/**
 * @file MySqlConnection.h
 * @brief MySQL / MariaDB 数据库连接实现
 * @author Gyanis
 * @date 2026-09-12
 * @version 1.0.0
 * @copyright Copyright (c) . All rights reserved.
 */

#pragma once

#include "AsynGyanisExport.h"

#include "Database/Common/DatabaseConnection.h"

#include <cstddef>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>

// MySQL C API 的全局 C 类型前置声明集中写在本头的全局作用域（全项目只此一处）：
// 只有 .cpp 才包含 <mysql/mysql.h>，避免第三方 C 头顺着包含链传染给所有使用方。
// MySqlResult.h 通过包含本头复用下面这几行声明，不得重复声明。
//
// 声明形式必须与真实头文件完全一致：libmysqlclient 8.x 起连接句柄与结果集都是
// 「结构体标签即类型名」（struct MYSQL / struct MYSQL_RES，与 mysql/client_plugin.h 里的
// struct MYSQL; 同源），写成 st_mysql 之类的别名会让同一个名字在 .cpp 里被重定义成
// 不同类型（C2371），进而让每个 mysql_* 调用的句柄形参都无法匹配（C2664）。
struct MYSQL;
struct MYSQL_RES;
struct MYSQL_STMT;

using MYSQL_ROW = char **; ///< 一行数据，对应 mysql.h 的 typedef char **MYSQL_ROW：每列一个 char*，该列为 SQL NULL 时元素为空指针

namespace AsynGyanis::Database
{
    /**
     * @brief MySQL / MariaDB 数据库连接
     *
     * @details 可选编译：找到 libmysqlclient 时编出真实实现，否则退化为「connect() 恒为 false、
     *          原因写进 lastError()」的桩。基类超时单位是毫秒而客户端选项只接受整秒（向上取整），
     *          且这三个选项只在握手前被读取一次，因此 setConnectTimeout() 与读写超时必须早于 connect()；
     *          queryTimeout() 另有一道服务端会话变量 max_execution_time（毫秒，只约束只读语句），
     *          那道可以在会话存续期间改，下一条语句即生效。一条连接同一时刻只能由一个线程使用；
     *          mysql_close 之后 mysql_error() 的返回值即失效。
     */
    class ASYN_DATABASE_API MySqlConnection : public DatabaseConnection
    {
    public:
        /**
         * @brief 使用配置构造 MySQL 连接，此阶段不分配句柄也不发生任何网络交互
         * @param configuration 连接配置；host/port 用于建连，userName/password 用于认证，
         *                      database 为登录后默认选中的库
         */
        explicit MySqlConnection(const ConnectionConfig &configuration);

        /**
         * @brief 析构时自动断开连接，释放底层 MYSQL 句柄
         */
        ~MySqlConnection() override;

        // 句柄所有权唯一：拷贝会让两个对象 mysql_close 同一个 MYSQL；
        // 移动会让源对象析构时再次 mysql_close（句柄已交给目标对象），
        // 因此拷贝与移动一律禁止（基类同样已删除，这里显式写清意图）。
        MySqlConnection(const MySqlConnection &) = delete;

        MySqlConnection &operator=(const MySqlConnection &) = delete;

        MySqlConnection(MySqlConnection &&) = delete;

        MySqlConnection &operator=(MySqlConnection &&) = delete;

        /**
         * @brief 连接 MySQL 服务
         * @details 重写 DatabaseConnection::connect()：已连接时直接返回 true（再次 mysql_real_connect
         *          相当于隐式重连、会丢掉全部会话状态）；MYSQL 句柄在本方法内创建，每次建连都重新下发
         *          超时设置与 utf8mb4 字符集；host 为空当场失败，任何一步失败都先摘好错误文本再释放句柄。
         *          其余与基类一致；桩构建下直接返回 false 并在 lastError() 给出缺失驱动的提示。
         * @return true 连接已建立（含默认库选择）
         * @return false 任一环节失败，原因（含客户端库原文与错误码）见 lastError()
         * @note 重连前修改超时设置即可生效；已连接状态下修改设置要等下一次 disconnect() + connect()
         */
        bool connect() override;

        /**
         * @brief 断开连接并释放底层 MYSQL 句柄
         * @details 重写 DatabaseConnection::disconnect()：只关句柄与复位状态，不清 m_lastError（失败路径常
         *          先写好原因再断开）；已交出的 MySqlResult 自带全部数据，断开后仍可读取；mysql_close 之后
         *          mysql_error() 的返回值即失效，失败路径必须「先取文本、再断开」。其余与基类一致。
         * @note 断开后句柄被置空，下一次 connect() 会重新 mysql_init 并按最新的超时设置下发选项
         */
        void disconnect() override;

