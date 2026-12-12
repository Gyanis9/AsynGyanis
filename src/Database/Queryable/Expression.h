/**
 * @file Expression.h
 * @brief 类型安全的表达式构建器 —— 提供流畅的链式语法构建 WhereCondition
 * @author Gyanis
 * @date 2026-09-12
 * @version 1.0.0
 * @copyright Copyright (c) . All rights reserved.
 *
 * @details 用运算符重载与成员函数构建 WhereCondition：比较运算符（==、!=、<、<=、>、>=）、
 *          逻辑组合（&&、||、!）、LIKE / IN 与 IS NULL / IS NOT NULL；与 nullptr 比较会自动
 *          转为 IS NULL / IS NOT NULL 语义。
 */
#pragma once

#include "Database/Common/BinaryBytes.h"
#include "Database/Queryable/Column.h"
#include "Database/Queryable/QueryNode.h"

#include <cstddef>
#include <string>
#include <type_traits>
#include <vector>

namespace AsynGyanis::Database::Queryable
{

    // ========================================================================
    // 内部辅助：C++ 值 → ParameterValue 转换
    // ========================================================================

    namespace Detail
    {

        // nullptr → nullptr_t
        inline ParameterValue toParameterValue(std::nullptr_t) noexcept
        {
            return nullptr;
        }

        /**
         * @brief bool 装箱进参数值
         *
         * @details bool 在 variant 里占独立一格，不能让它先被整数分支吃掉：一旦装箱成整数 1，求值侧
         *          就再也分不出 Boolean 与 Integer——两者在比较、排序与 NULL 传播上并不等价。
         * @param value 待装箱的布尔值
         * @return ParameterValue 持有 bool 备选
         */
        inline ParameterValue toParameterValue(bool value) noexcept
        {
            return value;
        }

        /**
         * @brief 有符号 64 位整数装箱进参数值
         *
         * @details 原样存一格 int64_t，不做收窄也不做符号转换：比较按位宽与符号域进行，提前归一化会让
         *          -1 与 18446744073709551615 这类边界值在比较时分不清。
         * @param value 待装箱的整数
         * @return ParameterValue 持有 int64_t 备选
         */
        inline ParameterValue toParameterValue(int64_t value) noexcept
        {
            return value;
        }

        /**
         * @brief 无符号 64 位整数装箱进参数值
         *
         * @details 与 int64_t 那条分属两个备选，不合并：uint64_t 的上半段装不进 int64_t，合并就得截断
         *          或转 double，两种都会改变比较结果。
         * @param value 待装箱的整数
         * @return ParameterValue 持有 uint64_t 备选
         */
        inline ParameterValue toParameterValue(uint64_t value) noexcept
        {
            return value;
        }

        /**
         * @brief 浮点数装箱进参数值
         *
         * @details 保持 IEEE-754 原值，不转定点也不转字符串：转字符串会丢掉 -0.0 与 NaN 的载荷，
         *          求值侧对这些值的比较语义由数据库层而非本层决定。
         * @param value 待装箱的浮点数
         * @return ParameterValue 持有 double 备选
         */
        inline ParameterValue toParameterValue(double value) noexcept
        {
            return value;
        }

        // std::string 移动存储（按值入参返回时本就是隐式移动，显式 std::move 会被
        // GCC 的 -Wredundant-move 拦下）
        inline ParameterValue toParameterValue(std::string value) noexcept
        {
            return value;
        }

        /**
         * @brief C 字符串装箱进参数值：先拷成 std::string 再存
         *
         * @details 必须复制——variant 里没有指针备选，而调用方传进来的字面量或临时缓冲区活不过本次语句。
         *          这条重载不带 noexcept：复制要分配内存，失败时抛 std::bad_alloc。
         * @param value 以 NUL 结尾的 C 字符串；空指针属调用方错误，本层不解引用也不校验
         * @return ParameterValue 持有 std::string 备选
         */
        inline ParameterValue toParameterValue(const char *value)
        {
            return std::string(value);
        }

        // std::string_view → std::string
        inline ParameterValue toParameterValue(const std::string_view value)
        {
            return std::string(value);
        }

        /**
         * @brief 二进制字节串装箱进参数值：二进制参数的规范入口
         *
         * @details 按值收下再直接返回，返回时的隐式移动省掉一次拷贝，故接受右值时没有额外代价。
         *          与 vector<std::byte> 那条是等价拼法，最终落到同一格备选，不会产生两种语义。
         * @param value 待装箱的字节串，所有权随按值入参移交
         * @return ParameterValue 持有二进制备选
         */
        inline ParameterValue toParameterValue(BinaryBytes value) noexcept
        {
            return value;
        }

