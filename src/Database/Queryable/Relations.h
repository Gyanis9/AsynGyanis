/**
 * @file Relations.h
 * @brief 显式关系装载：关系声明与「分批补取」的取值转换
 * @author Gyanis
 * @date 2026-10-15
 * @version 1.0.0
 * @copyright Copyright (c) . All rights reserved.
 *
 * @details 这一层的取向是显式装载：关系写在 `TableSchema<T>` 里（`kRelations`），要在查询上
 *          点名装载（`Queryable<T>::then()`）。本仓刻意不做懒加载代理——在协程运行时里「访问属性
 *          会挂起」是最容易咬人的形状（Dapper 的 `Split`、EF 的 `Include`、SqlSugar 的 `Includes`
 *          同样都是显式装载）。
 */

#pragma once

#include "AsynGyanisExport.h"

#include "Base/Exception/LogicException.h"

#include "Database/Common/DatabaseValue.h"
#include "Database/Queryable/QueryNode.h"

#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace AsynGyanis::Database::Queryable
{
    /**
     * @brief 一条关系的声明：成员指针 + 外键列名
     * @tparam OwnerType 声明它的行类型（`TableSchema<OwnerType>` 里写 `kRelations`）
     * @tparam MemberType 承载被装载对象的那一个成员的类型，方向由它决定：
     * `std::vector<U>` → 一对多：外键列在 U 的表里（指向本行的主键）；
     * `U` / `std::optional<U>` → 多对一：外键列在 本行所在的表里（指向 U 的主键）。
     *
     * @details 方向不另设枚举、由成员类型本身决定：装载时要回答的第一个问题就是「要不要摊成多行」，
     *          而成员是不是容器已经把答案写死了；再加一个方向字段，就有「字段与成员类型打架」这种
     *          只能靠运行期检查才发现的坏状态。代价是关系声明与成员声明绑死，改成员类型
     *          （vector → optional）会同时翻转装载语句的形状，这一点由编译期而非运行期暴露。
     * @note 用成员指针而非偏移量：装载时仍按类型安全的方式写回成员，成员可见性与布局变化都不会踩空
     */
    template<typename OwnerType, typename MemberType>
    struct RelationDescriptor
    {
        MemberType OwnerType::*memberPointer    = nullptr; ///< 装载结果落在这个成员上
        std::string_view       foreignKeyColumn = {};      ///< 外键列名，归属哪张表见上面 @tparam 的说明
    };

    /**
     * @brief 创建一条关系声明（编译期）
     * @tparam OwnerType 行类型（自动推导）
     * @tparam MemberType 成员类型（自动推导，决定方向）
     * @param memberPointer 装载结果落在哪个成员上
     * @param foreignKeyColumn 外键列名（多对一时是本表列，一对多时是对方表的列）
     * @return consteval RelationDescriptor<OwnerType, MemberType> 关系声明
     */
    template<typename OwnerType, typename MemberType>
    consteval auto Relation(MemberType OwnerType::*memberPointer, const std::string_view foreignKeyColumn) noexcept -> RelationDescriptor<OwnerType, MemberType>
    {
        return RelationDescriptor<OwnerType, MemberType>{.memberPointer = memberPointer, .foreignKeyColumn = foreignKeyColumn};
    }

    namespace Detail
    {
        /**
         * @brief 关系成员形状的默认判定：裸成员类型即「对一行」的多对一
         * @details 三个字段是装载路径唯一要看的分叉：RowType 决定去查哪张表，isCollection 决定
         *          补取一次拿多行还是拿一行，isOptional 决定查不到时是留空还是保持原值。
         *          用主模板加两个偏特化而不是一堆 if constexpr，是为了让不受支持的关系形状
         *          （如 std::map<U>）在实例化时直接没有匹配，而不是静默落进某个兜底分支。
         * @tparam MemberType 成员类型（vector<U> / optional<U> / U）
         */
        template<typename MemberType>
        struct RelationTarget
        {
            using RowType                      = MemberType; ///< 被装载的行类型
            static constexpr bool isCollection = false;      ///< false＝多对一（本条指向一行）
            static constexpr bool isOptional   = false;      ///< 是否可空（决定缺失时留空还是保持原值）
        };

        /**
         * @brief 一对多的形状：std::vector<U> 表示「本行关联到 U 的多行」
         * @details 此时外键列在 U 的表里、指向本行的主键，补取按「U.外键 IN (本批主键)」一次批量拉回，
         *          再按外键分组写回各自的行——不按行发 N 次查询，批量装载的代价是一趟往返而不是 N 趟。
         * @tparam RelatedRowType 被装载的行类型
         */
        template<typename RelatedRowType>
        struct RelationTarget<std::vector<RelatedRowType>>
        {
            using RowType                      = RelatedRowType; ///< 被装载的行类型
            static constexpr bool isCollection = true;            ///< 集合：一个本行对应多行关联行
            static constexpr bool isOptional   = false;           ///< 集合本身不必区分「空」与「未装载」
        };

        /**
         * @brief 可空多对一的形状：std::optional<U> 表示「关联目标可能不存在」
         * @details 与裸 U 的差别只在缺失语义：查不到时 optional 落空，而裸成员保持不动。
         *          不把裸 U 也当成可空，是因为裸成员的「无值」只能靠默认构造值表示，
         *          那样与「真的关联到一条值等于默认值的行」无法区分。
         * @tparam RelatedRowType 被装载的行类型
         */
        template<typename RelatedRowType>
        struct RelationTarget<std::optional<RelatedRowType>>
        {
            using RowType                      = RelatedRowType; ///< 被装载的行类型
            static constexpr bool isCollection = false;           ///< 单个关联目标
            static constexpr bool isOptional   = true;            ///< 缺失时落空，而非留给默认值
        };

        /**
         * @brief 把行键（DatabaseValue）转成查询树能绑定的参数
         * @details 键只可能是标量：整型、文本、浮点、布尔、二进制与空值。复合类型（列表/哈希）
         *          不可能是键——拿它当键是调用方写错了（`kPrimaryKey` 指的列类型不对），
         *          当场抛 `LogicException` 而不是生成一条服务端必拒的语句
         * @param key 键值
         * @param columnName 键所在的列名（报错文案里点名）
         * @return ParameterValue 绑定值
         * @throws Base::LogicException 键是复合类型
         */
        [[nodiscard]] inline ParameterValue toParameterValueFromKey(const DatabaseValue &key, const std::string_view columnName)
        {
            return std::visit(
                    [&columnName](const auto &concrete) -> ParameterValue
                    {
                        using ValueType = std::decay_t<decltype(concrete)>;
                        if constexpr (std::is_same_v<ValueType, std::monostate>)
                        {
                            return nullptr;
                        } else if constexpr (std::is_same_v<ValueType, bool> || std::is_same_v<ValueType, std::int64_t> || std::is_same_v<ValueType, double> ||
                                             std::is_same_v<ValueType, std::string> || std::is_same_v<ValueType, std::vector<std::uint8_t>>)
                        {
                            return concrete;
                        } else if constexpr (std::is_same_v<ValueType, Decimal>)
                        {
                            // 键落在十进制列上时按文本交给参数层：ParameterValue 没有 Decimal 这一档
                            // （它只服务查询条件的字面量），而十进制文本正是各家引擎都能精确收下的形态
                            return concrete.text();
                        } else if constexpr (std::is_same_v<ValueType, Timestamp> || std::is_same_v<ValueType, LocalDateTime>)
                        {
                            // 日期时间当外键时不折成文本再交给参数层：文本形态是按引擎分家的
                            // （MySQL 不带偏移、PostgreSQL 的 timestamptz 必须带 +00、SQLite 自带 Z），
                            // 而这一层拿不到「我是哪家」的信息。猜一种就是让关联条件静默失效，
                            // 所以点明原因：真需要按时间关联的模型请用整型或文本键
                            throw Base::LogicException("关系装载：列 \"" + std::string(columnName) +
                                                       "\" 的值是日期时间，不能当键用——"
                                                       "日期时间的文本形态按引擎不同（本层不知道是哪一家），请改用整型或文本类型的键");
                        } else
                        {
                            throw Base::LogicException("关系装载：列 \"" + std::string(columnName) + "\" 的值是复合类型，不能当键用——请检查 TableSchema 里那一格指向的列");
                        }
                    },
                    key);
        }
    } // namespace Detail

} // namespace AsynGyanis::Database::Queryable