        /**
         * @brief 判断连接是否可用
         * @details 重写 DatabaseConnection::isConnected()：不做 mysql_ping 活性探测，只校验
         *          m_isConnected 标志与句柄非空，两者不一致时按未连接处理；链路被对端单方面断开时
         *          这里仍返回 true，真实失效由 execute() 的失败路径发现并顺带断开连接。
         * @return true 已连接且句柄有效
         */
        [[nodiscard]] bool isConnected() const override;

        // 引入基类的全部 execute 重载：本类声明了名为 execute 的成员，按 C++ 名字查找规则
        // 会隐藏基类的同名重载，加上这一行后通过具体对象也能调用全部版本
        using DatabaseConnection::execute;

        /**
         * @brief 执行一条 SQL 命令
         * @details 重写 DatabaseConnection::execute()：每次调用开头清空 m_lastError；命令按「指针 + 长度」
         *          交给 mysql_real_query（二进制安全），命令为空或超长时直接失败、不发送任何字节；有返回列时
         *          预读成 MySqlResult，无返回列返回非空的空回执；客户端报连接级错误时顺手断开；一次只发一条
         *          语句（未启用 CLIENT_MULTI_STATEMENTS）。其余与基类一致。
         * @param command SQL 文本，例如 "SELECT id, name FROM users"
         * @return std::unique_ptr<DatabaseResult> 结果集；失败返回 nullptr，原因见 lastError()
         */
        [[nodiscard]] std::unique_ptr<DatabaseResult> execute(std::string_view command) override;

        /**
         * @brief 执行一条带占位符的 SQL 命令，参数按位置绑定
         * @details 重写 DatabaseConnection::execute()：用预处理语句接口（mysql_stmt_*）真正绑定参数，
         *          取值绝不拼进 SQL 文本。与基类默认实现（直接报「暂不支持」）不同：参数个数必须与
         *          占位符个数严格相等（少给参数会让条件静默变成永假 `WHERE id = NULL`）；NULL 用
         *          MYSQL_TYPE_NULL 表达（绑成空串会让 IS NULL 不再成立）；容器类型明确拒绝；结果预读成
         *          不引用语句句柄、可活得比连接更久的快照。其余与基类一致。
         * @param command 带 "?" 占位符的 SQL 文本，例如 "SELECT id FROM users WHERE age >= ?"
         * @param parameters 按占位符出现顺序排列的绑定参数，个数必须等于占位符个数
         * @return std::unique_ptr<DatabaseResult> 结果集；失败返回 nullptr，原因见 lastError()
         * @note 未连接、参数个数不匹配、命令为空、容器类型参数这几条判定都不需要服务端即可验证
         */
        [[nodiscard]] std::unique_ptr<DatabaseResult> execute(std::string_view command, std::span<const DatabaseValue> parameters) override;

        /**
         * @brief 执行一条 SQL 命令并交出流式结果集（行留在服务端，每调用一次 next() 取一行）
         * @details 重写 DatabaseConnection::executeStreaming()：命令照旧由 mysql_real_query 送出，
         *          区别只在收回结果用 mysql_use_result 而非 mysql_store_result——客户端因此只持有当前这一行，
         *          大结果集不再等额占内存。三条与预读不同的契约按基类落地：结果集比连接短命、它结束
         *          （读完或析构）之前这条连接不能再执行任何语句、rowCount() 回 0 表示「未知」。
         *          中间那条由本驱动本地拦截：在途未清的流式结果按计数记着（m_openStreamCount），
         *          期间任何 execute()/executeStreaming() 都在发送前被拒并说明原因；流式结果读完
         *          或析构时计数归位（见 MySqlResult 的结束通知）。替代了此前「让服务端回
         *          Commands out of sync 再说」的走法——那时语句已经在线上了
         * @warning 没有返回列的语句一律拒（INSERT/UPDATE/DDL 与事务语句）：那种命令本来就没有可流式的
         *          结果集，悄悄退回预读的「空回执」会让调用方把写语句当查询用，比报一条错难查得多。
         *          拒收发生在命令已送到服务端之后（C API 无从预判有没有返回列）：写语句的副作用可能
         *          已经发生，不要按「没执行过」重试。
         * @param command SQL 文本，例如 "SELECT id, payload FROM blobs"
         * @return std::unique_ptr<DatabaseResult> 流式结果集；未连接、命令为空或超长、语句无返回列、
         *         执行失败这几条都返回 nullptr，原因见 lastError()（前三条未曾发送，后两条发生在
         *         命令已送出之后）
         */
        [[nodiscard]] std::unique_ptr<DatabaseResult> executeStreaming(std::string_view command) override;