        // std::vector<std::byte> → 二进制备选（等价拼法，经共享转换规范化成 BinaryBytes）
        inline ParameterValue toParameterValue(const std::vector<std::byte> &value)
        {
            return AsynGyanis::Database::Detail::toBinaryBytes<std::vector<std::byte>>(value);
        }

        /**
         * @brief 整数类型（非 bool、非 int64_t/uint64_t）→ int64_t 或 uint64_t
         *
         * @details 使用 if constexpr 在单模板中处理有符号与无符号，
         *          避免 MSVC 上两个模板默认参数 SFINAE 的歧义问题。
         */
        template<typename T>
        auto toParameterValue(T value) noexcept
                -> std::enable_if_t<std::is_integral_v<T> && !std::is_same_v<T, bool> && !std::is_same_v<T, int64_t> && !std::is_same_v<T, uint64_t>, ParameterValue>
        {
            if constexpr (std::is_signed_v<T>)
            {
                return static_cast<int64_t>(value);
            } else
            {
                return static_cast<uint64_t>(value);
            }
        }

        /**
         * @brief 枚举 → int64_t
         */
        template<typename T>
        auto toParameterValue(T value) noexcept -> std::enable_if_t<std::is_enum_v<T>, ParameterValue>
        {
            return static_cast<int64_t>(value);
        }

        /**
         * @brief 浮点数（非 double）→ double
         */
        template<typename T>
        auto toParameterValue(T value) noexcept -> std::enable_if_t<std::is_floating_point_v<T> && !std::is_same_v<T, double>, ParameterValue>
        {
            return static_cast<double>(value);
        }

    } // namespace Detail

    // ========================================================================
    // 内部辅助：构建 FieldReference 值对象
    // ========================================================================

    namespace Detail
    {
        /// 从 std::string_view 快速创建 FieldReference
        inline FieldReference makeFieldRef(const std::string_view name)
        {
            return FieldReference{.name = std::string(name)};
        }
    } // namespace Detail

    // ========================================================================
    // 比较运算符
    // ========================================================================

    /**
     * @brief 相等比较（column == value）
     *
     * @details 当 value 为 nullptr 时自动转为 IS NULL 语义。
     */
    template<typename T, typename MemberType, typename ValueType>
    WhereCondition operator==(const ColumnDescriptor<T, MemberType> &column, const ValueType &value)
    {
        if constexpr (std::is_same_v<ValueType, std::nullptr_t>)
        {
            return WhereCondition{.left = Detail::makeFieldRef(column.columnName), .op = SqlOperator::IsNull, .right = ParameterValue{nullptr}};
        } else
        {
            return WhereCondition{.left = Detail::makeFieldRef(column.columnName), .op = SqlOperator::Eq, .right = Detail::toParameterValue(value)};
        }
    }

    /**
     * @brief 字符串字面量的相等比较
     */
    template<typename T>
    WhereCondition operator==(const ColumnDescriptor<T, std::string> &column, const char *value)
    {
        return WhereCondition{.left = Detail::makeFieldRef(column.columnName), .op = SqlOperator::Eq, .right = ParameterValue{std::string(value)}};
    }

    /**
     * @brief 不等比较（column != value）
     *
     * @details 当 value 为 nullptr 时自动转为 IS NOT NULL 语义。
     */
    template<typename T, typename MemberType, typename ValueType>
    WhereCondition operator!=(const ColumnDescriptor<T, MemberType> &column, const ValueType &value)
    {
        if constexpr (std::is_same_v<ValueType, std::nullptr_t>)
        {
            return WhereCondition{.left = Detail::makeFieldRef(column.columnName), .op = SqlOperator::IsNotNull, .right = ParameterValue{nullptr}};
        } else
        {
            return WhereCondition{.left = Detail::makeFieldRef(column.columnName), .op = SqlOperator::Neq, .right = Detail::toParameterValue(value)};
        }
    }

    /**
     * @brief 字符串字面量的不等比较
     */
    template<typename T>
    WhereCondition operator!=(const ColumnDescriptor<T, std::string> &column, const char *value)
    {
        return WhereCondition{.left = Detail::makeFieldRef(column.columnName), .op = SqlOperator::Neq, .right = ParameterValue{std::string(value)}};
    }

