/**
 * @file DatabaseConnection.h
 * @brief 数据库连接抽象基类
 * @author Gyanis
 * @date 2026-09-11
 * @version 1.0.0
 * @copyright Copyright (c) . All rights reserved.
 */
#pragma once

#include "AsynGyanisExport.h"

#include "Database/Common/ConnectionConfig.h"
#include "Database/Common/DatabaseResult.h"
#include "Database/Common/DatabaseType.h"

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace AsynGyanis::Database
{
    /**
     * @brief 数据库连接抽象基类
     *
     * @details 所有驱动（MySQL、PostgreSQL、Redis、SQLite）都继承本类，调用方只依赖本接口。
     *          生命周期：构造 → connect() → execute() → disconnect() → 析构。m_isConnected 是
     *          连接状态的唯一真值来源，派生类必须在 connect()/disconnect() 里同步维护它；
     *          isConnected() 必须是纯状态查询（各驱动均刻意不发网络探活），池在获取/归还热路径上调用它。
     */
    class ASYN_DATABASE_API DatabaseConnection
    {
    public:
        /**
         * @brief 一次失败的记录：中文文本 + 与之配对的驱动原生错误码
         *
         * @details 驱动一直把原生码拼在文本末尾（见 composeNativeErrorText），于是调用方要判
         *          「这条语句该不该重试」就只能去匹配中文——而 QueryExecutionException 拆成独立
         *          类型的全部理由就是重试语义不同。这里把码单独存一份，并用一条规则防住最容易
         *          犯的错：任何只写文本的赋值与 clear() 都会把码重置为「未知」，因此码永远不会
         *          配到上一条错误的文本上（各驱动的失败路径里既有带码的 capture*，也有只写文本的
         *          分支，混用是常态而不是边角情况）。
         * @note 之所以不在读取时现取句柄的错误码：MySQL 的语句错误挂在语句句柄上，连接级
         *       mysql_errno 此刻读到的可能还是上一条命令的码——该驱动自己的注释就写着这条。
         */
        class ErrorRecord
        {
        public:
            /// 驱动没有给出可与本条文本对应的错误码时的取值
            static constexpr std::int64_t kUnknownNativeCode = -1;

            /**
             * @brief 只写文本：把原生码一并重置为「未知」
             * @param text 中文错误文本
             * @return ErrorRecord& 自身引用
             */
            ErrorRecord &operator=(std::string text) noexcept
            {
                m_text       = std::move(text);
                m_nativeCode = kUnknownNativeCode;
                return *this;
            }

            /**
             * @brief 在既有文本尾部追加一段说明，原生码保持不变
             * @details 追加句是对同一次失败的补充说明（例如「只读语句时限未能下发」），
             *          换掉码反而会让它配到别的文本上去
             * @param extra 追加的文本
             * @return ErrorRecord& 自身引用
             */
            ErrorRecord &operator+=(std::string_view extra)
            {
                m_text.append(extra);
                return *this;
            }

            /**
             * @brief 记录一次带驱动原生码的失败：文本与码成对写入
             * @param text 中文错误文本
             * @param nativeCode 驱动给出的原生错误码
             */
            void assignNative(std::string text, std::int64_t nativeCode) noexcept
            {
                m_text       = std::move(text);
                m_nativeCode = nativeCode;
            }

            /**
             * @brief 清空文本，并把原生码重置为「未知」
             */
            void clear() noexcept
            {
                m_text.clear();
                m_nativeCode = kUnknownNativeCode;
            }

            /**
             * @brief 是否还没有记录任何错误文本
             * @return true 文本为空（此时原生码同为「未知」）
             */
            [[nodiscard]] bool empty() const noexcept
            {
                return m_text.empty();
            }

            /**
             * @brief 取错误文本
             * @return const std::string& 中文错误文本，无错误时为空串
             */
            [[nodiscard]] const std::string &text() const noexcept
            {
                return m_text;
            }

            /**
             * @brief 取与本条文本配对的驱动原生码
             * @return std::int64_t 原生码；驱动未给码时为 kUnknownNativeCode
             */
            [[nodiscard]] std::int64_t nativeCode() const noexcept
            {
                return m_nativeCode;
            }

        private:
            std::string  m_text{};                         ///< 中文错误文本
            std::int64_t m_nativeCode{kUnknownNativeCode}; ///< 与 m_text 配对的原生码
        };

        /**
         * @brief 默认构造函数
         */
        DatabaseConnection() = default;

        /**
         * @brief 虚析构函数，确保派生类经基类指针释放时正确析构
         */
        virtual ~DatabaseConnection() = default;

        DatabaseConnection(const DatabaseConnection &) = delete;

        DatabaseConnection &operator=(const DatabaseConnection &) = delete;

        DatabaseConnection(DatabaseConnection &&) = delete;

        DatabaseConnection &operator=(DatabaseConnection &&) = delete;

        /**
         * @brief 建立与数据库的连接
         * @return true 连接成功；false 失败，原因见 lastError()
         * @note 重复调用应当是幂等的：已连接时直接返回 true
         */
        virtual bool connect() = 0;

        /**
         * @brief 断开连接并释放底层句柄
         * @note 未连接时调用必须安全返回，不得崩溃
         */
        virtual void disconnect() = 0;

        /**
         * @brief 判断当前是否处于可用连接状态
         * @return true 已连接
         */
        [[nodiscard]] virtual bool isConnected() const = 0;

        /**
         * @brief 借出前的有效性探针：真去问一次对面还在不在（连接池按配置可选启用）
         * @details 与 isConnected() 的分工要分清：后者是纯状态读（本仓各驱动的约定，热路径上
         *          随便调），它只说「本端还不知道连接已断」；本函数允许花一次往返，因此只在
         *          `PoolConfig::probeBeforeAcquire` 打开时由池在借出前调一次。
         *          默认实现退回 isConnected()：没有更省的办法时就如实报「只读状态」，不要让某个
         *          驱动为了填这个口子去发一条它并不支持的命令。
         *          各驱动实际问的是什么（按「这条通路存在吗」逐条核过，不是省事才不重写）：
         *          MySQL 走 `mysql_ping`、Redis 走一条 `PING`，两者都是真的往返；PostgreSQL 不重写
         *          是因为 `PQstatus` 已经是 isConnected() 的第三个判据（对端单方面断开时它翻成
         *          CONNECTION_BAD），再发一条真查询要占回复流、还得处理事务中途执行的结果，收益不抵
         *          这份复杂；SQLite 是本地文件，没有对面可问，而 `sqlite3_get_autocommit`
         *          读的是句柄内的事务标志——它已由归还路径的 resetSessionState() 消费（判「上一位
         *          留没留事务」），拿它当存活探针只会把「读得出标志」说成「链路还活着」。
         * @note 不得抛异常：池在借出路径上调用它，抛出会把一次借用变成调用方的异常，而这里的
         *       失败本来就有明确的处置（丢弃这条连接、换下一条或重建）
         * @return true 这条连接还能对话；false 已失联或探测失败
         */
        [[nodiscard]] virtual bool probeAlive() noexcept
        {
            return isConnected();
        }

        /**
         * @brief 本连接最近一次建立成功的时刻
         * @details 连接池按它判「存活期是否已到」，因此这个时刻必须跟着连接本身走，而不是记在池
         *          的某张表里：连接被借出、归还、再借出的整段途中池拿不到一个稳定的载体。
         * @return std::chrono::steady_clock::time_point 由 markEstablishedAt() 定下的时刻；
         *         从未被定过则为构造时刻
         */
        [[nodiscard]] std::chrono::steady_clock::time_point establishedAt() const noexcept
        {
            return m_establishedAt;
        }

        /**
         * @brief 把「建立成功」的时刻记下来
         * @details 由连接池在 connect() 返回 true 之后调用一次。重连要刷新它，否则一条反复握手失败
         *          的连接会被按第一次成功的时刻判成过期。
         * @param moment 建立成功的时刻（通常紧挨着 connect() 返回时取一次 steady_clock）
         */
        void markEstablishedAt(const std::chrono::steady_clock::time_point moment) noexcept
        {
            m_establishedAt = moment;
        }

        /**
         * @brief 归还连接池时的会话状态复位（默认什么都不做）
         * @details 池在把连接放回空闲栈或直接交给等待者之前调用一次。会话级状态（未发送的
         *          管道缓冲、临时表、未提交的事务……）必须在这里清掉，否则会串给下一个借用者：
         *          Redis 的管道缓冲就是活例子——残留命令会被下一个借用者的 flushPipeline() 代发，
         *          回复按下标错位且毫无报错
         * @note 不得抛异常（池的归还路径不处理异常），实现必须是幂等的
         * @note 命令超时不在派生类的这条路径上：池调用本方法之后另行调用 restoreQueryTimeoutBaseline()，
         *       把借用者改过的 queryTimeout() 退回建连时记下的基线。三个驱动都吃这一份值，
         *       因此它只在一处复位，不随驱动各写一遍
         * @return true 会话已干净（或本来就没有要复位的东西）；false 没能复位干净——池据此把这条
         *         连接丢掉，而不是让它带着上一个借用者留下的事务回到空闲栈
         */
        [[nodiscard]] virtual bool resetSessionState() noexcept
        {
            return true;
        }

        /**
         * @brief 执行数据库命令（SQL 语句或 Redis 命令）
         * @param command 命令文本
         * @return std::unique_ptr<DatabaseResult> 结果集；失败返回 nullptr，原因见 lastError()
         */
        [[nodiscard]] virtual std::unique_ptr<DatabaseResult> execute(std::string_view command) = 0;

        /**
         * @brief 执行带参数的数据库命令（参数按位置绑定）
         *
         * @details 取值以绑定方式送入数据库而不是拼进 SQL 文本，因此含单引号、"--"、分号的字符串
         *          只会被当作普通数据（见 SqlStatement.h）；parameters[i] 绑定到第 i 个占位符。
         *          默认实现把 lastError() 置为中文提示并返回 nullptr，刻意不退化调用不带参数的
         *          execute()：那样占位符会全部按 NULL 执行，是最难排查的一类静默错误。
         *
         * @param command    带占位符的命令文本
         * @param parameters 按占位符出现顺序排列的绑定参数
         * @return std::unique_ptr<DatabaseResult> 结果集；失败或驱动不支持时返回 nullptr，
         *         原因见 lastError()
         * @note 参数个数与占位符个数不一致时必须失败而不是按缺省值执行；
         *       实现方应拒绝无法安全绑定的参数类型（如容器类型）并给出中文错误
         */
        [[nodiscard]] virtual std::unique_ptr<DatabaseResult> execute(const std::string_view command, const std::span<const DatabaseValue> parameters)
        {
            // 两个入参都不使用：本实现只负责给出明确的中文错误，不执行任何命令
            static_cast<void>(command);
            static_cast<void>(parameters);

            m_lastError = std::string("该驱动暂不支持参数化查询（") + databaseTypeName(databaseType()) + "）：请改用不带参数的 execute()，或为该驱动实现参数绑定";
            return nullptr;
        }

        /**
         * @brief 执行命令并交出流式结果集（行留在服务端，每调用一次 next() 才取一行）
         *
         * @details 它存在的唯一理由是大结果集的内存量级：execute() 走预读，整份行数据一次复制进客户端，
         *          而「读一千万行」与「读十行」在本框架里不该花同一份内存。默认实现把 lastError()
         *          置为中文提示并返回 nullptr，刻意不退化成预读的 execute()——那会让调用方以为自己在
         *          流式读、实际却把整份结果搬进内存，是最难排查的那类静默退化（与上面参数化那条同一判据）。
         *          当前覆写有三处：MySQL 的文本协议（mysql_use_result 逐行取数）与带参路径
         *          （预处理语句 + 预取窗口，见同名带参重载）、PostgreSQL 的单行模式；SQLite 与
         *          Redis、以及 ORM 链路走本默认实现的拒绝。SQLite 的素材已具备——它的结果集
         *          本就按游标取行（SqliteResult），接上它是排期问题而不是能力缺口。
         *
         * @warning 实现方要接受三条与预读不同的契约（逐条的理由写在 MySqlResult 的类注释与它自己的方法上）：
         *          结果集必须比产出它的连接短命；在它消费完或析构之前，那条连接不能再执行任何语句
         *          （把行留在网线对端的实现才受这条约束——MySQL 与 PostgreSQL；SQLite 的本地
         *          游标可与其它语句共存，这是有意差异，见它的 executeStreaming 说明）；
         *          rowCount() 回 0 的含义是「未知」，isEmpty() 不许据此宣称结果为空。
         *
         * @param command 命令文本（只对有返回列的语句有意义；写语句没有可流式的结果集）
         * @return std::unique_ptr<DatabaseResult> 流式结果集；失败或驱动不支持时返回 nullptr，
         *         原因见 lastError()
         */
        [[nodiscard]] virtual std::unique_ptr<DatabaseResult> executeStreaming(std::string_view command)
        {
            // 入参不使用：本实现只负责给出明确的中文原因，不执行任何命令
            static_cast<void>(command);

            m_lastError = std::string("该驱动暂不支持流式结果集（") + databaseTypeName(databaseType()) + "）：请改用 execute()（整份预读），或为该驱动实现逐行取数";
            return nullptr;
        }

        /**
         * @brief 执行带参数的命令并交出流式结果集（参数绑定与大结果集同时成立时用）
         *
         * @details 默认实现与上一支同一条口径：把 lastError() 置为中文提示并返回 nullptr，
         *          刻意不退化成 execute(command, parameters) 的整份预读——那会让调用方以为
         *          自己在流式读、实际却把整份结果搬进内存。「带参解绑」与「长结果集」撞在一起时，
         *          调用方要么显式落回预读（看见了内存代价），要么换一条实现了本路径的驱动。
         * @param command 命令文本
         * @param parameters 绑定参数（个别驱动的绑定语义与 execute(command, parameters) 同口径）
         * @return std::unique_ptr<DatabaseResult> 流式结果集；失败或驱动不支持时返回 nullptr，
         *         原因见 lastError()
         */
        [[nodiscard]] virtual std::unique_ptr<DatabaseResult> executeStreaming(const std::string_view command, const std::span<const DatabaseValue> parameters)
        {
            static_cast<void>(command);
            static_cast<void>(parameters);

            m_lastError = std::string("该驱动暂不支持带参数的流式结果集（") + databaseTypeName(databaseType()) + "）：请改用 execute()（整份预读），或为该驱动实现带参逐行取数";
            return nullptr;
        }

        /**
         * @brief 请求中断当前正在执行的命令
         * @details 供另一条线程在超时或取消时调用：驱动应尽快让正在跑的 execute/executeStreaming
         *          以失败返回，而不是等它自然结束。中断过的语句可能留下未完成的事务，调用方应回滚
         *          并丢弃这条连接，不要直接交回池里复用。
         * @return true 已向驱动发出中断请求
         * @return false 该驱动不支持中断，或连接尚未建立
         * @note 实现必须线程安全且不阻塞；对空闲连接发出的请求可能落到下一条语句，调用方应在
         *       确认有语句在执行时再请求
         */
        [[nodiscard]] virtual bool requestQueryCancel() noexcept
        {
            return false;
        }

        /**
         * @brief 获取数据库类型
         * @return DatabaseType 具体驱动对应的类型枚举
         */
        [[nodiscard]] virtual DatabaseType databaseType() const = 0;

        /**
         * @brief 获取最后一次错误信息
         * @return std::string 错误描述，无错误时为空串
         */
        [[nodiscard]] virtual std::string lastError() const
        {
            return m_lastError.text();
        }

        /**
         * @brief 取最近一次失败的驱动原生错误码
         * @details 与 lastError() 出自同一条记录，因此这个码一定对应那句文本：只写文本的
         *          赋值会把码重置为 -1（见 ErrorRecord）。有了它，调用方才能按「该不该重试」
         *          分支——MySQL 的 1213 死锁与 1062 唯一键冲突在文本上都是「执行失败」，
         *          处置却相反。
         * @return std::int64_t 驱动原生码；驱动未给码或本条文本没带码时为 -1
         */
        [[nodiscard]] std::int64_t lastNativeErrorCode() const noexcept
        {
            return m_lastError.nativeCode();
        }

        /**
         * @brief 一次没执行成功的命令：中文原因 + 与之配对的驱动原生码
         * @details 两格成对存在：只看 message 分不出「死锁」与「唯一键冲突」——文本上都写着执行失败，
         *          处置却相反（一个重试、一个报冲突），所以把原生码一起带出来。
         * @note nativeCode 为 -1 表示这条原因没配到码（与 lastNativeErrorCode() 同一取值），
         *       此时调用方不应再按码分支，只能按文本或直接失败处置。
         */
        struct ExecutionFailure
        {
            std::string  message;                                     ///< 失败原因（来自驱动那侧的中文文本）
            std::int64_t nativeCode{ErrorRecord::kUnknownNativeCode}; ///< 驱动原生码；-1＝本条原因没有配到码（与 lastNativeErrorCode() 同一取值）
        };

        /**
         * @brief 执行数据库命令，并把失败原因随结果一起交回来
         * @param command 命令文本
         * @return std::expected<std::unique_ptr<DatabaseResult>, ExecutionFailure> 成功为结果集，失败为原因
         * @details 这是 execute() 的「带成因」版本：后者失败只回一个空指针，原因留在连接对象里等
         *          lastError() 去读，于是每处调用都要自己写「判空 + 抄文本」，而这份原因是长在连接
         *          对象上的——连接归还池之后再读，读到的是下一个借用者那条命令的失败。本包装在
         *          execute() 返回的那一刻就把文本与原生码抄进返回值，调用方拿到的错误与那条命令一一对应，
         *          也因此可以在把连接还回去之后再处置失败（重试、降级、落日志）。
         * @note 不改 execute() 的签名：那三个驱动的实现、ORM 层与全部用例都按「空指针 + lastError()」
         *        这一约定写着，动它是把一层便利改成一次全仓重写
         * @note 驱动没留下任何文本时（已知退化情形）交回一句明确的「未给出原因」，而不是空字符串——
         *        空错误的失败比错误本身更难查
         */
        [[nodiscard]] std::expected<std::unique_ptr<DatabaseResult>, ExecutionFailure> executeChecked(const std::string_view command)
        {
            return wrapExecutionResult(execute(command));
        }

        /**
         * @brief 执行带位置参数的数据库命令，并把失败原因随结果一起交回来
         * @param command 带占位符的命令文本
         * @param parameters 按占位符出现顺序排列的绑定参数
         * @return std::expected<std::unique_ptr<DatabaseResult>, ExecutionFailure> 成功为结果集，失败为原因
         * @details 判据与包装形状同上一个重载：驱动不支持参数化查询时那条中文提示也照样从 lastError()
         *          抄回来（基类的默认实现就是写这条文本再回空指针），调用方不必各自认得这一情形
         */
        [[nodiscard]] std::expected<std::unique_ptr<DatabaseResult>, ExecutionFailure> executeChecked(const std::string_view               command,
                                                                                                      const std::span<const DatabaseValue> parameters)
        {
            return wrapExecutionResult(execute(command, parameters));
        }

        /**
         * @brief 获取连接配置的只读引用
         * @return const ConnectionConfig& 当前配置
         */
        [[nodiscard]] const ConnectionConfig &configuration() const noexcept
        {
            return m_configuration;
        }

        /**
         * @brief 设置连接超时时间
         * @param milliseconds 超时毫秒数，必须在 connect() 之前设置才会生效；0 与负数一律按「不设超时」处理
         * @note 派生类若在 connect() 内读取该值配置底层句柄，重连时需要再次调用
         */
        void setConnectTimeout(const int milliseconds) noexcept
        {
            m_connectTimeout = milliseconds;
        }

        /**
         * @brief 设置单条命令的执行超时时间
         * @param milliseconds 超时毫秒数，0 与负数一律按「不设超时」处理
         * @details 写入后立即调用 applyQueryTimeoutNow()，因此改值不必重连：SQLite 在每条语句入口现读
         *          这个值，Redis 当场改已建立上下文的收发超时，MySQL 下发会话变量 max_execution_time
         *          （改完下一条只读语句即受约束）。MySQL 那边只有客户端选项（连接超时与读写超时）必须在
         *          握手前设，因此改这个值不会同步刷新那两道——它们仍按 connect() 时的取值守着这条会话。
         * @note 同一线程借用期间调用：连接对象不是线程安全的，本方法会与命令执行争用同一个底层句柄
         * @note 从池里借来的连接上调用它，改的是池里那一份对象：归还时由
         *       restoreQueryTimeoutBaseline() 退回创建时的取值，不会串给下一个借用者
         */
        void setQueryTimeout(const int milliseconds) noexcept
        {
            m_queryTimeout = milliseconds;
            applyQueryTimeoutNow();
        }

        /**
         * @brief 读取当前连接超时设置
         * @return int 超时毫秒数
         */
        [[nodiscard]] int connectTimeout() const noexcept
        {
            return m_connectTimeout;
        }

        /**
         * @brief 读取当前命令执行超时设置
         * @return int 超时毫秒数
         */
        [[nodiscard]] int queryTimeout() const noexcept
        {
            return m_queryTimeout;
        }

        /**
         * @brief 把当前的 queryTimeout() 记成这条连接的基线取值
         * @details 由连接池在 connect() 返回 true 之后调用一次（紧挨着 markEstablishedAt）。基线记在连接
         *          自己身上而不是池的某张表里，理由与 establishedAt 相同：借出、归还、再借出的整段途中
         *          池拿不到一个稳定的载体，另建一张按裸指针索引的表还留下地址复用后的错配空间。
         */
        void markQueryTimeoutBaseline() noexcept
        {
            m_queryTimeoutBaseline = m_queryTimeout;
        }

        /**
         * @brief 把 queryTimeout() 退回基线取值，基线一致时什么也不做
         * @details 由连接池在归还路径上调用：借用者可以在借用期间改这个值（setQueryTimeout 明写「改完
         *          下一条命令即受新值约束」），而连接对象是池里那一份，不还回去就是把上一位的超时口径
         *          串给下一位——设短了下一位的正常查询莫名超时，设长了下一位失控的查询失去那道界，
         *          两边都不报错。相等时不调 setter：那会白付一趟驱动往返（MySQL 要下发一条 SET SESSION）。
         */
        void restoreQueryTimeoutBaseline() noexcept
        {
            if (m_queryTimeout != m_queryTimeoutBaseline)
            {
                setQueryTimeout(m_queryTimeoutBaseline);
            }
        }

    protected:
        /**
         * @brief 把「空指针 + lastError()」这一形状换成带着成因的返回值
         * @param result execute() 的原始返回值；非空即算成功
         * @return std::expected<std::unique_ptr<DatabaseResult>, ExecutionFailure> 结果或失败原因
         * @details 只在上面两个 executeChecked 重载之间共享这一份：抄文本必须发生在 execute() 刚返回、
         *        本连接还没接下一条命令的那一刻。写成两处就会有一处漏抄，而漏抄的那处看着仍然正常
         *        ——只是失败原因变成了别的命令的
         */
        [[nodiscard]] std::expected<std::unique_ptr<DatabaseResult>, ExecutionFailure> wrapExecutionResult(std::unique_ptr<DatabaseResult> result)
        {
            if (result != nullptr)
            {
                // 命名后再返回：`return std::move(result);` 在 GCC 上是 -Werror=redundant-move
                // （返回语句里的局部对象本来就按右值参与重载决议），而这里的移动要穿过
                // expected 的转换构造，写清楚比依赖隐式规则更容易读
                std::expected<std::unique_ptr<DatabaseResult>, ExecutionFailure> outcome{std::in_place, std::move(result)};
                return outcome;
            }
            const std::string reason = lastError();
            return std::unexpected(ExecutionFailure{.message    = reason.empty() ? std::string("驱动未给出失败原因（执行返回空结果，且错误文本为空）") : reason,
                                                    .nativeCode = lastNativeErrorCode()});
        }

        /**
         * @brief 把当前的 queryTimeout() 落到已建立的底层句柄上
         * @details 默认空实现：没有「存续期间可改」这一能力的驱动不必重写。重写它即表示本驱动能在连接
         *          已建立时改超时，调用方因此不必先断开再重连。
         * @note 未连接时必须是空操作——connect() 会按最新值配置句柄
         */
        virtual void applyQueryTimeoutNow() noexcept
        {
        }

        ConnectionConfig                      m_configuration;                                           ///< 连接配置
        ErrorRecord                           m_lastError;                                               ///< 最后一次失败：文本与配对的驱动原生码
        int                                   m_connectTimeout       = 5000;                             ///< 连接超时毫秒数
        int                                   m_queryTimeout         = 30000;                            ///< 单条命令执行超时毫秒数
        int                                   m_queryTimeoutBaseline = m_queryTimeout;                   ///< 归还时要退回的取值：池在建连时记下，见 markQueryTimeoutBaseline()
        bool                                  m_isConnected          = false;                            ///< 连接状态，由派生类同步维护
        std::chrono::steady_clock::time_point m_establishedAt        = std::chrono::steady_clock::now(); ///< 最近一次建立成功的时刻，池在 connect() 成功后改写
    };

    /**
     * @brief 把 PostgreSQL 的 SQLSTATE 文本打包成「驱动原生码」整数
     *
     * @details libpq 给出的原生错误码就是 5 字符的 SQLSTATE 字符串（`PQresultErrorField` 的
     *          `PG_DIAG_SQLSTATE`），没有数字形式；而 ErrorRecord / QueryExecutionException 的原生码
     *          是 std::int64_t。打包规则：5 个字符各占一字节、高位在前，`"23505"` 得到 `0x3233353035`。
     *          调用方判分支时用本函数生成期望值（`error.nativeErrorCode() == postgresSqlStateNativeCode("23505")`），
     *          不要硬编码数字——规则变了这处会跟着变。本函数为 constexpr，可作 switch 的 case 常量。
     *
     * @param sqlState SQLSTATE 文本（约定 5 字符；其余长度同样可打包，规则不依赖长度）
     * @return std::int64_t 打包后的原生码
     */
    [[nodiscard]] constexpr std::int64_t postgresSqlStateNativeCode(const std::string_view sqlState) noexcept
    {
        std::int64_t nativeCode = 0;
        for (const char character: sqlState)
        {
            nativeCode = (nativeCode << 8) | static_cast<unsigned char>(character);
        }
        return nativeCode;
    }

    /**
     * @brief 打包后的 SQLSTATE 是否落在 08 类（connection_exception）
     * @param nativeCode `postgresSqlStateNativeCode()` 的产物
     * @return true 前两个字符是 "08"
     */
    [[nodiscard]] constexpr bool isPostgresConnectionClassCode(const std::int64_t nativeCode) noexcept
    {
        // 打包规则是高位在前、每字符一字节（见 postgresSqlStateNativeCode），因此右移 24 位
        // 剩下的正是前两个字符：'0' = 0x30、'8' = 0x38
        return (nativeCode >> 24) == 0x3038;
    }

    /**
     * @brief 判一次建连失败是不是「重来一次可能就成了」那一类
     *
     * @details 连接池的建连重试只认这一个分类，判据按「重做一遍有没有副作用」定：建连本身不改动
     *          服务端状态，因此重试是安全的；而一条已经发出去的语句即便报「连接断开」也不能重放
     *          （MySQL 2006/2013 就属于这种——写可能已经生效），所以那两条不在本表里，
     *          `QueryExecutionException::isRetryable()` 也刻意不把它们算成可重试。
     *          各驱动的错误码词汇表不同，因此按 `databaseType()` 分档列，取值全部取自所用客户端库
     *          的公开常量（MySQL 的 CR_*、PostgreSQL 的 SQLCLASS 08/57P、SQLite 的主结果码、
     *          Redis 走系统 errno）。
     *
     * @param connection 刚失败的那条连接（读它的 lastError() 与 databaseType()，不改动它）
     * @return true 值得再试一次；false 重试也改变不了结局（配置错、鉴权错、库不存在），直接空手
     */
    [[nodiscard]] inline bool isTransientConnectFailure(const DatabaseConnection &connection) noexcept
    {
        const std::int64_t nativeCode = connection.lastNativeErrorCode();

        switch (connection.databaseType())
        {
            // MySQL：CR_CONNECTION_ERROR(2002 找不到/socket 打不开)、CR_CONN_HOST_ERROR(2003 连不上主机)
            // 都是「服务端此刻不在」的形状——重启、启动竞态、网络瞬断都归这一类
            case DatabaseType::MySql:
                return nativeCode == 2002 || nativeCode == 2003;

            // PostgreSQL：08xxx 是 connection_exception（含 08001 建不起连接、08004 服务端拒绝连接），
            // 57P01/57P02/57P03 是服务端正在关停/崩溃——两种都是「等一会儿再来」
            case DatabaseType::PostgreSql:
                return isPostgresConnectionClassCode(nativeCode) || nativeCode == postgresSqlStateNativeCode("57P01") || nativeCode == postgresSqlStateNativeCode("57P02") ||
                       nativeCode == postgresSqlStateNativeCode("57P03");

            // SQLite：本地文件，建连失败的「瞬态」只有锁竞争与内存不足两条（BUSY/LOCKED），
            // 路径不存在、权限不够这类重试一万次也一样
            case DatabaseType::Sqlite:
                return nativeCode == 5 || nativeCode == 6;

            // Redis：connect() 失败时 err 里放的是系统 errno（ECONNREFUSED 是最典型的一条：
            // 服务端正在重启），其余按「连不上」的形状算
            case DatabaseType::Redis:
                return nativeCode == ECONNREFUSED || nativeCode == EHOSTUNREACH || nativeCode == ETIMEDOUT || nativeCode == EAGAIN || nativeCode == EINTR;
        }
        return false;
    }

} // namespace AsynGyanis::Database