        /**
         * @brief 执行带参数的命令并交出流式结果集：预处理语句逐行取数，行留在服务端按预取窗口取回
         * @details 重写 DatabaseConnection::executeStreaming() 的带参重载：走预处理语句接口
         *          （mysql_stmt_*）真正绑定参数；执行后不 store_result，行留在服务端按预取窗口
         *          （STMT_ATTR_PREFETCH_ROWS，64 行）逐批取回，客户端内存只装窗口与当前行。
         *          列元数据取完即释放，语句句柄留在语句缓存里复用——取数期间在途流计数锁着整条连接，
         *          缓存不会逐出这条语句。与文本协议流式档同一套契约：行数未知（rowCount() 回 0、
         *          isEmpty() 回 false）、不可重扫、结果集必须比连接短命、收口之前连接不能再发任何语句。
         * @param command 命令文本
         * @param parameters 绑定参数（语义与 execute(command, parameters) 逐条一致）
         * @return std::unique_ptr<DatabaseResult> 查询给出流式结果集、写语句给出 0 行 0 列的写回执；
         *         未连接、命令为空或超长、预处理/绑定/执行失败都返回 nullptr，原因见 lastError()
         */
        [[nodiscard]] std::unique_ptr<DatabaseResult> executeStreaming(std::string_view command, std::span<const DatabaseValue> parameters) override;

        /**
         * @brief 获取数据库类型
         * @details 重写 DatabaseConnection::databaseType()：恒定返回 DatabaseType::MySql，不依赖连接状态。
         * @return DatabaseType DatabaseType::MySql
         */
        [[nodiscard]] DatabaseType databaseType() const override;

        /**
         * @brief 开始一个事务
         * @details 执行本方言（MySqlDialect）给出的开启语句 "START TRANSACTION"，是 MySQL 专有能力的
         *          便捷封装；语句文本以方言为唯一来源，与 Transaction 路径共用，二者不会漂移。
         * @return true 事务已开启
         * @return false 未连接、语句被服务端拒绝，或这条连接已经在一个事务里（原因见 lastError()）
         * @note 已经在事务里时不再发这条语句：MySQL 的 START TRANSACTION 会隐式提交上一笔未提交的
         *       工作，照发就等于替调用方把事情做成永久，而 SQLite 上同样的嵌套调用是失败的
         * @note 默认自动提交为 ON 时不需要显式开事务；本方法不会去改 autocommit 会话变量
         */
        bool beginTransaction();

        /**
         * @brief 提交当前事务
         * @details 执行本方言给出的提交语句 "COMMIT"，语句文本同样以方言为唯一来源。
         * @return true 提交成功
         * @return false 没有活动事务或未连接，原因见 lastError()
         */
        bool commit();

        /**
         * @brief 回滚当前事务
         * @details 执行本方言给出的回滚语句 "ROLLBACK"，语句文本同样以方言为唯一来源。
         * @return true 回滚成功
         * @return false 没有活动事务或未连接，原因见 lastError()
         */
        bool rollback();