    /**
     * @brief 小于比较（column < value）
     */
    template<typename T, typename MemberType, typename ValueType>
    WhereCondition operator<(const ColumnDescriptor<T, MemberType> &column, const ValueType &value)
    {
        return WhereCondition{.left = Detail::makeFieldRef(column.columnName), .op = SqlOperator::Lt, .right = Detail::toParameterValue(value)};
    }

    /**
     * @brief 字符串字面量的小于比较
     */
    template<typename T>
    WhereCondition operator<(const ColumnDescriptor<T, std::string> &column, const char *value)
    {
        return WhereCondition{.left = Detail::makeFieldRef(column.columnName), .op = SqlOperator::Lt, .right = ParameterValue{std::string(value)}};
    }

    /**
     * @brief 小于等于比较（column <= value）
     */
    template<typename T, typename MemberType, typename ValueType>
    WhereCondition operator<=(const ColumnDescriptor<T, MemberType> &column, const ValueType &value)
    {
        return WhereCondition{.left = Detail::makeFieldRef(column.columnName), .op = SqlOperator::Le, .right = Detail::toParameterValue(value)};
    }

    /**
     * @brief 字符串字面量的小于等于比较
     */
    template<typename T>
    WhereCondition operator<=(const ColumnDescriptor<T, std::string> &column, const char *value)
    {
        return WhereCondition{.left = Detail::makeFieldRef(column.columnName), .op = SqlOperator::Le, .right = ParameterValue{std::string(value)}};
    }

    /**
     * @brief 大于比较（column > value）
     */
    template<typename T, typename MemberType, typename ValueType>
    WhereCondition operator>(const ColumnDescriptor<T, MemberType> &column, const ValueType &value)
    {
        return WhereCondition{.left = Detail::makeFieldRef(column.columnName), .op = SqlOperator::Gt, .right = Detail::toParameterValue(value)};
    }

    /**
     * @brief 字符串字面量的大于比较
     */
    template<typename T>
    WhereCondition operator>(const ColumnDescriptor<T, std::string> &column, const char *value)
    {
        return WhereCondition{.left = Detail::makeFieldRef(column.columnName), .op = SqlOperator::Gt, .right = ParameterValue{std::string(value)}};
    }

    /**
     * @brief 大于等于比较（column >= value）
     */
    template<typename T, typename MemberType, typename ValueType>
    WhereCondition operator>=(const ColumnDescriptor<T, MemberType> &column, const ValueType &value)
    {
        return WhereCondition{.left = Detail::makeFieldRef(column.columnName), .op = SqlOperator::Ge, .right = Detail::toParameterValue(value)};
    }

    /**
     * @brief 字符串字面量的大于等于比较
     */
    template<typename T>
    WhereCondition operator>=(const ColumnDescriptor<T, std::string> &column, const char *value)
    {
        return WhereCondition{.left = Detail::makeFieldRef(column.columnName), .op = SqlOperator::Ge, .right = ParameterValue{std::string(value)}};
    }

    // ========================================================================
    // 逻辑组合运算符
    // ========================================================================

    /**
     * @brief 逻辑与组合（&& → AND），右值版本
     *
     * @details 将两个条件用 AND 组合成复合条件节点。
     *          子条件存入 children，由 Queryable::buildConditionString() 递归展开。
     */
    inline WhereCondition operator&&(WhereCondition &&leftCondition, WhereCondition &&rightCondition)
    {
        WhereCondition result;
        result.op    = SqlOperator::And;
        result.right = ParameterValue{nullptr};
        result.children.reserve(2);
        result.children.push_back(std::move(leftCondition));
        result.children.push_back(std::move(rightCondition));
        return result;
    }

    /**
     * @brief 逻辑与组合（&& → AND），左值版本（拷贝子条件）
     */
    inline WhereCondition operator&&(const WhereCondition &leftCondition, const WhereCondition &rightCondition)
    {
        WhereCondition result;
        result.op    = SqlOperator::And;
        result.right = ParameterValue{nullptr};
        result.children.reserve(2);
        result.children.push_back(leftCondition);
        result.children.push_back(rightCondition);
        return result;
    }

    /**
     * @brief 逻辑或组合（|| → OR），右值版本
     */
    inline WhereCondition operator||(WhereCondition &&leftCondition, WhereCondition &&rightCondition)
    {
        WhereCondition result;
        result.op    = SqlOperator::Or;
        result.right = ParameterValue{nullptr};
        result.children.reserve(2);
        result.children.push_back(std::move(leftCondition));
        result.children.push_back(std::move(rightCondition));
        return result;
    }

    /**
     * @brief 逻辑或组合（|| → OR），左值版本（拷贝子条件）
     */
    inline WhereCondition operator||(const WhereCondition &leftCondition, const WhereCondition &rightCondition)
    {
        WhereCondition result;
        result.op    = SqlOperator::Or;
        result.right = ParameterValue{nullptr};
        result.children.reserve(2);
        result.children.push_back(leftCondition);
        result.children.push_back(rightCondition);
        return result;
    }

    /**
     * @brief 逻辑非（! → NOT），右值版本
     */
    inline WhereCondition operator!(WhereCondition &&condition)
    {
        WhereCondition result;
        result.op    = SqlOperator::Not;
        result.right = ParameterValue{nullptr};
        result.children.reserve(1);
        result.children.push_back(std::move(condition));
        return result;
    }

    /**
     * @brief 逻辑非（! → NOT），左值版本（拷贝子条件）
     */
    inline WhereCondition operator!(const WhereCondition &condition)
    {
        WhereCondition result;
        result.op    = SqlOperator::Not;
        result.right = ParameterValue{nullptr};
        result.children.reserve(1);
        result.children.push_back(condition);
        return result;
    }

    // ========================================================================
    // LIKE / IN 表达式
    // ========================================================================

    /**
     * @brief LIKE 模式匹配
     *
     * @tparam T          结构体类型
     * @tparam MemberType 成员类型
     * @param column  字段描述符
     * @param pattern LIKE 模式字符串，如 "%张%"
     * @return WhereCondition 表示 column LIKE pattern 的条件
     */
    template<typename T, typename MemberType>
    WhereCondition like(const ColumnDescriptor<T, MemberType> &column, const std::string &pattern)
    {
        return WhereCondition{.left = Detail::makeFieldRef(column.columnName), .op = SqlOperator::Like, .right = ParameterValue{pattern}};
    }

    namespace Detail
    {
        /**
         * @brief 把一段任意文本转义成 LIKE 模式里的字面量片段
         * @details % 与 _ 在 LIKE 的模式语言里是通配符，转义符本身也要转义，否则取值 "!%"
         *          会被读成「一个转义过的 %」。配合 LikeLiteral 补出的 ESCAPE '!' 子句使用。
         * @param text 待匹配的字面文本，按字节处理、不解释编码
         * @return std::string 转义后的文本，可直接与通配符拼成 LIKE 模式
         *
         * @note 转义符选 '!' 而不是常见的 '\\'：MySQL 默认模式下字符串里的反斜杠本身是转义符，
         *       SQL 文本里写 ESCAPE '\' 会被解析成「引号被转义」而未闭合，换成 ESCAPE '\\' 又会在
         *       sql_mode 含 NO_BACKSLASH_ESCAPES 时变成两个字符。'!' 在两种模式下都是它自己，
         *       于 SQLite 与 MySQL 都不需要额外处理。
         */
        [[nodiscard]] inline std::string escapeLikeLiteralText(const std::string_view text)
        {
            std::string escaped;
            // 最坏情况是每个字符前都要补一个转义符：一次定够，避免边拼边扩容
            escaped.reserve(text.size() * 2U);
            for (const char character: text)
            {
                if (character == '%' || character == '_' || character == '!')
                {
                    escaped += kLikeEscapeCharacter;
                }
                escaped += character;
            }
            return escaped;
        }

        /**
         * @brief 造一个字面量匹配条件（contains / startsWith / endsWith 共用的那一份实现）
         * @param columnName 列名
         * @param pattern 已含通配符与转义的完整模式
         * @return WhereCondition op 为 LikeLiteral 的条件
         */
        [[nodiscard]] inline WhereCondition makeLikeLiteralCondition(const std::string_view columnName, std::string pattern)
        {
            return WhereCondition{.left = makeFieldRef(columnName), .op = SqlOperator::LikeLiteral, .right = ParameterValue{std::move(pattern)}};
        }
    } // namespace Detail