        /**
         * @brief 归还连接池时复位会话状态：滚掉活动事务，并退回自动提交、默认库、连接字符集与只读语句时限
         * @details 残留的事务会跟着连接串给下一个借用者：对方的语句悄悄并进上一笔事务，
         *          行锁与元数据锁也一直被握到事务结束（可能永远不结束）为止。
         *          判定取两条：本类 beginTransaction() 的记账，加上服务端在上一条应答里自报的
         *          SERVER_STATUS_IN_TRANS——只有后者认得出绕过本类入口手工执行的 "START TRANSACTION"
         *          与关掉 autocommit 之后被语句隐式带出来的事务。SQLite 侧按 sqlite3_get_autocommit
         *          判，两边同一判据：读引擎真值，而不是只读本类记了多少账。
         *          在途未清流直接判脏：还有流式结果没读完/没析构时，回包流停在中途，
         *          连 ROLLBACK 都发不出去（服务端回 Commands out of sync），这条连接已不可复位——
         *          一步不做、当场回 false，由池归还路径按「没复位干净」丢弃它（见 m_openStreamCount）。
         * @note 与基类契约一致：不抛异常、幂等；未连接、且下面这几格都说「与建连时一致」时不做任何事
         * @note 复位范围是「事务 + 自动提交 + 默认库 + 连接字符集 + 只读语句时限」这五格：借用者自己设的其他会话变量、临时表与本类的语句缓存都不在这条路径上。
         *       COM_RESET_CONNECTION 能一次清掉它们，但它同时作废服务端全部预编译语句，而语句缓存里
         *       留着的是 MYSQL_STMT 裸句柄——要走到那一步，得先让缓存与那次重置同生共死，
         *       而那会把「热语句不必重新 prepare」这份收益一并交出去。
         *       名单里还有两格要点名：显式表锁 `LOCK TABLES` 与会话级咨询锁 `GET_LOCK`——
         *       前者不属于事务（ROLLBACK 不放它），后者要 `RELEASE_ALL_LOCKS()` 才收得掉，而这两格
         *       都没有 server_status 那种「自报的位」可判，按文本认又太容易漏（存储过程、动态语句里都会出现）；
         *       要清就得每次归还都多发一条语句，与本方法「一致时不付往返」的口径相反。
         *       借用者若要用它们，请自己释放再归还。
         *       还有两格同样不在语句台账里：绕过 `setQueryTimeout()` 直接发的 `SET SESSION sql_mode=…`
         *       与 `SET SESSION TRANSACTION ISOLATION LEVEL …`——台账只认 `NAMES` 与 `max_execution_time`
         *       两个关键字（见 noteSessionCommand 里那段说明）。这两格也没有 server_status 那种自报位可判，
         *       而「退回基线」要先读回基线：sql_mode 得发一条 SELECT @@session.sql_mode 才拿得到，
         *       隔离级别同理。为了不让下一位继承上一位的严格度/隔离度，借用者改了它们请自己改回去再归还。
         * @note 还有一格的归属容易误判：`LAST_INSERT_ID()` 是会话级且复位路径不重设——下一位在插入之前
         *       查询会读到上一位的值（这是 MySQL 的会话语义，本层不做旧值清除）。框架自身的写回执
         *       走 `mysql_insert_id()` 快照，不受它影响；要跨借用者读它的部署方，请自己在插入后再查。
         * @note 只读语句时限有两条来路，各归一处：走 `setQueryTimeout()` 的那条由连接池在归还时按建连时的
         *       取值退回（`DatabaseConnection::restoreQueryTimeoutBaseline()`，命令超时是基类的账）；
         *       绕过 setter 直接发 `SET SESSION max_execution_time=…` 的那条由本方法按语句文本记下来并重申
         *       基类口径——两条都堵上，才有「下一位拿到的时限与配置一致」这句话
         * @note 自动提交那一格按建连时服务端自报的那一位退回（不是写死成「开」——服务端默认 off 的
         *       部署不该被本层改掉）。漏判的症状与事务那一格同一族：下一位并不会被告知自己不在自动提交
         *       模式下，他的每条单语句都隐式开事务，行锁握到他归还为止。判据读 server_status，
         *       与事务那一格同一份真值，因此一致时不额外付一趟查询
         * @return 未连接、且事务/自动提交/默认库/连接字符集/语句时限这几格都说「与建连时一致」时为 true；
         *         确实去滚了事务或退回过其中任何一格则按那条语句的结果交回——发不出去时交回 false，
         *         让池丢掉这条连接而不是把别人的事务、提交模式、库位、字符集或时限口径传下去
         */
        bool resetSessionState() noexcept override;

        /**
         * @brief 借出前探针：mysql_ping 一次，问服务端还在不在
         * @details 与复位不同，这里不改动任何会话状态。automatic-reconnect 由客户端库默认关闭
         *          （MySQL 8 / MariaDB 如此）；本驱动不显式设置 MYSQL_OPT_RECONNECT，因此探测失败
         *          就是把一条死人交回池里处理，不会在这里悄悄换一条新连接
         * @return true 服务端答了；false 句柄不在或已失联（原因见 lastError()）
         */
        [[nodiscard]] bool probeAlive() noexcept override;

        /**
         * @brief 获取服务端版本字符串
         * @details 走 mysql_get_server_info，它必须持有已建立连接的句柄，因此未连接时返回空串
         *          （这与 Sqlite 驱动不同：SQLite 是进程内引擎，版本随时可取）。
         * @return std::string 形如 "8.0.36" 的服务端版本号；未连接或桩构建下为空串
         */
        [[nodiscard]] std::string serverVersion() const;

        /**
         * @brief 获取底层 MYSQL 句柄，供需要直接使用 MySQL C API 的高级场景使用
         * @warning 句柄所有权始终属于本连接：调用方不得 mysql_close，也不得在连接销毁后继续使用；
         *          拿它去发命令会绕过本类的超时设置、错误处理与断链复位逻辑
         * @return MYSQL* 未连接（或桩构建）时为 nullptr
         */
        [[nodiscard]] MYSQL *nativeHandle() const noexcept
        {
            return m_mysqlHandle;
        }

        /**
         * @brief 语句缓存当前的预处理语句条数
         * @details 上界是 kMaximumCachedStatements。表满时逐出的是「最久没被读到」的那一条，条数因此
         *          稳定停在上界。与 SqliteConnection::cachedStatementCount() 同形，两驱动的策略要能对着看。
         * @return std::size_t 表里的语句条数
         */
        [[nodiscard]] std::size_t cachedStatementCount() const noexcept
        {
            return m_statementCache.size();
        }

        /**
         * @brief 语句缓存自本连接构造以来的累计命中次数
         * @details 一次命中省下的是一整趟 COM_STMT_PREPARE 往返，因此这个计数就是「热语句有没有被逐出」
         *          的可判定证据（用例按它判逐出策略，不靠测时间猜）。
         * @return std::uint64_t 累计命中次数
         */
        [[nodiscard]] std::uint64_t statementCacheHitCount() const noexcept
        {
            return m_statementCacheHits;
        }

    protected:
        /**
         * @brief 把新的 queryTimeout() 落成服务端的只读语句时限
         * @details 重写 DatabaseConnection::applyQueryTimeoutNow()：客户端选项（连接/读写超时）只能在握手前
         *          设，但服务端还有会话变量 max_execution_time 可以在会话存续期间改，改完下一条只读语句即受
         *          约束，因此这里下发的是后者。未连接时空操作，connect() 会按最新值配置。
         * @note 设不上（例如服务端不认识该变量）只把原因留在 lastError()，不改连接状态：客户端的读写超时
         *       仍在守着这条会话，只是那一道会连连接一起废掉
         */
        void applyQueryTimeoutNow() noexcept override;

    private:
        /**
         * @brief 语句文本的透明哈希，让 std::unordered_map 支持按 string_view 查 std::string 键
         * @details 标准库的 std::hash<std::string> 没有 is_transparent（各实现进度不一），因此自写一个。
         *          只给 string_view 这一个重载：std::string 经隐式转换走同一份实现，
         *          「建键」与「查键」因此不可能算出两个不同的桶。
         */
        struct StatementTextHash
        {
            using is_transparent = void; ///< 打开异质查找

            /**
             * @brief 算出语句文本的哈希值
             * @param statementText 语句文本
             * @return std::size_t 哈希值
             */
            [[nodiscard]] std::size_t operator()(std::string_view statementText) const noexcept
            {
                return std::hash<std::string_view>{}(statementText);
            }
        };

        /**
         * @brief 采集客户端库的错误文本与错误码并写入 m_lastError
         * @param description 面向使用者的中文动作说明，例如「执行 SQL 命令失败」
         */
        void captureError(std::string_view description);

        /**
         * @brief 这条连接当下是否处在一个事务里
         * @details 两种「事务开着」都算：① 本类 beginTransaction() 的记账；② 服务端在上一条应答里
         *          自报的 SERVER_STATUS_IN_TRANS。后者认得出绕过本类入口手工执行的 "START TRANSACTION"，
         *          也认得出关掉 autocommit 之后被语句隐式带出来的事务。开启与复位两条路径共用这一份判据，
         *          各写一遍就会出现「一条认得出、另一条认不出」的跨路径漂移。
         * @return true 有事务在身
         * @return false 没有
         */
        [[nodiscard]] bool isTransactionOpenNow() const;

        /**
         * @brief 这条连接当下是不是处于自动提交模式（服务端在上一条应答里自报的那一位）
         * @details 读句柄上的 server_status 而不是另发一条查询：与 isTransactionOpenNow() 同一份真值、
         *          同一处代价。借用者可以裸执行 `SET autocommit = 0`，那不是本类的记账看得见的，
         *          而这个设置是会话级的——它跟着连接回到池里，下一位的每条单语句都会隐式开事务，
         *          行锁握到他归还为止。桩构建里没有这个枚举，那一档恒回 true（桩里 execute 恒失败，
         *          本来也设不上自动提交，没有缺口）。
         * @return true 自动提交开着
         * @return false 被某条语句关掉了
         */
        [[nodiscard]] bool isAutocommitOnNow() const;

        /**
         * @brief 把自动提交退回这条连接建立时的那一份基线；已经一致时什么都不发
         * @details 由 resetSessionState() 在事务收口之后调用（SET autocommit 会隐式提交当时开着的事务，
         *          顺序不能反）。退回方向按基线走而不是写死成「开」：服务端默认 off 的部署不该被本层改掉。
         * @return true 无需退回，或那条 SET 被服务端接受
         * @return false 那条 SET 失败（原因写入 lastError()），调用方应把这条连接丢弃
         */
        [[nodiscard]] bool restoreAutocommitBaseline() noexcept;