    /**
     * @brief 构造「包含」条件：字段值含有给定的字面文本
     * @details 与 like() 的分工：like() 的入参是模式（% 与 _ 按通配符解释），本函数的入参是
     *          字面文本，其中的 % _ \ 按字符本身匹配。把外部输入直接交给 like() 会让一个
     *          恰好含 % 的搜索词放宽成「匹配任意内容」（选择性归零、退化成整表扫描），
     *          因此「用户输入的子串检索」应当走本函数而不是 like()。
     * @tparam T 结构体类型
     * @tparam MemberType 成员类型
     * @param column 字段描述符
     * @param text 要包含的字面文本；空串时等价于「匹配所有非 NULL 行」
     * @return WhereCondition 字面量包含条件
     */
    template<typename T, typename MemberType>
    WhereCondition contains(const ColumnDescriptor<T, MemberType> &column, const std::string &text)
    {
        return Detail::makeLikeLiteralCondition(column.columnName, "%" + Detail::escapeLikeLiteralText(text) + "%");
    }

    /**
     * @brief 构造「以前缀开头」条件：字段值以给定的字面文本开头
     * @details 通配符只加在尾部，前缀部分逐字符按字面量匹配；语义与取舍同 contains()。
     * @tparam T 结构体类型
     * @tparam MemberType 成员类型
     * @param column 字段描述符
     * @param prefix 作为前缀的字面文本；空串时等价于「匹配所有非 NULL 行」
     * @return WhereCondition 字面量前缀条件
     */
    template<typename T, typename MemberType>
    WhereCondition startsWith(const ColumnDescriptor<T, MemberType> &column, const std::string &prefix)
    {
        return Detail::makeLikeLiteralCondition(column.columnName, Detail::escapeLikeLiteralText(prefix) + "%");
    }

    /**
     * @brief 构造「以后缀结尾」条件：字段值以给定的字面文本结尾
     * @details 通配符只加在头部，后缀部分逐字符按字面量匹配；语义与取舍同 contains()。
     * @tparam T 结构体类型
     * @tparam MemberType 成员类型
     * @param column 字段描述符
     * @param suffix 作为后缀的字面文本；空串时等价于「匹配所有非 NULL 行」
     * @return WhereCondition 字面量后缀条件
     */
    template<typename T, typename MemberType>
    WhereCondition endsWith(const ColumnDescriptor<T, MemberType> &column, const std::string &suffix)
    {
        return Detail::makeLikeLiteralCondition(column.columnName, "%" + Detail::escapeLikeLiteralText(suffix));
    }

    /**
     * @brief IN 集合判断
     *
     * @tparam T          结构体类型
     * @tparam MemberType 成员类型
     * @tparam Container  容器类型，需支持迭代和 value_type
     * @param column  字段描述符
     * @param values  值集合
     * @return WhereCondition 表示 column IN (values) 的条件
     */
    template<typename T, typename MemberType, typename Container>
    WhereCondition in(const ColumnDescriptor<T, MemberType> &column, const Container &values)
    {
        std::vector<ParameterValue> convertedValues;
        convertedValues.reserve(std::size(values));

        for (const auto &value: values)
        {
            convertedValues.push_back(Detail::toParameterValue(value));
        }

        WhereCondition result;
        result.left     = Detail::makeFieldRef(column.columnName);
        result.op       = SqlOperator::In;
        result.right    = ParameterValue{static_cast<int64_t>(0)};
        result.inValues = std::move(convertedValues);
        return result;
    }

    // ========================================================================
    // OrderByClause 构建辅助
    // ========================================================================

    /**
     * @brief 创建升序排序子句
     *
     * @param columnName 列名
     * @return OrderByClause 升序排序子句
     * @warning `columnName` 按原样拼进 SQL（见 Queryable::select() 的信任边界说明）：只接受编译期常量
     *          或可信文本，用户输入一律走参数绑定
     */
    inline OrderByClause asc(const std::string_view columnName)
    {
        return OrderByClause{.field = FieldReference{.name = std::string(columnName)}, .descending = false};
    }

    /**
     * @brief 创建降序排序子句
     *
     * @param columnName 列名
     * @return OrderByClause 降序排序子句
     * @warning `columnName` 按原样拼进 SQL（见 Queryable::select() 的信任边界说明）：只接受编译期常量
     *          或可信文本，用户输入一律走参数绑定
     */
    inline OrderByClause desc(const std::string_view columnName)
    {
        return OrderByClause{.field = FieldReference{.name = std::string(columnName)}, .descending = true};
    }

} // namespace AsynGyanis::Database::Queryable