        /**
         * @brief 连接前的配置闸：空主机与链路 TLS 策略的自洽性
         * @details 两类都是「本端配置错」而不是「连不上」，分开更利于排查；失败原因写进 m_lastError
         * @return true 配置可用，可以继续拨号
         * @return false 配置错误，调用方直接按失败收尾
         */
        [[nodiscard]] bool validateConfigurationBeforeConnect();

        /**
         * @brief 在握手前把超时与字符集选项下发到句柄
         * @details 读取 connectTimeout() / queryTimeout() 的当前毫秒值，换算成客户端需要的整秒。
         * @return true 全部选项都被客户端库接受
         * @return false 任一选项被拒（原因已写入 m_lastError），调用方应放弃本次连接而不是留下无超时会话
         */
        bool applyConnectionOptions();

        /**
         * @brief 把 queryTimeout() 下发成服务端的会话级只读语句时限
         * @details 走 execute()：结果与错误处理只此一份实现。上限毫秒数直接进语句文本（它来自
         *          queryTimeout() 这个 int，不是外部输入），非正值下发 0，含义是服务端不限——
         *          留着上一次设过的值会让「改成不设时限」变成一句空话。
         * @return true 会话变量已设上
         * @return false 被服务端拒绝（不认识该变量的分支等），原因留在 lastError()，不影响连接可用
         */
        bool applyStatementTimeLimit();

        /**
         * @brief 从被服务端接受的原始语句里认出「改的是这条会话的状态」并记账
         * @param command 刚刚成功交给服务端的语句原文
         * @details 默认库（`USE …`）、连接字符集（`SET NAMES …`）与只读语句时限
         *          （`SET [SESSION] max_execution_time=…`）都是会话级的，而本类没有对应的
         *          setter——借用者只能发原始语句，那份改动因此不会经过任何本类的账。不记下来的后果
         *          不是报错而是认错对象：方言的元数据查询按 `DATABASE()` 限定库名（见 MySqlDialect），
         *          上一位换了库，下一位的「这张表不存在」其实是「在别人的库里不存在」，于是 migrator
         *          在别人的库里建表，或读写落在同名而不同的那张表上；字符集那格则是中文列被读成乱码。
         *          判据是「首词 + `SET` 之后前 80 个字符里的关键字」（与 Redis 侧 `noteSessionCommand()`
         *          同一手法）：注释前缀、存储过程里的同名语句认不出来，误判的方向是多退一次本来就有的
         *          基线，那一档由归还路径的「退不掉就判没干净」兜住，不假装完备。
         */
        void noteSessionScopedStatement(std::string_view command) noexcept;

        /**
         * @brief 把记账记到的三格会话状态退回配置里的取值（默认库、连接字符集与只读语句时限）
         * @details 由 resetSessionState() 在事务与自动提交都处理完之后调用：`USE`、`SET NAMES` 与
         *          `SET SESSION max_execution_time=…` 都是会话级设置，而本类没有对应 setter，不退回
         *          就会出现「下一位的元数据查询查的是别人的库」「中文列被按别的字符集读」与「被上
         *          一位的只读时限卡住」三类静默错位；没记到改动时什么都不发，稳态归还因此不付额外往返。
         * @return true 没有要退的，或都退成了
         * @return false 退不掉（配置没有默认库、句柄已断、服务端拒绝），原因留在 lastError()，
         *         调用方应把这条会话判成「没复位干净」
         */
        [[nodiscard]] bool restoreSessionScopedStatements() noexcept;

        /**
         * @brief 采集预处理语句上的错误文本与错误码并写入 m_lastError
         * @details mysql_stmt_* 的错误状态挂在语句句柄上而不是连接句柄上，
         *          必须用 mysql_stmt_error / mysql_stmt_errno 取，用连接级接口会读到上一次
         *          连接操作的陈旧错误。文本同样必须先拷贝再关语句（mysql_stmt_close 会释放该缓冲）。
         * @param statement 出错的预处理语句句柄
         * @param description 面向使用者的中文动作说明，例如「执行预处理语句失败」
         */
        void captureStatementError(MYSQL_STMT *statement, std::string_view description);

        /**
         * @brief 绑定参数并执行一条已预处理的语句
         * @details 绑定缓冲区（参数个数、长度表、布尔与整数的落地位）都是本函数的局部变量，客户端库在
         *          mysql_stmt_execute 内部读取它们并写进网络包，因此「绑定」与「执行」必须成对出现在
         *          同一个函数里，绑定结果不能留到函数外使用。执行失败时按连接级错误码判断链路是否已断
         *          （CR_SERVER_GONE_ERROR / CR_SERVER_LOST），是则顺手 disconnect()。
         * @param statement 已 prepare 成功的预处理语句句柄
         * @param parameters 按占位符出现顺序排列的绑定参数
         * @return true 参数个数匹配、绑定与执行都成功
         * @return false 任一步失败，原因（含错误码）见 lastError()
         */
        bool bindAndExecuteStatement(MYSQL_STMT *statement, std::span<const DatabaseValue> parameters);

        /**
         * @brief 把已执行并 store_result 的预处理语句的全部行预读成结果集快照
         * @details 先取一次列元数据（列名、声明类型、max_length），按每列的 max_length 分配取值缓冲区，
         *          再用 mysql_stmt_fetch 逐行取回并转换成 DatabaseValue；任何一列比 max_length 长时按实际
         *          长度补取一次（客户端库未按 STMT_ATTR_UPDATE_MAX_LENGTH 更新长度才会发生），绝不把截断的
         *          数据交给调用方。
         * @param statement 已 mysql_stmt_execute + mysql_stmt_store_result 成功的语句句柄
         * @return std::unique_ptr<DatabaseResult> 结果集快照；失败返回 nullptr，原因见 lastError()
         */
        [[nodiscard]] std::unique_ptr<DatabaseResult> materializePreparedResult(MYSQL_STMT *statement);

        /**
         * @brief 在语句缓存里找一条已预处理的语句，并记下这次读取
         * @details 按视图查（C++20 的透明哈希 + 异质比较），命中时不必为键再分配一份字符串。
         *          命中要把使用戳记推到最新并累计一次命中，因此本方法不是 const：一条连接同一时刻
         *          只由一个线程使用，这两个字段不需要原子量。
         * @param statementText 语句文本，与预处理时交给客户端库的完全一致
         * @return MYSQL_STMT* 命中返回该语句（所有权仍属缓存）；未命中为 nullptr
         */
        [[nodiscard]] MYSQL_STMT *findCachedStatement(std::string_view statementText) noexcept;

        /**
         * @brief 取得（命中缓存或新预处理入表）这条命令的语句句柄——带参的两个执行入口共用
         * @details 所有权的两种形态一次讲清：命中缓存时句柄归表；未命中时 init → 属性 → prepare →
         *          cacheStatement，表未接管（分配失败）的那条须由调用方的作用域兜底关闭。取得时
         *          顺带打开 STMT_ATTR_UPDATE_MAX_LENGTH（只影响元数据；理由见实现处注释）。
         * @param statementText 语句文本，与预处理时交给客户端库的完全一致
         * @param tableOwnsStatement 输出：true 表示句柄归缓存（失败路径按文本弃掉）；
         *        false 表示表未接管，调用方须在退出前关闭它
         * @return MYSQL_STMT* 语句句柄；失败为 nullptr（原因已写进 lastError()）
         */
        [[nodiscard]] MYSQL_STMT *acquireStatementForCommand(std::string_view statementText, bool &tableOwnsStatement);

        /**
         * @brief 把一条刚预处理成功的语句放进缓存，成功即由表接管它的所有权
         * @details 表满时逐出最久没被读到的一条（见 evictLeastRecentlyUsedStatement()）：条数与内存
         *          仍有常数上界，而热语句不会被一批一次性语句整批挤掉。
         * @param statementText 语句文本，接管其内容作键
         * @param statement 已 prepare 的语句句柄
         * @return true 表已接管该句柄，后续由各条失败路径的 discardCachedStatement() 按键关闭
         * @return false 未接管（插入语句结点或键字符串时分配失败）：本函数是 noexcept，
         *         不能让它抛穿成 terminate；而调用方手里那份句柄还要继续绑定与执行，
         *         因此这里不替调用方关闭它，只回报「表外」这一事实，由调用方的作用域兜底收尾
         */
        [[nodiscard]] bool cacheStatement(std::string statementText, MYSQL_STMT *statement) noexcept;

        /**
         * @brief 逐出使用戳记最小的一条语句并关闭它
         * @details 上限只有 64 条，线性扫最小戳记即可，为它再挂一条链表不值（那样每次命中都要搬迁节点）
         */
        void evictLeastRecentlyUsedStatement() noexcept;

        /**
         * @brief 关闭并从表中移除一条语句（这条不再被认为可复用）
         * @details 表里没有该键时空操作——断链路径上 disconnect() 已整表清过，重复调用不能二次关闭。
         * @param statementText 语句文本
         */
        void discardCachedStatement(std::string_view statementText) noexcept;

        /**
         * @brief 流式结果结束（读完或析构）时的通知：在途未清流计数归位
         * @details 由 MySqlResult 在两个终态各调一次（终态去重由它自己的标记保证）：读完全部行时
         *          回复流已经排空、析构走 mysql_free_result 时客户端库把没读完的回复流一并吃掉，
         *          两种情况下这条连接都重新可发命令，计数随之归零。低于零不出现（每次开流
         *          都配一次通知），真漏进来也只是把拦截多留一拍，宁可保守
         */
        void noteStreamClosed() noexcept;

        /**
         * @brief 新命令发送之前的统一前置：清 lastError → 连接 → 空命令 → 在途未清流
         * @details 每条发送入口都是独立尝试：先清上一轮错误，成功路径不残留失败文本。
         *          在途未清流时回复流停在中途，新语句会与它交错（服务端回 Commands out of sync）；
         *          判在发送之前——语句一条不发、不改变任何服务端状态，这类拒绝因此可以安全重试。
         *          计数在流读完或结果析构时归位（见 noteStreamClosed）
         * @param command 待发送的命令原文（这里只判它是否为空）
         * @return true 可以发送新命令
         * @return false 已写明 lastError()，调用方直接回 nullptr
         */
        [[nodiscard]] bool isReadyToSendCommand(std::string_view command);

        friend class MySqlResult; ///< 流式结果按上面这条通知回来对账（计数是私有的）

        friend class MySqlStreamingStatementResult; ///< 带参流式结果同一条对账；清不干净时按文本弃掉缓存语句

        /**
         * @brief 关闭表中全部语句并清空缓存
         * @details 必须在 mysql_close 之前调用：语句句柄由调用方负责关闭，客户端库不会替我们在
         *          关连接时释放它们，留着就是服务端语句与客户端内存双双泄漏。
         */
        void clearStatementCache() noexcept;

        /// 语句缓存的条数上限。服务端每条预处理语句都占一份会话级资源，上限换来可预期的占用
        static constexpr std::size_t kMaximumCachedStatements = 64;

        /**
         * @brief 缓存里的一条语句连同它的使用记号
         * @details 句柄所有权归表而不归这里的字段，所以既没有析构也没有 unique_ptr 守卫：入表即由表
         *          负责关闭，逐出与整表清理只走一条路径。加了守卫反而会与 clearStatementCache()
         *          二次关闭同一条语句。戳记只用于逐出排序，不参与任何正确性判定
         */
        struct CachedStatement
        {
            MYSQL_STMT   *statement{nullptr}; ///< 已 prepare 的语句句柄，所有权在表
            std::uint64_t lastUseStamp{0};    ///< 最近一次被读到或写入时的戳记，越小越先被逐出
        };

        MYSQL *m_mysqlHandle{nullptr}; ///< MySQL C API 连接句柄，本对象独占所有权，未连接时为 nullptr
        /// 语句文本 → 已预处理的语句句柄。所有权归表：预处理成功即入表，此后的失败路径一律走
        /// discardCachedStatement，本地不再持有 unique_ptr 守卫，避免与 disconnect() 的整表清理二次关闭
        std::unordered_map<std::string, CachedStatement, StatementTextHash, std::equal_to<>> m_statementCache;
        /// 单调递增的使用计数器，充当「最近使用」的比较依据：只用于逐出排序，不参与任何正确性判定
        std::uint64_t m_statementCacheUseStamp{0};
        /// 缓存命中累计次数：命中一次即少一趟 COM_STMT_PREPARE 往返，供用例判定逐出策略是否留住了热语句
        std::uint64_t m_statementCacheHits{0};
        /// 本类开着的事务（beginTransaction 置位，commit/rollback 与连接生命周期重置清零）：
        /// 归还路径的判据之一，另一半是服务端自报的 SERVER_STATUS_IN_TRANS，见 resetSessionState
        bool m_isTransactionOpen{false};
        /// 这条连接建立时服务端自报的自动提交模式：归还路径按它退回，而不是写死成「开」。
        /// 有的部署把服务端默认设成 off，写死退回就等于替他们改了会话（见 resetSessionState）
        bool m_autocommitBaselineOn{true};

        /// 借用者发过「本类没有 setter、因此记在别处就看不见」的会话级语句的标记：归还路径按它们
        /// 把默认库、连接字符集与只读语句时限退回各自的基线（见 noteSessionScopedStatement 与 resetSessionState）
        bool m_isDefaultSchemaChanged{false};
        bool m_isCharacterSetChanged{false};
        bool m_isStatementTimeLimitChanged{false};

        /// 在途未清流的流式结果条数（每个 executeStreaming 成功开流 +1，结果读完或析构时 -1）：
        /// 大于 0 时回复流停在中途，本连接不能再发任何语句——execute 两条路径与 executeStreaming
        /// 都据此在发送之前拒绝，resetSessionState 也据此拒复位（那条连接已不可复用，交回池
        /// 只会让下一个借用者的第一条语句撞上协议错位）
        std::size_t m_openStreamCount{0};
    };

} // namespace AsynGyanis::Database
