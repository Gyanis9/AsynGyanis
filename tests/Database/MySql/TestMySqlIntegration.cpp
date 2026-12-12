// 覆盖场景（MySQL 真实服务端集成；与只测离线失败语义的 TestMySqlConnection.cpp 互补）：
// 建连与服务端版本、错误口令的中文失败原因
// 参数化执行（mysql_stmt_*）：影响行数、各类取值与 NULL/空串的往返、注入文本、参数个数与容器参数的拒绝面
// 同一语句文本重复执行走连接的预处理语句缓存：必须读到最新数据，且失败一次后同一条文本仍可复用
// ORM 端到端：CRUD、排序分页、批量插入分块、引用标识符（保留字/空格/反引号）、SchemaMigrator 建表与删表
// 表存在性查询只认基表：同名视图不算「表已存在」，基表仍要算（TableExistsIgnoresViewsAndStillSeesBaseTables）
// BIT 列在文本协议与预处理协议上都按整数读出（BitColumnsAreReadAsIntegersOnBothProtocolPaths）
// 自增标识挂在写回执上：两条协议路径同口径、非插入语句与无自增列都回 0、宽不进 int64 时如实报 0 并写明原因
// 自增主键端到端：SchemaMigrator 生成的 DDL 被 InnoDB 接受，单条与批量两条写入路径都省略主键、标识连着排成 1..N
// 二进制列按 BLOB 存取而文本列仍按文本读回；异步读写链路与同步结果逐项一致；事务提交/回滚/析构/保存点与会话复位
//   （复位按服务端自报的状态位判事务，因此绕过 beginTransaction() 手工 START TRANSACTION 也滚得掉）
// 多语句文本在两条协议路径上都整次拒绝且首条不落库（这是「握手不开 CLIENT_MULTI_STATEMENTS」的可证形式）
// 语句表到顶时逐出最久没被读到的那一条：条数停在上界、热语句第二轮仍逐条命中
// 预处理结果的取值缓冲区跟着「本次数据长度」走：先读 1 MiB 再读 20 字节，同一句缓存语句的读数要收缩回百字节级
// 带参流式（executeStreaming(command, parameters)）：跨预取窗口读全每一行（含逐列补取路径与 NULL）、
//   在途流封锁三个执行入口、中途丢弃不串流、写语句给出写回执
// 借出前探针（probeAlive）：被 KILL 杀掉的会话要判死（状态读起来还连着），在途未清流时发送前先拒
// 门控：口令（ASYN_MYSQL_TEST_PASSWORD）没有默认值，未设置时整组 GTEST_SKIP，仓库零明文口令。
// 用例只碰自建专用库，表由各用例自建自清；表名必须按用例区分（并行执行时不得与其它用例共用同名表）。

#include "AllocationProbe.h"
#include "DatabaseTestSupport.h"

#include "Database/Common/BinaryBytes.h"
#include "Database/Common/ConnectionConfig.h"
#include "Database/Common/DatabaseConnection.h"
#include "Database/Common/DatabaseFactory.h"
#include "Database/Common/DatabaseResult.h"
#include "Database/Common/DatabaseValue.h"
#include "Database/Common/Decimal.h"
#include "Database/Dialect/MySqlDialect.h"
#include "Database/MySql/MySqlConnection.h"
#include "Database/Pool/ConnectionPool.h"
#include "Database/Pool/PoolConfig.h"
#include "Database/Pool/Transaction.h"
#include "Database/Queryable/Column.h"
#include "Database/Queryable/Expression.h"
#include "Database/Queryable/Queryable.h"
#include "Database/Queryable/SchemaMigrator.h"
#include "Database/Queryable/TableSchema.h"
#include "ExpectedAssertions.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace AsynGyanis::Database
{

    using TestSupport::readEnvironmentPortOrDefault;
    using TestSupport::readEnvironmentTextOrDefault;

    using TestSupport::containsLocalizedText;

    // 分配探针住在 AsynGyanis::TestSupport（跨模块共用），与本命名空间下的 Database::TestSupport 不是一处
    using AsynGyanis::TestSupport::AllocationProfile;
    using AsynGyanis::TestSupport::measureOperations;
    namespace
    {
#ifdef DATABASE_HAS_MYSQL
        /// 当前构建是否编译了真实的 libmysqlclient 驱动；桩构建里连不上任何服务端，整组跳过
        constexpr bool kMySqlDriverCompiled = true;
#else
        /// 桩构建：与「未提供口令即跳过」一起构成本文件在任何环境下都只跳过不失败的第二道保险
        constexpr bool kMySqlDriverCompiled = false;
#endif

        // ------------------------------------------------------------------------
        // 环境变量名与默认值（口令恒无默认值）
        // ------------------------------------------------------------------------

        constexpr const char *kHostVariableName     = "ASYN_MYSQL_TEST_HOST";
        constexpr const char *kPortVariableName     = "ASYN_MYSQL_TEST_PORT";
        constexpr const char *kUserVariableName     = "ASYN_MYSQL_TEST_USER";
        constexpr const char *kPasswordVariableName = "ASYN_MYSQL_TEST_PASSWORD";
        constexpr const char *kDatabaseVariableName = "ASYN_MYSQL_TEST_DATABASE";

        constexpr const char   *kDefaultHost         = "127.0.0.1";
        constexpr std::uint16_t kDefaultPort         = 3306U;
        constexpr const char   *kDefaultUserName     = "root";
        constexpr const char   *kDefaultDatabaseName = "asyngyanis_test";

        // ------------------------------------------------------------------------
        // 测试用表：每个用例一张独立表，互不共用
        // ------------------------------------------------------------------------

        /// 参数化插入用例的表
        constexpr std::string_view kParameterInsertTableName = "Asyn_Mysql_ParamInsert";
        constexpr std::string_view kParameterInsertColumns   = "`id` BIGINT PRIMARY KEY, `name` VARCHAR(191) NOT NULL, `amount` DOUBLE NOT NULL";

        /// 参数化取值往返用例的表（含 NULL 列、空串列与 TEXT 列）
        constexpr std::string_view kParameterSelectTableName = "Asyn_Mysql_ParamSelect";
        constexpr std::string_view kParameterSelectColumns   = "`id` BIGINT PRIMARY KEY, `name` VARCHAR(191) NOT NULL, `amount` DOUBLE NOT NULL, "
                                                               "`note` VARCHAR(191) NULL, `payload` TEXT NULL";

        /// 语句复用用例的表：同一文本要连跑多次，列故意少到能一眼看出读到的是哪一版
        constexpr std::string_view kReusedStatementTableName = "Asyn_Mysql_ReuseStmt";
        constexpr std::string_view kReusedStatementColumns   = "`id` BIGINT PRIMARY KEY, `name` VARCHAR(64) NOT NULL";

        /// 带参流式用例的表：行数跨过预取窗口（64 行），列含长 TEXT（逐列补取路径）与 NULL。
        /// 每个用例一张独立表名：ctest 逐用例并行起进程，同名表会在对方 Drop/Create 时被抽走
        constexpr std::string_view kParameterizedStreamingColumns          = "`id` BIGINT PRIMARY KEY, `label` VARCHAR(64) NOT NULL, `payload` MEDIUMTEXT NULL";
        constexpr std::size_t      kParameterizedStreamingRowCount         = 150;
        constexpr std::string_view kParameterizedStreamingReadTableName    = "Asyn_Mysql_ParamStream";
        constexpr std::string_view kParameterizedStreamingHoldTableName    = "Asyn_Mysql_ParamStreamHold";
        constexpr std::string_view kParameterizedStreamingDiscardTableName = "Asyn_Mysql_ParamStreamDiscard";
        constexpr std::string_view kParameterizedStreamingWriteTableName   = "Asyn_Mysql_ParamStreamWrite";

        /// 带参流式用例第 1 行的大载荷：远超最小取值缓冲，逼出 mysql_stmt_fetch_column 逐列补取那条路
        [[nodiscard]] std::string makeStreamingBigPayload()
        {
            std::string bigPayload;
            for (int index = 0; index < 2000; ++index)
            {
                bigPayload += "流式";
                bigPayload += std::to_string(index);
            }
            return bigPayload;
        }

        /// 往带参流式的表里灌 kParameterizedStreamingRowCount 行：第 1 行大载荷、第 8 行 NULL、其余小载荷
        [[nodiscard]] bool seedParameterizedStreamingRows(MySqlConnection &connection, const std::string_view tableName, const std::string &bigPayload)
        {
            const MySqlDialect dialect;
            const std::string  insertStatement = "INSERT INTO " + dialect.quoteIdentifier(tableName) + " (`id`, `label`, `payload`) VALUES (?, ?, ?)";
            for (std::size_t index = 0; index < kParameterizedStreamingRowCount; ++index)
            {
                const std::int64_t         rowId = static_cast<std::int64_t>(index + 1U);
                std::vector<DatabaseValue> row{rowId, std::string("row-") + std::to_string(rowId)};
                if (rowId == 1)
                {
                    row.emplace_back(bigPayload);
                } else if (rowId == 8)
                {
                    row.emplace_back(std::monostate{});
                } else
                {
                    row.emplace_back(std::string("small"));
                }
                if (connection.execute(insertStatement, row) == nullptr)
                {
                    return false;
                }
            }
            return true;
        }

        /// 注入证明用例的表
        constexpr std::string_view kInjectionTableName = "Asyn_Mysql_Injection";
        constexpr std::string_view kInjectionColumns   = "`id` BIGINT PRIMARY KEY, `name` VARCHAR(191) NOT NULL";

        /// ORM CRUD 用例的表
        constexpr std::string_view kAccountTableName = "Asyn_Mysql_Account";
        constexpr std::string_view kAccountColumns   = "`id` BIGINT PRIMARY KEY, `name` VARCHAR(191) NOT NULL, `balance` DOUBLE NOT NULL, "
                                                       "`note` VARCHAR(191) NULL, `active` TINYINT(1) NOT NULL";

        /// ORM 批量插入分块用例的表（列数与分块换算直接相关，勿随意增减）
        constexpr std::string_view kBatchTableName = "Asyn_Mysql_Batch";
        constexpr std::string_view kBatchColumns   = "`id` BIGINT PRIMARY KEY, `name` VARCHAR(191) NOT NULL, `score` DOUBLE NOT NULL, "
                                                     "`note` VARCHAR(191) NULL, `active` TINYINT(1) NOT NULL";

        /// ORM 特殊标识符用例的表（表名含连字符，列名含保留字、空格与反引号）
        constexpr std::string_view kQuotedTableName = "Asyn_Mysql_Quote-Table";
        constexpr std::string_view kQuotedColumns   = "`id` BIGINT PRIMARY KEY, "
                                                      "`order` VARCHAR(191) NOT NULL, "
                                                      "`group` VARCHAR(191) NOT NULL, "
                                                      "`weird name` VARCHAR(191) NULL, "
                                                      "`tick``column` VARCHAR(191) NULL";

        /// ORM 空结果集用例的表
        constexpr std::string_view kProbeTableName = "Asyn_Mysql_Empty";
        constexpr std::string_view kProbeColumns   = "`id` BIGINT PRIMARY KEY, `name` VARCHAR(191) NOT NULL";

        /// 事务用例的四张表（提交可见 / 回滚不可见 / 析构自动回滚 / 异常穿越）
        constexpr std::string_view kTransactionCommitTableName   = "Asyn_Mysql_Tx_Commit";
        constexpr std::string_view kTransactionRollbackTableName = "Asyn_Mysql_Tx_Rollback";

        // 会话复位用例刻意不与回滚用例共用表：ctest 每个用例是独立进程且并行执行，
        // 共用同一张表时两个用例会互相 DROP/撞主键（并行偶发、串行必过）
        constexpr std::string_view kTransactionResetTableName      = "Asyn_Mysql_Tx_Reset";
        constexpr std::string_view kTransactionDestructorTableName = "Asyn_Mysql_Tx_Destructor";
        constexpr std::string_view kTransactionExceptionTableName  = "Asyn_Mysql_Tx_Exception";
        // 「绕过本类入口手工开启的事务」那条用例另起一张表，理由与上面那条注释相同（并行不得共用）
        constexpr std::string_view kTransactionRawBeginTableName = "Asyn_Mysql_Tx_RawBegin";
        // 嵌套事务用例同样各持一张表：它要在第一笔里留一行未提交的记录
        constexpr std::string_view kTransactionNestedTableName = "Asyn_Mysql_Tx_Nested";
        // 保存点的三条用例也各持一张表（并行不得共用，理由与上面两条注释相同）
        constexpr std::string_view kTransactionSavepointTableName     = "Asyn_Mysql_Tx_Savepoint";
        constexpr std::string_view kTransactionSavepointMissTableName = "Asyn_Mysql_Tx_Savepoint_Miss";
        constexpr std::string_view kTransactionSavepointLateTableName = "Asyn_Mysql_Tx_Savepoint_Late";
        // 时限透传读数用例的表：并行不得共用，理由与上面几条注释相同
        constexpr std::string_view kTransactionBudgetTableName = "Asyn_Mysql_Tx_Budget";
        // 非有限取值用例的表：DOUBLE 列必须可空，否则旧实现会撞 NOT NULL 约束而「看起来也在拒绝」
        constexpr std::string_view kNonFiniteTableName = "Asyn_Mysql_NonFinite_Double";
        constexpr std::string_view kTransactionColumns = "`id` BIGINT PRIMARY KEY, `name` VARCHAR(191) NOT NULL, `amount` DOUBLE NOT NULL";

        /// 建表迁移用例的表：由 SchemaMigrator 生成 DDL，表名必须是编译期常量（见下面的 TableSchema 特化）
        constexpr std::string_view kMigratedTableName = "Asyn_Mysql_Migrated";

        /// 无符号取值域用例的表：与建表迁移用例分开，各用例各持一张物理表（并行执行时互不干扰）
        constexpr std::string_view kUnsignedTableName = "Asyn_Mysql_Unsigned";
        /// 十进制金额用例的表名：与其余用例分开，并行执行时互不干扰
        constexpr std::string_view kDecimalTableName = "Asyn_Mysql_Decimal";
        /// 日期时间用例的表名（本映射建的 DATETIME(6) 那台）
        constexpr std::string_view kTemporalTableName = "Asyn_Mysql_Temporal";
        /// 对照表：同一份字面读数并排存进 DATETIME(6) 与 TIMESTAMP(6)，用来看会话时区各自怎么处理
        constexpr std::string_view kTemporalPairTableName = "Asyn_Mysql_Temporal_Pair";

        /// 版本化迁移用例的表：同一条理由；它还要 DROP 库级的迁移登记表，与建表迁移用例共用一张表时并行会互相删表
        constexpr std::string_view kVersionedTableName = "Asyn_Mysql_Versioned";

        /// 跨实例迁移互斥用例的两张表：各用例各持物理表，并行执行互不干扰
        constexpr std::string_view kConcurrentMigrationTableOne = "Asyn_Mysql_MigConcurrent_A";
        constexpr std::string_view kConcurrentMigrationTableTwo = "Asyn_Mysql_MigConcurrent_B";

        /// 二进制列用例的表：同表内放一列 LONGBLOB 与一列 TEXT，用于验证字符集是二者在协议层的唯一区分
        constexpr std::string_view kBinaryTableName = "Asyn_Mysql_Binary";

        /// 取值缓冲区定量用例的表：一列 LONGBLOB，先后各放一条大载荷与小载荷
        constexpr std::string_view kBlobSizingTableName = "Asyn_Mysql_BlobSizing";
        constexpr std::string_view kBlobSizingColumns   = "`id` BIGINT PRIMARY KEY, `payload` LONGBLOB NOT NULL";

        /// 大载荷的字节数：够大到让缓冲区明显跟着涨，又不至于把一次真机往返拉到秒级
        constexpr std::size_t kBlobSizingLargePayloadBytes = 1024U * 1024U;
        /// 小载荷的字节数
        constexpr std::size_t kBlobSizingSmallPayloadBytes = 20U;
        /// 大载荷格的连跑次数（每次要多搬 1 MiB，刻意压得比小载荷格低）
        constexpr std::uint64_t kBlobSizingLargeRepetitions = 20U;
        /// 小载荷格的连跑次数：一次真机往返约 0.4 毫秒，两百次量到的是稳态而不是首轮抖动
        constexpr std::uint64_t kBlobSizingSmallRepetitions = 200U;
        /// 大载荷格的下限：必须明显量出「缓冲区按数据大小分配」的痕迹，否则小载荷格的上限断言只是运气
        constexpr std::uint64_t kBlobSizingLargeBytesFloor = 128U * 1024U;
        /**
         * @brief 小载荷格每次查询允许申请的字节数上界
         * @details 实测稳态读数 542 B/次（余下的是绑定数组、逐列长度/类型表与行快照）。
         *          这道界守的是「语句复用时缓冲区要跟着本次结果收缩」：缓冲区按元数据的
         *          max_length 分配，而 max_length 由 store_result 每次执行重写；哪天改成
         *          「取历史最大值」，小载荷格立刻跳到 MiB 一档。
         */
        constexpr std::uint64_t kBlobSizingBytesBudget = 4096U;

        /// 异步读写链路用例的表（异步路径与同步路径在同一张表上对照）
        constexpr std::string_view kAsyncChainTableName = "Asyn_Mysql_AsyncChain";
        constexpr std::string_view kAsyncChainColumns   = "`id` BIGINT PRIMARY KEY, `name` VARCHAR(191) NOT NULL, `note` VARCHAR(191) NULL";

        /// 异步批量插入用例的表
        constexpr std::string_view kAsyncBatchTableName = "Asyn_Mysql_AsyncBatch";
        constexpr std::string_view kAsyncBatchColumns   = "`id` BIGINT PRIMARY KEY, `name` VARCHAR(191) NOT NULL, `note` VARCHAR(191) NULL";

        /// 异步错误路径用例的表名：本表刻意不创建，用于制造「表不存在」这条异常路径
        constexpr std::string_view kAsyncMissingTableName = "Asyn_Mysql_AsyncMissing";

        /// 乐观锁用例的表：带版本列，两个会话同时改同一行
        constexpr std::string_view kVersionedLockTableName = "Asyn_Mysql_VersionedLock";
        constexpr std::string_view kVersionedLockColumns   = "`id` BIGINT PRIMARY KEY, `name` VARCHAR(191) NOT NULL, `version` BIGINT NOT NULL";

        /// 关系装载用例的三张表：都由用例自建自清（表名先 grep 过，整个文件零命中）。
        /// include 用例另起一套表名：ctest 按进程并行跑用例，两套用例共表会在对方 DROP/CREATE
        /// 的窗口里读到「表不存在」（实测：并发那一轮两条都红，串行跑各自都绿）
        constexpr std::string_view kRelationAuthorTableName  = "Asyn_Mysql_RelAuthors";
        constexpr std::string_view kRelationPostTableName    = "Asyn_Mysql_RelPosts";
        constexpr std::string_view kRelationCommentTableName = "Asyn_Mysql_RelComments";
        constexpr std::string_view kIncludeAuthorTableName   = "Asyn_Mysql_IncAuthors";
        constexpr std::string_view kIncludePostTableName     = "Asyn_Mysql_IncPosts";
        constexpr std::string_view kIncludeCommentTableName  = "Asyn_Mysql_IncComments";

        /// 自增标识用例的表：AUTO_INCREMENT 主键，验证写回执带出生成本条语句的标识
        constexpr std::string_view kAutoIncrementTableName = "Asyn_Mysql_AutoIncrement";

        /// 种子幂等用例的表：与迁移用例同形，表名独立以免并行时撞车
        constexpr std::string_view kSeedTableName        = "Asyn_Mysql_Seed";
        constexpr std::string_view kAutoIncrementColumns = "`id` BIGINT NOT NULL AUTO_INCREMENT PRIMARY KEY, `name` VARCHAR(191) NOT NULL";

        /// 空改动 UPDATE 用例的表：借用自增表的列定义，表名独立以免与其它用例并行时撞车
        constexpr std::string_view kNoOpUpdateTableName = "Asyn_Mysql_NoOpUpdate";

        /// 无自增列的对照表：插入之后自增标识必须是 0，不能凭空给出一个值
        constexpr std::string_view kPlainKeyTableName = "Asyn_Mysql_PlainKey";
        constexpr std::string_view kPlainKeyColumns   = "`id` BIGINT PRIMARY KEY, `name` VARCHAR(191) NOT NULL";

        /// 超宽自增标识用例的表：BIGINT UNSIGNED 的自增列可以播种到 int64 上界之外
        constexpr std::string_view kWideAutoIncrementTableName = "Asyn_Mysql_WideAutoIncrement";
        constexpr std::string_view kWideAutoIncrementColumns   = "`id` BIGINT UNSIGNED NOT NULL AUTO_INCREMENT PRIMARY KEY, `name` VARCHAR(191) NOT NULL";

        /// 播种起点 2^63：恰在有符号 64 位能表达的最大值之外一格
        /// 自增主键 ORM 用例的表：由 SchemaMigrator 用方言生成的 DDL 建出来
        constexpr std::string_view kOrmAutoIncrementTableName = "Asyn_Mysql_OrmAutoInc";

        constexpr std::uint64_t kWideAutoIncrementSeed = 9223372036854775808ULL;

        /**
         * @brief 读取一个环境变量
         * @details 口令只经由本函数进入测试，源码里不出现任何明文。底层实现按平台取环境变量
         *          并立即拷贝成 std::string（MSVC /W4 下 std::getenv 是弃用告警）
         * @param variableName 环境变量名
         * @return std::string 变量值；未设置时为空串
         */
        [[nodiscard]] std::string readEnvironmentText(const char *variableName)
        {
            return TestSupport::readEnvironmentVariableText(variableName);
        }

    } // namespace

    // ========================================================================
    // 测试用数据结构
    // ========================================================================

    namespace
    {
        /**
         * @brief 账号表结构体：覆盖整型、文本、浮点、可空列与布尔列
         * @details note 列是唯一能把「NULL」与「空串」分开的地方：NULL 读成空 optional，空串读成有值的空串；name 含中文与单引号，顺带压一遍字符集与转义。
         */
        struct IntegrationAccountRow
        {
            std::int64_t               id;      ///< 主键
            std::string                name;    ///< 户名（含中文与单引号）
            double                     balance; ///< 余额（含负数）
            std::optional<std::string> note;    ///< 备注：NULL → 空 optional，空串 → 有值的空串
            bool                       active;  ///< 是否启用（TINYINT(1) 的 0/1）
        };

        /**
         * @brief 批量插入表结构体：五列，用于把 65535 的参数上限换算成每批行数
         * @details 每行占 5 个占位符，批大小由 65535 的参数上限除以列数算出；列数一改，这条用例的期望批大小也要跟着改。
         */
        struct IntegrationBatchRow
        {
            std::int64_t               id;     ///< 主键
            std::string                name;   ///< 名称
            double                     score;  ///< 分值
            std::optional<std::string> note;   ///< 备注，可空
            bool                       active; ///< 是否启用
        };

        /**
         * @brief 特殊标识符表结构体：列名覆盖保留字、空格与反引号
         * @details order 与 group 是保留字、weird name 含空格、tick`column 里的反引号必须翻倍才能引用；这些名字一律经标识符引用函数进 SQL，漏掉一处服务端就报语法错。
         */
        struct IntegrationQuotedRow
        {
            std::int64_t id;           ///< 主键
            std::string  order;        ///< 列名是保留字 order
            std::string  group;        ///< 列名是保留字 group
            std::string  spacedColumn; ///< 列名含空格（"weird name"）
            std::string  tickColumn;   ///< 列名含反引号（"tick`column"），必须靠翻倍转义才能引用
        };

        /**
         * @brief 空结果集探针表结构体
         * @details 表建好但不插数据：用来把「查询命中 0 行」与「查询出错」分开，前者是空结果集、后者是 nullptr 加错误码。
         */
        struct IntegrationProbeRow
        {
            std::int64_t id;   ///< 主键
            std::string  name; ///< 名称
        };

        /**
         * @brief 事务用例表结构体：只经由 Queryable(Transaction&) 使用
         * @details 表名是编译期常量，本行型固定绑「提交可见」用例的表；其余事务用例的表名各不相同，一律走直连的参数化语句写入。
         */
        struct IntegrationTransactionRow
        {
            std::int64_t id;     ///< 主键
            std::string  name;   ///< 名称
            double       amount; ///< 金额
        };

        /**
         * @brief 时限透传用例的行型：与事务列同形，但 TableSchema 绑定到本用例专属的表
         * @details 预算透传只在经 Queryable 的语句上发生，因此这条用例必须走 ORM 而不是
         *          insertTransactionRow() 的直连通道；TableSchema 的表名是编译期常量、
         *          一个行型只能绑一张表，于是给它单起一个行型（并行用例不得共表）
         */
        struct IntegrationBudgetRow
        {
            std::int64_t id;     ///< 主键
            std::string  name;   ///< 名称
            double       amount; ///< 金额
        };

        /**
         * @brief 建表迁移用例的结构体：覆盖 SchemaMigrator 的全部类型映射分支
         *
         * @details 六列的成员类型分别对应 Int64 / Text / 可空 Text / Double / Bool / UInt64，
         *          因此建表语句会同时用到 BIGINT、TEXT、DOUBLE、TINYINT(1) 与 BIGINT UNSIGNED。
         */
        struct IntegrationMigratedRow
        {
            std::int64_t               id;       ///< 主键（BIGINT NOT NULL PRIMARY KEY）
            std::string                name;     ///< 户名（TEXT NOT NULL）
            std::optional<std::string> note;     ///< 备注（TEXT，可空）
            double                     balance;  ///< 余额（DOUBLE NOT NULL）
            bool                       active;   ///< 是否启用（TINYINT(1) NOT NULL）
            std::uint64_t              sequence; ///< 序号（BIGINT UNSIGNED NOT NULL）
        };

        /**
         * @brief 日期时间用例的行：表由 SchemaMigrator 按本映射建（两个逻辑类型都落 DATETIME(6)）
         * @details 两个逻辑类型都落 DATETIME(6)：Timestamp 是 UTC 瞬时、LocalDateTime 是墙上时间，同表共存用来验证序列化方向按列类型选，而不是按值猜。
         */
        struct IntegrationTemporalRow
        {
            std::int64_t                        id;       ///< 主键
            AsynGyanis::Database::Timestamp     bookedAt; ///< UTC 瞬时
            AsynGyanis::Database::LocalDateTime localAt;  ///< 墙上时间
        };

        /**
         * @brief 十进制金额用例的行：表由 SchemaMigrator 按本映射建（MySQL 落 DECIMAL(65,30)）
         * @details Decimal 落 DECIMAL(65,30) 且全程不经 double：用例取满 30 位小数，中间过一趟 double 就会丢位，映射一错立刻对不上。
         */
        struct IntegrationDecimalRow
        {
            std::int64_t                  id;     ///< 主键
            AsynGyanis::Database::Decimal amount; ///< 金额列：走 Decimal 一档
        };

        /**
         * @brief 种子幂等用例的行：显式给主键（幂等键就是它），表由迁移建出来
         * @details 幂等键就是显式给的主键：同一份种子重复播种应更新已有行而不是新增，播种后行数仍为 1。
         */
        struct IntegrationSeedRow
        {
            std::int64_t id;   ///< 主键（种子行的幂等键）
            std::string  name; ///< 名称
        };

        /**
         * @brief 无符号取值域用例的结构体：与建表迁移用例同构，但绑定独立的物理表
         *
         * @details SchemaMigrator 的表名只能来自编译期常量：与建表迁移用例共用结构体就等于共用同一张表，
         *          并行执行时会互相删表、互相撞主键，因此本用例单列一个绑定独立表名的结构体。
         */
        struct IntegrationUnsignedRow
        {
            std::int64_t               id;       ///< 主键（BIGINT NOT NULL PRIMARY KEY）
            std::string                name;     ///< 名称（TEXT NOT NULL）
            std::optional<std::string> note;     ///< 备注（TEXT，可空）
            double                     balance;  ///< 余额（DOUBLE NOT NULL）
            bool                       active;   ///< 是否启用（TINYINT(1) NOT NULL）
            std::uint64_t              sequence; ///< 序号（BIGINT UNSIGNED NOT NULL）
        };

        /**
         * @brief 版本化迁移用例的结构体：与建表迁移用例同构，但绑定独立的物理表
         *
         * @details 同 IntegrationUnsignedRow 的理由：表名只能来自编译期常量，共用结构体就是共用一张表；
         *          本用例还要在建表前后 DROP 与回退，共用时并行会互相删表。
         */
        struct IntegrationMigrationRoundTripRow
        {
            std::int64_t               id;       ///< 主键（BIGINT NOT NULL PRIMARY KEY）
            std::string                name;     ///< 名称（TEXT NOT NULL）
            std::optional<std::string> note;     ///< 备注（TEXT，可空）
            double                     balance;  ///< 余额（DOUBLE NOT NULL）
            bool                       active;   ///< 是否启用（TINYINT(1) NOT NULL）
            std::uint64_t              sequence; ///< 序号（BIGINT UNSIGNED NOT NULL）
        };

        /**
         * @brief 二进制列用例的结构体：一列二进制与一列文本同表共存
         *
         * @details 文本列的协议类型码与 BLOB 相同（都是 MYSQL_TYPE_BLOB），只有列的字符集不同，
         *          因此「两列必须各自读成正确的类型」这一条断言同时验证了字符集判定的两个方向。
         */
        struct IntegrationBinaryRow
        {
            std::int64_t id;      ///< 主键（BIGINT NOT NULL PRIMARY KEY）
            BinaryBytes  payload; ///< 二进制列（LONGBLOB NOT NULL）
            std::string  label;   ///< 文本对照列（TEXT NOT NULL）：必须仍按文本读回
        };

        /**
         * @brief 构造一行账号数据
         * @param id 主键
         * @param name 户名
         * @param balance 余额
         * @param note 备注，可为空
         * @param active 是否启用
         * @return IntegrationAccountRow 结构体
         */
        [[nodiscard]] IntegrationAccountRow makeAccountRow(const std::int64_t id, std::string name, const double balance, std::optional<std::string> note, const bool active)
        {
            return IntegrationAccountRow{.id = id, .name = std::move(name), .balance = balance, .note = std::move(note), .active = active};
        }

        /**
         * @brief 异步读写链路用例的结构体：主键 + 文本 + 可空文本
         * @details 三列足够覆盖异步路径要验证的东西（写入、查询、更新、删除、可空列映射），
         *          类型映射的正确性已由同步用例覆盖，这里不再重复。
         */
        struct IntegrationAsyncRow
        {
            std::int64_t               id;   ///< 主键
            std::string                name; ///< 名称
            std::optional<std::string> note; ///< 备注，可空
        };

        /**
         * @brief 异步批量插入用例的结构体：列定义与链路用例相同，但绑定到独立的表
         * @details 列定义与链路用例相同，但表名是编译期常量绑死的独立表：共表会让并行用例互相删表。
         */
        struct IntegrationAsyncBatchRow
        {
            std::int64_t               id;   ///< 主键
            std::string                name; ///< 名称
            std::optional<std::string> note; ///< 备注，可空
        };

        /**
         * @brief 异步错误路径用例的结构体：绑定到一张刻意不创建的表
         * @details 只有 id 一列且表刻意不创建：异步写失败这条链路靠服务端报「表不存在」制造，错误要能跨线程回到 await 点而不是被吞掉。
         */
        struct IntegrationAsyncMissingRow
        {
            std::int64_t id; ///< 唯一一列
        };

        /**
         * @brief 关系装载用例：作者（多对一的「一」）
         * @details 多对一的「一」侧，没有外键列：装载方向是帖子的 author_id 指向作者 id，作者侧不出现引用。
         */
        struct IntegrationRelationAuthor
        {
            std::int64_t id;   ///< 主键
            std::string  name; ///< 姓名
        };

        /**
         * @brief 关系装载用例：评论（一对多的「多」，外键在子表这一侧）
         * @details 一对多的「多」侧，外键在子表这侧：按父 id 一次批量取回全部子行；返回顺序本仓不声明，断言按文本集合比。
         */
        struct IntegrationRelationComment
        {
            std::int64_t id;     ///< 主键
            std::int64_t postId; ///< 所属帖子（外键）
            std::string  text;   ///< 正文
        };

        /**
         * @brief 关系装载用例：帖子（两个关系成员不进 kColumns，只进 kRelations）
         * @details author 与 comments 两个装载结果不进 kColumns——它们不是列，误写进列表会让取列地址编译失败，这条约束由类型钉住而非注释约定。
         */
        struct IntegrationRelationPost
        {
            std::int64_t                             id;       ///< 主键
            std::string                              title;    ///< 标题
            std::int64_t                             authorId; ///< 外键列
            std::optional<IntegrationRelationAuthor> author;   ///< 装载结果：作者
            std::vector<IntegrationRelationComment>  comments; ///< 装载结果：评论
        };

        /**
         * @brief include 用例的行：与 then 用例同形，但表名各自独立（ctest 按进程并行跑，
         * @details include 用例单独占一张表：ctest 按进程并行，共表会在对方 DROP/CREATE 的窗口里读到「表不存在」。
         */
        struct IntegrationIncludeAuthor
        {
            std::int64_t id;   ///< 主键
            std::string  name; ///< 姓名
        };

        /**
         * @brief include 用例：评论（一对多的「多」）
         * @details 与 then 用例同形但表名独立（并行会互相删表）；外键在子表这侧，按父 id 批量取回。
         */
        struct IntegrationIncludeComment
        {
            std::int64_t id;     ///< 主键
            std::int64_t postId; ///< 所属帖子（外键）
            std::string  text;   ///< 正文
        };

        /**
         * @brief include 用例：帖子（两个关系成员不进 kColumns，只进 kRelations）
         * @details 两个关系成员只进 kRelations、不进 kColumns；表名与 then 用例分开，避免并行删表时读到「表不存在」。
         */
        struct IntegrationIncludePost
        {
            std::int64_t                            id;       ///< 主键
            std::string                             title;    ///< 标题
            std::int64_t                            authorId; ///< 外键列
            std::optional<IntegrationIncludeAuthor> author;   ///< 装载结果：作者
            std::vector<IntegrationIncludeComment>  comments; ///< 装载结果：评论
        };

        /**
         * @brief 乐观锁用例的行：版本列声明进 TableSchema 之后，update() 的 WHERE 会带上它
         * @details 版本列声明进 TableSchema 之后 update() 的 WHERE 会带上它：版本不匹配时受影响行数是 0 而不是抛错，用例靠这个数字区分「更新成功」与「已被别人抢先改过」。
         */
        struct IntegrationVersionedRow
        {
            std::int64_t id;      ///< 主键
            std::string  name;    ///< 业务列
            std::int64_t version; ///< 版本列（每次成功更新由服务端加一）
        };

    } // namespace

    // ========================================================================
    // TableSchema 特化：把结构体注册到各自的表
    // ========================================================================

    /**
     * @brief 把 IntegrationAccountRow 注册到账号表（kAccountTableName），主键 id，五列与成员一一对应
     * @details 特化只登记表名、列映射、主键与（可选）版本列/关系，运行期行为全由 Queryable 按这份声明推导；表名必须是编译期常量，因而一个行型只能绑一张表，并行用例不得共用。
     */
    template<>
    struct Queryable::TableSchema<IntegrationAccountRow>
    {
        static constexpr std::string_view kTableName = kAccountTableName;
        static constexpr auto             kColumns   = std::tuple{
                Column(&IntegrationAccountRow::id, "id"),     Column(&IntegrationAccountRow::name, "name"),     Column(&IntegrationAccountRow::balance, "balance"),
                Column(&IntegrationAccountRow::note, "note"), Column(&IntegrationAccountRow::active, "active"),
        };
        static constexpr std::string_view kPrimaryKey = "id";
    };

    /**
     * @brief 把 IntegrationBatchRow 注册到批量插入表（kBatchTableName），主键 id，五列
     * @details 特化只登记表名、列映射、主键与（可选）版本列/关系，运行期行为全由 Queryable 按这份声明推导；表名必须是编译期常量，因而一个行型只能绑一张表，并行用例不得共用。
     */
    template<>
    struct Queryable::TableSchema<IntegrationBatchRow>
    {
        static constexpr std::string_view kTableName = kBatchTableName;
        static constexpr auto             kColumns   = std::tuple{
                Column(&IntegrationBatchRow::id, "id"),     Column(&IntegrationBatchRow::name, "name"),     Column(&IntegrationBatchRow::score, "score"),
                Column(&IntegrationBatchRow::note, "note"), Column(&IntegrationBatchRow::active, "active"),
        };
        static constexpr std::string_view kPrimaryKey = "id";
    };

    /**
     * @brief 把 IntegrationQuotedRow 注册到特殊标识符表：列名写的就是 SQL 里要出现的字面名（含保留字、空格、反引号）
     * @details 特化只登记表名、列映射、主键与（可选）版本列/关系，运行期行为全由 Queryable 按这份声明推导；表名必须是编译期常量，因而一个行型只能绑一张表，并行用例不得共用。
     */
    template<>
    struct Queryable::TableSchema<IntegrationQuotedRow>
    {
        static constexpr std::string_view kTableName = kQuotedTableName;
        static constexpr auto             kColumns   = std::tuple{
                Column(&IntegrationQuotedRow::id, "id"),
                Column(&IntegrationQuotedRow::order, "order"),
                Column(&IntegrationQuotedRow::group, "group"),
                Column(&IntegrationQuotedRow::spacedColumn, "weird name"),
                Column(&IntegrationQuotedRow::tickColumn, "tick`column"),
        };
        static constexpr std::string_view kPrimaryKey = "id";
    };

    /**
     * @brief 把 IntegrationProbeRow 注册到空结果集探针表（kProbeTableName），主键 id
     * @details 特化只登记表名、列映射、主键与（可选）版本列/关系，运行期行为全由 Queryable 按这份声明推导；表名必须是编译期常量，因而一个行型只能绑一张表，并行用例不得共用。
     */
    template<>
    struct Queryable::TableSchema<IntegrationProbeRow>
    {
        static constexpr std::string_view kTableName = kProbeTableName;
        static constexpr auto             kColumns   = std::tuple{
                Column(&IntegrationProbeRow::id, "id"),
                Column(&IntegrationProbeRow::name, "name"),
        };
        static constexpr std::string_view kPrimaryKey = "id";
    };

    /**
     * @brief 把 IntegrationTransactionRow 注册到「提交可见」事务表（kTransactionCommitTableName），主键 id
     * @details 特化只登记表名、列映射、主键与（可选）版本列/关系，运行期行为全由 Queryable 按这份声明推导；表名必须是编译期常量，因而一个行型只能绑一张表，并行用例不得共用。
     */
    template<>
    struct Queryable::TableSchema<IntegrationTransactionRow>
    {
        // 表名只能是编译期常量，因此本结构体固定绑定到「提交可见」用例的表：
        // 其余事务用例外加的表名各不相同，一律走 insertTransactionRow() 的原始参数化语句写入
        static constexpr std::string_view kTableName = kTransactionCommitTableName;
        static constexpr auto             kColumns   = std::tuple{
                Column(&IntegrationTransactionRow::id, "id"),
                Column(&IntegrationTransactionRow::name, "name"),
                Column(&IntegrationTransactionRow::amount, "amount"),
        };
        static constexpr std::string_view kPrimaryKey = "id";
    };

    /**
     * @brief 把 IntegrationBudgetRow 注册到时限透传用例专属的事务表，主键 id；单起行型是为了不与其他事务用例共表
     * @details 特化只登记表名、列映射、主键与（可选）版本列/关系，运行期行为全由 Queryable 按这份声明推导；表名必须是编译期常量，因而一个行型只能绑一张表，并行用例不得共用。
     */
    template<>
    struct Queryable::TableSchema<IntegrationBudgetRow>
    {
        // 预算用例必须经 Queryable 才有透传，因此不能像其他事务用例那样走直连通道：
        // 单起一个行型把它绑到本用例专属的表上（并行执行时不得与别的用例共用表名）
        static constexpr std::string_view kTableName = kTransactionBudgetTableName;
        static constexpr auto             kColumns   = std::tuple{
                Column(&IntegrationBudgetRow::id, "id"),
                Column(&IntegrationBudgetRow::name, "name"),
                Column(&IntegrationBudgetRow::amount, "amount"),
        };
        static constexpr std::string_view kPrimaryKey = "id";
    };

    /**
     * @brief 把 IntegrationMigratedRow 注册到建表迁移用例的表，六列覆盖 SchemaMigrator 的全部类型映射分支
     * @details 特化只登记表名、列映射、主键与（可选）版本列/关系，运行期行为全由 Queryable 按这份声明推导；表名必须是编译期常量，因而一个行型只能绑一张表，并行用例不得共用。
     */
    template<>
    struct Queryable::TableSchema<IntegrationMigratedRow>
    {
        // 表名固定为 kMigratedTableName：SchemaMigrator 的表名只能来自编译期常量
        static constexpr std::string_view kTableName = kMigratedTableName;
        // 列名与成员一一对应，覆盖 SchemaMigrator 需要处理的全部类型映射分支
        static constexpr auto kColumns = std::tuple{
                Column(&IntegrationMigratedRow::id, "id"),           Column(&IntegrationMigratedRow::name, "name"),     Column(&IntegrationMigratedRow::note, "note"),
                Column(&IntegrationMigratedRow::balance, "balance"), Column(&IntegrationMigratedRow::active, "active"), Column(&IntegrationMigratedRow::sequence, "sequence"),
        };
        static constexpr std::string_view kPrimaryKey = "id";
    };

    /**
     * @brief 把 IntegrationSeedRow 注册到种子幂等用例的表，主键 id 即幂等键
     * @details 特化只登记表名、列映射、主键与（可选）版本列/关系，运行期行为全由 Queryable 按这份声明推导；表名必须是编译期常量，因而一个行型只能绑一张表，并行用例不得共用。
     */
    template<>
    struct Queryable::TableSchema<IntegrationSeedRow>
    {
        static constexpr std::string_view kTableName = kSeedTableName;
        static constexpr auto             kColumns   = std::tuple{
                Column(&IntegrationSeedRow::id, "id"),
                Column(&IntegrationSeedRow::name, "name"),
        };
        static constexpr std::string_view kPrimaryKey = "id";
    };

    /**
     * @brief 把 IntegrationUnsignedRow 注册到无符号取值域用例的独立表，避免与建表迁移用例并行时互相删表
     * @details 特化只登记表名、列映射、主键与（可选）版本列/关系，运行期行为全由 Queryable 按这份声明推导；表名必须是编译期常量，因而一个行型只能绑一张表，并行用例不得共用。
     */
    template<>
    struct Queryable::TableSchema<IntegrationUnsignedRow>
    {
        // 表名固定为 kUnsignedTableName：与建表迁移用例的表分开，并行执行时互不干扰
        static constexpr std::string_view kTableName = kUnsignedTableName;
        static constexpr auto             kColumns   = std::tuple{
                Column(&IntegrationUnsignedRow::id, "id"),           Column(&IntegrationUnsignedRow::name, "name"),     Column(&IntegrationUnsignedRow::note, "note"),
                Column(&IntegrationUnsignedRow::balance, "balance"), Column(&IntegrationUnsignedRow::active, "active"), Column(&IntegrationUnsignedRow::sequence, "sequence"),
        };
        static constexpr std::string_view kPrimaryKey = "id";
    };

    /**
     * @brief 把 IntegrationTemporalRow 注册到日期时间用例的表，两列逻辑类型都由 SchemaMigrator 建成 DATETIME(6)
     * @details 特化只登记表名、列映射、主键与（可选）版本列/关系，运行期行为全由 Queryable 按这份声明推导；表名必须是编译期常量，因而一个行型只能绑一张表，并行用例不得共用。
     */
    template<>
    struct Queryable::TableSchema<IntegrationTemporalRow>
    {
        static constexpr std::string_view kTableName = kTemporalTableName;
        static constexpr auto             kColumns   = std::tuple{
                Column(&IntegrationTemporalRow::id, "id"),
                Column(&IntegrationTemporalRow::bookedAt, "booked_at"),
                Column(&IntegrationTemporalRow::localAt, "local_at"),
        };
        static constexpr std::string_view kPrimaryKey = "id";
    };

    /**
     * @brief 把 IntegrationDecimalRow 注册到十进制金额用例的表，amount 列由迁移建成 DECIMAL(65,30)
     * @details 特化只登记表名、列映射、主键与（可选）版本列/关系，运行期行为全由 Queryable 按这份声明推导；表名必须是编译期常量，因而一个行型只能绑一张表，并行用例不得共用。
     */
    template<>
    struct Queryable::TableSchema<IntegrationDecimalRow>
    {
        static constexpr std::string_view kTableName = kDecimalTableName;
        static constexpr auto             kColumns   = std::tuple{
                Column(&IntegrationDecimalRow::id, "id"),
                Column(&IntegrationDecimalRow::amount, "amount"),
        };
        static constexpr std::string_view kPrimaryKey = "id";
    };

    /**
     * @brief 把 IntegrationMigrationRoundTripRow 注册到版本化迁移用例的独立表，主键 id、六列
     * @details 特化只登记表名、列映射、主键与（可选）版本列/关系，运行期行为全由 Queryable 按这份声明推导；表名必须是编译期常量，因而一个行型只能绑一张表，并行用例不得共用。
     */
    template<>
    struct Queryable::TableSchema<IntegrationMigrationRoundTripRow>
    {
        // 表名固定为 kVersionedTableName：版本化迁移用例单列一张物理表（见上面结构体的说明）
        static constexpr std::string_view kTableName = kVersionedTableName;
        static constexpr auto             kColumns   = std::tuple{
                Column(&IntegrationMigrationRoundTripRow::id, "id"),         Column(&IntegrationMigrationRoundTripRow::name, "name"),
                Column(&IntegrationMigrationRoundTripRow::note, "note"),     Column(&IntegrationMigrationRoundTripRow::balance, "balance"),
                Column(&IntegrationMigrationRoundTripRow::active, "active"), Column(&IntegrationMigrationRoundTripRow::sequence, "sequence"),
        };
        static constexpr std::string_view kPrimaryKey = "id";
    };

    /**
     * @brief 把 IntegrationBinaryRow 注册到二进制用例的表，payload 与 label 同表共存以验证字符集判定
     * @details 特化只登记表名、列映射、主键与（可选）版本列/关系，运行期行为全由 Queryable 按这份声明推导；表名必须是编译期常量，因而一个行型只能绑一张表，并行用例不得共用。
     */
    template<>
    struct Queryable::TableSchema<IntegrationBinaryRow>
    {
        static constexpr std::string_view kTableName = kBinaryTableName;
        static constexpr auto             kColumns   = std::tuple{
                Column(&IntegrationBinaryRow::id, "id"),
                Column(&IntegrationBinaryRow::payload, "payload"),
                Column(&IntegrationBinaryRow::label, "label"),
        };
        static constexpr std::string_view kPrimaryKey = "id";
    };

    /**
     * @brief 把 IntegrationAsyncRow 注册到异步链路用例的表，主键 id、三列
     * @details 特化只登记表名、列映射、主键与（可选）版本列/关系，运行期行为全由 Queryable 按这份声明推导；表名必须是编译期常量，因而一个行型只能绑一张表，并行用例不得共用。
     */
    template<>
    struct Queryable::TableSchema<IntegrationAsyncRow>
    {
        static constexpr std::string_view kTableName = kAsyncChainTableName;
        static constexpr auto             kColumns   = std::tuple{
                Column(&IntegrationAsyncRow::id, "id"),
                Column(&IntegrationAsyncRow::name, "name"),
                Column(&IntegrationAsyncRow::note, "note"),
        };
        static constexpr std::string_view kPrimaryKey = "id";
    };

    /**
     * @brief 把 IntegrationAsyncBatchRow 注册到异步批量用例的独立表，列与链路用例相同
     * @details 特化只登记表名、列映射、主键与（可选）版本列/关系，运行期行为全由 Queryable 按这份声明推导；表名必须是编译期常量，因而一个行型只能绑一张表，并行用例不得共用。
     */
    template<>
    struct Queryable::TableSchema<IntegrationAsyncBatchRow>
    {
        static constexpr std::string_view kTableName = kAsyncBatchTableName;
        static constexpr auto             kColumns   = std::tuple{
                Column(&IntegrationAsyncBatchRow::id, "id"),
                Column(&IntegrationAsyncBatchRow::name, "name"),
                Column(&IntegrationAsyncBatchRow::note, "note"),
        };
        static constexpr std::string_view kPrimaryKey = "id";
    };

    /**
     * @brief 把 IntegrationAsyncMissingRow 注册到一张从不创建的表，只在 id 一列上制造「表不存在」
     * @details 特化只登记表名、列映射、主键与（可选）版本列/关系，运行期行为全由 Queryable 按这份声明推导；表名必须是编译期常量，因而一个行型只能绑一张表，并行用例不得共用。
     */
    template<>
    struct Queryable::TableSchema<IntegrationAsyncMissingRow>
    {
        // 表名指向一张本文件从不创建的表：异步写失败这条链路靠它制造
        static constexpr std::string_view kTableName = kAsyncMissingTableName;
        static constexpr auto             kColumns   = std::tuple{
                Column(&IntegrationAsyncMissingRow::id, "id"),
        };
        static constexpr std::string_view kPrimaryKey = "id";
    };

    /**
     * @brief 把 IntegrationRelationAuthor 注册到关系用例的作者表，主键 id、无外键列
     * @details 特化只登记表名、列映射、主键与（可选）版本列/关系，运行期行为全由 Queryable 按这份声明推导；表名必须是编译期常量，因而一个行型只能绑一张表，并行用例不得共用。
     */
    template<>
    struct Queryable::TableSchema<IntegrationRelationAuthor>
    {
        static constexpr std::string_view kTableName = kRelationAuthorTableName;
        static constexpr auto             kColumns   = std::tuple{
                Column(&IntegrationRelationAuthor::id, "id"),
                Column(&IntegrationRelationAuthor::name, "name"),
        };
        static constexpr std::string_view kPrimaryKey = "id";
    };

    /**
     * @brief 把 IntegrationRelationComment 注册到关系用例的评论表，post_id 是外键列（子表这侧）
     * @details 特化只登记表名、列映射、主键与（可选）版本列/关系，运行期行为全由 Queryable 按这份声明推导；表名必须是编译期常量，因而一个行型只能绑一张表，并行用例不得共用。
     */
    template<>
    struct Queryable::TableSchema<IntegrationRelationComment>
    {
        static constexpr std::string_view kTableName = kRelationCommentTableName;
        static constexpr auto             kColumns   = std::tuple{
                Column(&IntegrationRelationComment::id, "id"),
                Column(&IntegrationRelationComment::postId, "post_id"),
                Column(&IntegrationRelationComment::text, "text"),
        };
        static constexpr std::string_view kPrimaryKey = "id";
    };

    /**
     * @brief 把 IntegrationRelationPost 注册到关系用例的帖子表，三列落库，kRelations 另声明 author 与 comments 两条装载关系
     * @details 特化只登记表名、列映射、主键与（可选）版本列/关系，运行期行为全由 Queryable 按这份声明推导；表名必须是编译期常量，因而一个行型只能绑一张表，并行用例不得共用。
     */
    template<>
    struct Queryable::TableSchema<IntegrationRelationPost>
    {
        static constexpr std::string_view kTableName = kRelationPostTableName;
        static constexpr auto             kColumns   = std::tuple{
                Column(&IntegrationRelationPost::id, "id"),
                Column(&IntegrationRelationPost::title, "title"),
                Column(&IntegrationRelationPost::authorId, "author_id"),
        };
        static constexpr std::string_view kPrimaryKey = "id";
        static constexpr auto             kRelations  = std::tuple{
                AsynGyanis::Database::Queryable::Relation(&IntegrationRelationPost::author, "author_id"),
                AsynGyanis::Database::Queryable::Relation(&IntegrationRelationPost::comments, "post_id"),
        };
    };

    /**
     * @brief 把 IntegrationIncludeAuthor 注册到 include 用例的作者表，与 then 用例的表各自独立
     * @details 特化只登记表名、列映射、主键与（可选）版本列/关系，运行期行为全由 Queryable 按这份声明推导；表名必须是编译期常量，因而一个行型只能绑一张表，并行用例不得共用。
     */
    template<>
    struct Queryable::TableSchema<IntegrationIncludeAuthor>
    {
        static constexpr std::string_view kTableName = kIncludeAuthorTableName;
        static constexpr auto             kColumns   = std::tuple{
                Column(&IntegrationIncludeAuthor::id, "id"),
                Column(&IntegrationIncludeAuthor::name, "name"),
        };
        static constexpr std::string_view kPrimaryKey = "id";
    };

    /**
     * @brief 把 IntegrationIncludeComment 注册到 include 用例的评论表，post_id 是外键列
     * @details 特化只登记表名、列映射、主键与（可选）版本列/关系，运行期行为全由 Queryable 按这份声明推导；表名必须是编译期常量，因而一个行型只能绑一张表，并行用例不得共用。
     */
    template<>
    struct Queryable::TableSchema<IntegrationIncludeComment>
    {
        static constexpr std::string_view kTableName = kIncludeCommentTableName;
        static constexpr auto             kColumns   = std::tuple{
                Column(&IntegrationIncludeComment::id, "id"),
                Column(&IntegrationIncludeComment::postId, "post_id"),
                Column(&IntegrationIncludeComment::text, "text"),
        };
        static constexpr std::string_view kPrimaryKey = "id";
    };

    /**
     * @brief 把 IntegrationIncludePost 注册到 include 用例的帖子表，kRelations 声明 author 与 comments
     * @details 特化只登记表名、列映射、主键与（可选）版本列/关系，运行期行为全由 Queryable 按这份声明推导；表名必须是编译期常量，因而一个行型只能绑一张表，并行用例不得共用。
     */
    template<>
    struct Queryable::TableSchema<IntegrationIncludePost>
    {
        static constexpr std::string_view kTableName = kIncludePostTableName;
        static constexpr auto             kColumns   = std::tuple{
                Column(&IntegrationIncludePost::id, "id"),
                Column(&IntegrationIncludePost::title, "title"),
                Column(&IntegrationIncludePost::authorId, "author_id"),
        };
        static constexpr std::string_view kPrimaryKey = "id";
        static constexpr auto             kRelations  = std::tuple{
                AsynGyanis::Database::Queryable::Relation(&IntegrationIncludePost::author, "author_id"),
                AsynGyanis::Database::Queryable::Relation(&IntegrationIncludePost::comments, "post_id"),
        };
    };

    /**
     * @brief 把 IntegrationVersionedRow 注册到乐观锁用例的表，额外声明 kVersionColumn 让 update() 带上版本条件
     * @details 特化只登记表名、列映射、主键与（可选）版本列/关系，运行期行为全由 Queryable 按这份声明推导；表名必须是编译期常量，因而一个行型只能绑一张表，并行用例不得共用。
     */
    template<>
    struct Queryable::TableSchema<IntegrationVersionedRow>
    {
        static constexpr std::string_view kTableName = kVersionedLockTableName;
        static constexpr auto             kColumns   = std::tuple{
                Column(&IntegrationVersionedRow::id, "id"),
                Column(&IntegrationVersionedRow::name, "name"),
                Column(&IntegrationVersionedRow::version, "version"),
        };
        static constexpr std::string_view kPrimaryKey    = "id";
        static constexpr std::string_view kVersionColumn = "version";
    };

    // ========================================================================
    // 夹具
    // ========================================================================

    namespace
    {
        using Queryable::asc;
        using Queryable::Column;
        using Queryable::SchemaMigrator;

        /**
         * @brief ORM 查询构建器模板的本地别名
         * @details 这里刻意不用 `using Queryable::Queryable;`：该 using 声明会把类模板名
         *          `Queryable` 注入匿名命名空间，而匿名命名空间的成员在 AsynGyanis::Database
         *          里可见，于是与同名的 `AsynGyanis::Database::Queryable` 命名空间构成歧义
         *          （C2872），此后每一处 `Queryable<T>` 都会编译失败。换一个别名即可绕开。
         * @tparam RowType 表数据结构类型
         */
        template<typename RowType>
        using OrmQuery = Queryable::Queryable<RowType>;

        /**
         * @brief MySQL 真实服务端集成测试夹具
         *
         * @details SetUp 只做两件事：从环境变量装载连接配置（缺口令即 GTEST_SKIP），
         *          以及创建测试专用库。表由用例自己在用例体内按需创建（prepareTable），
         *          由其记录表名并在 TearDown 里删除——这样即使断言中途失败也不会留下残留。
         */
        class MySqlIntegrationTest : public ::testing::Test
        {
        protected:
            void SetUp() override
            {
                // 桩构建里没有任何客户端库可连：直接跳过，不让用例以「连不上」的名义失败
                if (!kMySqlDriverCompiled)
                {
                    GTEST_SKIP() << "当前构建未编译 MySQL 驱动（未定义 DATABASE_HAS_MYSQL），"
                                    "跳过真实服务端集成测试";
                }

                const std::string passwordText = readEnvironmentText(kPasswordVariableName);
                if (passwordText.empty())
                {
                    // 口令是唯一的必需项：没有它就无法建立任何会话，本组用例整体跳过而不是失败，
                    // 因此无服务端的 CI 与本地日常构建同样保持全绿
                    GTEST_SKIP() << "未设置环境变量 " << kPasswordVariableName << "，跳过真实 MySQL 集成测试（连接参数与环境变量名见文件头说明）";
                }

                m_configuration.host     = readEnvironmentTextOrDefault(kHostVariableName, kDefaultHost);
                m_configuration.port     = readEnvironmentPortOrDefault(kPortVariableName, kDefaultPort);
                m_configuration.userName = readEnvironmentTextOrDefault(kUserVariableName, kDefaultUserName);
                m_configuration.password = passwordText;
                m_configuration.database = readEnvironmentTextOrDefault(kDatabaseVariableName, kDefaultDatabaseName);

                // 专用库由本文件自己创建；除它以外不触碰任何既有库表
                if (!createTestDatabase())
                {
                    FAIL() << "无法创建测试专用库 " << m_configuration.database << "：" << m_lastSetupError;
                }
            }

            void TearDown() override
            {
                // 建表失败或本用例不需要表时无事可做；IF EXISTS 让残留表（上次崩溃剩下）也能被清掉
                if (!m_preparedTableName.empty())
                {
                    dropPreparedTable();
                }
            }

            /**
             * @brief 取得本用例的连接配置
             * @return const ConnectionConfig& 从环境变量装载的配置
             */
            [[nodiscard]] const ConnectionConfig &configuration() const noexcept
            {
                return m_configuration;
            }

            /**
             * @brief 用生产方言引用一个标识符（测试不自己拼反引号，顺带验证引用实现）
             * @param identifier 待引用的标识符
             * @return std::string 形如 `identifier` 的文本
             */
            [[nodiscard]] static std::string quote(const std::string_view identifier)
            {
                const MySqlDialect dialect;
                return dialect.quoteIdentifier(identifier);
            }

            /**
             * @brief 把迁移的两张记账表一起删掉（记录表与校验和伴生表）
             * @details 这两张表是一个状态的两半：迁移器按记录表判断「应用过没有」，再往伴生表写校验和。
             *          只删记录表的话，下一次跑时迁移器读到空台账、去插那一行，撞的还是上一轮留下的
             *          主键（1062）——真机用例的「二跑必红」就是这么来的，所以清理必须成对
             * @param connection 已连接的服务端句柄，本函数只在它上面发两条 DROP
             */
            static void dropMigrationLedgerTables(MySqlConnection &connection)
            {
                static_cast<void>(connection.execute("DROP TABLE IF EXISTS " + quote(std::string(Queryable::SchemaMigrator::kMigrationLedgerTableName))));
                static_cast<void>(connection.execute("DROP TABLE IF EXISTS " + quote(std::string(Queryable::SchemaMigrator::kMigrationChecksumTableName))));
            }

            /**
             * @brief 新建一条独立连接（不经过连接池）
             * @return std::unique_ptr<MySqlConnection> 尚未 connect() 的连接
             */
            [[nodiscard]] std::unique_ptr<MySqlConnection> makeConnection() const
            {
                return std::make_unique<MySqlConnection>(m_configuration);
            }

            /**
             * @brief 新建一个指向真实服务端的连接池
             * @param maximumPoolSize 连接数上限
             * @return std::unique_ptr<ConnectionPool> 连接池
             */
            [[nodiscard]] std::unique_ptr<ConnectionPool> makePool(const std::size_t maximumPoolSize) const
            {
                PoolConfig poolConfiguration;
                poolConfiguration.maximumPoolSize = maximumPoolSize;

                return std::make_unique<ConnectionPool>(
                        [databaseConfiguration = m_configuration]() -> std::unique_ptr<DatabaseConnection>
                        {
                            std::unique_ptr<DatabaseConnection> connection = DatabaseFactory::createMySql(databaseConfiguration);
                            // 连接池的工厂契约要求交出已经 connect() 完成的连接
                            connection->connect();
                            return connection;
                        },
                        poolConfiguration);
            }

            /**
             * @brief 取得后台事件循环运行器，首次调用时才创建
             *
             * @details 运行器刻意延迟创建（放在 std::optional 里）：SetUp 在未编译驱动或未设置口令时会 GTEST_SKIP 并提前返回，
             *          直接做成夹具成员会让「构造即起线程」的对象在跳过的用例里也启停一轮。真正跑异步链路时才创建，
             *          事件循环线程活到 runToCompletion() 返回之后，协程帧的销毁时机由 EventLoopThread 的内部约定保证。
             *
             * @return TestSupport::EventLoopThread& 已启动且确认进入运行状态的事件循环运行器
             */
            [[nodiscard]] TestSupport::EventLoopThread &asyncLoop()
            {
                if (!m_asyncLoop.has_value())
                {
                    m_asyncLoop.emplace();
                    if (!m_asyncLoop->waitUntilRunning())
                    {
                        // 循环没跑起来时提交的协程永远不会被恢复；显式记一笔失败，
                        // 免得后面以「任务未在时限内完成」的表象掩盖真正的原因
                        ADD_FAILURE() << "后台事件循环未在时限内进入运行状态";
                    }
                }
                return m_asyncLoop.value();
            }

            /**
             * @brief 建立本用例专用的表
             * @details 先 DROP TABLE IF EXISTS 再 CREATE TABLE，因此上次运行留下的残留表
             *          （结构可能已不同）也会被清掉，本用例总是从一张空表开始。
             * @param tableName 表名
             * @param columnsDdl 建表语句括号内的列定义
             * @return true 表已建好；false 失败，原因见 m_lastSetupError
             */
            [[nodiscard]] bool prepareTable(const std::string_view tableName, const std::string_view columnsDdl)
            {
                MySqlConnection connection(m_configuration);
                if (!connection.connect())
                {
                    m_lastSetupError = connection.lastError();
                    return false;
                }

                const std::string quotedTableName = quote(tableName);
                if (connection.execute("DROP TABLE IF EXISTS " + quotedTableName) == nullptr)
                {
                    m_lastSetupError = connection.lastError();
                    return false;
                }

                const std::string createStatement = "CREATE TABLE " + quotedTableName + " (" + std::string(columnsDdl) + ") CHARACTER SET utf8mb4";
                if (connection.execute(createStatement) == nullptr)
                {
                    m_lastSetupError = connection.lastError();
                    return false;
                }

                // 记下待清理的表名：TearDown 据此删除，用例中途失败也不会留下残留
                m_preparedTableName = std::string(tableName);
                return true;
            }

            /**
             * @brief 读一条「只回一行一列」查询的文本值
             * @param connection 执行查询的连接
             * @param sql 语句原文
             * @return std::string 首列文本；读不出或不是文本时返回空串（让断言直接暴露失败而不是误判成相等）
             */
            [[nodiscard]] static std::string readScalarText(DatabaseConnection &connection, const std::string_view sql)
            {
                const std::unique_ptr<DatabaseResult> result = connection.execute(sql);
                if (result == nullptr || !result->next())
                {
                    return {};
                }

                const DatabaseValue value = result->getValue(0);
                const auto         *text  = std::get_if<std::string>(&value);
                return text != nullptr ? *text : std::string{};
            }

            /**
             * @brief 统计一张表的行数
             * @param connection 执行查询的连接
             * @param tableName 表名
             * @return std::int64_t 行数；查询失败时返回 -1（让断言直接暴露失败而不是误判成 0 行）
             */
            [[nodiscard]] static std::int64_t countRows(DatabaseConnection &connection, const std::string_view tableName)
            {
                const std::unique_ptr<DatabaseResult> result = connection.execute("SELECT COUNT(*) FROM " + quote(tableName));
                if (result == nullptr || !result->next())
                {
                    return -1;
                }

                const DatabaseValue countValue  = result->getValue(0);
                const auto         *countedRows = std::get_if<std::int64_t>(&countValue);
                return countedRows != nullptr ? *countedRows : -1;
            }

            /**
             * @brief 读这条会话当前的自动提交开关
             * @param connection 执行查询的连接
             * @return std::int64_t 1 开着、0 被关掉；读不出来返回 -1（让断言直接暴露失败而不是误判成 0）
             */
            [[nodiscard]] static std::int64_t readAutocommitFlag(DatabaseConnection &connection)
            {
                const std::unique_ptr<DatabaseResult> result = connection.execute("SELECT @@autocommit");
                if (result == nullptr || !result->next())
                {
                    return -1;
                }

                const DatabaseValue flagValue = result->getValue(0);
                const auto         *flag      = std::get_if<std::int64_t>(&flagValue);
                return flag != nullptr ? *flag : -1;
            }

            /**
             * @brief 在给定连接上按参数绑定插入一行事务用数据
             * @param connection 执行语句的连接
             * @param tableName 表名
             * @param id 主键
             * @param name 名称
             * @param amount 金额
             * @return true 语句执行成功且恰好改动一行
             */
            [[nodiscard]] static bool insertTransactionRow(DatabaseConnection &connection, const std::string_view tableName, const std::int64_t id, std::string name,
                                                           const double amount)
            {
                const std::vector<DatabaseValue>      parameters{id, std::move(name), amount};
                const std::unique_ptr<DatabaseResult> result = connection.execute("INSERT INTO " + quote(tableName) + " (`id`, `name`, `amount`) VALUES (?, ?, ?)", parameters);

                return result != nullptr && result->affectedRowCount() == 1;
            }

            /**
             * @brief 读取指定主键的行，返回其 name 列
             * @param connection 执行查询的连接
             * @param tableName 表名
             * @param id 主键
             * @return std::optional<std::string> 命中行的 name；无该行或执行失败时为空
             */
            [[nodiscard]] static std::optional<std::string> readTransactionRowName(DatabaseConnection &connection, const std::string_view tableName, const std::int64_t id)
            {
                const std::vector<DatabaseValue>      parameters{id};
                const std::unique_ptr<DatabaseResult> result = connection.execute("SELECT `name` FROM " + quote(tableName) + " WHERE `id` = ?", parameters);
                if (result == nullptr || !result->next())
                {
                    return std::nullopt;
                }

                const DatabaseValue nameValue = result->getValue(0);
                const auto         *nameText  = std::get_if<std::string>(&nameValue);
                return nameText != nullptr ? std::optional<std::string>(*nameText) : std::nullopt;
            }

            // 以下成员必须放在 protected：用例体位于派生自本夹具的测试类里，
            // 私有成员对派生类不可见，断言就无法把建表失败的原因输出到失败信息中
            ConnectionConfig m_configuration;     ///< 从环境变量装载的连接配置
            std::string      m_preparedTableName; ///< 本用例建好的表名，供 TearDown 清理；空表示无需清理
            std::string      m_lastSetupError;    ///< 建库/建表失败的原因，供断言输出
            // 后台事件循环运行器：只在用到异步 API 的用例里才创建（见 asyncLoop()），
            // 因此被 GTEST_SKIP 的用例不会白起一个线程；它声明在最后，析构最先发生，
            // 内部的驱动协程帧也随它一起销毁（晚于循环线程 join）
            std::optional<TestSupport::EventLoopThread> m_asyncLoop;

        private:
            /**
             * @brief 创建测试专用库
             * @details 建库必须用一条「不指定默认库」的连接：目标库此刻还不存在，
             *          带着它去握手会在认证阶段就失败。IF NOT EXISTS 让重复执行也安全。
             * @return true 库已存在或已建好；false 失败，原因见 m_lastSetupError
             */
            [[nodiscard]] bool createTestDatabase()
            {
                ConnectionConfig bootstrapConfiguration = m_configuration;
                // 空库名 = 不断言任何默认库，这是 mysql_real_connect 的正规用法之一
                bootstrapConfiguration.database.clear();

                MySqlConnection connection(bootstrapConfiguration);
                if (!connection.connect())
                {
                    m_lastSetupError = connection.lastError();
                    return false;
                }

                const std::string createStatement = "CREATE DATABASE IF NOT EXISTS " + quote(m_configuration.database) + " CHARACTER SET utf8mb4";
                if (connection.execute(createStatement) == nullptr)
                {
                    m_lastSetupError = connection.lastError();
                    return false;
                }

                return true;
            }

            /**
             * @brief 删除本用例建好的表，失败一律忽略（清理动作不该让用例结论变色）
             */
            void dropPreparedTable()
            {
                MySqlConnection connection(m_configuration);
                if (!connection.connect())
                {
                    return;
                }

                static_cast<void>(connection.execute("DROP TABLE IF EXISTS " + quote(m_preparedTableName)));
            }
        };

    } // namespace

    // ========================================================================
    // 连接
    // ========================================================================

    /**
     * @brief 验证用环境变量里的连接参数能真正连上服务端并读到服务端版本
     */
    TEST_F(MySqlIntegrationTest, ConnectsWithEnvironmentConfigurationAndReportsServerVersion)
    {
        MySqlConnection connection(configuration());

        ASSERT_TRUE(connection.connect()) << connection.lastError();
        EXPECT_TRUE(connection.isConnected());
        EXPECT_TRUE(connection.lastError().empty());

        // 服务端版本形如 "8.0.36" 或 "5.7.44-log"：非空且含数字是跨版本都成立的判据
        const std::string serverVersion = connection.serverVersion();
        EXPECT_FALSE(serverVersion.empty());
        EXPECT_NE(serverVersion.find_first_of("0123456789"), std::string::npos) << serverVersion;

        // 连接已建立时再次 connect() 必须是幂等的空操作（重复握手会丢掉会话状态）
        EXPECT_TRUE(connection.connect());
        EXPECT_EQ(connection.serverVersion(), serverVersion);

        connection.disconnect();
        EXPECT_FALSE(connection.isConnected());
    }

    /**
     * @brief 验证「服务端在发出列定义之后才报错」不会被当成链路断裂，从而白废一条好连接
     *
     * @details mysql_store_result() 返回 NULL 有两条来路，驱动只能靠 mysql_errno() 分辨：
     *          ①服务端把 ERR 包发在列元数据之后（3024 语句超时、3636 递归深度超限都是这个形状），
     *          回复包已被完整读完，链路完好；②客户端预读时分配不出内存，回复流的位置不可知，连接必须弃用。
     *          判错方向的后果是任何一句被服务端拒绝的查询都让池里永久少一条可用连接。
     */
    TEST_F(MySqlIntegrationTest, ServerErrorAfterColumnMetadataKeepsTheConnectionUsable)
    {
        MySqlConnection connection(configuration());
        ASSERT_TRUE(connection.connect()) << connection.lastError();

        // 把递归深度上限压到 10：语句本身合法，是服务端跑到一半才中止的。列定义此时已经发出，
        // 因此错误只可能从 mysql_store_result 这条路上回来——正是上面说的第 ① 种来路
        ASSERT_NE(connection.execute("SET SESSION cte_max_recursion_depth = 10"), nullptr) << connection.lastError();

        const std::unique_ptr<DatabaseResult> abortedScan = connection.execute("WITH RECURSIVE seq (n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM seq WHERE n < 100000)"
                                                                               " SELECT n FROM seq");

        ASSERT_EQ(abortedScan, nullptr) << "递归深度超限本该报错";
        EXPECT_TRUE(connection.isConnected()) << "服务端报错不该把链路完好的连接一起废掉：" << connection.lastError();
        // 报错文本是服务端原文（"Recursive query aborted ..."）而不是「读取结果集失败」，
        // 说明驱动按「服务端拒绝」而非「客户端读不动」来归类
        EXPECT_NE(connection.lastError().find("ursive"), std::string::npos) << connection.lastError();

        // 同一条会话还能继续用：这才是本用例真正钉住的行为
        const std::unique_ptr<DatabaseResult> followUp = connection.execute("SELECT 1");
        ASSERT_NE(followUp, nullptr) << "报错之后连接不可用：" << connection.lastError();
        ASSERT_TRUE(followUp->next());
    }

    /**
     * @brief 验证语句表到顶时逐出的是「最久没被读到」的那一条，而不是把整表关掉
     *
     * @details 一次命中省下的是一整趟 COM_STMT_PREPARE 往返，判据因此用命中计数与表内条数，不测时间。
     *          形状是挑过的：热集合恰好 64 条（=上限）填满表，再插进一条一次性语句——LRU 只该逐出最久
     *          没读到的那一条，而「到顶整表清空」会把表打回 1 条、并让第二遍一条也命中不了。
     */
    TEST_F(MySqlIntegrationTest, StatementCacheEvictsTheLeastRecentlyReadNotTheWholeTable)
    {
        constexpr std::size_t kHotStatementCount = 64U; // 与驱动里的 kMaximumCachedStatements 同值

        MySqlConnection connection(configuration());
        ASSERT_TRUE(connection.connect()) << connection.lastError();
        EXPECT_EQ(connection.cachedStatementCount(), 0U) << "新连接不该带着任何缓存语句";
        EXPECT_EQ(connection.statementCacheHitCount(), 0U) << "命中计数初值不为 0";

        const std::array<DatabaseValue, 1> echoed{std::string{"x"}};
        const auto                         runStatement = [&connection, &echoed](const std::size_t probeNumber)
        {
            // 每条文本只差一个字面量，因此它们是互不相同的预处理语句；回显值仍走占位符
            const std::string                     sqlText = "SELECT " + std::to_string(probeNumber) + " AS probe, ? AS echoed";
            const std::unique_ptr<DatabaseResult> result  = connection.execute(sqlText, std::span<const DatabaseValue>{echoed});
            EXPECT_NE(result, nullptr) << probeNumber << ": " << connection.lastError();
            if (result == nullptr)
            {
                return;
            }
            // 读回 probe 才证明命中的是「那一条」语句：缓存键与句柄错配时这里会拿到别的数
            EXPECT_TRUE(result->next()) << probeNumber;
            const DatabaseValue probeValue = result->getValue(0);
            EXPECT_TRUE(std::holds_alternative<std::int64_t>(probeValue)) << probeNumber;
            if (const auto *number = std::get_if<std::int64_t>(&probeValue); number != nullptr)
            {
                EXPECT_EQ(*number, static_cast<std::int64_t>(probeNumber)) << "缓存把语句配错了行";
            }
        };

        // 第一步：热集合把表填满（64 条各不相同，因此一条都不该命中）
        for (std::size_t index = 0; index < kHotStatementCount; ++index)
        {
            runStatement(index);
        }
        ASSERT_EQ(connection.cachedStatementCount(), kHotStatementCount) << "「填满上限」这条前提没成立";
        ASSERT_EQ(connection.statementCacheHitCount(), 0U) << "第一遍全是首次出现，不该有命中";

        // 第二步：再塞一条一次性语句。LRU 逐出的应当只有最久没被读到的那条（热集合的第 0 条）
        runStatement(kHotStatementCount + 1000U);
        EXPECT_EQ(connection.cachedStatementCount(), kHotStatementCount) << "越界的一条语句把整表关掉了：条数没有停在上界";

        // 第三步：热集合剩下那 63 条重跑一遍，应当逐条命中——整表清空那一版一条也命中不了
        const std::uint64_t hitsBeforeSecondPass = connection.statementCacheHitCount();
        for (std::size_t index = 1; index < kHotStatementCount; ++index)
        {
            runStatement(index);
        }
        EXPECT_EQ(connection.statementCacheHitCount() - hitsBeforeSecondPass, kHotStatementCount - 1U) << "热语句被一次性语句挤掉了：逐出的不是最久没被读到的那一条";

        connection.disconnect();
        EXPECT_EQ(connection.cachedStatementCount(), 0U) << "断开时表里的语句必须全部关掉";
    }

    /**
     * @brief 钉住「带第二条语句的文本整次被拒，且第一条也不执行」——多语句注入那道防线要可证
     *
     * @details SQLite 侧同一形状早已钉住（MultipleStatementsAreRejectedWithoutRunningTheFirst），
     *          MySQL 侧此前只靠「握手时不开 CLIENT_MULTI_STATEMENTS」这一个实现事实，没有用例守着：
     *          谁把这个位加上（它正是拼接注入的常规出口），行为就会静默变成「首条照跑、后段报错」。
     *          两条协议路径都钉：文本走 mysql_real_query，预处理走 mysql_stmt_prepare，服务端都要在
     *          解析阶段就拒，且首条不落库——半执行状态比报错危险得多。
     */
    TEST_F(MySqlIntegrationTest, MultipleStatementsAreRejectedWithoutRunningTheFirst)
    {
        MySqlConnection connection(configuration());
        ASSERT_TRUE(connection.connect()) << connection.lastError();

        // 首条是 DDL：它若生效，下面那句「查这张表」就会成功，判据正是它不成功
        static constexpr std::string_view kNeverCreatedTable = "Asyn_Mysql_MultiStatementProbe";
        static_cast<void>(connection.execute("DROP TABLE IF EXISTS " + quote(kNeverCreatedTable)));

        const std::string script = "CREATE TABLE " + quote(kNeverCreatedTable) + " (id INT); SELECT 1";
        EXPECT_EQ(connection.execute(script), nullptr) << "多语句文本没被拒绝（CLIENT_MULTI_STATEMENTS 被谁打开了？）";
        EXPECT_TRUE(containsLocalizedText(connection.lastError())) << connection.lastError();

        EXPECT_EQ(connection.execute("SELECT * FROM " + quote(kNeverCreatedTable)), nullptr) << "第二条被拒了但第一条已经执行：留下半执行状态";
        EXPECT_TRUE(connection.isConnected()) << "服务端拒绝一条语句不该把链路判断：" << connection.lastError();

        // 预处理路径同形，且首条换成写语句：这一格的半执行就是脏数据
        ASSERT_TRUE(prepareTable(kNoOpUpdateTableName, kAutoIncrementColumns)) << m_lastSetupError;
        const std::vector<DatabaseValue> noParameters;
        EXPECT_EQ(connection.execute("INSERT INTO " + quote(kNoOpUpdateTableName) + " (`name`) VALUES ('脏数据'); SELECT 2", noParameters), nullptr) << "预处理路径没拒绝多语句";

        const std::unique_ptr<DatabaseResult> probe = connection.execute("SELECT COUNT(*) FROM " + quote(kNoOpUpdateTableName), noParameters);
        ASSERT_NE(probe, nullptr) << connection.lastError();
        ASSERT_TRUE(probe->next());
        EXPECT_EQ(std::get<std::int64_t>(probe->getValue(0)), 0) << "首条 INSERT 落库了：半执行状态";
    }

    /**
     * @brief 验证 queryTimeout 在服务端给只读语句装上时限，且打断的是语句而不是这条连接
     *
     * @details 客户端侧只有整秒的读写超时，那道界是以「废掉整条连接」为代价的（池里就此少一条可用连接，
     *          而服务端可能还在跑那条查询）。会话变量 max_execution_time 把同一笔预算交给服务端：
     *          到点只中止语句，会话留着。判据因此不能只看「返回空」——读写超时也会返回空——要看连接还在。
     */
    TEST_F(MySqlIntegrationTest, ReadOnlyStatementTimeLimitStopsTheQueryNotTheConnection)
    {
        MySqlConnection connection(configuration());
        ASSERT_TRUE(connection.connect()) << connection.lastError();

        // 递归 CTE 的默认深度上限只有 1000，会先以 3636 报错而不是跑满时间；把上限抬到本用例的规模，
        // 才让「被打断」这一件事由语句时限来说话
        ASSERT_NE(connection.execute("SET SESSION cte_max_recursion_depth = 200000000"), nullptr) << connection.lastError();

        // 建连之后再改：语句时限走的是会话变量，下一条语句就该受它约束（不必断开重连）
        connection.setQueryTimeout(500);

        // 刻意不用 SELECT SLEEP(n)：那条被时限掐断时 SLEEP 会返回「被打断」而语句本身算成功，
        // 报不出超时。递归 CTE 计数是真要在服务端跑完的只读语句，只能以报错收场。
        const auto                            startedAt           = std::chrono::steady_clock::now();
        const std::unique_ptr<DatabaseResult> longScan            = connection.execute("WITH RECURSIVE seq (n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM seq WHERE n < 100000000)"
                                                                                       " SELECT COUNT(*) FROM seq");
        const auto                            elapsedMilliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - startedAt).count();

        ASSERT_EQ(longScan, nullptr) << "这条递归统计没被只读语句时限打断";
        EXPECT_LT(elapsedMilliseconds, 3000) << "耗时 " << elapsedMilliseconds << " 毫秒，不像 500 毫秒的会话时限";
        // 服务端原文（而不是客户端的「Lost connection」之类）说明中止是服务端做的，链路没被拆掉
        EXPECT_NE(connection.lastError().find("maximum statement execution time"), std::string::npos) << connection.lastError();
        EXPECT_TRUE(connection.isConnected()) << "只读语句超时不该把连接一起废掉：" << connection.lastError();

        // 同一条会话还能继续用：这正是相比读写超时的关键差别
        const std::unique_ptr<DatabaseResult> followUp = connection.execute("SELECT 1");
        ASSERT_NE(followUp, nullptr) << "超时之后连接不可用：" << connection.lastError();
        ASSERT_TRUE(followUp->next());
    }

    /**
     * @brief 验证错误口令连不上，且失败原因是面向使用者的中文
     */
    TEST_F(MySqlIntegrationTest, ConnectWithWrongPasswordFailsWithLocalizedReason)
    {
        ConnectionConfig wrongConfiguration = configuration();
        // 在真实口令后追加一段固定后缀：口令本身恒从环境变量来，本文件不出现任何明文
        wrongConfiguration.password += "-definitely-wrong-on-purpose";

        MySqlConnection connection(wrongConfiguration);

        EXPECT_FALSE(connection.connect());
        EXPECT_FALSE(connection.isConnected());
        EXPECT_EQ(connection.nativeHandle(), nullptr);

        const std::string failureReason = connection.lastError();
        EXPECT_FALSE(failureReason.empty());
        // 中文文案 + 点明是 MySQL 驱动 + 带上客户端库原文与错误码
        EXPECT_TRUE(containsLocalizedText(failureReason)) << failureReason;
        EXPECT_NE(failureReason.find("MySQL"), std::string::npos) << failureReason;
        EXPECT_NE(failureReason.find("错误码"), std::string::npos) << failureReason;
    }

    // ========================================================================
    // 参数化执行（mysql_stmt_*）
    // ========================================================================

    /**
     * @brief 验证参数化 INSERT 成功回执携带真实的影响行数
     */
    TEST_F(MySqlIntegrationTest, ParameterizedInsertReportsSingleAffectedRow)
    {
        ASSERT_TRUE(prepareTable(kParameterInsertTableName, kParameterInsertColumns)) << m_lastSetupError;

        MySqlConnection connection(configuration());
        ASSERT_TRUE(connection.connect()) << connection.lastError();

        const std::string                insertStatement = "INSERT INTO " + quote(kParameterInsertTableName) + " (`id`, `name`, `amount`) VALUES (?, ?, ?)";
        const std::vector<DatabaseValue> parameters{std::int64_t{1}, std::string("张三"), 1234.5};

        const std::unique_ptr<DatabaseResult> insertResult = connection.execute(insertStatement, parameters);
        ASSERT_NE(insertResult, nullptr) << connection.lastError();
        // 写语句交出的是空回执：0 行 0 列，影响行数来自 mysql_stmt_affected_rows 的语句级快照
        EXPECT_EQ(insertResult->affectedRowCount(), 1);
        EXPECT_EQ(insertResult->rowCount(), 0U);
        EXPECT_TRUE(insertResult->isEmpty());

        // 用不带参数的路径独立复核：参数确实按顺序绑到了对应的列上
        const std::unique_ptr<DatabaseResult> selectResult = connection.execute("SELECT `name`, `amount` FROM " + quote(kParameterInsertTableName) + " WHERE `id` = 1");
        ASSERT_NE(selectResult, nullptr) << connection.lastError();
        ASSERT_TRUE(selectResult->next());
        EXPECT_EQ(std::get<std::string>(selectResult->getValue("name")), "张三");
        EXPECT_DOUBLE_EQ(std::get<double>(selectResult->getValue("amount")), 1234.5);
        EXPECT_FALSE(selectResult->next());
    }

    /**
     * @brief 验证参数化 SELECT 的列名与各类取值都能原样往返，且 NULL 与空串不会混淆
     */
    TEST_F(MySqlIntegrationTest, ParameterizedSelectRoundTripsEveryValueKind)
    {
        ASSERT_TRUE(prepareTable(kParameterSelectTableName, kParameterSelectColumns)) << m_lastSetupError;

        MySqlConnection connection(configuration());
        ASSERT_TRUE(connection.connect()) << connection.lastError();

        // 长文本：刻意控制在 TEXT 的 65535 字节容量之内——越过容量时服务端会报
        // "Data too long for column" 并整条拒绝，那属于服务端容量语义而不是驱动的取值缺陷，
        // 因此这里只断言「容量内的长文本逐字节不丢」，不对截断行为做任何断言
        std::string longText;
        for (int index = 0; index < 3000; ++index)
        {
            longText += "中文";
            longText += std::to_string(index);
        }

        // 内嵌 '\0'（"前" + '\0' + "后"，共 7 字节）：驱动按「指针 + 长度」绑定与取值，
        // 因此 NUL 应当逐字节保留，与「空串」「NULL」三者互不相同
        const std::string embeddedNulText("前\0后", 7);

        const std::string insertStatement = "INSERT INTO " + quote(kParameterSelectTableName) + " (`id`, `name`, `amount`, `note`, `payload`) VALUES (?, ?, ?, ?, ?)";

        const std::vector<std::vector<DatabaseValue>> sampleRows{// 第 1 行：note 是 SQL NULL，payload 是空串——两者必须可区分
                                                                 {std::int64_t{1}, std::string("张三"), 1234.5, std::monostate{}, std::string("")},
                                                                 // 第 2 行：负数、中文备注、内嵌 '\0'
                                                                 {std::int64_t{2}, std::string("O'Brien"), -99.5, std::string("普通备注"), embeddedNulText},
                                                                 // 第 3 行：零值、空串备注、长文本
                                                                 {std::int64_t{3}, std::string("李四"), 0.0, std::string(""), longText}};

        for (const std::vector<DatabaseValue> &sampleRow: sampleRows)
        {
            const std::unique_ptr<DatabaseResult> insertResult = connection.execute(insertStatement, sampleRow);
            ASSERT_NE(insertResult, nullptr) << connection.lastError();
            EXPECT_EQ(insertResult->affectedRowCount(), 1);
        }

        const std::string selectStatement = "SELECT `id`, `name`, `amount`, `note`, `payload` FROM " + quote(kParameterSelectTableName) + " WHERE `id` = ?";
        const auto        selectRowById   = [&connection, &selectStatement](const std::int64_t identifier) -> std::unique_ptr<DatabaseResult>
        { return connection.execute(selectStatement, std::vector<DatabaseValue>{identifier}); };

        // ---- 第 1 行：列名、中文、正常浮点、NULL 与空串的区分 ----
        const std::unique_ptr<DatabaseResult> firstRow = selectRowById(1);
        ASSERT_NE(firstRow, nullptr) << connection.lastError();
        EXPECT_EQ(firstRow->columnCount(), 5U);
        // 列名按 SELECT 列表原样交出，列序与列表一致
        EXPECT_EQ(firstRow->columnNames(), (std::vector<std::string>{"id", "name", "amount", "note", "payload"}));
        EXPECT_EQ(firstRow->columnIndex("payload").value_or(99U), 4U);

        ASSERT_TRUE(firstRow->next());
        EXPECT_EQ(std::get<std::int64_t>(firstRow->getValue("id")), 1);
        EXPECT_EQ(std::get<std::string>(firstRow->getValue("name")), "张三");
        EXPECT_DOUBLE_EQ(std::get<double>(firstRow->getValue("amount")), 1234.5);
        // note 是 SQL NULL → monostate；payload 是「有值且为空」的空串 → std::string
        EXPECT_TRUE(std::holds_alternative<std::monostate>(firstRow->getValue("note")));
        ASSERT_TRUE(std::holds_alternative<std::string>(firstRow->getValue("payload")));
        EXPECT_TRUE(std::get<std::string>(firstRow->getValue("payload")).empty());
        EXPECT_FALSE(firstRow->next());

        // ---- 第 2 行：单引号文本、负数、中文备注、内嵌 '\0' ----
        const std::unique_ptr<DatabaseResult> secondRow = selectRowById(2);
        ASSERT_NE(secondRow, nullptr) << connection.lastError();
        ASSERT_TRUE(secondRow->next());
        EXPECT_EQ(std::get<std::string>(secondRow->getValue("name")), "O'Brien");
        EXPECT_DOUBLE_EQ(std::get<double>(secondRow->getValue("amount")), -99.5);
        EXPECT_EQ(std::get<std::string>(secondRow->getValue("note")), "普通备注");

        // 内嵌 '\0' 逐字节保留：先比长度（截断一定改变长度），再比内容
        const std::string readBackNulText = std::get<std::string>(secondRow->getValue("payload"));
        EXPECT_EQ(readBackNulText.size(), embeddedNulText.size());
        EXPECT_EQ(readBackNulText, embeddedNulText);

        // ---- 第 3 行：零值、空串备注、长文本 ----
        const std::unique_ptr<DatabaseResult> thirdRow = selectRowById(3);
        ASSERT_NE(thirdRow, nullptr) << connection.lastError();
        ASSERT_TRUE(thirdRow->next());
        EXPECT_DOUBLE_EQ(std::get<double>(thirdRow->getValue("amount")), 0.0);
        EXPECT_TRUE(std::get<std::string>(thirdRow->getValue("note")).empty());

        const std::string readBackLongText = std::get<std::string>(thirdRow->getValue("payload"));
        EXPECT_EQ(readBackLongText.size(), longText.size());
        EXPECT_EQ(readBackLongText, longText);
    }

    /**
     * @brief 钉住被复用的预处理语句仍读到最新数据，且失败一次不会把这条语句用坏
     * @details 语句缓存带来的风险不是崩溃而是两件静默的事：复用的语句读出上一轮的旧结果，
     *          或者一次失败之后同一条文本再也执行不成功。前者用「改数据后再跑同一文本」钉住，
     *          后者用「本地拒绝 → 服务端拒绝 → 同文本继续正常」这一段钉住。
     */
    TEST_F(MySqlIntegrationTest, ReusedStatementServesFreshRowsAndRecoversFromFailure)
    {
        ASSERT_TRUE(prepareTable(kReusedStatementTableName, kReusedStatementColumns)) << m_lastSetupError;

        MySqlConnection connection(configuration());
        ASSERT_TRUE(connection.connect()) << connection.lastError();

        const std::string insertStatement = "INSERT INTO " + quote(kReusedStatementTableName) + " (`id`, `name`) VALUES (?, ?)";
        const std::string selectStatement = "SELECT `name` FROM " + quote(kReusedStatementTableName) + " WHERE `id` = ?";
        const std::string updateStatement = "UPDATE " + quote(kReusedStatementTableName) + " SET `name` = ? WHERE `id` = ?";

        ASSERT_NE(connection.execute(insertStatement, std::vector<DatabaseValue>{std::int64_t{1}, std::string{"第一版"}}), nullptr) << connection.lastError();

        // 同一条文本被反复执行：第二次起走的就是缓存里那条已预编译的语句
        const auto readNameById = [&connection, &selectStatement](const std::int64_t identifier) -> std::string
        {
            const std::unique_ptr<DatabaseResult> result = connection.execute(selectStatement, std::vector<DatabaseValue>{identifier});
            EXPECT_NE(result, nullptr) << connection.lastError();
            if (result == nullptr || !result->next())
            {
                return {};
            }
            return std::get<std::string>(result->getValue(0));
        };

        EXPECT_EQ(readNameById(1), "第一版");

        ASSERT_NE(connection.execute(updateStatement, std::vector<DatabaseValue>{std::string{"第二版"}, std::int64_t{1}}), nullptr) << connection.lastError();
        // 复用的语句若把上一轮的结果留在客户端缓冲里交出来，这里就会读到「第一版」
        EXPECT_EQ(readNameById(1), "第二版");
        EXPECT_EQ(readNameById(1), "第二版");

        // 参数个数与占位符不符：驱动本地拒绝，同一条文本随后仍要正常工作
        EXPECT_EQ(connection.execute(selectStatement, std::vector<DatabaseValue>{}), nullptr);
        EXPECT_FALSE(connection.lastError().empty());
        EXPECT_EQ(readNameById(1), "第二版");

        // 服务端拒绝的一次（主键冲突）：这条语句被弃掉，同一条插入文本下一次换参数仍要成功
        EXPECT_EQ(connection.execute(insertStatement, std::vector<DatabaseValue>{std::int64_t{1}, std::string{"重复"}}), nullptr);
        EXPECT_NE(connection.execute(insertStatement, std::vector<DatabaseValue>{std::int64_t{2}, std::string{"新增"}}), nullptr) << connection.lastError();
        EXPECT_EQ(readNameById(2), "新增");
    }

    /**
     * @brief 验证含单引号与 "--" 的文本经参数绑定后原样回读，且表结构未被破坏
     *
     * @details 若取值是被拼进 SQL 文本而不是绑定送入，这段文本会提前闭合字符串字面量，
     *          后半段则变成注释与新的语句：轻则插入失败，重则表被删掉。这里既断言文本原样
     *          回读，也断言注入残留（DROP TABLE）没有生效。
     */
    TEST_F(MySqlIntegrationTest, ParameterizedTextWithQuotesAndCommentMarkersRoundTripsVerbatim)
    {
        ASSERT_TRUE(prepareTable(kInjectionTableName, kInjectionColumns)) << m_lastSetupError;

        MySqlConnection connection(configuration());
        ASSERT_TRUE(connection.connect()) << connection.lastError();

        // 恶意文本直接点名本用例的表，让「注入是否生效」可被观察
        const std::string hostileText = "O'Brien -- DROP TABLE " + quote(kInjectionTableName) + "; --";
        // 先自检恶意文本确实带齐了危险字符，否则本用例会变成一个空断言
        EXPECT_NE(hostileText.find('\''), std::string::npos);
        EXPECT_NE(hostileText.find("--"), std::string::npos);
        EXPECT_NE(hostileText.find("DROP TABLE"), std::string::npos);

        const std::vector<DatabaseValue>      insertParameters{std::int64_t{1}, hostileText};
        const std::unique_ptr<DatabaseResult> insertResult = connection.execute("INSERT INTO " + quote(kInjectionTableName) + " (`id`, `name`) VALUES (?, ?)", insertParameters);
        ASSERT_NE(insertResult, nullptr) << connection.lastError();
        ASSERT_EQ(insertResult->affectedRowCount(), 1);

        // 按值查询：WHERE 的取值同样走绑定，能精确命中说明存进去的就是原文
        const std::vector<DatabaseValue>      selectParameters{hostileText};
        const std::unique_ptr<DatabaseResult> selectResult = connection.execute("SELECT `name` FROM " + quote(kInjectionTableName) + " WHERE `name` = ?", selectParameters);
        ASSERT_NE(selectResult, nullptr) << connection.lastError();
        ASSERT_TRUE(selectResult->next());
        EXPECT_EQ(std::get<std::string>(selectResult->getValue("name")), hostileText);
        EXPECT_FALSE(selectResult->next());

        // 表仍在、恰好一行：证明 "--" 没有注释掉后续内容，分号也没有开启新语句
        EXPECT_EQ(countRows(connection, kInjectionTableName), 1);
    }

    /**
     * @brief 验证参数个数与占位符个数不匹配（少传 / 多传）都会被拒绝且错误为中文
     */
    TEST_F(MySqlIntegrationTest, ParameterizedStatementRejectsMismatchedParameterCount)
    {
        MySqlConnection connection(configuration());
        ASSERT_TRUE(connection.connect()) << connection.lastError();

        // "SELECT ?" 恰好一个占位符且不需要任何表，把「个数不匹配」这一条单独隔离出来：
        // 语句本身能 prepare 成功，失败必然来自参数个数校验
        const std::unique_ptr<DatabaseResult> tooFewResult = connection.execute("SELECT ?", std::span<const DatabaseValue>{});
        EXPECT_EQ(tooFewResult, nullptr);
        const std::string tooFewReason = connection.lastError();
        EXPECT_TRUE(containsLocalizedText(tooFewReason)) << tooFewReason;
        EXPECT_NE(tooFewReason.find("参数数量不匹配"), std::string::npos) << tooFewReason;
        // 原因里要同时给出「需要几个」与「实际给了几个」，否则调用方无从定位
        EXPECT_NE(tooFewReason.find("需要 1"), std::string::npos) << tooFewReason;
        EXPECT_NE(tooFewReason.find("实际提供 0"), std::string::npos) << tooFewReason;

        const std::vector<DatabaseValue>      extraParameters{std::int64_t{1}, std::int64_t{2}};
        const std::unique_ptr<DatabaseResult> tooManyResult = connection.execute("SELECT ?", extraParameters);
        EXPECT_EQ(tooManyResult, nullptr);
        const std::string tooManyReason = connection.lastError();
        EXPECT_TRUE(containsLocalizedText(tooManyReason)) << tooManyReason;
        EXPECT_NE(tooManyReason.find("参数数量不匹配"), std::string::npos) << tooManyReason;
        EXPECT_NE(tooManyReason.find("实际提供 2"), std::string::npos) << tooManyReason;
    }

    /**
     * @brief 验证容器类型参数被明确拒绝并给出中文原因
     *
     * @details DatabaseValue 允许承载 List / Hash（Redis 的返回形态），但把它们当成单个
     *          标量参数绑定给 SQL 占位符没有正确语义：正确用法是展开成多个标量参数
     *          （IN 列表由方言展开）。静默按 NULL 或空串执行会让调用方以为条件生效了。
     */
    TEST_F(MySqlIntegrationTest, ParameterizedStatementRejectsContainerParameter)
    {
        MySqlConnection connection(configuration());
        ASSERT_TRUE(connection.connect()) << connection.lastError();

        // 列表：对应 Redis List 形态
        const std::vector<DatabaseValue>      listParameters{std::vector<std::string>{"甲", "乙"}};
        const std::unique_ptr<DatabaseResult> listResult = connection.execute("SELECT ?", listParameters);
        EXPECT_EQ(listResult, nullptr);
        const std::string listReason = connection.lastError();
        EXPECT_TRUE(containsLocalizedText(listReason)) << listReason;
        EXPECT_NE(listReason.find("容器"), std::string::npos) << listReason;
        EXPECT_NE(listReason.find("List"), std::string::npos) << listReason;

        // 哈希：对应 Redis Hash 形态
        const std::vector<DatabaseValue>      hashParameters{std::unordered_map<std::string, std::string>{{"键", "值"}}};
        const std::unique_ptr<DatabaseResult> hashResult = connection.execute("SELECT ?", hashParameters);
        EXPECT_EQ(hashResult, nullptr);
        const std::string hashReason = connection.lastError();
        EXPECT_TRUE(containsLocalizedText(hashReason)) << hashReason;
        EXPECT_NE(hashReason.find("容器"), std::string::npos) << hashReason;
        EXPECT_NE(hashReason.find("Hash"), std::string::npos) << hashReason;

        // 容器参数被拒后连接仍可继续使用：校验发生在任何服务端交互之前
        EXPECT_TRUE(connection.isConnected());
        EXPECT_NE(connection.execute("SELECT 1"), nullptr) << connection.lastError();
    }

    // ========================================================================
    // ORM 端到端（SQL 由 MySqlDialect 生成）
    // ========================================================================

    /**
     * @brief Upsert 在真实 MySQL 上生成 `ON DUPLICATE KEY UPDATE`：冲突行被就地更新，不新增行
     * @details 判据落在「受影响行数为 2」与「读回来只有一行且值是新的」：MySQL 的
     *          `ON DUPLICATE KEY UPDATE` 更新一行时 affected rows 报 2（插入报 1），
     *          REPLACE 也会报 2，但 REPLACE 会先删后插；这里同时钉住行数仍为 1
     */
    TEST_F(MySqlIntegrationTest, UpsertUpdatesTheConflictingRowInPlace)
    {
        ASSERT_TRUE(prepareTable(kAccountTableName, kAccountColumns)) << m_lastSetupError;

        std::unique_ptr<ConnectionPool> pool = makePool(3);
        OrmQuery<IntegrationAccountRow> query(*pool);
        ASSERT_EQ(query.insert(makeAccountRow(1, "before", 1.0, std::string("keep"), true)), 1);

        EXPECT_EQ(query.insert(makeAccountRow(1, "after", 2.5, std::string("new"), false), Queryable::InsertConflict::Upsert), 2)
                << "MySQL 的 ON DUPLICATE KEY UPDATE 更新冲突行时应当报 2 行受影响";

        const std::optional<IntegrationAccountRow> row = query.where(Column(&IntegrationAccountRow::id, "id") == std::int64_t{1}).first();
        ASSERT_HAS_VALUE(row);
        EXPECT_EQ(row->name, "after");
        EXPECT_DOUBLE_EQ(row->balance, 2.5);
        EXPECT_EQ(row->note.value_or(""), "new");
        EXPECT_FALSE(row->active);
        EXPECT_EQ(query.count(), 1) << "Upsert 变成了又一次插入";
    }

    /**
     * @brief 验证 ORM 的插入、条件查询、排序分页、单行读取、计数、更新与删除在真实 MySQL 上成立
     */
    TEST_F(MySqlIntegrationTest, OrmCrudRoundTripOverWhereOrderByPagingAndPrimaryKey)
    {
        ASSERT_TRUE(prepareTable(kAccountTableName, kAccountColumns)) << m_lastSetupError;

        std::unique_ptr<ConnectionPool> pool = makePool(3);

        OrmQuery<IntegrationAccountRow> insertQuery(*pool);
        ASSERT_EQ(1, insertQuery.insert(makeAccountRow(1, "张三", 1234.56, std::string("普通备注"), true)));
        ASSERT_EQ(1, insertQuery.insert(makeAccountRow(2, "O'Brien", -99.5, std::nullopt, false)));
        // 第三行的备注是空串：与第 2 行的 NULL 必须能区分开
        ASSERT_EQ(1, insertQuery.insert(makeAccountRow(3, "李四", 0.0, std::string(""), true)));

        // ---- toList：WHERE + ORDER BY + LIMIT + OFFSET（分页走 MySQL 的 "LIMIT ? OFFSET ?"）----
        {
            OrmQuery<IntegrationAccountRow>          query(*pool);
            const std::vector<IntegrationAccountRow> rows = query.orderBy(asc("id")).limit(2).offset(1).toList();

            ASSERT_EQ(rows.size(), 2U);
            EXPECT_EQ(rows[0].id, 2);
            EXPECT_EQ(rows[1].id, 3);
            EXPECT_EQ(rows[0].name, "O'Brien");
            EXPECT_DOUBLE_EQ(rows[0].balance, -99.5);
            EXPECT_FALSE(rows[0].active);
            // NULL → 空 optional；空串 → 有值的空 optional
            EXPECT_FALSE(rows[0].note.has_value());
            ASSERT_TRUE(rows[1].note.has_value());
            EXPECT_TRUE(rows[1].note->empty());
        }

        // ---- WHERE 取子集 ----
        {
            OrmQuery<IntegrationAccountRow>          query(*pool);
            const std::vector<IntegrationAccountRow> rows = query.where(Column(&IntegrationAccountRow::id, "id") >= std::int64_t{2}).orderBy(asc("id")).toList();

            ASSERT_EQ(rows.size(), 2U);
            EXPECT_EQ(rows[0].id, 2);
            EXPECT_EQ(rows[1].id, 3);
        }

        // ---- first：命中与不命中 ----
        {
            OrmQuery<IntegrationAccountRow>            hitQuery(*pool);
            const std::optional<IntegrationAccountRow> hit = hitQuery.where(Column(&IntegrationAccountRow::id, "id") == std::int64_t{1}).first();

            ASSERT_HAS_VALUE(hit);
            EXPECT_EQ(hit->name, "张三");
            EXPECT_DOUBLE_EQ(hit->balance, 1234.56);
            ASSERT_TRUE(hit->note.has_value());
            EXPECT_EQ(hit->note.value(), "普通备注");
            EXPECT_TRUE(hit->active);

            OrmQuery<IntegrationAccountRow> missQuery(*pool);
            EXPECT_FALSE(missQuery.where(Column(&IntegrationAccountRow::id, "id") == std::int64_t{404}).first().has_value());
        }

        // ---- count：无条件与带条件 ----
        {
            OrmQuery<IntegrationAccountRow> countQuery(*pool);
            EXPECT_EQ(countQuery.count(), 3);

            OrmQuery<IntegrationAccountRow> negativeCountQuery(*pool);
            EXPECT_EQ(negativeCountQuery.where(Column(&IntegrationAccountRow::balance, "balance") < 0.0).count(), 1);
        }

        // ---- update：按主键只改目标行 ----
        {
            OrmQuery<IntegrationAccountRow> updateQuery(*pool);
            EXPECT_EQ(updateQuery.update(makeAccountRow(2, "王五", 888.25, std::string("已更新"), true)), 1);

            OrmQuery<IntegrationAccountRow>          readQuery(*pool);
            const std::vector<IntegrationAccountRow> rows = readQuery.orderBy(asc("id")).toList();
            ASSERT_EQ(rows.size(), 3U);
            EXPECT_EQ(rows[1].id, 2);
            EXPECT_EQ(rows[1].name, "王五");
            EXPECT_DOUBLE_EQ(rows[1].balance, 888.25);
            ASSERT_TRUE(rows[1].note.has_value());
            EXPECT_EQ(rows[1].note.value(), "已更新");
            EXPECT_TRUE(rows[1].active);
            // 其它两行不受影响
            EXPECT_EQ(rows[0].name, "张三");
            EXPECT_EQ(rows[2].name, "李四");
        }

        // ---- executeNonQuery：带条件删除并回报受影响行数 ----
        {
            OrmQuery<IntegrationAccountRow> deleteQuery(*pool);
            EXPECT_EQ(deleteQuery.where(Column(&IntegrationAccountRow::id, "id") >= std::int64_t{2}).executeNonQuery(), 2);

            OrmQuery<IntegrationAccountRow> remainingQuery(*pool);
            EXPECT_EQ(remainingQuery.count(), 1);

            OrmQuery<IntegrationAccountRow>          lastRowQuery(*pool);
            const std::vector<IntegrationAccountRow> remainingRows = lastRowQuery.orderBy(asc("id")).toList();
            ASSERT_EQ(remainingRows.size(), 1U);
            EXPECT_EQ(remainingRows[0].id, 1);
        }
    }

    /**
     * @brief 验证 insertBatch 在行数超过方言参数上限时自动分块，且分块边界不丢不多
     *
     * @details MySQL 单条预处理语句的参数上限是 65535（协议层 num_params 字段只有 2 字节），
     *          每行占用「列数」个参数，因此每批最多 65535 ÷ 列数 行。这里插入「每批行数 + 1」行，
     *          让第二批恰好只剩一行——分块最常见的缺陷（最后一块上界算错）正落在这个边界上。
     */
    TEST_F(MySqlIntegrationTest, OrmBatchInsertChunksRowsBeyondDialectParameterLimit)
    {
        ASSERT_TRUE(prepareTable(kBatchTableName, kBatchColumns)) << m_lastSetupError;

        // 每行的绑定参数个数就是列数，由 TableSchema 的列数在编译期给出；
        // 该常量必须写在此处（特化声明之后），否则会先实例化空列的主模板而算出 0
        constexpr std::size_t kBatchColumnCount = std::tuple_size_v<std::remove_cvref_t<decltype(Queryable::TableSchema<IntegrationBatchRow>::kColumns)>>;

        const MySqlDialect dialect;
        const std::size_t  rowsPerStatement = dialect.maximumStatementParameters() / kBatchColumnCount;
        const std::size_t  totalRowCount    = rowsPerStatement + 1U;
        ASSERT_GE(rowsPerStatement, 2U);

        std::vector<IntegrationBatchRow> rows;
        rows.reserve(totalRowCount);
        for (std::size_t rowIndex = 0; rowIndex < totalRowCount; ++rowIndex)
        {
            const std::int64_t identifier = static_cast<std::int64_t>(rowIndex) + 1;
            rows.push_back(IntegrationBatchRow{.id    = identifier,
                                               .name  = "批量行" + std::to_string(identifier),
                                               .score = static_cast<double>(identifier),
                                               // 偶数行不给备注（NULL）、奇数行给备注：让分块边界两侧的取值形态也不同
                                               .note   = (identifier % 2 == 0) ? std::optional<std::string>{} : std::optional<std::string>{"奇数行备注"},
                                               .active = identifier % 2 != 0});
        }

        std::unique_ptr<ConnectionPool> pool = makePool(3);

        OrmQuery<IntegrationBatchRow> batchQuery(*pool);
        // 分块路径必须把所有块落进同一个事务，累计影响行数等于总行数
        EXPECT_EQ(batchQuery.insertBatch(rows), static_cast<std::int64_t>(totalRowCount));

        OrmQuery<IntegrationBatchRow> countQuery(*pool);
        EXPECT_EQ(countQuery.count(), static_cast<std::int64_t>(totalRowCount));

        const auto readBackRow = [&pool](const std::int64_t identifier) -> std::optional<IntegrationBatchRow>
        {
            OrmQuery<IntegrationBatchRow> query(*pool);
            return query.where(Column(&IntegrationBatchRow::id, "id") == identifier).first();
        };

        // 第一块的首行：各列取值与写入一致
        const std::optional<IntegrationBatchRow> headRow = readBackRow(1);
        ASSERT_HAS_VALUE(headRow);
        EXPECT_EQ(headRow->name, "批量行1");
        EXPECT_DOUBLE_EQ(headRow->score, 1.0);
        ASSERT_TRUE(headRow->note.has_value());
        EXPECT_EQ(headRow->note.value(), "奇数行备注");
        EXPECT_TRUE(headRow->active);

        // 第一块的末行：恰好落在「每批行数」这个分块上界上，最常见缺陷是这里被算丢
        const std::optional<IntegrationBatchRow> boundaryRow = readBackRow(static_cast<std::int64_t>(rowsPerStatement));
        ASSERT_HAS_VALUE(boundaryRow);
        EXPECT_EQ(boundaryRow->name, "批量行" + std::to_string(rowsPerStatement));

        // 第二块的唯一一行：证明溢出到第二批的行确实被写进去了
        const std::optional<IntegrationBatchRow> tailRow = readBackRow(static_cast<std::int64_t>(totalRowCount));
        ASSERT_HAS_VALUE(tailRow);
        EXPECT_EQ(tailRow->name, "批量行" + std::to_string(totalRowCount));
        EXPECT_DOUBLE_EQ(tailRow->score, static_cast<double>(totalRowCount));
        EXPECT_FALSE(tailRow->note.has_value());
        EXPECT_FALSE(tailRow->active);
    }

    /**
     * @brief 验证 MySqlDialect 生成的反引号引用、多行 VALUES 与 "LIMIT ? OFFSET ?" 在真实服务端可执行
     *
     * @details 表名含连字符，列名覆盖保留字（order / group）、空格与反引号：
     *          只有把标识符正确加反引号（并把内部反引号翻倍）才能建表并被 ORM 读写。
     *          若方言偷懒不加引用或转义写错，这里会直接收到服务端的语法错误。
     */
    TEST_F(MySqlIntegrationTest, OrmQuotedIdentifiersRemainExecutableOnRealServer)
    {
        ASSERT_TRUE(prepareTable(kQuotedTableName, kQuotedColumns)) << m_lastSetupError;

        std::unique_ptr<ConnectionPool> pool = makePool(3);

        // ---- 单行插入：走 "INSERT INTO `表` (`列`…) VALUES (?, …)" ----
        OrmQuery<IntegrationQuotedRow> insertQuery(*pool);
        EXPECT_EQ(1, insertQuery.insert(IntegrationQuotedRow{.id = 1, .order = "保留字order", .group = "保留字group", .spacedColumn = "空格列值", .tickColumn = "反引号列值"}));

        // ---- 多行 VALUES：走方言的 translateInsertBatch ----
        const std::vector<IntegrationQuotedRow> batchRows{
                IntegrationQuotedRow{.id = 2, .order = "第二行order", .group = "第二行group", .spacedColumn = std::string("第二行空格"), .tickColumn = std::string("第二行反引号")},
                IntegrationQuotedRow{
                        .id = 3, .order = "第三行order", .group = "第三行group", .spacedColumn = std::string("第三行空格"), .tickColumn = std::string("第三行反引号")}};
        EXPECT_EQ(2, insertQuery.insertBatch(batchRows));

        // ---- WHERE 命中保留字列 + LIMIT ? OFFSET ? ----
        {
            OrmQuery<IntegrationQuotedRow>          query(*pool);
            const std::vector<IntegrationQuotedRow> rows =
                    query.where(Column(&IntegrationQuotedRow::order, "order") == "保留字order").orderBy(asc("id")).limit(1).offset(0).toList();

            ASSERT_EQ(rows.size(), 1U);
            EXPECT_EQ(rows[0].id, 1);
            EXPECT_EQ(rows[0].group, "保留字group");
            // 含空格的列名与含反引号的列名都被正确引用，取值能原样读回
            EXPECT_EQ(rows[0].spacedColumn, "空格列值");
            EXPECT_EQ(rows[0].tickColumn, "反引号列值");
        }

        // ---- 分页在同一批数据上取第二行：OFFSET 以绑定参数送出 ----
        {
            OrmQuery<IntegrationQuotedRow>          query(*pool);
            const std::vector<IntegrationQuotedRow> rows = query.orderBy(asc("id")).limit(1).offset(1).toList();

            ASSERT_EQ(rows.size(), 1U);
            EXPECT_EQ(rows[0].id, 2);
            EXPECT_EQ(rows[0].tickColumn, "第二行反引号");
        }

        // ---- 计数、更新与删除同样要能穿过这些标识符 ----
        {
            OrmQuery<IntegrationQuotedRow> countQuery(*pool);
            EXPECT_EQ(countQuery.count(), 3);

            OrmQuery<IntegrationQuotedRow> updateQuery(*pool);
            EXPECT_EQ(updateQuery.update(IntegrationQuotedRow{
                              .id = 3, .order = "改后order", .group = "改后group", .spacedColumn = std::string("改后空格"), .tickColumn = std::string("改后反引号")}),
                      1);

            OrmQuery<IntegrationQuotedRow>            updatedQuery(*pool);
            const std::optional<IntegrationQuotedRow> updated = updatedQuery.where(Column(&IntegrationQuotedRow::id, "id") == std::int64_t{3}).first();
            ASSERT_HAS_VALUE(updated);
            EXPECT_EQ(updated->order, "改后order");
            EXPECT_EQ(updated->tickColumn, "改后反引号");

            OrmQuery<IntegrationQuotedRow> deleteQuery(*pool);
            // 上一段更新把第三行的 group 改成了 "改后group"，这里按当前取值删除才命中该行
            EXPECT_EQ(deleteQuery.where(Column(&IntegrationQuotedRow::group, "group") == "改后group").executeNonQuery(), 1);

            OrmQuery<IntegrationQuotedRow> remainingQuery(*pool);
            EXPECT_EQ(remainingQuery.count(), 2);
        }
    }

    /**
     * @brief 验证 SchemaMigrator 在真实服务端建表后能被 ORM 直接读写，并能查存在与删表
     *
     * @details 覆盖与 SQLite 端到端用例相同的链路，但走真实 MySQL：DDL 的物理类型名
     *          （BIGINT / BIGINT UNSIGNED / DOUBLE / TINYINT(1) / TEXT）必须在本服务端被接受，
     *          且建出来的表要能被 ORM 的绑定与行映射直接读写。表名独立，不与其它用例共用。
     */
    TEST_F(MySqlIntegrationTest, SchemaMigratorCreatesTableThenOrmRoundTripAndDrops)
    {
        // 记下待清理的表名：即使断言中途失败，TearDown 也会 DROP TABLE IF EXISTS 兜底
        m_preparedTableName = std::string(kMigratedTableName);

        std::string errorText;

        // 先清掉上次运行可能留下的残留表：建表用例必须从「表不存在」这个前提出发
        ASSERT_TRUE(SchemaMigrator::dropTable<IntegrationMigratedRow>(*makePool(1), true, &errorText)) << errorText;

        std::unique_ptr<ConnectionPool> pool = makePool(2);
        EXPECT_FALSE(SchemaMigrator::tableExists<IntegrationMigratedRow>(*pool, &errorText));
        // 表确实不存在时 errorText 必须留空：它只承载「查询失败」这类原因
        EXPECT_TRUE(errorText.empty()) << errorText;

        // ---- 建表：DDL 由 SchemaMigrator 从 TableSchema 生成 ----
        ASSERT_TRUE(SchemaMigrator::createTable<IntegrationMigratedRow>(*pool, true, &errorText)) << errorText;
        EXPECT_TRUE(SchemaMigrator::tableExists<IntegrationMigratedRow>(*pool, &errorText)) << errorText;

        // ---- 写入两行：第一行有备注，第二行备注为 NULL（TEXT 列可空） ----
        {
            OrmQuery<IntegrationMigratedRow> insertQuery(*pool);
            EXPECT_EQ(1, insertQuery.insert(IntegrationMigratedRow{.id = 1, .name = "张三", .note = std::string("首条"), .balance = 1234.5, .active = true, .sequence = 7U}));
            EXPECT_EQ(1, insertQuery.insert(IntegrationMigratedRow{.id = 2, .name = "Li Si", .note = std::nullopt, .balance = -0.25, .active = false, .sequence = 8U}));
        }

        // ---- 读回：六列逐一核对，证明 DDL 的类型与可空性恰好匹配 ORM 的映射规则 ----
        {
            OrmQuery<IntegrationMigratedRow>          query(*pool);
            const std::vector<IntegrationMigratedRow> rows = query.orderBy(asc("id")).toList();

            ASSERT_EQ(rows.size(), 2U);
            EXPECT_EQ(rows[0].id, 1);
            EXPECT_EQ(rows[0].name, "张三");
            ASSERT_TRUE(rows[0].note.has_value());
            EXPECT_EQ(rows[0].note.value(), "首条");
            EXPECT_DOUBLE_EQ(rows[0].balance, 1234.5);
            EXPECT_TRUE(rows[0].active);
            EXPECT_EQ(rows[0].sequence, 7U);

            EXPECT_EQ(rows[1].name, "Li Si");
            EXPECT_FALSE(rows[1].note.has_value());
            EXPECT_DOUBLE_EQ(rows[1].balance, -0.25);
            EXPECT_FALSE(rows[1].active);
            EXPECT_EQ(rows[1].sequence, 8U);
        }

        // ---- 重复建表（IF NOT EXISTS）幂等：返回 true，已写入的数据不受影响 ----
        EXPECT_TRUE(SchemaMigrator::createTable<IntegrationMigratedRow>(*pool)) << errorText;
        {
            OrmQuery<IntegrationMigratedRow> countQuery(*pool);
            EXPECT_EQ(countQuery.count(), 2);
        }

        // ---- 关掉 IF NOT EXISTS 后对已存在的表如实失败，并给出可读的中文原因 ----
        errorText.clear();
        EXPECT_FALSE(SchemaMigrator::createTable<IntegrationMigratedRow>(*pool, false, &errorText));
        EXPECT_FALSE(errorText.empty());
        EXPECT_NE(errorText.find("DDL 执行失败"), std::string::npos) << errorText;

        // ---- 删表：表不存在了，且 errorText 仍为空（false 表示确实不存在而不是查询失败） ----
        ASSERT_TRUE(SchemaMigrator::dropTable<IntegrationMigratedRow>(*pool, true, &errorText)) << errorText;
        EXPECT_FALSE(SchemaMigrator::tableExists<IntegrationMigratedRow>(*pool, &errorText));
        EXPECT_TRUE(errorText.empty()) << errorText;
    }

    /**
     * @brief 验证 BIGINT UNSIGNED 列的完整取值域都能往返，含 int64 装不下的那一段
     *
     * @details BIGINT UNSIGNED 的上界超出 int64，驱动只能以十进制文本返回这类取值，写方向同样降级为文本：
     *          读方向缺了文本支路就会「写得进、读不回」。本用例与建表迁移用例同构但绑定独立表名，
     *          各自持有自己的物理表，并行执行时不会互删对方正在使用的表。
     */
    TEST_F(MySqlIntegrationTest, UnsignedColumnRoundTripsAcrossInt64Boundary)
    {
        m_preparedTableName = std::string(kUnsignedTableName);

        std::string errorText;
        ASSERT_TRUE(SchemaMigrator::dropTable<IntegrationUnsignedRow>(*makePool(1), true, &errorText)) << errorText;

        std::unique_ptr<ConnectionPool> pool = makePool(2);
        ASSERT_TRUE(SchemaMigrator::createTable<IntegrationUnsignedRow>(*pool, true, &errorText)) << errorText;

        /// 2^63：int64 表示不了、BIGINT UNSIGNED 表示得了的第一个取值
        constexpr std::uint64_t kTwoToTheSixtyThird = 9223372036854775808ULL;
        /// 2^64-1：BIGINT UNSIGNED 的上界，也是 uint64 的上界
        constexpr std::uint64_t kMaximumUnsignedValue = std::numeric_limits<std::uint64_t>::max();
        const auto              maximumSignedValue    = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());

        // ---- 写入四个代表性取值 ----
        {
            OrmQuery<IntegrationUnsignedRow> insertQuery(*pool);
            EXPECT_EQ(1, insertQuery.insert(IntegrationUnsignedRow{.id = 1, .name = "零", .note = std::nullopt, .balance = 0.0, .active = true, .sequence = 0U}));
            EXPECT_EQ(1, insertQuery.insert(
                                 IntegrationUnsignedRow{.id = 2, .name = "int64上界", .note = std::nullopt, .balance = 0.0, .active = true, .sequence = maximumSignedValue}));
            EXPECT_EQ(1, insertQuery.insert(
                                 IntegrationUnsignedRow{.id = 3, .name = "2的63次方", .note = std::nullopt, .balance = 0.0, .active = true, .sequence = kTwoToTheSixtyThird}));
            EXPECT_EQ(1, insertQuery.insert(
                                 IntegrationUnsignedRow{.id = 4, .name = "uint64上界", .note = std::nullopt, .balance = 0.0, .active = true, .sequence = kMaximumUnsignedValue}));
        }

        // ---- 读回：四个取值必须逐位相等，任何一个被降级成 double 都会在这里暴露 ----
        {
            OrmQuery<IntegrationUnsignedRow>          query(*pool);
            const std::vector<IntegrationUnsignedRow> rows = query.orderBy(asc("id")).toList();

            ASSERT_EQ(rows.size(), 4U);
            EXPECT_EQ(rows[0].sequence, 0U);
            EXPECT_EQ(rows[1].sequence, maximumSignedValue);
            EXPECT_EQ(rows[2].sequence, kTwoToTheSixtyThird);
            EXPECT_EQ(rows[3].sequence, kMaximumUnsignedValue);
        }

        // ---- 服务端确实按无符号数值存：数值比较能命中，而文本比较不会 ——
        // BIGINT UNSIGNED 上的 '>' 走数值语义，因此这条条件能命中 id=3/4 两行；
        // 若取值被存成文本（例如列类型被误建为 TEXT），SQLite 那种字典序比较会给出不同结果
        {
            OrmQuery<IntegrationUnsignedRow> query(*pool);
            const std::int64_t               aboveBoundaryCount =
                    query.where(Column(&IntegrationUnsignedRow::sequence, "sequence") > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())).count();
            EXPECT_EQ(aboveBoundaryCount, 2);
        }

        ASSERT_TRUE(SchemaMigrator::dropTable<IntegrationUnsignedRow>(*pool, true, &errorText)) << errorText;
    }

    /**
     * @brief 钉住 Decimal 成员在真实 MySQL 上不经二进制浮点：写入的每一位都存得下、读得回
     *
     * @details 表由 SchemaMigrator 按本映射建出来（DECIMAL(65,30)），因此这一条同时钉住
     *          「迁移侧的新列类型能真建出表」与「值进出都不经 double」。
     *          判据是逐字符比对，但期望值要按列定义的标度算：DECIMAL(65,30) 把小数补齐到 30 位，
     *          那是引擎按列定义做的定标，不是本库的换算 —— 所以写入 "0.1" 读回
     *          "0.1000000000000000000000000000"（30 位小数）。把这条写成「与写入逐字符相同」
     *          会去钉一件引擎没承诺过的事；真正要钉的是位与位宽都不丢：
     *          19 位整数的金额（超出 double 能逐位还原的范围）读回来必须一位不差。
     * @note 最后那一格钉的是「这一列是数值列而不是文本列」：DECIMAL 上的 ">" 走数值语义，
     *          因此 "> 0.2" 命中 3 与 5 两行；若是文本存储（SQLite 那一档取舍），字典序会给出不同计数。
     * @note 证伪：把驱动的十进制绑定臂降级成 MYSQL_TYPE_DOUBLE，"3.000000000000000000000000000001"
     *          这类超出 double 分辨率的取值会先被服务端拒或折成 3，用例当场红。
     */
    TEST_F(MySqlIntegrationTest, DecimalColumnKeepsEveryDigitAndComparesNumerically)
    {
        m_preparedTableName = std::string(kDecimalTableName);

        std::string errorText;
        ASSERT_TRUE(SchemaMigrator::dropTable<IntegrationDecimalRow>(*makePool(1), true, &errorText)) << errorText;
        std::unique_ptr<ConnectionPool> pool = makePool(2);
        ASSERT_TRUE(SchemaMigrator::createTable<IntegrationDecimalRow>(*pool, true, &errorText)) << errorText;

        // 期望值在这里逐条写死（不是算出来的）：DECIMAL(65,30) 把小数补齐到 30 位，
        // 那是服务端按列定义做的定标，与本库的换算无关
        const std::vector<std::pair<std::string, std::string>> writtenAndExpected{
                std::make_pair(std::string("0.1"), std::string("0.100000000000000000000000000000")),
                std::make_pair(std::string("1234567890123456789"), std::string("1234567890123456789.000000000000000000000000000000")),
                std::make_pair(std::string("3.000000000000000000000000000001"), std::string("3.000000000000000000000000000001")),
        };

        {
            OrmQuery<IntegrationDecimalRow> insertQuery(*pool);
            for (std::size_t rowIndex = 0; rowIndex < writtenAndExpected.size(); ++rowIndex)
            {
                const auto parsed = AsynGyanis::Database::Decimal::tryParse(writtenAndExpected[rowIndex].first);
                ASSERT_HAS_VALUE(parsed) << writtenAndExpected[rowIndex].first;
                ASSERT_EQ(1, insertQuery.insert(IntegrationDecimalRow{.id = static_cast<std::int64_t>(rowIndex + 1), .amount = *parsed}))
                        << "写不进去：" << writtenAndExpected[rowIndex].first;
            }
        }

        {
            OrmQuery<IntegrationDecimalRow>          query(*pool);
            const std::vector<IntegrationDecimalRow> rows = query.orderBy(asc("id")).toList();
            ASSERT_EQ(rows.size(), writtenAndExpected.size());
            for (std::size_t rowIndex = 0; rowIndex < rows.size(); ++rowIndex)
            {
                EXPECT_EQ(rows[rowIndex].amount.text(), writtenAndExpected[rowIndex].second) << "第 " << (rowIndex + 1) << " 行的金额文本被改写过";
            }
        }

        // 数值语义那一格：0.1 < 0.2 < 3 < 5，"> 0.2" 应命中两行（文本存储会给出错乱的字典序结果）
        {
            OrmQuery<IntegrationDecimalRow> query(*pool);
            EXPECT_EQ(2, query.where(Column(&IntegrationDecimalRow::amount, "amount") > std::string("0.2")).count());
        }

        ASSERT_TRUE(SchemaMigrator::dropTable<IntegrationDecimalRow>(*pool, true, &errorText)) << errorText;
    }

    /**
     * @brief 验证二进制列在真实服务端上按 BLOB 存取，且同表的文本列不会被误判成二进制
     *
     * @details MySQL 协议层不区分 BLOB 与 TEXT（类型码同为 MYSQL_TYPE_BLOB），驱动只能靠列的字符集号
     *          （binary = 63）判断。载荷刻意含单独出现的 0xFF（不是合法 utf8mb4 序列）：按文本绑定会被
     *          服务端按连接字符集替换，因此只有按 BLOB 存取才能逐字节往返。
     */
    TEST_F(MySqlIntegrationTest, BinaryColumnRoundTripsAsBlobWhileTextColumnStaysText)
    {
        m_preparedTableName = std::string(kBinaryTableName);

        std::string errorText;
        ASSERT_TRUE(SchemaMigrator::dropTable<IntegrationBinaryRow>(*makePool(1), true, &errorText)) << errorText;

        std::unique_ptr<ConnectionPool> pool = makePool(2);
        ASSERT_TRUE(SchemaMigrator::createTable<IntegrationBinaryRow>(*pool, true, &errorText)) << errorText;

        // 三家共用的载荷：0x00 是内嵌 NUL、0xFF 单独出现不是合法 utf8mb4 序列，两者都是「按文本搬运会坏」
        // 的形态；再加 0x5C（反斜杠）与「你」的三字节 UTF-8 序列，与 PG 的 BYTEA、SQLite 的 BLOB 同解
        const BinaryBytes payload{0x00, 0x5C, 0xFF, 0x41, 0xE4, 0xBD, 0xA0, 0x00};

        {
            OrmQuery<IntegrationBinaryRow> insertQuery(*pool);
            EXPECT_EQ(1, insertQuery.insert(IntegrationBinaryRow{.id = 1, .payload = payload, .label = "文本对照"}));
            EXPECT_EQ(1, insertQuery.insert(IntegrationBinaryRow{.id = 2, .payload = BinaryBytes{}, .label = "zero"}));
        }

        {
            OrmQuery<IntegrationBinaryRow>          query(*pool);
            const std::vector<IntegrationBinaryRow> rows = query.orderBy(asc("id")).toList();

            ASSERT_EQ(rows.size(), 2U);
            // 逐字节相等：任何按字符集做过的转换都会在这里露出差异
            EXPECT_EQ(rows[0].payload, payload);
            EXPECT_TRUE(rows[1].payload.empty());
            // 文本列仍按文本读回——它与 payload 的类型码相同，只有字符集能把两者分开
            EXPECT_EQ(rows[0].label, "文本对照");
            EXPECT_EQ(rows[1].label, "zero");
        }

        // 按二进制列做条件查询：真机上验证 ParameterValue 的二进制支路（与写入路径是两套变体）
        {
            OrmQuery<IntegrationBinaryRow>          query(*pool);
            const std::vector<IntegrationBinaryRow> matched = query.where(Column(&IntegrationBinaryRow::payload, "payload") == payload).toList();
            ASSERT_EQ(matched.size(), 1U);
            EXPECT_EQ(matched[0].id, 1);
            EXPECT_EQ(matched[0].payload, payload);
        }

        ASSERT_TRUE(SchemaMigrator::dropTable<IntegrationBinaryRow>(*pool, true, &errorText)) << errorText;
    }

    /**
     * @brief 验证预处理结果的取值缓冲区跟着「本次数据长度」走，既不跟列的声明上限也不跟历史最大值
     * @details 缓冲区按列元数据的 max_length 分配，而 max_length 由 store_result 每次执行时按本次
     *          结果重写。两个方向都会出错：跟着类型上限走，读 20 字节也要先清零一整个上限；跟着
     *          历史最大值走，一句被复用的语句会永久停在首次的大载荷上。因此先量大载荷格（它的下限
     *          证明这台探针确实看得见缓冲区大小），再量小载荷格（它的上限证明缓冲区收缩了）。
     */
    TEST_F(MySqlIntegrationTest, PreparedResultBuffersFollowThisExecutionDataLength)
    {
        ASYN_SKIP_IF_ALLOCATION_PROBE_IS_BLIND();
        ASSERT_TRUE(prepareTable(kBlobSizingTableName, kBlobSizingColumns)) << m_lastSetupError;

        std::unique_ptr<MySqlConnection> connection = makeConnection();
        ASSERT_TRUE(connection->connect()) << connection->lastError();

        const std::string insertText = "INSERT INTO " + std::string(kBlobSizingTableName) + " (id, payload) VALUES (?, ?)";
        // 1 号行放大载荷、2 号行放小载荷：两格读的是同一条语句文本，因此第二格命中的是同一份缓存元数据
        for (const std::pair<std::int64_t, std::size_t> entry: {std::pair{1LL, kBlobSizingLargePayloadBytes}, {2LL, kBlobSizingSmallPayloadBytes}})
        {
            const BinaryBytes                payload(entry.second, 0x41);
            const std::vector<DatabaseValue> values{entry.first, payload};
            ASSERT_NE(connection->execute(insertText, values), nullptr) << connection->lastError();
        }

        const std::string selectText = "SELECT payload FROM " + std::string(kBlobSizingTableName) + " WHERE id = ?";

        // 预热：首次执行要编译语句并登记进缓存，那份一次性开销不该记进稳态读数
        const std::vector<DatabaseValue> largeRowValues{static_cast<std::int64_t>(1)};
        const std::vector<DatabaseValue> smallRowValues{static_cast<std::int64_t>(2)};
        ASSERT_NE(connection->execute(selectText, largeRowValues), nullptr) << connection->lastError();
        ASSERT_NE(connection->execute(selectText, smallRowValues), nullptr) << connection->lastError();

        const auto measureRead = [&connection, &selectText](const std::vector<DatabaseValue> &rowValues, const std::size_t expectedBytes,
                                                            const std::uint64_t repetitions) -> AllocationProfile
        {
            return measureOperations(repetitions,
                                     [&connection, &selectText, &rowValues, expectedBytes]() -> std::uint64_t
                                     {
                                         const std::unique_ptr<DatabaseResult> result = connection->execute(selectText, rowValues);
                                         if (result == nullptr || !result->next())
                                         {
                                             return 0U;
                                         }

                                         // 标记只认「整条载荷原样读回」：少读一个字节都不算命中，空转更算不出来
                                         const DatabaseValue value = result->getValue(0);
                                         const BinaryBytes  *bytes = std::get_if<BinaryBytes>(&value);
                                         return (bytes != nullptr && bytes->size() == expectedBytes) ? 1U : 0U;
                                     });
        };

        const AllocationProfile largeProfile = measureRead(largeRowValues, kBlobSizingLargePayloadBytes, kBlobSizingLargeRepetitions);
        const AllocationProfile smallProfile = measureRead(smallRowValues, kBlobSizingSmallPayloadBytes, kBlobSizingSmallRepetitions);

        EXPECT_EQ(largeProfile.resultSum, kBlobSizingLargeRepetitions) << "大载荷格没能每次都读回完整载荷";
        EXPECT_EQ(smallProfile.resultSum, kBlobSizingSmallRepetitions) << "小载荷格没能每次都读回完整载荷";

        // 对照格：MiB 级载荷至少要被搬两遍（驱动缓冲一份、交出去的 BinaryBytes 一份），读数必然远超小载荷格
        EXPECT_GE(largeProfile.bytesPerOperation, kBlobSizingLargeBytesFloor)
                << "大载荷格每次只申请了 " << largeProfile.bytesPerOperation << " 字节：读数看不见缓冲区大小，下面的上限断言就只是运气";
        EXPECT_LE(smallProfile.bytesPerOperation, kBlobSizingBytesBudget) << "同一条缓存语句改读 " << kBlobSizingSmallPayloadBytes << " 字节后仍申请 "
                                                                          << smallProfile.bytesPerOperation << " 字节：缓冲区没有跟着本次结果收缩，而是停在了历史最大值上";
    }

    /**
     * @brief 验证空结果集上 toList() 为空、first() 为空、count() 为零
     */
    TEST_F(MySqlIntegrationTest, OrmEmptyResultSetYieldsEmptyListAndEmptyFirst)
    {
        ASSERT_TRUE(prepareTable(kProbeTableName, kProbeColumns)) << m_lastSetupError;

        std::unique_ptr<ConnectionPool> pool = makePool(2);

        // 整张表为空
        {
            OrmQuery<IntegrationProbeRow> query(*pool);
            EXPECT_TRUE(query.toList().empty());
            EXPECT_FALSE(query.first().has_value());
            EXPECT_EQ(query.count(), 0);
        }

        // 表里有数据但条件不命中
        {
            OrmQuery<IntegrationProbeRow> insertQuery(*pool);
            ASSERT_EQ(1, insertQuery.insert(IntegrationProbeRow{.id = 1, .name = "唯一一行"}));
        }

        {
            OrmQuery<IntegrationProbeRow>          query(*pool);
            const std::vector<IntegrationProbeRow> rows = query.where(Column(&IntegrationProbeRow::id, "id") == std::int64_t{404}).toList();
            EXPECT_TRUE(rows.empty());

            OrmQuery<IntegrationProbeRow> firstQuery(*pool);
            EXPECT_FALSE(firstQuery.where(Column(&IntegrationProbeRow::id, "id") == std::int64_t{404}).first().has_value());

            OrmQuery<IntegrationProbeRow> countQuery(*pool);
            EXPECT_EQ(countQuery.where(Column(&IntegrationProbeRow::id, "id") == std::int64_t{404}).count(), 0);

            // 命中条件时三者都要给出数据，证明上面的「空」不是查询整体失败造成的
            OrmQuery<IntegrationProbeRow> hitQuery(*pool);
            EXPECT_EQ(hitQuery.where(Column(&IntegrationProbeRow::id, "id") == std::int64_t{1}).count(), 1);
        }
    }

    // ========================================================================
    // ORM 异步链路（门控：没有口令时整个夹具在 SetUp 里跳过）
    // ========================================================================

    /**
     * @brief 验证真实服务端上的异步读写全链路与同步版在同一张表上逐项一致
     *
     * @details 覆盖 insertAsync → toListAsync → countAsync → updateAsync → executeNonQueryAsync：每一步都与同一张表上的
     *          同步版本对照，异步写之后一律用同步查询读回——同步查询看到的才是服务端的真实数据，这是「写确实提交上去了」
     *          的权威证据。执行器沿用进程级共享实例（顺带覆盖零配置的默认路径），协程的恢复都发生在后台事件循环线程上。
     */
    TEST_F(MySqlIntegrationTest, AsyncReadWriteChainMatchesSyncResults)
    {
        ASSERT_TRUE(prepareTable(kAsyncChainTableName, kAsyncChainColumns)) << m_lastSetupError;

        std::unique_ptr<ConnectionPool> pool       = makePool(3);
        TestSupport::EventLoopThread   &loopRunner = asyncLoop();

        // ---- insertAsync：异步写一行，随后同步写一行作对照 ----
        {
            OrmQuery<IntegrationAsyncRow>                  asyncInsertQuery(*pool);
            const TestSupport::CompletedTask<std::int64_t> inserted =
                    loopRunner.runToCompletion(asyncInsertQuery.insertAsync(IntegrationAsyncRow{.id = 1, .name = "异步写入", .note = std::string("首条")}, loopRunner.loop()));

            ASSERT_TRUE(inserted.finished) << "异步写入未在时限内完成";
            ASSERT_EQ(inserted.error, nullptr);
            ASSERT_TRUE(inserted.value.has_value());
            EXPECT_EQ(inserted.value.value(), 1);

            OrmQuery<IntegrationAsyncRow> syncInsertQuery(*pool);
            const std::int64_t            syncAffectedRows = syncInsertQuery.insert(IntegrationAsyncRow{.id = 2, .name = "同步写入", .note = std::nullopt});
            EXPECT_EQ(inserted.value.value(), syncAffectedRows);
        }

        // ---- toListAsync：与同步 toList 逐行逐列比对 ----
        {
            OrmQuery<IntegrationAsyncRow>          syncQuery(*pool);
            const std::vector<IntegrationAsyncRow> syncRows = syncQuery.orderBy(asc("id")).toList();

            OrmQuery<IntegrationAsyncRow> asyncQuery(*pool);
            asyncQuery.orderBy(asc("id"));
            const TestSupport::CompletedTask<std::vector<IntegrationAsyncRow>> listed = loopRunner.runToCompletion(asyncQuery.toListAsync(loopRunner.loop()));

            ASSERT_TRUE(listed.finished) << "异步查询未在时限内完成";
            ASSERT_EQ(listed.error, nullptr);
            ASSERT_TRUE(listed.value.has_value());
            ASSERT_EQ(listed.value->size(), syncRows.size());
            ASSERT_EQ(listed.value->size(), 2U);
            for (std::size_t index = 0; index < syncRows.size(); ++index)
            {
                EXPECT_EQ((*listed.value)[index].id, syncRows[index].id);
                EXPECT_EQ((*listed.value)[index].name, syncRows[index].name);
                EXPECT_EQ((*listed.value)[index].note, syncRows[index].note);
            }

            // 异步写进去的那一行，被同步查询原样读到：字段与可空列的取值都对得上
            EXPECT_EQ(syncRows[0].name, "异步写入");
            ASSERT_TRUE(syncRows[0].note.has_value());
            EXPECT_EQ(syncRows[0].note.value(), "首条");
            // NULL 与空串在真实服务端上仍是两种形态：第 2 行的备注写的是 NULL
            EXPECT_FALSE(syncRows[1].note.has_value());
        }

        // ---- countAsync：与同步 count 相等 ----
        {
            OrmQuery<IntegrationAsyncRow> syncCountQuery(*pool);
            const std::int64_t            syncCount = syncCountQuery.count();

            OrmQuery<IntegrationAsyncRow>                  asyncCountQuery(*pool);
            const TestSupport::CompletedTask<std::int64_t> counted = loopRunner.runToCompletion(asyncCountQuery.countAsync(loopRunner.loop()));

            ASSERT_TRUE(counted.finished);
            ASSERT_EQ(counted.error, nullptr);
            ASSERT_TRUE(counted.value.has_value());
            EXPECT_EQ(counted.value.value(), syncCount);
            EXPECT_EQ(counted.value.value(), 2);
        }

        // ---- updateAsync：异步改第 1 行（备注置为 NULL），同步改第 2 行作对照 ----
        {
            OrmQuery<IntegrationAsyncRow>                  asyncUpdateQuery(*pool);
            const TestSupport::CompletedTask<std::int64_t> updated =
                    loopRunner.runToCompletion(asyncUpdateQuery.updateAsync(IntegrationAsyncRow{.id = 1, .name = "异步改后", .note = std::nullopt}, loopRunner.loop()));
            ASSERT_TRUE(updated.finished);
            ASSERT_EQ(updated.error, nullptr);
            ASSERT_TRUE(updated.value.has_value());
            EXPECT_EQ(updated.value.value(), 1);

            OrmQuery<IntegrationAsyncRow> syncUpdateQuery(*pool);
            const std::int64_t            syncAffectedRows = syncUpdateQuery.update(IntegrationAsyncRow{.id = 2, .name = "同步改后", .note = std::string("同步备注")});
            EXPECT_EQ(updated.value.value(), syncAffectedRows);

            // 同步读回：逐字段核对，并且第 1 行的备注从「有值」变成了 NULL
            OrmQuery<IntegrationAsyncRow>          readQuery(*pool);
            const std::vector<IntegrationAsyncRow> rows = readQuery.orderBy(asc("id")).toList();
            ASSERT_EQ(rows.size(), 2U);
            EXPECT_EQ(rows[0].id, 1);
            EXPECT_EQ(rows[0].name, "异步改后");
            EXPECT_FALSE(rows[0].note.has_value());
            EXPECT_EQ(rows[1].name, "同步改后");
            ASSERT_TRUE(rows[1].note.has_value());
            EXPECT_EQ(rows[1].note.value(), "同步备注");
        }

        // ---- executeNonQueryAsync 与 executeNonQuery：同一张表上按条件删除，行数对照 ----
        {
            OrmQuery<IntegrationAsyncRow>                  asyncDeleteQuery(*pool);
            const TestSupport::CompletedTask<std::int64_t> deleted =
                    loopRunner.runToCompletion(asyncDeleteQuery.where(Column(&IntegrationAsyncRow::id, "id") == std::int64_t{1}).executeNonQueryAsync(loopRunner.loop()));
            ASSERT_TRUE(deleted.finished);
            ASSERT_EQ(deleted.error, nullptr);
            ASSERT_TRUE(deleted.value.has_value());
            EXPECT_EQ(deleted.value.value(), 1);

            OrmQuery<IntegrationAsyncRow> syncDeleteQuery(*pool);
            const std::int64_t            syncDeletedRows = syncDeleteQuery.where(Column(&IntegrationAsyncRow::id, "id") == std::int64_t{2}).executeNonQuery();
            EXPECT_EQ(deleted.value.value(), syncDeletedRows);

            // 两条删除各命中一行，表最终被清空（异步写路径同样真的落到了服务端）
            OrmQuery<IntegrationAsyncRow> remainingQuery(*pool);
            EXPECT_EQ(remainingQuery.count(), 0);
        }
    }

    /**
     * @brief 验证 insertBatchAsync 在真实服务端上的行数与逐行内容都与同步 insertBatch 一致
     *
     * @details 行数远低于 MySQL 的参数上限，走一次生成多行 VALUES 的单语句分支，不与 SQLite 端的分块用例重复。
     *          对照方式：异步批量写完同步读回全部行，清空表再交给同步 insertBatch 写同一份数据，
     *          两次读回必须逐字段相等，顺带钉住「多行 VALUES 在真实服务端可接受（空串与 NULL 并存）」。
     */
    TEST_F(MySqlIntegrationTest, AsyncBatchInsertWritesRowsEqualToSyncInsertBatch)
    {
        ASSERT_TRUE(prepareTable(kAsyncBatchTableName, kAsyncBatchColumns)) << m_lastSetupError;

        std::unique_ptr<ConnectionPool> pool       = makePool(3);
        TestSupport::EventLoopThread   &loopRunner = asyncLoop();

        const std::vector<IntegrationAsyncBatchRow> batchRows{IntegrationAsyncBatchRow{.id = 1, .name = "异步批量甲", .note = std::string("有备注")},
                                                              IntegrationAsyncBatchRow{.id = 2, .name = "异步批量乙", .note = std::nullopt},
                                                              // 空串与 NULL 必须能被区分开：两者在服务端上是不同的取值
                                                              IntegrationAsyncBatchRow{.id = 3, .name = "异步批量丙", .note = std::string("")}};

        OrmQuery<IntegrationAsyncBatchRow>             asyncBatchQuery(*pool);
        const TestSupport::CompletedTask<std::int64_t> inserted = loopRunner.runToCompletion(asyncBatchQuery.insertBatchAsync(batchRows, loopRunner.loop()));

        ASSERT_TRUE(inserted.finished) << "异步批量插入未在时限内完成";
        ASSERT_EQ(inserted.error, nullptr);
        ASSERT_TRUE(inserted.value.has_value());
        EXPECT_EQ(inserted.value.value(), 3);

        OrmQuery<IntegrationAsyncBatchRow>          asyncReadQuery(*pool);
        const std::vector<IntegrationAsyncBatchRow> asyncRows = asyncReadQuery.orderBy(asc("id")).toList();
        ASSERT_EQ(asyncRows.size(), batchRows.size());
        for (std::size_t index = 0; index < batchRows.size(); ++index)
        {
            EXPECT_EQ(asyncRows[index].id, batchRows[index].id);
            EXPECT_EQ(asyncRows[index].name, batchRows[index].name);
            EXPECT_EQ(asyncRows[index].note, batchRows[index].note);
        }

        // ---- 清空后交给同步 insertBatch 写同一份数据：行数与读回内容都必须一致 ----
        OrmQuery<IntegrationAsyncBatchRow> clearQuery(*pool);
        EXPECT_EQ(clearQuery.executeNonQuery(), static_cast<std::int64_t>(batchRows.size()));

        OrmQuery<IntegrationAsyncBatchRow> syncBatchQuery(*pool);
        EXPECT_EQ(syncBatchQuery.insertBatch(batchRows), inserted.value.value());

        OrmQuery<IntegrationAsyncBatchRow>          syncReadQuery(*pool);
        const std::vector<IntegrationAsyncBatchRow> syncRows = syncReadQuery.orderBy(asc("id")).toList();
        ASSERT_EQ(syncRows.size(), asyncRows.size());
        for (std::size_t index = 0; index < syncRows.size(); ++index)
        {
            EXPECT_EQ(syncRows[index].id, asyncRows[index].id);
            EXPECT_EQ(syncRows[index].name, asyncRows[index].name);
            EXPECT_EQ(syncRows[index].note, asyncRows[index].note);
        }
    }

    /**
     * @brief 验证异步写落在不存在的表上时，异常按原类型与原中文消息从协程里穿出
     *
     * @details 与 SQLite 端的同名前缀用例互补：这里的失败来自真实服务端（表确实不存在），
     *          中间要经过「工作线程 → 调度投递 → 协程恢复」三跳，因此消息必须与同步版一字不差，
     *          否则就是把服务端的真实原因在某一层被包装或截断了。
     */
    TEST_F(MySqlIntegrationTest, AsyncWriteOnMissingTableSurfacesOriginalException)
    {
        // 本表刻意不创建：错误只能来自服务端的执行失败，而不是任何本地前置校验
        std::unique_ptr<ConnectionPool> pool       = makePool(2);
        TestSupport::EventLoopThread   &loopRunner = asyncLoop();

        // 同步版先把失败原因固定下来
        OrmQuery<IntegrationAsyncMissingRow> syncQuery(*pool);
        std::string                          syncMessage;
        try
        {
            static_cast<void>(syncQuery.insert(IntegrationAsyncMissingRow{.id = 1}));
            FAIL() << "表不存在时同步插入应当抛出 std::runtime_error";
        } catch (const std::runtime_error &exception)
        {
            syncMessage = exception.what();
        }
        EXPECT_NE(syncMessage.find("语句执行失败"), std::string::npos) << syncMessage;
        EXPECT_TRUE(containsLocalizedText(syncMessage)) << syncMessage;

        OrmQuery<IntegrationAsyncMissingRow>           asyncQuery(*pool);
        const TestSupport::CompletedTask<std::int64_t> inserted = loopRunner.runToCompletion(asyncQuery.insertAsync(IntegrationAsyncMissingRow{.id = 1}, loopRunner.loop()));

        ASSERT_TRUE(inserted.finished) << "写失败也必须完成（否则协程会被永久挂起）";
        ASSERT_NE(inserted.error, nullptr);
        EXPECT_FALSE(inserted.value.has_value());

        try
        {
            // rethrow_exception 是 [[noreturn]]：后面写 FAIL() 只会被判成不可达代码（/W4 C4702）。
            // 若抛出的类型与下面的 catch 不符，异常会继续外传，gtest 同样把这条测试判失败
            std::rethrow_exception(inserted.error);
        } catch (const std::runtime_error &exception)
        {
            // 类型与消息都与同步版相同：异常原样穿过工作线程与调度投递，没有被包装或降级
            EXPECT_EQ(std::string(exception.what()), syncMessage);
        }
    }

    // ========================================================================
    // 事务
    // ========================================================================

    /**
     * @brief 验证事务提交的行对另一条连接可见，提交前不可见
     */
    TEST_F(MySqlIntegrationTest, TransactionCommitIsVisibleToAnotherConnection)
    {
        ASSERT_TRUE(prepareTable(kTransactionCommitTableName, kTransactionColumns)) << m_lastSetupError;

        // 观察者是一条完全独立的连接：自动提交下每条 SELECT 各自取快照，
        // 因此「提交前看不见 / 提交后看得见」是确定性结论，不需要任何等待
        std::unique_ptr<MySqlConnection> observer = makeConnection();
        ASSERT_TRUE(observer->connect()) << observer->lastError();
        EXPECT_EQ(countRows(*observer, kTransactionCommitTableName), 0);

        std::unique_ptr<ConnectionPool> pool = makePool(3);
        {
            Transaction transaction(*pool);
            EXPECT_TRUE(transaction.isActive());

            // 走事务连接写入：Queryable(Transaction&) 保证语句与 START TRANSACTION 落在同一条连接上，
            // 否则写语句会运行在自动提交模式，回滚只能回滚一个空事务
            OrmQuery<IntegrationTransactionRow> transactionalQuery(transaction);
            EXPECT_EQ(1, transactionalQuery.insert(IntegrationTransactionRow{.id = 1, .name = "事务提交", .amount = 12.5}));

            // 提交之前：写者自己的连接能读到，另一条连接读不到
            const std::optional<IntegrationTransactionRow> uncommittedRow = transactionalQuery.where(Column(&IntegrationTransactionRow::id, "id") == std::int64_t{1}).first();
            ASSERT_HAS_VALUE(uncommittedRow);
            EXPECT_EQ(uncommittedRow->name, "事务提交");
            EXPECT_EQ(countRows(*observer, kTransactionCommitTableName), 0);

            ASSERT_TRUE(transaction.commit()) << transaction.lastError();
            EXPECT_FALSE(transaction.isActive());
        }

        // 提交之后：另一条连接立刻可见，且字段值完整
        EXPECT_EQ(countRows(*observer, kTransactionCommitTableName), 1);
        const std::optional<std::string> committedName = readTransactionRowName(*observer, kTransactionCommitTableName, 1);
        ASSERT_HAS_VALUE(committedName);
        EXPECT_EQ(committedName.value(), "事务提交");
    }

    /**
     * @brief 验证事务回滚后任何连接都看不到那一行
     */
    TEST_F(MySqlIntegrationTest, TransactionRollbackLeavesNoRowBehind)
    {
        ASSERT_TRUE(prepareTable(kTransactionRollbackTableName, kTransactionColumns)) << m_lastSetupError;

        std::unique_ptr<ConnectionPool> pool = makePool(3);
        {
            Transaction transaction(*pool);

            ASSERT_TRUE(insertTransactionRow(transaction.connection(), kTransactionRollbackTableName, 1, "事务回滚", 3.5)) << transaction.connection().lastError();
            // 事务内可见：证明这一行确实被写进去过，回滚要撤销的是真实存在的数据
            EXPECT_EQ(countRows(transaction.connection(), kTransactionRollbackTableName), 1);

            ASSERT_TRUE(transaction.rollback()) << transaction.lastError();
            EXPECT_FALSE(transaction.isActive());
            // 回滚是幂等的：事务已结束时再提交/回滚都是空操作，不会误发 COMMIT 把数据救回来
            EXPECT_TRUE(transaction.commit());
            EXPECT_TRUE(transaction.rollback());
        }

        // 换一条全新的连接复核：库表里没有任何残留
        std::unique_ptr<MySqlConnection> observer = makeConnection();
        ASSERT_TRUE(observer->connect()) << observer->lastError();
        EXPECT_EQ(countRows(*observer, kTransactionRollbackTableName), 0);
    }

    /**
     * @brief 验证嵌套的 beginTransaction() 被拒，而不是把上一笔没提交的工作隐式提交掉
     * @details MySQL 的 START TRANSACTION 自带隐式提交：不加这道闸时第二次调用既回 true，又把前一笔
     *          还没 commit 的写入永久落库——调用方以为自己在开第二笔事务，实际是把第一笔结了账。
     *          SQLite 上同样这次嵌套是失败的（BEGIN 在事务中报错），两条通道对「嵌套」的答复必须一致，
     *          所以这里判的是「第二笔没生效 + 第一笔的行仍可回滚」，而不是只看返回值
     */
    TEST_F(MySqlIntegrationTest, NestedBeginTransactionIsRejectedWithoutCommittingTheOpenOne)
    {
        ASSERT_TRUE(prepareTable(kTransactionNestedTableName, kTransactionColumns)) << m_lastSetupError;

        std::unique_ptr<MySqlConnection> connection = makeConnection();
        ASSERT_TRUE(connection->connect()) << connection->lastError();

        ASSERT_TRUE(connection->beginTransaction()) << connection->lastError();
        ASSERT_TRUE(insertTransactionRow(*connection, kTransactionNestedTableName, 1, "第一笔未提交", 1.5)) << connection->lastError();

        EXPECT_FALSE(connection->beginTransaction()) << "嵌套的第二笔必须被拒：MySQL 会替你先隐式提交上一笔";
        EXPECT_NE(connection->lastError().find("已经在一个事务"), std::string::npos) << connection->lastError();

        // 判据落在「第一笔仍然是未提交事务」：若第二笔真的发出去了，这一行就被隐式提交，回滚之后还在
        EXPECT_EQ(connection->rollback(), true) << connection->lastError();
        EXPECT_EQ(countRows(*connection, kTransactionNestedTableName), 0) << "嵌套的第二笔把第一笔隐式提交了";
    }

    /**
     * @brief 真机上验证回退到保存点只撤那一段，而事务照旧开着
     * @details MySQL 的 `ROLLBACK TO SAVEPOINT` 与 `ROLLBACK` 的差别正是这条用例存在的原因：
     *          前者保住更早的工作、后者整笔作废。判据分两层——事务内先读到「退掉的那条已经不在了」
     *          （走的是同一条连接，看得见未提交的工作），再由旁观连接确认最终只落了该落的两个号。
     *          真机才测得出这一条：桩件不实现服务端的事务状态机。
     */
    TEST_F(MySqlIntegrationTest, SavepointRollbackKeepsEarlierWorkAndLeavesTransactionOpen)
    {
        ASSERT_TRUE(prepareTable(kTransactionSavepointTableName, kTransactionColumns)) << m_lastSetupError;

        std::unique_ptr<ConnectionPool> pool = makePool(3);
        {
            Transaction transaction(*pool);

            ASSERT_TRUE(insertTransactionRow(transaction.connection(), kTransactionSavepointTableName, 1, "保存点之前", 1.5)) << transaction.connection().lastError();
            ASSERT_TRUE(transaction.savepoint("keep")) << transaction.lastError();
            EXPECT_TRUE(transaction.isActive());

            ASSERT_TRUE(insertTransactionRow(transaction.connection(), kTransactionSavepointTableName, 2, "要被退掉", 2.5)) << transaction.connection().lastError();
            EXPECT_EQ(countRows(transaction.connection(), kTransactionSavepointTableName), 2);

            ASSERT_TRUE(transaction.rollbackToSavepoint("keep")) << transaction.lastError();
            EXPECT_TRUE(transaction.isActive()) << "回退到保存点把整笔事务结束了";
            // 同一条连接上读得到未提交的工作：退掉的那条此刻应当真的不在了
            EXPECT_EQ(countRows(transaction.connection(), kTransactionSavepointTableName), 1) << "ROLLBACK TO SAVEPOINT 没撤掉那之后的写入";

            ASSERT_TRUE(insertTransactionRow(transaction.connection(), kTransactionSavepointTableName, 3, "回退之后又写的", 3.5)) << transaction.connection().lastError();
            ASSERT_TRUE(transaction.commit()) << transaction.lastError();
        }

        std::unique_ptr<MySqlConnection> observer = makeConnection();
        ASSERT_TRUE(observer->connect()) << observer->lastError();
        EXPECT_EQ(countRows(*observer, kTransactionSavepointTableName), 2);
    }

    /**
     * @brief 真机上验证回退一个没立过的名字是失败而不是结束事务
     * @details 服务端报的是「SAVEPOINT does not exist」（1735），事务仍在——调用方因此可以在同一条
     *          连接上继续把工作做完并提交。证伪：让失败路径复用 `rollback()` 的收尾（断开连接、
     *          置假 m_isActive），这里随后的 commit() 就会红。
     */
    TEST_F(MySqlIntegrationTest, UnknownSavepointRollbackFailsWithoutEndingTransaction)
    {
        ASSERT_TRUE(prepareTable(kTransactionSavepointMissTableName, kTransactionColumns)) << m_lastSetupError;

        std::unique_ptr<ConnectionPool> pool = makePool(3);
        {
            Transaction transaction(*pool);
            ASSERT_TRUE(insertTransactionRow(transaction.connection(), kTransactionSavepointMissTableName, 1, "留在事务里", 1.5)) << transaction.connection().lastError();
            ASSERT_TRUE(transaction.savepoint("known")) << transaction.lastError();

            EXPECT_FALSE(transaction.rollbackToSavepoint("ghost"));
            EXPECT_FALSE(transaction.lastError().empty()) << "失败没有给出可读原因";
            EXPECT_TRUE(transaction.isActive());

            ASSERT_TRUE(insertTransactionRow(transaction.connection(), kTransactionSavepointMissTableName, 2, "失败之后写的", 2.5)) << transaction.connection().lastError();
            ASSERT_TRUE(transaction.commit()) << transaction.lastError();
        }

        std::unique_ptr<MySqlConnection> observer = makeConnection();
        ASSERT_TRUE(observer->connect()) << observer->lastError();
        EXPECT_EQ(countRows(*observer, kTransactionSavepointMissTableName), 2);
    }

    /**
     * @brief 真机上验证事务结束后不再发保存点语句，连接上没有半个事务压着
     * @details 判据问的是「这条连接现在是不是在自动提交」：在一个已结束的事务上再要保存点时，
     *          若拒绝路径真把 `SAVEPOINT` 发了出去，MySQL 当场起一笔新事务，那么紧接着同一条连接的
     *          写入就仍压在未提交状态——旁观连接读到的行数会少一条，这里就红。
     *          （不读 `MySqlConnection::isTransactionOpenNow()`：它是私有成员，测试够不着，
     *          而这条判据本来也不需要多一个出口。）
     */
    TEST_F(MySqlIntegrationTest, SavepointAfterCommitRefusesToSendAnything)
    {
        ASSERT_TRUE(prepareTable(kTransactionSavepointLateTableName, kTransactionColumns)) << m_lastSetupError;

        std::unique_ptr<ConnectionPool> pool = makePool(3);
        Transaction                     transaction(*pool);
        ASSERT_TRUE(insertTransactionRow(transaction.connection(), kTransactionSavepointLateTableName, 1, "已提交", 1.5)) << transaction.connection().lastError();
        ASSERT_TRUE(transaction.commit()) << transaction.lastError();
        ASSERT_FALSE(transaction.isActive());

        EXPECT_FALSE(transaction.savepoint("late"));
        EXPECT_NE(transaction.lastError().find("已结束"), std::string::npos) << transaction.lastError();
        EXPECT_FALSE(transaction.rollbackToSavepoint("late"));
        EXPECT_FALSE(transaction.releaseSavepoint("late"));

        // 事务已结束后这条连接应当回到自动提交：这一行写完立刻对旁观连接可见
        ASSERT_TRUE(insertTransactionRow(transaction.connection(), kTransactionSavepointLateTableName, 9, "本条应立刻可见", 9.5)) << transaction.connection().lastError();

        std::unique_ptr<MySqlConnection> observer = makeConnection();
        ASSERT_TRUE(observer->connect()) << observer->lastError();
        EXPECT_EQ(countRows(*observer, kTransactionSavepointLateTableName), 2) << "拒绝路径留下了一笔没人负责的事务：这条写入还压在未提交状态";
    }

    /**
     * @brief 验证非有限的 double 参数在绑定前就被拒，而不是静默写成 NULL
     * @details SQLite 与 Redis 两侧早有这道闸（sqlite3_bind_double 会把 NaN 改绑成 NULL），MySQL 的参数
     *          绑定此前原样交出——DOUBLE 列装不下 NaN 与无穷大，服务端把它改成 NULL 并只留一条 warning，
     *          「写入一个数」静默变成「写入空值」。被判的那一列刻意可空：给它加 NOT NULL 会让旧实现撞
     *          约束失败而「看起来也在拒绝」，本用例就失去证伪能力
     */
    TEST_F(MySqlIntegrationTest, NonFiniteDoubleParameterIsRejectedInsteadOfSilentlyBoundAsNull)
    {
        ASSERT_TRUE(prepareTable(kNonFiniteTableName, "`id` BIGINT PRIMARY KEY, `value` DOUBLE NULL")) << m_lastSetupError;

        std::unique_ptr<MySqlConnection> connection = makeConnection();
        ASSERT_TRUE(connection->connect()) << connection->lastError();

        const std::array<double, 3> nonFiniteValues{std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity()};
        for (std::size_t valueIndex = 0; valueIndex < nonFiniteValues.size(); ++valueIndex)
        {
            const std::array<DatabaseValue, 2> parameters{static_cast<std::int64_t>(valueIndex), nonFiniteValues[valueIndex]};
            EXPECT_EQ(connection->execute("INSERT INTO `" + std::string(kNonFiniteTableName) + "` VALUES (?, ?)", std::span<const DatabaseValue>(parameters)), nullptr)
                    << "第 " << valueIndex << " 个非有限取值被当成可写入的参数放过了";
            EXPECT_NE(connection->lastError().find("第 2 个参数"), std::string::npos) << connection->lastError();
        }

        // 三条语句都没留下任何行：留下「value IS NULL」的行正是这个缺陷的原始形态
        EXPECT_EQ(countRows(*connection, kNonFiniteTableName), 0);

        // 有限取值不受影响，含边界上的极大有限值
        const std::array<DatabaseValue, 2> finiteParameters{std::int64_t{7}, 3.5};
        EXPECT_NE(connection->execute("INSERT INTO `" + std::string(kNonFiniteTableName) + "` VALUES (?, ?)", std::span<const DatabaseValue>(finiteParameters)), nullptr)
                << connection->lastError();
    }

    /**
     * @brief 验证归还连接池时（resetSessionState）把未提交的事务滚掉
     * @details 残留的事务会跟着连接串给下一个借用者：对方的语句悄悄并进上一笔事务，
     *          行锁一直被握到事务结束为止
     */
    TEST_F(MySqlIntegrationTest, ResetSessionStateRollsBackUncommittedTransaction)
    {
        ASSERT_TRUE(prepareTable(kTransactionResetTableName, kTransactionColumns)) << m_lastSetupError;

        std::unique_ptr<MySqlConnection> connection = makeConnection();
        ASSERT_TRUE(connection->connect()) << connection->lastError();

        ASSERT_TRUE(connection->beginTransaction()) << connection->lastError();
        ASSERT_TRUE(insertTransactionRow(*connection, kTransactionResetTableName, 1, "会话复位", 1.5)) << connection->lastError();
        // 事务内可见：证明这一行确实被写进去过，复位要撤销的是真实存在的数据
        ASSERT_EQ(countRows(*connection, kTransactionResetTableName), 1);

        connection->resetSessionState();

        // 事务被滚掉：未提交的行随之消失，也就是没有串给下一个借用者
        EXPECT_EQ(countRows(*connection, kTransactionResetTableName), 0) << "归还时没有滚掉未提交的事务";
        // 幂等：没有活动事务时再调一次什么都不做
        EXPECT_NO_THROW(connection->resetSessionState());
    }

    /**
     * @brief 验证会话复位认得出「绕过连接对象手工开启的事务」，并按服务端的自报把它滚掉
     *
     * @details 上一条用例走的是 `beginTransaction()`，那份事务开着的信息是本类自己记的账。
     *          本条刻意绕开本类入口、直接执行 `START TRANSACTION`：只有服务端在应答里带回的
     *          SERVER_STATUS_IN_TRANS 认得出它，而下一个借用者接手的后果完全一样——语句悄悄并进
     *          上一笔事务，行锁一直握到那笔事务结束为止。SQLite 侧的同一判据由
     *          Pool/TestTransaction.cpp 的 `PoolResetRollsBackTransactionOpenedByRawSql` 钉住。
     */
    TEST_F(MySqlIntegrationTest, ResetSessionStateRollsBackTransactionOpenedByRawSql)
    {
        ASSERT_TRUE(prepareTable(kTransactionRawBeginTableName, kTransactionColumns)) << m_lastSetupError;

        std::unique_ptr<MySqlConnection> connection = makeConnection();
        ASSERT_TRUE(connection->connect()) << connection->lastError();

        ASSERT_TRUE(connection->execute("START TRANSACTION") != nullptr) << connection->lastError();
        ASSERT_TRUE(insertTransactionRow(*connection, kTransactionRawBeginTableName, 1, "手工开启的事务", 2.5)) << connection->lastError();
        // 未提交的行在这条连接上自己看得见：证明写确实发生了，复位要撤销的是真实存在的数据
        ASSERT_EQ(countRows(*connection, kTransactionRawBeginTableName), 1) << "行没写进去，后面的判据就没意义了";

        connection->resetSessionState();

        // 同一连接读回 0 行：未提交的那一行被滚掉，而不是留着串给下一个借用者
        EXPECT_EQ(countRows(*connection, kTransactionRawBeginTableName), 0) << "复位只认本类记下的事务：手工 START TRANSACTION 串给了下一个借用者";
    }

    /**
     * @brief 钉住：归还路径把借用者裸设的 `SET autocommit = 0` 退回建连时那一份
     * @details 上面两条钉的是「已经开出来的那笔事务」，而 `autocommit` 本身是会话级设置：不退回去，
     *          下一位的每条单语句都会隐式开事务并把行锁握到他归还为止，而他自己并不知道不在自动提交模式下。
     *          判据读的是服务端在应答里自报的那一位（与本类记账无关），因此这一格只有真服务端测得出来。
     */
    TEST_F(MySqlIntegrationTest, ResetSessionStateRestoresAutocommitTurnedOffByRawSql)
    {
        std::unique_ptr<MySqlConnection> connection = makeConnection();
        ASSERT_TRUE(connection->connect()) << connection->lastError();

        // 前提自己造，并逐格验：本来在自动提交下 → 裸设成关 → 确实关了
        ASSERT_EQ(readAutocommitFlag(*connection), 1) << "夹具连上的服务端默认不在自动提交下，后面的判据就没意义了";
        ASSERT_TRUE(connection->execute("SET autocommit = 0") != nullptr) << connection->lastError();
        ASSERT_EQ(readAutocommitFlag(*connection), 0) << "那条 SET 没生效，用例的前提没立住";

        ASSERT_TRUE(connection->resetSessionState()) << connection->lastError();

        EXPECT_EQ(readAutocommitFlag(*connection), 1) << "复位只滚事务：借用者关掉的自动提交串给了下一个借用者";
    }

    /**
     * @brief 钉住：借用者裸发 `USE` 换掉的默认库在归还时退回配置那一份
     * @details 本类没有「换库」的 setter（Redis 有 selectDatabase()，MySQL 侧就是发原始语句），因此这份账
     *          只能从语句文本上记。不退回的后果不是报错而是认错对象：方言的元数据查询按 `DATABASE()`
     *          限定库名，下一位的「这张表不存在」其实是「在别人的库里不存在」，于是 migrator 到别人的库里
     *          建表，或读写落到同名而不同的那张表上。用例借用 `information_schema` 这张恒在的库做切换目标，
     *          不新建也不触碰任何业务库
     */
    TEST_F(MySqlIntegrationTest, ResetSessionStateRestoresDefaultSchemaAfterARawUse)
    {
        std::unique_ptr<MySqlConnection> connection = makeConnection();
        ASSERT_TRUE(connection->connect()) << connection->lastError();

        const std::string configuredSchema = readScalarText(*connection, "SELECT DATABASE()");
        ASSERT_FALSE(configuredSchema.empty()) << "夹具连上的会话没有默认库，用例前提不成立";

        ASSERT_TRUE(connection->execute("USE information_schema") != nullptr) << connection->lastError();
        ASSERT_EQ(readScalarText(*connection, "SELECT DATABASE()"), "information_schema") << "那条 USE 没换库，用例前提不成立";

        ASSERT_TRUE(connection->resetSessionState()) << connection->lastError();

        EXPECT_EQ(readScalarText(*connection, "SELECT DATABASE()"), configuredSchema) << "归还时没把默认库退回配置那一份：下一位的元数据查询查的是别人的库";
    }

    /**
     * @brief 钉住：借用者裸发 `SET NAMES` 换掉的连接字符集在归还时退回 utf8mb4
     * @details 与默认库同一族——本类只在握手期定一次字符集，之后没人重申。漏掉的形状是「中文列被读成
     *          乱码而一句报错都没有」，比报错更难在现场归因
     */
    TEST_F(MySqlIntegrationTest, ResetSessionStateRestoresConnectionCharacterSetAfterARawSetNames)
    {
        std::unique_ptr<MySqlConnection> connection = makeConnection();
        ASSERT_TRUE(connection->connect()) << connection->lastError();

        const std::string configuredCharacterSet = readScalarText(*connection, "SELECT @@character_set_connection");
        ASSERT_EQ(configuredCharacterSet, "utf8mb4") << "connect() 没把连接字符集定成 utf8mb4，用例前提不成立（读到「" << configuredCharacterSet << "」）";

        ASSERT_TRUE(connection->execute("SET NAMES latin1") != nullptr) << connection->lastError();
        ASSERT_EQ(readScalarText(*connection, "SELECT @@character_set_connection"), "latin1") << "那条 SET NAMES 没改动这条会话，用例前提不成立";

        ASSERT_TRUE(connection->resetSessionState()) << connection->lastError();

        EXPECT_EQ(readScalarText(*connection, "SELECT @@character_set_connection"), "utf8mb4") << "归还时没退回连接字符集：下一位把中文列读成乱码而没有任何报错";
    }

    /**
     * @brief 钉住：绕过 `setQueryTimeout()` 直接发 `SET SESSION max_execution_time` 也在归还时被重申
     * @details 基类那份账只认自己 setter 设过的值，两条来路各归一处才不漏：走 setter 的那条由池退回基线，
     *          走原始语句的那条由 `resetSessionState()` 按文本记下来再重申一次。期望值取改动前的读数，
     *          不在用例里重算毫秒→秒的换算（那是 `applyStatementTimeLimit` 自己的判据，另有直测）
     */
    TEST_F(MySqlIntegrationTest, ResetSessionStateReappliesStatementTimeLimitAfterARawSet)
    {
        std::unique_ptr<MySqlConnection> connection = makeConnection();
        ASSERT_TRUE(connection->connect()) << connection->lastError();

        // 这一格是整数，交出文本的 readScalarText 取不到值（会误判成「读不出来」），因此现读 int64
        const auto readTimeLimit = [](DatabaseConnection &target) -> std::optional<std::int64_t>
        {
            const std::unique_ptr<DatabaseResult> result = target.execute("SELECT @@session.max_execution_time");
            if (result == nullptr || !result->next())
            {
                return std::nullopt;
            }
            const DatabaseValue value = result->getValue(0);
            const auto         *count = std::get_if<std::int64_t>(&value);
            return count != nullptr ? std::optional<std::int64_t>(*count) : std::nullopt;
        };

        const std::optional<std::int64_t> baselineTimeLimit = readTimeLimit(*connection);
        ASSERT_HAS_VALUE(baselineTimeLimit) << "读不出会话级只读时限，用例前提不成立";

        ASSERT_TRUE(connection->execute("SET SESSION max_execution_time = 1") != nullptr) << connection->lastError();
        ASSERT_EQ(readTimeLimit(*connection), std::optional<std::int64_t>(1)) << "那条 SET 没改动这条会话，用例前提不成立";

        ASSERT_TRUE(connection->resetSessionState()) << connection->lastError();

        EXPECT_EQ(readTimeLimit(*connection), baselineTimeLimit) << "归还时没重申只读语句时限：下一位的失控查询失去那道界";
    }

    /**
     * @brief 验证事务对象析构（未提交）时自动回滚
     */
    TEST_F(MySqlIntegrationTest, TransactionDestructorRollsBackUncommittedRows)
    {
        ASSERT_TRUE(prepareTable(kTransactionDestructorTableName, kTransactionColumns)) << m_lastSetupError;

        std::unique_ptr<ConnectionPool> pool = makePool(3);
        {
            Transaction transaction(*pool);
            ASSERT_TRUE(insertTransactionRow(transaction.connection(), kTransactionDestructorTableName, 1, "析构未提交", 1.0)) << transaction.connection().lastError();
            // 事务内可见，说明行已写入、只是没提交
            EXPECT_EQ(countRows(transaction.connection(), kTransactionDestructorTableName), 1);
            EXPECT_TRUE(transaction.isActive());

            // 刻意不调用 commit()/rollback()：交给析构函数收尾
        }

        std::unique_ptr<MySqlConnection> observer = makeConnection();
        ASSERT_TRUE(observer->connect()) << observer->lastError();
        EXPECT_EQ(countRows(*observer, kTransactionDestructorTableName), 0);
    }

    /**
     * @brief 钉住：整笔事务的剩余预算透传到服务端的 max_execution_time
     *
     * @details 走事务的语句在下发前把「剩余预算与连接会话级超时的更严者」交给引擎，
     *          正在执行的只读语句因此能在预算耗尽时被服务端打断（打断能力本身由
     *          ReadOnlyStatementTimeLimitStopsTheQueryNotTheConnection 钉住，
     *          本条只钉「预算确实到了服务端」这一环）。直连通道读这条变量不经 Queryable，
     *          不会再触发一次透传，读到的就是上一条语句下发的结果。
     *          证伪：拆掉 Queryable 取租约时的透传调用，max_execution_time 停在基线 30000，变红。
     */
    TEST_F(MySqlIntegrationTest, TransactionTimeBudgetReachesTheServerMaxExecutionTime)
    {
        ASSERT_TRUE(prepareTable(kTransactionBudgetTableName, kTransactionColumns)) << m_lastSetupError;

        std::unique_ptr<ConnectionPool> pool = makePool(1);
        {
            Transaction transaction(*pool);
            transaction.setTimeLimit(std::chrono::seconds(10));

            OrmQuery<IntegrationBudgetRow> transactionalQuery(transaction);
            ASSERT_EQ(1, transactionalQuery.insert(IntegrationBudgetRow{.id = 1, .name = "预算透传", .amount = 1.0}));

            const std::unique_ptr<DatabaseResult> probe = transaction.connection().execute("SELECT @@session.max_execution_time");
            ASSERT_NE(probe, nullptr) << transaction.connection().lastError();
            ASSERT_TRUE(probe->next());
            const DatabaseValue probeValue   = probe->getValue(0);
            const auto         *milliseconds = std::get_if<std::int64_t>(&probeValue);
            ASSERT_NE(milliseconds, nullptr) << "max_execution_time 的读数不是整数毫秒";
            EXPECT_LE(*milliseconds, 10000) << "预算没有收紧服务端的只读语句时限，读数 " << *milliseconds;
            EXPECT_GT(*milliseconds, 5000) << "读数 " << *milliseconds << " 不像 10 秒预算刚走掉几毫秒的样子";

            ASSERT_TRUE(transaction.commit()) << transaction.lastError();
        }
    }

    /**
     * @brief 验证异常穿越事务作用域后，只留下事务之前已提交的数据
     */
    TEST_F(MySqlIntegrationTest, ExceptionUnwindingKeepsOnlyPreviouslyCommittedRows)
    {
        ASSERT_TRUE(prepareTable(kTransactionExceptionTableName, kTransactionColumns)) << m_lastSetupError;

        std::unique_ptr<ConnectionPool> pool = makePool(3);

        // 第一步：先提交一行，作为「事务之前已落库」的既有数据
        {
            Transaction committedTransaction(*pool);
            ASSERT_TRUE(insertTransactionRow(committedTransaction.connection(), kTransactionExceptionTableName, 1, "已提交", 1.0)) << committedTransaction.connection().lastError();
            ASSERT_TRUE(committedTransaction.commit()) << committedTransaction.lastError();
        }

        // 第二步：事务中途抛异常，异常直接穿越作用域，显式 rollback() 来不及执行
        try
        {
            Transaction failingTransaction(*pool);
            ASSERT_TRUE(insertTransactionRow(failingTransaction.connection(), kTransactionExceptionTableName, 2, "异常未提交", 2.0)) << failingTransaction.connection().lastError();

            throw std::runtime_error("模拟业务异常：事务应当被析构函数回滚");
        } catch (const std::runtime_error &)
        {
            // 异常已被事务对象在栈展开时处理（析构补一次 ROLLBACK），此处只负责继续断言
        }

        // 只剩第一步提交的那一行，且残留的确实是 id = 1
        std::unique_ptr<MySqlConnection> observer = makeConnection();
        ASSERT_TRUE(observer->connect()) << observer->lastError();
        EXPECT_EQ(countRows(*observer, kTransactionExceptionTableName), 1);
        EXPECT_EQ(readTransactionRowName(*observer, kTransactionExceptionTableName, 1).value_or(""), "已提交");
        EXPECT_FALSE(readTransactionRowName(*observer, kTransactionExceptionTableName, 2).has_value());
    }

    /**
     * @brief 钉住表存在性查询只认基表：同名视图不能被算成「表已存在」
     * @details 视图与表在 MySQL 里共用一个名字空间。视图被算成表时，建表被当成多余而跳过，
     *          随后按表写数据的语句落在视图上，只换来一句「目标表不可插入」——问题要到第一次写入才暴露。
     * @note 对象名带进程级随机后缀并自建自清：并行执行时别的用例/进程不会撞上这个名字
     */
    TEST_F(MySqlIntegrationTest, TableExistsIgnoresViewsAndStillSeesBaseTables)
    {
        const std::string  objectName = "asyngyanis_itg_view_" + std::to_string(std::random_device{}());
        const MySqlDialect dialect;

        std::unique_ptr<ConnectionPool> pool       = makePool(1);
        PooledConnection                connection = pool->acquire();
        ASSERT_TRUE(connection);

        // 计数只读元数据，不碰任何业务表：走方言自己给的语句与参数，判据与 SchemaMigrator 一致
        const auto countMetadataMatches = [&connection, &dialect](const std::string &name) -> std::int64_t
        {
            const SqlStatement                    probeStatement = dialect.tableExistsStatement(name);
            const std::unique_ptr<DatabaseResult> result         = connection->execute(std::string_view{probeStatement.sql}, probeStatement.parameters);
            EXPECT_NE(result, nullptr) << connection->lastError();
            if (result == nullptr || !result->next())
            {
                return -1;
            }
            return std::get<std::int64_t>(result->getValue(0));
        };

        ASSERT_TRUE(connection->execute("CREATE VIEW " + objectName + " AS SELECT 1 AS one") != nullptr) << connection->lastError();
        EXPECT_EQ(countMetadataMatches(objectName), 0) << "视图被算成了基表：建表会被跳过，写入却落在视图上";

        // 换名前的视图必须先撤掉才能建同名基表（名字空间共用），建好之后计数必须是 1
        ASSERT_TRUE(connection->execute("DROP VIEW " + objectName) != nullptr) << connection->lastError();
        ASSERT_TRUE(connection->execute("CREATE TABLE " + objectName + " (id INT PRIMARY KEY)") != nullptr) << connection->lastError();
        EXPECT_EQ(countMetadataMatches(objectName), 1) << "table_type 过滤把基表也一起排除了";

        EXPECT_TRUE(connection->execute("DROP TABLE " + objectName) != nullptr) << connection->lastError();
    }

    /**
     * @brief 钉住真机 BIT 列在两条读取路径上都按整数交出，而不是原样控制字节
     * @details 线格式实测为 ⌈M/8⌉ 字节的大端无符号整数（BIT(8) 的 200 就是单字节 0xC8），
     *          文本协议与 mysql_stmt_* 二进制协议都过同一份列转换，因此两条路都要钉：
     *          只测一条时，另一条的取值缓冲形状不同（二进制协议按长度前缀读），漏改不会被发现。
     * @note 表名带进程级随机后缀并自建自清，并行执行时不会与其它用例撞名
     */
    TEST_F(MySqlIntegrationTest, BitColumnsAreReadAsIntegersOnBothProtocolPaths)
    {
        const std::string tableName = "asyngyanis_itg_bit_" + std::to_string(std::random_device{}());

        std::unique_ptr<ConnectionPool> pool       = makePool(1);
        PooledConnection                connection = pool->acquire();
        ASSERT_TRUE(connection);

        ASSERT_TRUE(connection->execute("CREATE TABLE " + tableName + " (id INT PRIMARY KEY, flags BIT(8), one BIT(1), wide BIT(64))") != nullptr) << connection->lastError();
        ASSERT_TRUE(connection->execute("INSERT INTO " + tableName + " VALUES (1, b'11001000', b'0', b'1111111111111111111111111111111111111111111111111111111111111111')") !=
                    nullptr)
                << connection->lastError();

        // ---- 文本协议（mysql_store_result）----
        const std::unique_ptr<DatabaseResult> textResult = connection->execute("SELECT flags, one, wide FROM " + tableName);
        ASSERT_TRUE(textResult != nullptr) << connection->lastError();
        ASSERT_TRUE(textResult->next());
        EXPECT_EQ(std::get<std::int64_t>(textResult->getValue(0)), 200);
        EXPECT_EQ(std::get<std::int64_t>(textResult->getValue(1)), 0) << "清位的 BIT(1) 不能读成长度 1 的 NUL 文本";
        // BIT(64) 的全 1 装不进 int64：按十进制文本交出，与 BIGINT UNSIGNED 同一条约定
        EXPECT_EQ(std::get<std::string>(textResult->getValue(2)), "18446744073709551615");

        // ---- 二进制协议（mysql_stmt_* 预处理语句）----
        const std::unique_ptr<DatabaseResult> preparedResult =
                connection->execute("SELECT flags, one, wide FROM " + tableName + " WHERE id = ?", std::vector<DatabaseValue>{std::int64_t{1}});
        ASSERT_TRUE(preparedResult != nullptr) << connection->lastError();
        ASSERT_TRUE(preparedResult->next());
        EXPECT_EQ(std::get<std::int64_t>(preparedResult->getValue(0)), 200);
        EXPECT_EQ(std::get<std::int64_t>(preparedResult->getValue(1)), 0);
        EXPECT_EQ(std::get<std::string>(preparedResult->getValue(2)), "18446744073709551615");

        EXPECT_TRUE(connection->execute("DROP TABLE " + tableName) != nullptr) << connection->lastError();
    }

    /**
     * @brief 验证自增标识挂在写回执上，两条协议路径同口径，且不会把上一条的值冒充过来
     */
    TEST_F(MySqlIntegrationTest, GeneratedIdRidesOnTheWriteReceiptOfBothProtocolPaths)
    {
        ASSERT_TRUE(prepareTable(kAutoIncrementTableName, kAutoIncrementColumns)) << m_lastSetupError;

        MySqlConnection connection(configuration());
        ASSERT_TRUE(connection.connect()) << connection.lastError();

        const std::string insertPrefix = "INSERT INTO " + quote(kAutoIncrementTableName) + " (`name`) VALUES (";

        // ---- 预处理协议：只给 name，id 由服务端生成 ----
        const std::vector<DatabaseValue>      parameters{std::string("甲")};
        const std::unique_ptr<DatabaseResult> firstReceipt = connection.execute(insertPrefix + "?)", parameters);
        ASSERT_NE(firstReceipt, nullptr) << connection.lastError();
        EXPECT_EQ(firstReceipt->affectedRowCount(), 1);
        // 刻意通过基类引用取值：这条通道对全部驱动开放，调用方不必向下转型到 MySqlResult
        const DatabaseResult &firstBase = *firstReceipt;
        EXPECT_EQ(firstBase.lastInsertRowId(), 1);

        // ---- 文本协议：同一条语句形状，走的是 mysql_insert_id 那一格 ----
        const std::unique_ptr<DatabaseResult> secondReceipt = connection.execute(insertPrefix + "'乙')");
        ASSERT_NE(secondReceipt, nullptr) << connection.lastError();
        EXPECT_EQ(secondReceipt->lastInsertRowId(), 2) << "两条协议路径的自增标识口径不一致";

        // 标识要指向真那一行：只比计数器查不出「计数器对、行没写进去」
        const std::unique_ptr<DatabaseResult> readBack = connection.execute("SELECT `name` FROM " + quote(kAutoIncrementTableName) + " WHERE `id` = 2");
        ASSERT_NE(readBack, nullptr) << connection.lastError();
        ASSERT_TRUE(readBack->next());
        EXPECT_EQ(std::get<std::string>(readBack->getValue(std::size_t{0})), "乙");

        // 非插入的写语句要回 0：服务端每条 OK 包都带这个字段，未生成时给的是 0，
        // 而不是上一条 INSERT 的值——把残值交给调用方是最容易被当成主键用的那类错
        const std::unique_ptr<DatabaseResult> updateReceipt = connection.execute("UPDATE " + quote(kAutoIncrementTableName) + " SET `name` = '丙' WHERE `id` = 1");
        ASSERT_NE(updateReceipt, nullptr) << connection.lastError();
        EXPECT_EQ(updateReceipt->affectedRowCount(), 1);
        EXPECT_EQ(updateReceipt->lastInsertRowId(), 0) << "写回执把上一条插入的自增标识冒充成了本条的结果";

        // 只读结果集同样不给值（构造时按约定传 0）
        const std::unique_ptr<DatabaseResult> selection = connection.execute("SELECT `id` FROM " + quote(kAutoIncrementTableName));
        ASSERT_NE(selection, nullptr) << connection.lastError();
        EXPECT_EQ(selection->lastInsertRowId(), 0);
    }

    /**
     * @brief 验证没有自增列的表上插入不给出自增标识，也不给上一条插入的残值
     */
    TEST_F(MySqlIntegrationTest, InsertIntoTableWithoutAutoIncrementGivesNoGeneratedId)
    {
        ASSERT_TRUE(prepareTable(kPlainKeyTableName, kPlainKeyColumns)) << m_lastSetupError;

        MySqlConnection connection(configuration());
        ASSERT_TRUE(connection.connect()) << connection.lastError();

        const std::string insertStatement = "INSERT INTO " + quote(kPlainKeyTableName) + " (`id`, `name`) VALUES (?, ?)";
        for (const std::int64_t id: {std::int64_t{11}, std::int64_t{12}})
        {
            const std::vector<DatabaseValue>      parameters{id, std::string("手填主键")};
            const std::unique_ptr<DatabaseResult> receipt = connection.execute(insertStatement, parameters);
            ASSERT_NE(receipt, nullptr) << connection.lastError();
            // 主键由调用方给定，服务端没有「生成」任何东西；显式给的值不该被当成生成结果
            EXPECT_EQ(receipt->affectedRowCount(), 1);
            EXPECT_EQ(receipt->lastInsertRowId(), 0) << "表上没有自增列，回执却给出了一个标识";
        }
    }

    /**
     * @brief 验证自增标识宽不进有符号 64 位时如实报 0 并写明原因，而不是回绕成负数
     */
    TEST_F(MySqlIntegrationTest, GeneratedIdBeyondSignedSixtyFourBitsReportsZeroWithAReason)
    {
        ASSERT_TRUE(prepareTable(kWideAutoIncrementTableName, kWideAutoIncrementColumns)) << m_lastSetupError;

        MySqlConnection connection(configuration());
        ASSERT_TRUE(connection.connect()) << connection.lastError();

        // 把自增起点播种到 2^63：下一条 INSERT 生成的值就落在 int64 能表达的最大值之外一格
        const std::string seedStatement = "ALTER TABLE " + quote(kWideAutoIncrementTableName) + " AUTO_INCREMENT = " + std::to_string(kWideAutoIncrementSeed);
        ASSERT_NE(connection.execute(seedStatement), nullptr) << connection.lastError();

        const std::vector<DatabaseValue>      parameters{std::string("超宽")};
        const std::unique_ptr<DatabaseResult> receipt = connection.execute("INSERT INTO " + quote(kWideAutoIncrementTableName) + " (`name`) VALUES (?)", parameters);
        ASSERT_NE(receipt, nullptr) << connection.lastError();

        // 行确实写进去了（起点被服务端接受），否则「报 0」可能只是插入没成功的假证据
        EXPECT_EQ(countRows(connection, kWideAutoIncrementTableName), 1);

        // 交不出这个值就如实说交不出：0 + lastError() 写明原因，比补码回绕成一个看似合理的负数安全
        EXPECT_EQ(receipt->lastInsertRowId(), 0);
        EXPECT_NE(receipt->lastError().find("超出有符号 64 位"), std::string::npos) << receipt->lastError();
    }

    /**
     * @brief 钉住「匹配到但没改动任何值」的 UPDATE 报的是匹配数，与 SQLite 同口径
     *
     * @details 调用方拿这个数判的是「那行在不在」，而 MySQL 的默认口径是「改了值才算一行」：同一条
     *          更新在 SQLite 上报 1、在这里报 0，「0 就是没找到」这个再自然不过的分支在换驱动时就错。
     *          驱动因此在握手里开 CLIENT_FOUND_ROWS（SQLite 的 sqlite3_changes 本来就是匹配数口径，
     *          那个方向也已被 TestSqliteConnection 钉住）。对齐之后两种情况可区分：匹配到 1、没匹配到 0。
     */
    TEST_F(MySqlIntegrationTest, UpdateThatChangesNoValueStillReportsTheMatchedRow)
    {
        ASSERT_TRUE(prepareTable(kNoOpUpdateTableName, kAutoIncrementColumns)) << m_lastSetupError;

        MySqlConnection connection(configuration());
        ASSERT_TRUE(connection.connect()) << connection.lastError();

        const std::vector<DatabaseValue>      insertParameters{std::string("原值")};
        const std::unique_ptr<DatabaseResult> insertReceipt = connection.execute("INSERT INTO " + quote(kNoOpUpdateTableName) + " (`name`) VALUES (?)", insertParameters);
        ASSERT_NE(insertReceipt, nullptr) << connection.lastError();
        const std::int64_t targetId = insertReceipt->lastInsertRowId();
        ASSERT_GT(targetId, 0);

        // 同样的值再写一次：行被匹配到了，但没有一格的值发生变化
        const std::vector<DatabaseValue>      sameValueParameters{std::string("原值"), targetId};
        const std::unique_ptr<DatabaseResult> noOpPrepared = connection.execute("UPDATE " + quote(kNoOpUpdateTableName) + " SET `name` = ? WHERE `id` = ?", sameValueParameters);
        ASSERT_NE(noOpPrepared, nullptr) << connection.lastError();

        const std::unique_ptr<DatabaseResult> noOpText =
                connection.execute("UPDATE " + quote(kNoOpUpdateTableName) + " SET `name` = '原值' WHERE `id` = " + std::to_string(targetId));
        ASSERT_NE(noOpText, nullptr) << connection.lastError();

        // 两条协议路径必须同口径，否则调用方换个入口就会拿到不同的数
        EXPECT_EQ(noOpPrepared->affectedRowCount(), 1) << "预处理路径报的是改动数而不是匹配数，与 SQLite 分歧";
        EXPECT_EQ(noOpText->affectedRowCount(), 1) << "文本路径与预处理路径口径不一致";

        // 真改了值同样算一行：排除「本驱动把所有 UPDATE 都记成 1」这种误读
        const std::vector<DatabaseValue>      changedParameters{std::string("新值"), targetId};
        const std::unique_ptr<DatabaseResult> changedReceipt = connection.execute("UPDATE " + quote(kNoOpUpdateTableName) + " SET `name` = ? WHERE `id` = ?", changedParameters);
        ASSERT_NE(changedReceipt, nullptr) << connection.lastError();
        EXPECT_EQ(changedReceipt->affectedRowCount(), 1);

        // 行不存在是 0：与上面那一格分得开，这正是「0 就是没找到」这个分支能成立的前提
        const std::vector<DatabaseValue>      missingParameters{std::string("新值"), targetId + 1000};
        const std::unique_ptr<DatabaseResult> missingReceipt = connection.execute("UPDATE " + quote(kNoOpUpdateTableName) + " SET `name` = ? WHERE `id` = ?", missingParameters);
        ASSERT_NE(missingReceipt, nullptr) << connection.lastError();
        EXPECT_EQ(missingReceipt->affectedRowCount(), 0);
    }

    /**
     * @brief 自增主键行：id 由 InnoDB 生成，声明里把主键标成自增
     * @details 主键由 InnoDB 生成，插入必须整列省略：一旦把显式 id 写进 INSERT，读回的 id 就不会连成 1..5。
     */
    struct IntegrationTicketRow
    {
        std::int64_t id   = 0;  ///< 数据库生成的自增主键
        std::string  name = ""; ///< 名称列
    };

    /**
     * @brief 把 IntegrationTicketRow 注册到自增主键用例的表，置 kIsAutoIncrementPrimaryKey 让插入省略 id 列
     * @details 特化只登记表名、列映射、主键与（可选）版本列/关系，运行期行为全由 Queryable 按这份声明推导；表名必须是编译期常量，因而一个行型只能绑一张表，并行用例不得共用。
     */
    template<>
    struct Queryable::TableSchema<IntegrationTicketRow>
    {
        static constexpr std::string_view kTableName = kOrmAutoIncrementTableName;
        static constexpr auto             kColumns   = std::tuple{
                Column(&IntegrationTicketRow::id, "id"),
                Column(&IntegrationTicketRow::name, "name"),
        };
        static constexpr std::string_view kPrimaryKey                = "id";
        static constexpr bool             kIsAutoIncrementPrimaryKey = true;
    };

    /**
     * @brief 验证自增主键在真实 MySQL 上端到端成立：方言生成的 DDL 被服务端接受，省略主键的写入真生成标识
     *
     * @details 离线断言只能证明 DDL 文本长什么样，本用例证明 InnoDB 认它，并且单条与批量两条写入路径
     *          都没有把主键列写进 INSERT（写了就会存下那个显式值，读回来的 id 不会连着排成 1..5）。
     */
    TEST_F(MySqlIntegrationTest, OrmAutoIncrementPrimaryKeyWorksOnRealServer)
    {
        // 先登记清理：中途任何断言失败，TearDown 都会把这张表删掉，不留残留
        m_preparedTableName = std::string(kOrmAutoIncrementTableName);

        std::unique_ptr<ConnectionPool> pool = makePool(2);
        std::string                     errorText;

        // 上次崩溃可能留下的表先清掉，保证自增计数从 1 起
        ASSERT_TRUE(SchemaMigrator::dropTable<IntegrationTicketRow>(*pool, true, &errorText)) << errorText;
        ASSERT_TRUE(SchemaMigrator::createTable<IntegrationTicketRow>(*pool, false, &errorText)) << errorText;

        OrmQuery<IntegrationTicketRow> query(*pool);
        // 结构体里刻意填了主键值：声明为自增之后它必须被忽略
        EXPECT_EQ(query.insertAndGetGeneratedId(IntegrationTicketRow{999, "第一张"}), 1) << "自增主键仍被写进 INSERT：显式值占了号段";
        EXPECT_EQ(query.insertAndGetGeneratedId(IntegrationTicketRow{0, "第二张"}), 2);

        // 批量路径同样省略主键：三行的标识必须接着往下走
        const std::vector<IntegrationTicketRow> batchRows{IntegrationTicketRow{0, "第三张"}, IntegrationTicketRow{0, "第四张"}, IntegrationTicketRow{0, "第五张"}};
        ASSERT_EQ(query.insertBatch(batchRows), 3);

        const std::vector<IntegrationTicketRow> rows = query.orderBy(asc("id")).toList();
        ASSERT_EQ(rows.size(), 5U);
        for (std::size_t index = 0; index < rows.size(); ++index)
        {
            EXPECT_EQ(rows[index].id, static_cast<std::int64_t>(index) + 1) << "第 " << index << " 行的主键不是生成的";
        }
        EXPECT_EQ(rows[0].name, "第一张");
        EXPECT_EQ(rows[4].name, "第五张");
    }

    // ============================================================================
    // 流式结果集（executeStreaming / mysql_use_result）
    // ============================================================================

    namespace
    {
        /**
         * @brief 两条协议路径共用的探集语句：1000 行、三列（整数 / 文本 / 可空小数）
         * @details 刻意不建表：判据要的是「同一份数据走两遍取数路径」，建表与清理只会把注意力
         *          引到 DDL 上，还会与别的用例抢表名。可空那一列每 7 行给一个 NULL，
         *          这样「NULL 与空串与 0 是三件事」这条映射在两条路径上都被比到。
         */
        constexpr const char *kStreamingProbeQuery = "WITH RECURSIVE seq (n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM seq WHERE n < 1000)"
                                                     " SELECT n AS id, CONCAT('row-', n) AS label,"
                                                     " CASE WHEN MOD(n, 7) = 0 THEN NULL ELSE n * 1.5 END AS weight"
                                                     " FROM seq ORDER BY n";

        /// 上面那句该交出的行数（预读那一份按它断言，流式那一份按它逐行对照）
        constexpr std::size_t kStreamingProbeRowCount = 1000U;

        /**
         * @brief 「流被中途掐断」那一条用的探集语句：5 万行、每行约 700 字节，总量远超任何套接字缓冲
         * @details 尺寸是这条判据的前提。服务端被 KILL 之后，客户端仍会把已经在途的那些行读完
         *          （它们早就进了套接字缓冲），才撞上断链——所以一份只有 1000 行、约 30 KB 的结果
         *          完全可能整体落在缓冲里，让「读完」与「断了」在客户端看不出差别，用例就变成
         *          赌时序。按 5 万行 × 700 字节（约 34 MB）走，客户端能读到的前缀必然远小于总量，
         *          「读到了中断」这一侧才成立。递归深度靠 `SET SESSION cte_max_recursion_depth` 抬上去
         *          （默认 1000，正是上面那份的由来）。
         */
        constexpr const char *kBrokenLinkProbeQuery = "WITH RECURSIVE seq (n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM seq WHERE n < 50000)"
                                                      " SELECT n AS id, REPEAT('x', 700) AS payload FROM seq ORDER BY n";

        /// 上面那句本该交出的行数（本用例断言的是「远远读不到这个数就断了」）
        constexpr std::size_t kBrokenLinkProbeRowCount = 50000U;
    } // namespace

    /**
     * @brief 流式读与预读交出同一份数据，三条契约差异按文档落地
     * @details 两条路径共用 MySqlValueConversion 的列值映射，但数据来源不同（客户端缓冲 vs 服务端回复流），
     *          最容易坏在「流式那一份悄悄少读了几行」或「NULL 被读成空串」。因此判据按行逐格比对，
     *          行数以预读那一份为基准，而流式那一份必须老实说「行数未知」（rowCount() 回 0）且
     *          绝不宣称自己是空的——这两个 0 / false 的含义不同，都指向同一件事：没读完就不知道。
     * @note 证伪：把 MySqlConnection::executeStreaming 里的 mysql_use_result 换回 mysql_store_result，
     *       rowCount()==0 与「不宣称空」这两条仍绿，但下一条用例的「未读完就发新语句被拒」会转绿（即本组
     *       判据失去分辨力）；把流式分支的 isEmpty() 改成按 m_rowCount 判定，本条的 isEmpty 断言当场红
     */
    TEST_F(MySqlIntegrationTest, StreamingSelectAgreesWithTheBufferedPathRowByRow)
    {
        MySqlConnection bufferedConnection(configuration());
        ASSERT_TRUE(bufferedConnection.connect()) << bufferedConnection.lastError();
        MySqlConnection streamingConnection(configuration());
        ASSERT_TRUE(streamingConnection.connect()) << streamingConnection.lastError();

        const std::unique_ptr<DatabaseResult> buffered = bufferedConnection.execute(kStreamingProbeQuery);
        ASSERT_NE(buffered, nullptr) << bufferedConnection.lastError();
        ASSERT_EQ(buffered->rowCount(), kStreamingProbeRowCount) << "预读那一份的行数是两条路径对照的基准，它错了后面都不用比";

        const std::unique_ptr<DatabaseResult> stream = streamingConnection.executeStreaming(kStreamingProbeQuery);
        ASSERT_NE(stream, nullptr) << streamingConnection.lastError();

        EXPECT_EQ(stream->rowCount(), 0U) << "流式结果的 rowCount() 含义是「未知」：给一个凭空数出来的值会让调用方按它预留容器";
        EXPECT_FALSE(stream->isEmpty()) << "没读完就没有宣称「这是空的」的依据";
        ASSERT_EQ(stream->columnCount(), buffered->columnCount());
        EXPECT_EQ(stream->columnNames(), buffered->columnNames()) << "列名与列序两条路径必须一字不差";

        std::size_t comparedRowCount = 0;
        while (true)
        {
            const bool bufferedHasRow = buffered->next();
            const bool streamHasRow   = stream->next();
            ASSERT_EQ(bufferedHasRow, streamHasRow) << "第 " << comparedRowCount << " 行之后两条路径的总行数对不上";
            if (!bufferedHasRow)
            {
                break;
            }

            for (size_t columnIndex = 0; columnIndex < stream->columnCount(); ++columnIndex)
            {
                EXPECT_EQ(stream->getValue(columnIndex), buffered->getValue(columnIndex)) << "第 " << comparedRowCount << " 行第 " << columnIndex << " 列分歧";
            }
            ++comparedRowCount;
        }

        EXPECT_EQ(comparedRowCount, kStreamingProbeRowCount);
        EXPECT_TRUE(stream->lastError().empty()) << "读到末尾不该留下错误：" << stream->lastError();

        // 流读完了，回复流已尽：同一条连接不必等结果集析构就能继续用
        const std::unique_ptr<DatabaseResult> followUp = streamingConnection.execute("SELECT 1");
        ASSERT_NE(followUp, nullptr) << "读完之后连接不可用：" << streamingConnection.lastError();
        EXPECT_TRUE(followUp->next());
    }

    /**
     * @brief 流式结果未消费完之前占住这条连接，丢掉之后又把它交还
     * @details 这一条同时干两件事。前半是本组的本地拦截：未读完就发新语句在发送之前被拒
     *          （文案点名「未消费完的流式结果」）——此前这一拒来自服务端 Commands out of sync，语句已经
     *          上了线；现在语句一条都不发，因此这类拒绝不改变任何服务端状态、可安全重试。
     *          「use_result 的行确实留在服务端」这条分辨力改由断链那条用例承担（它按「远超套接字缓冲」
     *          的 34 MB 结果设计：预读实现会把 5 万行整份读进来，断链断言当场失效）。
     *          后半是收口的安全性：只取前几行就丢弃结果集时，析构里的 mysql_free_result 会把剩下的
     *          回复流吃掉，连接因此可继续使用（「只要前 10 行」是流式读最常见的用法，不能要求调用方自己读完）。
     */
    TEST_F(MySqlIntegrationTest, StreamingResultHoldsItsConnectionUntilItIsGone)
    {
        MySqlConnection connection(configuration());
        ASSERT_TRUE(connection.connect()) << connection.lastError();

        // 这一份故意不是 const：本用例后半要提前丢掉它，验证「只读前几行」之后连接能交还
        std::unique_ptr<DatabaseResult> stream = connection.executeStreaming(kStreamingProbeQuery);
        ASSERT_NE(stream, nullptr) << connection.lastError();
        ASSERT_TRUE(stream->next());

        ASSERT_EQ(connection.execute("SELECT 1"), nullptr) << "上一条流还没读完就接受了新命令：那份结果其实被整份读进了客户端";
        // 拒绝是本地给出的（发送前拦截）：点名「未消费完的流式结果」，且不产生服务端错误码——
        // 语句根本没发出去，留一个原生码只会是上一轮的旧值，读起来才是真的像驱动坏了
        EXPECT_NE(connection.lastError().find("未消费完的流式结果"), std::string::npos) << connection.lastError();

        // 丢掉未读完的结果集即交还连接：这一步失败的话「只读前几行」就成了不可用的用法
        stream.reset();
        const std::unique_ptr<DatabaseResult> followUp = connection.execute("SELECT 1");
        ASSERT_NE(followUp, nullptr) << "丢掉未读完的流之后连接不可用：" << connection.lastError();
        ASSERT_TRUE(followUp->next());
        EXPECT_TRUE(connection.lastError().empty()) << followUp->lastError();

        // 零行的流式结果：next() 立刻 false，isEmpty() 仍不宣称空（方向见 MySqlResult::isEmpty 的注释）
        const std::unique_ptr<DatabaseResult> emptyStream = connection.executeStreaming("SELECT typed.n FROM (SELECT 1 AS n) typed WHERE typed.n = 0");
        ASSERT_NE(emptyStream, nullptr) << connection.lastError();
        EXPECT_FALSE(emptyStream->next());
        EXPECT_FALSE(emptyStream->isEmpty());
        EXPECT_EQ(emptyStream->rowCount(), 0U);

        // 没有返回列的语句在流式入口上明确拒，而不是退回预读那条路径交一个「空回执」哄调用方
        EXPECT_EQ(connection.executeStreaming("DO 1"), nullptr) << "写语句没有可流式的结果集，这里不该装作成功";
        EXPECT_NE(connection.lastError().find("没有返回列"), std::string::npos) << connection.lastError();

        // 拒了之后连接照旧可用：那条语句本来就执行成功了，只是没有结果集可流
        const std::unique_ptr<DatabaseResult> afterRejected = connection.execute("SELECT 2");
        ASSERT_NE(afterRejected, nullptr) << connection.lastError();
        EXPECT_TRUE(afterRejected->next());
    }

    /**
     * @brief 流读到一半服务端把这条会话杀掉：next() 报「中断」而不是「读完」
     *
     * @details 这条用例补的是上一条判据的另一半。`mysql_fetch_row` 交出空指针有两解——回复流读完了，
     *          或者中途断了；驱动靠 `mysql_errno(连接)` 分辨（见 MySqlResult::next()），而两个方向都要有人钉：
     *          上一条用例读到底并断言「错误状态是空的」，本条把会话打死并断言「错误状态不是空的、且点名中断」。
     *          只留前者会让「一概当读完」的实现照样全绿，而那种实现把残缺结果交给调用方当完整数据用——
     *          按行数预留容器、按「拿齐了」提交业务后果，都是这一格决定的。
     *
     * @details 故障注入走服务端而不是本层：从另一条连接发 `KILL <线程号>`，服务端随即关闭这条会话，
     *          客户端下一次读就撞上「查询期间连接中断」。刻意不做进程内模拟——真要覆盖的是
     *          「驱动读到的是网络层的断」，自己造的状态位证明不了这件事。
     *
     * @note 证伪：把 next() 里那句 `mysql_errno` 判定删掉（空指针一律当读完），本条当场红；
     *       上一条用例仍绿，因为它的方向是「读完时不该有错误」。
     */
    TEST_F(MySqlIntegrationTest, StreamingNextReportsBrokenLinkInsteadOfEndOfRows)
    {
        MySqlConnection victim(configuration());
        ASSERT_TRUE(victim.connect()) << victim.lastError();

        // 线程号要在开流之前取：流没消费完之前这条连接不接受新命令，那是上一条用例钉住的规矩
        const std::unique_ptr<DatabaseResult> identity = victim.execute("SELECT CONNECTION_ID()");
        ASSERT_NE(identity, nullptr) << victim.lastError();
        ASSERT_TRUE(identity->next());
        const std::int64_t victimThreadId = std::get<std::int64_t>(identity->getValue(0));

        // 递归 CTE 默认只长到 1000 行，而这条判据要的是「远超套接字缓冲」的那一份（理由见常量注释）
        ASSERT_NE(victim.execute("SET SESSION cte_max_recursion_depth = 200000"), nullptr) << victim.lastError();

        std::unique_ptr<DatabaseResult> stream = victim.executeStreaming(kBrokenLinkProbeQuery);
        ASSERT_NE(stream, nullptr) << victim.lastError();
        // 先确认真读到过行：一条都没读到的话，后面的 false 就成了「本来就没数据」而非「中途断了」，
        // 它同时证明服务端已经把首行发进了链路——于是 KILL 落在流的中段，不是在物化 CTE 那一步
        ASSERT_TRUE(stream->next());

        MySqlConnection executioner(configuration());
        ASSERT_TRUE(executioner.connect()) << executioner.lastError();
        ASSERT_NE(executioner.execute("KILL " + std::to_string(victimThreadId)), nullptr) << executioner.lastError();

        // 把在途的那些行读完，直到 next() 交出 false。循环带上限：真要是「断」没发生，
        // 用例该停在「整份都读完了」这条红上，而不是把 5 万行跑成一分钟空转
        std::size_t rowsBeforeBreak = 1U;
        while (rowsBeforeBreak < kBrokenLinkProbeRowCount && stream->next())
        {
            ++rowsBeforeBreak;
        }

        EXPECT_LT(rowsBeforeBreak, kBrokenLinkProbeRowCount) << "整份 5 万行都读到了：这条流压根没被掐断，下面两条断言测的就不是断链";
        EXPECT_FALSE(stream->lastError().empty()) << "断链被当成「读完了」：调用方会把残缺结果当完整数据";
        EXPECT_NE(stream->lastError().find("流式读取中断"), std::string::npos) << stream->lastError();

        // 会话已经没了，这条连接上的后续命令同样拿不到结果。刻意放在流还活着的时候执行：
        // 驱动的「连接级错误顺手断开」会走到 mysql_close，而那正是下面这条 ASan 判据要盯的顺序
        EXPECT_EQ(victim.execute("SELECT 1"), nullptr) << "被服务端杀掉的会话还能继续执行";
    }

    /**
     * @brief 在途未清流同样拦住流式入口、借出前探针与复位路径：计数与拒绝覆盖三条发送路径、一处探针、一处复位出口
     * @details 前半：流开着时 executeStreaming() 也在发送前被拒（此前那一拒要等语句上线、由服务端回
     *          Commands out of sync），借出前的探针读同一份计数——mysql_ping 也是一条命令，排在没收完
     *          的回复流前面撞上 out-of-sync 后，那次失败说的是「这条连接不能再用」而不是「服务端不在」，
     *          混进探针的判死里就会把一条其实活着的连接丢掉的。后半：这条连接此时复位不出干净状态——
     *          resetSessionState() 必须回 false 并说明原因，池归还路径据此按「没复位干净」丢弃它，
     *          而不是把一条回包流停在中途的连接交给下一个借用者。结果集析构后三处都放开。
     * @note 证伪：把 m_openStreamCount 的读取改成恒 0（拦不住、也不判脏、探针也不再拒），本条各处断言当场红。
     */
    TEST_F(MySqlIntegrationTest, OpenStreamBlocksBothTheStreamingEntryAndSessionReset)
    {
        MySqlConnection connection(configuration());
        ASSERT_TRUE(connection.connect()) << connection.lastError();

        std::unique_ptr<DatabaseResult> stream = connection.executeStreaming(kStreamingProbeQuery);
        ASSERT_NE(stream, nullptr) << connection.lastError();
        ASSERT_TRUE(stream->next());

        // 流式入口同样被拦：拒绝发生在发送之前，语句一条不发
        EXPECT_EQ(connection.executeStreaming("SELECT 2"), nullptr) << "流没读完时流式入口又开了一条";
        EXPECT_NE(connection.lastError().find("未消费完的流式结果"), std::string::npos) << connection.lastError();

        // 借出前的探针读同一份计数，也在发送之前拒
        EXPECT_FALSE(connection.probeAlive()) << "流没读完时探针把 mysql_ping 发了出去";
        EXPECT_NE(connection.lastError().find("未消费完的流式结果"), std::string::npos) << connection.lastError();

        // 复位路径判脏：这条连接回不到可复用状态，必须由池丢弃而不是交出去
        EXPECT_FALSE(connection.resetSessionState()) << "流开着时复位却报成功：下一位会拿到一条回包流停在中途的连接";
        EXPECT_NE(connection.lastError().find("流式结果"), std::string::npos) << connection.lastError();

        // 丢掉结果集（free_result 吃掉剩余回复流）之后三处都放开
        stream.reset();
        EXPECT_TRUE(connection.probeAlive()) << "流已收回，探针不该再拒一次：" << connection.lastError();
        EXPECT_TRUE(connection.resetSessionState()) << "流已收回，复位不该再被拒：" << connection.lastError();
        const std::unique_ptr<DatabaseResult> followUp = connection.execute("SELECT 3");
        ASSERT_NE(followUp, nullptr) << connection.lastError();
        EXPECT_TRUE(followUp->next());
    }

    /**
     * @brief 带参流式跨预取窗口读全每一行：行序、大载荷（逐列补取路径）、NULL 与流式档哨兵都要对
     */
    TEST_F(MySqlIntegrationTest, ParameterizedStreamingReadsEveryRowAcrossPrefetchWindows)
    {
        ASSERT_TRUE(prepareTable(kParameterizedStreamingReadTableName, kParameterizedStreamingColumns)) << m_lastSetupError;

        MySqlConnection connection(configuration());
        ASSERT_TRUE(connection.connect()) << connection.lastError();

        const std::string bigPayload = makeStreamingBigPayload();
        ASSERT_TRUE(seedParameterizedStreamingRows(connection, kParameterizedStreamingReadTableName, bigPayload)) << connection.lastError();

        const std::unique_ptr<DatabaseResult> stream =
                connection.executeStreaming("SELECT `id`, `label`, `payload` FROM " + quote(kParameterizedStreamingReadTableName) + " WHERE `id` >= ? ORDER BY `id`",
                                            std::vector<DatabaseValue>{std::int64_t{1}});
        ASSERT_NE(stream, nullptr) << connection.lastError();

        // 流式档的歧义哨兵取不漏检一侧：行数未知回 0、isEmpty 回 false（不诱导「没有行」的短路径）
        EXPECT_EQ(stream->rowCount(), 0U);
        EXPECT_FALSE(stream->isEmpty());
        EXPECT_EQ(stream->columnCount(), 3U);
        EXPECT_EQ(stream->columnNames(), (std::vector<std::string>{"id", "label", "payload"}));

        std::size_t readRows = 0;
        while (stream->next())
        {
            ++readRows;
            EXPECT_EQ(std::get<std::int64_t>(stream->getValue("id")), static_cast<std::int64_t>(readRows)) << "行序错乱";
            if (readRows == 1)
            {
                // 大载荷走的是「绑定缓冲装不下 → mysql_stmt_fetch_column 逐列补取」那条路，逐字节复核
                const std::string payload = std::get<std::string>(stream->getValue("payload"));
                EXPECT_EQ(payload.size(), bigPayload.size());
                EXPECT_EQ(payload, bigPayload);
            }
            if (readRows == 8)
            {
                EXPECT_TRUE(std::holds_alternative<std::monostate>(stream->getValue("payload"))) << "NULL 被读成了别的值";
            }
        }
        EXPECT_EQ(readRows, kParameterizedStreamingRowCount);

        // 读完即收口：同一连接接着执行别的语句
        const std::unique_ptr<DatabaseResult> afterDrain = connection.execute("SELECT 1");
        ASSERT_NE(afterDrain, nullptr) << connection.lastError();
    }

    /**
     * @brief 流在途封锁连接：没读完之前三个执行入口都在发送之前拒，读完（或析构）后恢复
     */
    TEST_F(MySqlIntegrationTest, StreamingResultHoldsTheConnectionUntilDrainedOrDisposed)
    {
        ASSERT_TRUE(prepareTable(kParameterizedStreamingHoldTableName, kParameterizedStreamingColumns)) << m_lastSetupError;

        MySqlConnection connection(configuration());
        ASSERT_TRUE(connection.connect()) << connection.lastError();
        ASSERT_TRUE(seedParameterizedStreamingRows(connection, kParameterizedStreamingHoldTableName, "x")) << connection.lastError();

        {
            const std::unique_ptr<DatabaseResult> stream = connection.executeStreaming(
                    "SELECT `id` FROM " + quote(kParameterizedStreamingHoldTableName) + " WHERE `id` >= ? ORDER BY `id`", std::vector<DatabaseValue>{std::int64_t{1}});
            ASSERT_NE(stream, nullptr) << connection.lastError();
            ASSERT_TRUE(stream->next());

            EXPECT_EQ(connection.execute("SELECT 1"), nullptr) << "流没读完时又发了一条语句";
            EXPECT_NE(connection.lastError().find("未消费完"), std::string::npos) << connection.lastError();
            EXPECT_EQ(connection.execute("SELECT ?", std::vector<DatabaseValue>{std::int64_t{1}}), nullptr);
            EXPECT_NE(connection.lastError().find("未消费完"), std::string::npos) << connection.lastError();
            EXPECT_EQ(connection.executeStreaming("SELECT ?", std::vector<DatabaseValue>{std::int64_t{1}}), nullptr) << "带参流式入口没被在途流拦住";
            EXPECT_NE(connection.lastError().find("未消费完"), std::string::npos) << connection.lastError();
        } // 析构 = free_result 吃掉剩余回复流

        const std::unique_ptr<DatabaseResult> afterDisposal = connection.execute("SELECT 1");
        ASSERT_NE(afterDisposal, nullptr) << connection.lastError();
        EXPECT_TRUE(afterDisposal->next());
    }

    /**
     * @brief 中途丢弃带参流后连接仍可用且下一条结果新鲜：预取窗里多读来的行要被吞干净
     */
    TEST_F(MySqlIntegrationTest, DiscardingAParameterizedStreamMidwayDrainsThePrefetchWindow)
    {
        ASSERT_TRUE(prepareTable(kParameterizedStreamingDiscardTableName, kParameterizedStreamingColumns)) << m_lastSetupError;

        MySqlConnection connection(configuration());
        ASSERT_TRUE(connection.connect()) << connection.lastError();
        ASSERT_TRUE(seedParameterizedStreamingRows(connection, kParameterizedStreamingDiscardTableName, "x")) << connection.lastError();

        const std::string selectStatement = "SELECT `id` FROM " + quote(kParameterizedStreamingDiscardTableName) + " WHERE `id` >= ? ORDER BY `id`";
        {
            const std::unique_ptr<DatabaseResult> stream = connection.executeStreaming(selectStatement, std::vector<DatabaseValue>{std::int64_t{1}});
            ASSERT_NE(stream, nullptr) << connection.lastError();
            ASSERT_TRUE(stream->next()); // 只读一行就收手
        }

        // 再来一遍并读全：预取窗残留没有串进下一条结果（行数精确、首行仍是第一行）
        const std::unique_ptr<DatabaseResult> secondStream = connection.executeStreaming(selectStatement, std::vector<DatabaseValue>{std::int64_t{1}});
        ASSERT_NE(secondStream, nullptr) << connection.lastError();
        std::size_t count = 0;
        while (secondStream->next())
        {
            ++count;
            EXPECT_EQ(std::get<std::int64_t>(secondStream->getValue("id")), static_cast<std::int64_t>(count));
        }
        EXPECT_EQ(count, kParameterizedStreamingRowCount);
    }

    /**
     * @brief 写语句走带参流式入口：给出写回执（0 行 0 列 + 影响行数），不把连接卡在流态
     */
    TEST_F(MySqlIntegrationTest, StreamingEntryHandlesParameterizedWritesAsReceipts)
    {
        ASSERT_TRUE(prepareTable(kParameterizedStreamingWriteTableName, kParameterizedStreamingColumns)) << m_lastSetupError;

        MySqlConnection connection(configuration());
        ASSERT_TRUE(connection.connect()) << connection.lastError();
        ASSERT_TRUE(seedParameterizedStreamingRows(connection, kParameterizedStreamingWriteTableName, "x")) << connection.lastError();

        const std::unique_ptr<DatabaseResult> receipt = connection.executeStreaming("UPDATE " + quote(kParameterizedStreamingWriteTableName) + " SET `label` = ? WHERE `id` = ?",
                                                                                    std::vector<DatabaseValue>{std::string("renamed"), std::int64_t{3}});
        ASSERT_NE(receipt, nullptr) << connection.lastError();
        EXPECT_EQ(receipt->rowCount(), 0U);
        EXPECT_TRUE(receipt->isEmpty());
        EXPECT_EQ(receipt->affectedRowCount(), 1);

        // 写回执不是流：连接立刻可用
        const std::unique_ptr<DatabaseResult> followUp = connection.execute("SELECT 1");
        ASSERT_NE(followUp, nullptr) << connection.lastError();
        EXPECT_TRUE(followUp->next());
    }

    /**
     * @brief 借出前探针问的是服务端：被 KILL 掉的会话状态读起来还「连着」，探针要判死
     * @details 与 Redis 那侧 `ProbeAliveAsksTheServerAndNotTheLocalFlag` 同形——同一格在两个驱动上
     *          都要有人钉。`isConnected()` 按本仓约定只读本端标志（见其注释：刻意不发 mysql_ping），
     *          服务端单方面杀掉会话时它照读成「已连接」，池不开探针就把这条死人交出去。故障注入走
     *          服务端而不是本层：从另一条连接发 `KILL <线程号>`，手法取自
     *          `StreamingNextReportsBrokenLinkInsteadOfEndOfRows`。
     * @note 证伪：把 probeAlive() 退回基类默认（只读 isConnected()），「探针判死」那条当场红；
     *       把 mysql_ping 的失败原因丢掉（不回 false 或不记错误），后两条红。
     */
    TEST_F(MySqlIntegrationTest, ProbeAliveTellsAKilledSessionApartFromALiveOne)
    {
        MySqlConnection victim(configuration());
        ASSERT_TRUE(victim.connect()) << victim.lastError();
        EXPECT_TRUE(victim.probeAlive()) << victim.lastError();

        const std::unique_ptr<DatabaseResult> identity = victim.execute("SELECT CONNECTION_ID()");
        ASSERT_NE(identity, nullptr) << victim.lastError();
        ASSERT_TRUE(identity->next());
        const std::int64_t victimThreadId = std::get<std::int64_t>(identity->getValue(0));

        MySqlConnection executioner(configuration());
        ASSERT_TRUE(executioner.connect()) << executioner.lastError();
        const std::string killStatement = "KILL " + std::to_string(victimThreadId);
        ASSERT_NE(executioner.execute(killStatement), nullptr) << executioner.lastError();
        executioner.disconnect();

        // 杀掉之后本端还没碰过链路，因此状态读起来仍是「已连接」——这一条是下一条判据的前提
        ASSERT_TRUE(victim.isConnected()) << "探针还没发，本端标志已经先转假，后面那条判据就测不到「死人」";
        EXPECT_FALSE(victim.probeAlive()) << "服务端已经杀掉这条会话，探针却照着状态位放行";
        EXPECT_NE(victim.lastError().find("借出前的连接探针"), std::string::npos) << victim.lastError();

        // 这一族失败码刻意不在建连重试表里：它说的是「一条已发出的语句中途断了」，写可能已经生效
        EXPECT_FALSE(isTransientConnectFailure(victim)) << victim.lastError();
    }

    /**
     * @brief 真机上钉住乐观锁的「两个会话同时改同一行」：后写的拿到冲突，先写的改动没被抹掉
     * @details 进程内替身穿不出真服务端的 MVCC 语义（SQLite 那条用的是文件库，MySQL 这条走的是真正的两条
     *          会话连接）。两个会话各自读出行（版本都是 0），会话一先写成功，会话二拿过期版本再写——必须抛
     *          OptimisticLockException，且会话一写进去的值原样还在。
     * @note 与 InsertConflict 那三档正交：那一档管 INSERT 撞唯一键，本档管 UPDATE 条件匹配不上；这条用例里
     *          没有任何唯一键冲突，唯一的失败来源就是版本条件
     */
    TEST_F(MySqlIntegrationTest, OptimisticLockRejectsTheStaleWriteFromASecondSession)
    {
        ASSERT_TRUE(prepareTable(kVersionedLockTableName, kVersionedLockColumns)) << m_lastSetupError;

        std::unique_ptr<ConnectionPool>   pool = makePool(2);
        OrmQuery<IntegrationVersionedRow> firstSession(*pool);
        OrmQuery<IntegrationVersionedRow> secondSession(*pool);

        ASSERT_EQ(firstSession.insert(IntegrationVersionedRow{.id = 1, .name = "原值", .version = 0}), 1);

        const std::optional<IntegrationVersionedRow> firstView  = firstSession.where(Column(&IntegrationVersionedRow::id, "id") == std::int64_t{1}).first();
        const std::optional<IntegrationVersionedRow> secondView = secondSession.where(Column(&IntegrationVersionedRow::id, "id") == std::int64_t{1}).first();
        ASSERT_HAS_VALUE(firstView);
        ASSERT_HAS_VALUE(secondView);
        ASSERT_EQ(firstView->version, 0);
        ASSERT_EQ(secondView->version, 0);

        IntegrationVersionedRow firstRow = *firstView;
        firstRow.name                    = "会话一写的";
        EXPECT_EQ(firstSession.update(firstRow), 1) << "第一个写者不该失败";

        IntegrationVersionedRow secondRow = *secondView;
        secondRow.name                    = "会话二写的";
        try
        {
            static_cast<void>(secondSession.update(secondRow));
            FAIL() << "会话二用过期版本写成功了：会话一的改动已经被静默覆盖";
        } catch (const OptimisticLockException &error)
        {
            const std::string message = error.what();
            EXPECT_NE(message.find(kVersionedLockTableName), std::string::npos) << "冲突消息没点出表名：" << message;
            EXPECT_NE(message.find("version"), std::string::npos) << "冲突消息没点出版本列：" << message;
            EXPECT_NE(message.find("期望值 0"), std::string::npos) << "冲突消息没点出期望的版本值：" << message;
        }

        const std::optional<IntegrationVersionedRow> after = OrmQuery<IntegrationVersionedRow>(*pool).where(Column(&IntegrationVersionedRow::id, "id") == std::int64_t{1}).first();
        ASSERT_HAS_VALUE(after);
        EXPECT_EQ(after->name, "会话一写的") << "先写的那份数据被覆盖了";
        EXPECT_EQ(after->version, 1) << "成功的这次没有把版本加一（MySQL 侧只统计真变了的行，加一必须由语句本身完成）";
    }


    /**
     * @brief 真机上钉住「应用 → 幂等 → 回退 → 再应用」这一整圈（MySQL 侧）
     * @details 与 SQLite 那一组同一份判据，换到真服务端：应用把表建出来并记账；第二次调用一条都不
     *          应用；回退把表撤掉并把记账一起删；再应用把结构建回来。MySQL 的 DDL 隐式提交，因此
     *          「一条一笔事务」在这里测不出回滚语义（那一格由 SQLite 侧钉），本用例只覆盖成功的往返。
     *
     * @note 迁移表由本用例自己清理：它是库级共享对象，留着会跟着进下一个用例的现场
     */
    TEST_F(MySqlIntegrationTest, VersionedMigrationAppliesRollsBackAndReapplies)
    {
        // 清理上一次跑留下的迁移表（断在半路时它可能还在），这一次从干净状态开始
        {
            MySqlConnection cleanup(m_configuration);
            ASSERT_TRUE(cleanup.connect()) << cleanup.lastError();
            static_cast<void>(cleanup.execute("DROP TABLE IF EXISTS " + quote(kVersionedTableName)));
            dropMigrationLedgerTables(cleanup);
        }
        // 迁移会自己建这张表，因此只登记表名给 TearDown（不要先 prepareTable()，那样测的就不是迁移了）
        m_preparedTableName = std::string(kVersionedTableName);

        std::unique_ptr<ConnectionPool> pool = makePool(1);

        const std::shared_ptr<AsynGyanis::Database::SqlDialect> dialect = Queryable::SchemaMigrator::dialectOf(*pool);
        ASSERT_NE(dialect, nullptr);

        const std::vector<Queryable::SchemaMigrator::MigrationStep> steps{
                Queryable::SchemaMigrator::MigrationStep{
                        .name           = "0001-create-migrated",
                        .upStatements   = {Queryable::SchemaMigrator::createTableStatement<IntegrationVersionedRow>(*dialect)},
                        .downStatements = {Queryable::SchemaMigrator::dropTableStatement<IntegrationVersionedRow>(*dialect)},
                },
        };

        std::size_t applied = 0;
        std::string error;
        ASSERT_TRUE(Queryable::SchemaMigrator::migrate(*pool, steps, &applied, &error)) << error;
        EXPECT_EQ(applied, 1U);
        EXPECT_TRUE(Queryable::SchemaMigrator::tableExists<IntegrationVersionedRow>(*pool)) << "迁移没把表建出来";

        // 幂等
        std::size_t appliedAgain = 0;
        ASSERT_TRUE(Queryable::SchemaMigrator::migrate(*pool, steps, &appliedAgain, &error)) << error;
        EXPECT_EQ(appliedAgain, 0U) << "重复应用同一迁移";

        // 回退：表消失、记账清空
        std::size_t rolledBack = 0;
        ASSERT_TRUE(Queryable::SchemaMigrator::rollbackLast(*pool, steps, 1, &rolledBack, &error)) << error;
        EXPECT_EQ(rolledBack, 1U);
        EXPECT_FALSE(Queryable::SchemaMigrator::tableExists<IntegrationVersionedRow>(*pool)) << "回退没把表撤掉";
        std::vector<std::string> recorded;
        ASSERT_TRUE(Queryable::SchemaMigrator::appliedMigrations(*pool, &recorded, &error)) << error;
        EXPECT_TRUE(recorded.empty()) << "记账没跟着回退一起删";

        // 再应用：往返闭合
        std::size_t reapplied = 0;
        ASSERT_TRUE(Queryable::SchemaMigrator::migrate(*pool, steps, &reapplied, &error)) << error;
        EXPECT_EQ(reapplied, 1U);
        EXPECT_TRUE(Queryable::SchemaMigrator::tableExists<IntegrationVersionedRow>(*pool)) << "回退之后重新应用没把结构建回来";

        // 收尾：迁移表是库级共享对象，本用例自己清掉（表由 TearDown 管）
        MySqlConnection cleanup(m_configuration);
        ASSERT_TRUE(cleanup.connect()) << cleanup.lastError();
        dropMigrationLedgerTables(cleanup);
    }

    /**
     * @brief 真机上钉住迁移的跨实例互斥：两个连接池同时 migrate，每一步只应用一次
     *
     * @details 两个池各持一条连接（上限 1），并发调用 `migrate()`。`GET_LOCK` 让其中一个先跑完，
     *          另一个等锁后读到最新记账、一步都不再应用。判据：两个调用都成功、两个实例的
     *          appliedCount 之和等于步骤数、台账里每个名字只有一行、两张表都真的建出来。
     *          把取锁那一步去掉，两个实例会同时读到空台账并各应用一遍，第二个的记账 INSERT
     *          撞主键失败——本用例当场红。
     */
    TEST_F(MySqlIntegrationTest, ConcurrentMigrationsApplyEachStepExactlyOnce)
    {
        {
            MySqlConnection cleanup(m_configuration);
            ASSERT_TRUE(cleanup.connect()) << cleanup.lastError();
            static_cast<void>(cleanup.execute("DROP TABLE IF EXISTS " + quote(kConcurrentMigrationTableOne)));
            static_cast<void>(cleanup.execute("DROP TABLE IF EXISTS " + quote(kConcurrentMigrationTableTwo)));
            dropMigrationLedgerTables(cleanup);
        }

        const std::unique_ptr<ConnectionPool> firstPool  = makePool(1);
        const std::unique_ptr<ConnectionPool> secondPool = makePool(1);

        const std::vector<Queryable::SchemaMigrator::MigrationStep> steps{
                Queryable::SchemaMigrator::MigrationStep{
                        .name           = "0001-concurrent-a",
                        .upStatements   = {SqlStatement{.sql = "CREATE TABLE " + quote(kConcurrentMigrationTableOne) + " (`id` BIGINT PRIMARY KEY)"}},
                        .downStatements = {SqlStatement{.sql = "DROP TABLE IF EXISTS " + quote(kConcurrentMigrationTableOne)}},
                },
                Queryable::SchemaMigrator::MigrationStep{
                        .name           = "0002-concurrent-b",
                        .upStatements   = {SqlStatement{.sql = "CREATE TABLE " + quote(kConcurrentMigrationTableTwo) + " (`id` BIGINT PRIMARY KEY)"}},
                        .downStatements = {SqlStatement{.sql = "DROP TABLE IF EXISTS " + quote(kConcurrentMigrationTableTwo)}},
                },
        };

        std::atomic<int>           readyCount{0};
        std::atomic<bool>          startGate{false};
        std::array<bool, 2>        succeeded{};
        std::array<std::string, 2> errors;
        std::array<std::size_t, 2> appliedCounts{};

        const auto runMigration = [&](const std::size_t index, ConnectionPool &pool)
        {
            readyCount.fetch_add(1, std::memory_order_release);
            while (!startGate.load(std::memory_order_acquire))
            {
                std::this_thread::yield();
            }
            succeeded[index] = Queryable::SchemaMigrator::migrate(pool, steps, &appliedCounts[index], &errors[index]);
        };

        std::thread firstThread(runMigration, std::size_t{0}, std::ref(*firstPool));
        std::thread secondThread(runMigration, std::size_t{1}, std::ref(*secondPool));
        while (readyCount.load(std::memory_order_acquire) < 2)
        {
            std::this_thread::yield();
        }
        startGate.store(true, std::memory_order_release);
        firstThread.join();
        secondThread.join();

        EXPECT_TRUE(succeeded[0]) << "实例一迁移失败：" << errors[0];
        EXPECT_TRUE(succeeded[1]) << "实例二迁移失败：" << errors[1];
        EXPECT_EQ(appliedCounts[0] + appliedCounts[1], 2U) << "同一步被两个实例各应用了一次";

        std::string              error;
        std::vector<std::string> recorded;
        ASSERT_TRUE(Queryable::SchemaMigrator::appliedMigrations(*firstPool, &recorded, &error)) << error;
        ASSERT_EQ(recorded.size(), 2U) << "台账里的步数不对";
        EXPECT_EQ(std::count(recorded.begin(), recorded.end(), "0001-concurrent-a"), 1) << "第一步被记了不止一行";
        EXPECT_EQ(std::count(recorded.begin(), recorded.end(), "0002-concurrent-b"), 1) << "第二步被记了不止一行";

        MySqlConnection verification(m_configuration);
        ASSERT_TRUE(verification.connect()) << verification.lastError();
        for (const std::string_view tableName: {kConcurrentMigrationTableOne, kConcurrentMigrationTableTwo})
        {
            const std::unique_ptr<DatabaseResult> result = verification.execute("SELECT COUNT(*) FROM " + quote(tableName));
            EXPECT_NE(result, nullptr) << "表 " << tableName << " 不存在：" << verification.lastError();
        }

        // 库级共享对象：本用例自己清掉（两张表 + 台账）
        static_cast<void>(verification.execute("DROP TABLE IF EXISTS " + quote(kConcurrentMigrationTableOne)));
        static_cast<void>(verification.execute("DROP TABLE IF EXISTS " + quote(kConcurrentMigrationTableTwo)));
        dropMigrationLedgerTables(verification);
    }

    /**
     * @brief 真机上钉住种子数据的幂等：连跑两轮，第二轮一行都不新增
     * @details 与 SQLite 那条同一份判据，换到真服务端——MySQL 侧的关键差异是
     *          「`INSERT IGNORE` 的影响行数不含被跳过的行」这条取值语义，计数判据因此必须真机验
     * @note 池上限为 1：迁移与种子各自要借连接，握着不放就是死等（同一条纪律）
     */
    TEST_F(MySqlIntegrationTest, SeedingIsIdempotentOnTheRealServer)
    {
        {
            MySqlConnection cleanup(m_configuration);
            ASSERT_TRUE(cleanup.connect()) << cleanup.lastError();
            static_cast<void>(cleanup.execute("DROP TABLE IF EXISTS " + quote(kSeedTableName)));
            dropMigrationLedgerTables(cleanup);
        }
        m_preparedTableName = std::string(kSeedTableName);

        std::unique_ptr<ConnectionPool> pool = makePool(1);

        const std::shared_ptr<AsynGyanis::Database::SqlDialect> dialect = Queryable::SchemaMigrator::dialectOf(*pool);
        ASSERT_NE(dialect, nullptr);

        // 一个部署步骤的形状：迁移建表 → 种子落数据
        const std::vector<Queryable::SchemaMigrator::MigrationStep> steps{
                Queryable::SchemaMigrator::MigrationStep{
                        .name           = "0001-create-seed",
                        .upStatements   = {Queryable::SchemaMigrator::createTableStatement<IntegrationSeedRow>(*dialect)},
                        .downStatements = {Queryable::SchemaMigrator::dropTableStatement<IntegrationSeedRow>(*dialect)},
                },
        };
        std::string error;
        ASSERT_TRUE(Queryable::SchemaMigrator::migrate(*pool, steps, nullptr, &error)) << error;

        const std::vector<IntegrationSeedRow> seedRows = {
                IntegrationSeedRow{.id = 1, .name = "真机种子一"},
                IntegrationSeedRow{.id = 2, .name = "真机种子二"},
        };

        std::size_t inserted = 0;
        ASSERT_TRUE(Queryable::SchemaMigrator::seed(*pool, seedRows, &inserted, &error)) << error;
        EXPECT_EQ(inserted, 2U) << "第一轮的新增行数不对";

        std::size_t insertedAgain = 0;
        ASSERT_TRUE(Queryable::SchemaMigrator::seed(*pool, seedRows, &insertedAgain, &error)) << error;
        EXPECT_EQ(insertedAgain, 0U) << "重复落种子数据产生了新行（MySQL 的 IGNORE 影响行数语义？）";

        const std::vector<IntegrationSeedRow> rows = OrmQuery<IntegrationSeedRow>(*pool).orderBy(asc("id")).toList();
        ASSERT_EQ(rows.size(), 2U) << "重复落种子数据让行数变了";
        EXPECT_EQ(rows[0].name, "真机种子一");
        EXPECT_EQ(rows[1].name, "真机种子二");

        // 收尾：迁移表是库级共享对象，本用例自己清掉（种子表由 TearDown 管）
        MySqlConnection cleanup(m_configuration);
        ASSERT_TRUE(cleanup.connect()) << cleanup.lastError();
        dropMigrationLedgerTables(cleanup);
    }

    /**
     * @brief 真机上钉住关系装载的两个方向（多对一 + 一对多，一条 IN 查询各补取一次）
     * @details 与 SQLite 那一组同一份判据，换到真服务端：`IN (…)` 的参数绑定、分组键的取值、
     *          以及「对端不存在时留空」在 MySQL 的取值映射下同样成立。三张表都由本用例自建自清
     * @note 池上限为 1：这顺带把「补取必须在外层连接释放之后」这条纪律在真机上也压了一遍——
     *       握着取数连接去开第二条查询会等满借用超时
     */
    TEST_F(MySqlIntegrationTest, RelationLoadingWorksOnTheRealServer)
    {
        // 上一次跑断在半路时可能留下这三张表：先清干净再建（这三张表之间没有外键约束，顺序无所谓）
        {
            MySqlConnection cleanup(m_configuration);
            ASSERT_TRUE(cleanup.connect()) << cleanup.lastError();
            static_cast<void>(cleanup.execute("DROP TABLE IF EXISTS " + quote(kRelationCommentTableName)));
            static_cast<void>(cleanup.execute("DROP TABLE IF EXISTS " + quote(kRelationPostTableName)));
            static_cast<void>(cleanup.execute("DROP TABLE IF EXISTS " + quote(kRelationAuthorTableName)));
        }
        m_preparedTableName = std::string(kRelationPostTableName);

        std::unique_ptr<ConnectionPool> pool = makePool(1);
        {
            MySqlConnection ddl(m_configuration);
            ASSERT_TRUE(ddl.connect()) << ddl.lastError();
            ASSERT_NE(ddl.execute("CREATE TABLE " + quote(kRelationAuthorTableName) + " (`id` BIGINT PRIMARY KEY, `name` VARCHAR(191) NOT NULL)"), nullptr) << ddl.lastError();
            ASSERT_NE(ddl.execute("CREATE TABLE " + quote(kRelationPostTableName) + " (`id` BIGINT PRIMARY KEY, `title` VARCHAR(191) NOT NULL, `author_id` BIGINT NOT NULL)"),
                      nullptr)
                    << ddl.lastError();
            ASSERT_NE(ddl.execute("CREATE TABLE " + quote(kRelationCommentTableName) + " (`id` BIGINT PRIMARY KEY, `post_id` BIGINT NOT NULL, `text` VARCHAR(191) NOT NULL)"),
                      nullptr)
                    << ddl.lastError();
        }

        {
            OrmQuery<IntegrationRelationAuthor> authors(*pool);
            ASSERT_EQ(authors.insert(IntegrationRelationAuthor{.id = 1, .name = "真机作者一"}), 1);
            ASSERT_EQ(authors.insert(IntegrationRelationAuthor{.id = 2, .name = "真机作者二"}), 1);

            OrmQuery<IntegrationRelationPost> posts(*pool);
            ASSERT_EQ(posts.insert(IntegrationRelationPost{.id = 10, .title = "真机第一篇", .authorId = 1}), 1);
            ASSERT_EQ(posts.insert(IntegrationRelationPost{.id = 11, .title = "真机第二篇", .authorId = 2}), 1);
            ASSERT_EQ(posts.insert(IntegrationRelationPost{.id = 12, .title = "真机孤儿篇", .authorId = 999}), 1);

            OrmQuery<IntegrationRelationComment> comments(*pool);
            ASSERT_EQ(comments.insert(IntegrationRelationComment{.id = 100, .postId = 10, .text = "真机第一评"}), 1);
            ASSERT_EQ(comments.insert(IntegrationRelationComment{.id = 101, .postId = 10, .text = "真机第二评"}), 1);
        }

        // 多对一：命中的挂对、命不中的留空
        const std::vector<IntegrationRelationPost> posts = OrmQuery<IntegrationRelationPost>(*pool).orderBy(asc("id")).then(&IntegrationRelationPost::author).toList();
        ASSERT_EQ(posts.size(), 3U);
        ASSERT_TRUE(posts[0].author.has_value());
        EXPECT_EQ(posts[0].author->name, "真机作者一") << "第一条帖子挂错了作者";
        ASSERT_TRUE(posts[1].author.has_value());
        EXPECT_EQ(posts[1].author->name, "真机作者二") << "两条帖子挂成了同一个作者";
        EXPECT_FALSE(posts[2].author.has_value()) << "对端不存在却挂上了一行";

        // 一对多：按外键分组，没有子行的留空列表
        const std::vector<IntegrationRelationPost> withComments = OrmQuery<IntegrationRelationPost>(*pool).orderBy(asc("id")).then(&IntegrationRelationPost::comments).toList();
        ASSERT_EQ(withComments.size(), 3U);
        ASSERT_EQ(withComments[0].comments.size(), 2U) << "第一条帖子的评论数不对";
        EXPECT_EQ(withComments[0].comments[0].text, "真机第一评");
        ASSERT_EQ(withComments[1].comments.size(), 0U) << "第二条帖子没有评论（分组键错位会把别家的挂上来）";
        EXPECT_TRUE(withComments[2].comments.empty());

        // 收尾：三张表都清掉（TearDown 只会 DROP 登记的那一张）
        MySqlConnection cleanup(m_configuration);
        ASSERT_TRUE(cleanup.connect()) << cleanup.lastError();
        static_cast<void>(cleanup.execute("DROP TABLE IF EXISTS " + quote(kRelationCommentTableName)));
        static_cast<void>(cleanup.execute("DROP TABLE IF EXISTS " + quote(kRelationAuthorTableName)));
    }

    /**
     * @brief 钉住 include（一次 LEFT JOIN）在真服务端上的两个方向
     * @details 与 then() 那条真机用例同一份数据形状，换的是取数方式：别名投影
     *          （`r0`.`id` AS `r0__id`）与折叠重复父行都在 MySQL 的取值映射下成立。
     *          三张表用独立表名（Asyn_Mysql_Inc*）：ctest 按进程并行跑用例，与 then 用例共表
     *          会在对方 DROP/CREATE 的窗口里读到「表不存在」——并发那一轮两条都红过
     * @note 池上限为 1：include 自始至终只用一条连接，握着它也不会再开第二条查询
     */
    TEST_F(MySqlIntegrationTest, IncludeLoadsBothDirectionsOnTheRealServer)
    {
        {
            MySqlConnection cleanup(m_configuration);
            ASSERT_TRUE(cleanup.connect()) << cleanup.lastError();
            static_cast<void>(cleanup.execute("DROP TABLE IF EXISTS " + quote(kIncludeCommentTableName)));
            static_cast<void>(cleanup.execute("DROP TABLE IF EXISTS " + quote(kIncludePostTableName)));
            static_cast<void>(cleanup.execute("DROP TABLE IF EXISTS " + quote(kIncludeAuthorTableName)));
        }
        m_preparedTableName = std::string(kIncludePostTableName);

        std::unique_ptr<ConnectionPool> pool = makePool(1);
        {
            MySqlConnection ddl(m_configuration);
            ASSERT_TRUE(ddl.connect()) << ddl.lastError();
            ASSERT_NE(ddl.execute("CREATE TABLE " + quote(kIncludeAuthorTableName) + " (`id` BIGINT PRIMARY KEY, `name` VARCHAR(191) NOT NULL)"), nullptr) << ddl.lastError();
            ASSERT_NE(ddl.execute("CREATE TABLE " + quote(kIncludePostTableName) + " (`id` BIGINT PRIMARY KEY, `title` VARCHAR(191) NOT NULL, `author_id` BIGINT NOT NULL)"),
                      nullptr)
                    << ddl.lastError();
            ASSERT_NE(ddl.execute("CREATE TABLE " + quote(kIncludeCommentTableName) + " (`id` BIGINT PRIMARY KEY, `post_id` BIGINT NOT NULL, `text` VARCHAR(191) NOT NULL)"),
                      nullptr)
                    << ddl.lastError();
        }

        {
            OrmQuery<IntegrationIncludeAuthor> authors(*pool);
            ASSERT_EQ(authors.insert(IntegrationIncludeAuthor{.id = 1, .name = "真机作者一"}), 1);
            ASSERT_EQ(authors.insert(IntegrationIncludeAuthor{.id = 2, .name = "真机作者二"}), 1);

            OrmQuery<IntegrationIncludePost> posts(*pool);
            ASSERT_EQ(posts.insert(IntegrationIncludePost{.id = 10, .title = "真机第一篇", .authorId = 1}), 1);
            ASSERT_EQ(posts.insert(IntegrationIncludePost{.id = 11, .title = "真机第二篇", .authorId = 2}), 1);
            ASSERT_EQ(posts.insert(IntegrationIncludePost{.id = 12, .title = "真机孤儿篇", .authorId = 999}), 1);

            OrmQuery<IntegrationIncludeComment> comments(*pool);
            ASSERT_EQ(comments.insert(IntegrationIncludeComment{.id = 100, .postId = 10, .text = "真机第一评"}), 1);
            ASSERT_EQ(comments.insert(IntegrationIncludeComment{.id = 101, .postId = 10, .text = "真机第二评"}), 1);
        }

        // 查询树形状：两条 include 各一条 JOIN + 各自的别名投影（引用字符的渲染由方言测试钉；
        // 这里是「走的是 JOIN 而不是补取」那条判据在真机侧的对照）
        const std::string sql = OrmQuery<IntegrationIncludePost>(*pool).include(&IntegrationIncludePost::author).include(&IntegrationIncludePost::comments).toSql();
        EXPECT_NE(sql.find("LEFT JOIN " + std::string(kIncludeAuthorTableName) + " AS r0"), std::string::npos) << sql;
        EXPECT_NE(sql.find("r1.text AS r1__text"), std::string::npos) << sql;

        // 两个方向一起：多对一挂对/留空，一对多折叠回父行
        const std::vector<IntegrationIncludePost> posts =
                OrmQuery<IntegrationIncludePost>(*pool).orderBy(asc("id")).include(&IntegrationIncludePost::author).include(&IntegrationIncludePost::comments).toList();
        ASSERT_EQ(posts.size(), 3U) << "一对多没有折叠：父行被子行乘开了";
        ASSERT_TRUE(posts[0].author.has_value());
        EXPECT_EQ(posts[0].author->name, "真机作者一") << "第一条帖子挂错了作者";
        // 子行的返回顺序由服务端定（本仓没有子行排序的声明口）：按文本集合比对，不按位置取元素
        ASSERT_EQ(posts[0].comments.size(), 2U) << "第一条帖子的评论数不对";
        std::set<std::string> firstPostTexts;
        for (const IntegrationIncludeComment &comment: posts[0].comments)
        {
            firstPostTexts.insert(comment.text);
        }
        const std::set<std::string> expectedTexts = {"真机第一评", "真机第二评"};
        EXPECT_EQ(firstPostTexts, expectedTexts) << "第一条帖子的评论集合不对";
        ASSERT_TRUE(posts[1].author.has_value());
        EXPECT_EQ(posts[1].author->name, "真机作者二");
        EXPECT_TRUE(posts[1].comments.empty()) << "第二条帖子没有评论（分组键错位会把别家的挂上来）";
        EXPECT_FALSE(posts[2].author.has_value()) << "对端不存在却挂上了一行";
        EXPECT_TRUE(posts[2].comments.empty());

        // 收尾：三张表都清掉（TearDown 只会 DROP 登记的那一张）
        MySqlConnection cleanup(m_configuration);
        ASSERT_TRUE(cleanup.connect()) << cleanup.lastError();
        static_cast<void>(cleanup.execute("DROP TABLE IF EXISTS " + quote(kIncludeCommentTableName)));
        static_cast<void>(cleanup.execute("DROP TABLE IF EXISTS " + quote(kIncludePostTableName)));
        static_cast<void>(cleanup.execute("DROP TABLE IF EXISTS " + quote(kIncludeAuthorTableName)));
    }

    /**
     * @brief 钉住两个日期时间在真实 MySQL 上往返同解，且会话时区不参与这件事
     *
     * @details 本映射把 UTC 瞬时存成 DATETIME(6) 的 UTC 字面量（选型理由见 MySqlDialect::columnTypeName）。
     *          这一条把那个理由变成读数：成员经 ORM 写入、把会话 time_zone 挪到 +05:30 之后再读回来，
     *          瞬时与历法读数都必须一个字节都不动。
     * @note 下一格负责证明「换作 TIMESTAMP(6) 就会动」——那才是我们不用它的理由。两格合起来才说清
     *       「不是没考虑时区，是知道哪一种会被会话改写、所以选了不会的那一种」。
     * @note 收尾必须把会话时区改回 UTC：`SET time_zone` 是会话级的，而本驱动的会话账本只记
     *       USE／SET NAMES／max_execution_time 三格（见 MySqlConnection::noteSessionScopedStatement），
     *       不改回去就会把 +05:30 随这条连接还给连接池，下一个借用者读到的是别的时区。
     */
    TEST_F(MySqlIntegrationTest, TemporalMembersKeepTheirValuesAcrossSessionTimeZoneChange)
    {
        m_preparedTableName = std::string(kTemporalTableName);

        std::string errorText;
        ASSERT_TRUE(SchemaMigrator::dropTable<IntegrationTemporalRow>(*makePool(1), true, &errorText)) << errorText;
        std::unique_ptr<ConnectionPool> pool = makePool(2);
        ASSERT_TRUE(SchemaMigrator::createTable<IntegrationTemporalRow>(*pool, true, &errorText)) << errorText;

        // 2026-10-18 是 1970-01-01 之后第 20744 天，2026-03-01 是第 20513 天（期望值按公历直接写）
        const AsynGyanis::Database::Timestamp     bookedAt{std::chrono::days{20744} + std::chrono::hours{3} + std::chrono::minutes{50} + std::chrono::seconds{30} +
                                                           std::chrono::microseconds{123456}};
        const AsynGyanis::Database::LocalDateTime localAt{std::chrono::days{20513} + std::chrono::hours{2} + std::chrono::minutes{30} + std::chrono::microseconds{500000}};
        ASSERT_EQ(1, OrmQuery<IntegrationTemporalRow>(*pool).insert(IntegrationTemporalRow{.id = 1, .bookedAt = bookedAt, .localAt = localAt}));

        {
            PooledConnection connection = pool->acquire();
            ASSERT_TRUE(connection);
            ASSERT_TRUE(connection->execute("SET time_zone = '+05:30'") != nullptr) << connection->lastError();
            // 非空判据：会话确实改了，否则「值没变」这条绿是白给的
            const std::unique_ptr<DatabaseResult> zoneResult = connection->execute("SELECT @@session.time_zone");
            ASSERT_TRUE(zoneResult != nullptr) << connection->lastError();
            ASSERT_TRUE(zoneResult->next());
            EXPECT_EQ(std::get<std::string>(zoneResult->getValue(0)), "+05:30");
        }

        const std::optional<IntegrationTemporalRow> readBack = OrmQuery<IntegrationTemporalRow>(*pool).first();
        ASSERT_HAS_VALUE(readBack) << "日期时间行读不回来";
        EXPECT_EQ(readBack->bookedAt, bookedAt) << "DATETIME(6) 里的 UTC 字面量被会话时区改写了";
        EXPECT_EQ(readBack->localAt, localAt) << "墙上时间被会话时区改写了";

        {
            PooledConnection connection = pool->acquire();
            ASSERT_TRUE(connection);
            ASSERT_TRUE(connection->execute("SET time_zone = '+00:00'") != nullptr) << connection->lastError();
        }
        ASSERT_TRUE(SchemaMigrator::dropTable<IntegrationTemporalRow>(*pool, true, &errorText)) << errorText;
    }

    /**
     * @brief 钉住 TIMESTAMP(6) 会被会话时区重新渲染 —— 本映射不选它的实测理由
     * @details 同一份字面读数 '2026-10-18 03:50:30.123456' 在会话还是 UTC 时分别写进
     *          DATETIME(6) 与 TIMESTAMP(6) 两列；把会话挪到 +05:30 之后按文本读回：
     *          DATETIME 那列一字不变，TIMESTAMP 那列变成 09:20:30.123456（服务端按新时区换算过，
     *          而交回的文本不带任何偏移标记）。这就是「本驱动不拥有会话时区参数，
     *          所以不能把瞬时交给 TIMESTAMP」这条判断的证据，不是注释里的说法。
     */
    TEST_F(MySqlIntegrationTest, TimestampColumnIsRewrittenBySessionTimeZoneWhileDateTimeIsNot)
    {
        PooledConnection connection = makePool(1)->acquire();
        ASSERT_TRUE(connection);
        static_cast<void>(connection->execute("DROP TABLE IF EXISTS Asyn_Mysql_Temporal_Pair"));
        ASSERT_TRUE(connection->execute("SET time_zone = '+00:00'") != nullptr) << connection->lastError();
        ASSERT_TRUE(connection->execute("CREATE TABLE Asyn_Mysql_Temporal_Pair (id BIGINT PRIMARY KEY, dt DATETIME(6), ts TIMESTAMP(6))") != nullptr) << connection->lastError();
        ASSERT_TRUE(connection->execute("INSERT INTO Asyn_Mysql_Temporal_Pair (id, dt, ts) VALUES (1, '2026-10-18 03:50:30.123456', '2026-10-18 03:50:30.123456')") != nullptr)
                << connection->lastError();

        // 读原始文本，不经 ORM：这一格要比的是服务端交回了什么
        const auto readRow = [&](PooledConnection &holder)
        {
            const std::unique_ptr<DatabaseResult> result = holder->execute("SELECT dt, ts FROM Asyn_Mysql_Temporal_Pair WHERE id = 1");
            EXPECT_TRUE(result != nullptr) << holder->lastError();
            if (result == nullptr || !result->next())
            {
                return std::pair<std::string, std::string>{};
            }
            return std::make_pair(std::get<std::string>(result->getValue(0)), std::get<std::string>(result->getValue(1)));
        };

        const std::pair<std::string, std::string> underUtc = readRow(connection);
        EXPECT_EQ(underUtc.first, "2026-10-18 03:50:30.123456");
        EXPECT_EQ(underUtc.second, "2026-10-18 03:50:30.123456");

        ASSERT_TRUE(connection->execute("SET time_zone = '+05:30'") != nullptr) << connection->lastError();
        const std::pair<std::string, std::string> underKolkata = readRow(connection);
        EXPECT_EQ(underKolkata.first, "2026-10-18 03:50:30.123456") << "DATETIME 不该被会话时区改写，改了就是本映射的前提不成立";
        EXPECT_EQ(underKolkata.second, "2026-10-18 09:20:30.123456") << "TIMESTAMP 本该被会话时区改写（这才是我们不用它的理由）";

        // 会话参数改回去再删表：归还给池的连接不能带着 +05:30
        static_cast<void>(connection->execute("SET time_zone = '+00:00'"));
        static_cast<void>(connection->execute("DROP TABLE IF EXISTS Asyn_Mysql_Temporal_Pair"));
    }


    /**
     * @brief 悲观锁：A 会话带锁读到的行挡住 B 会话，直到 A 提交为止
     * @details 判据 1 的 MySQL 那一格。B 的等锁上限设成 1 秒——实现没生效时用例必须红而不是挂死。
     *          池上限取 2：悲观锁天然要两条连接同时在场，上限为 1 时第二条永远等不到名额。
     *          count() 那一格钉的是聚合路径必须丢掉行锁标志，而不是把一句服务端必拒的语句送出去。
     * @note 证伪：删掉 translate 里的行锁追加，A 不持锁，B 的第一句直接成功，这条当场红。
     */
    TEST_F(MySqlIntegrationTest, RowLockBlocksTheSecondSessionUntilTheHolderCommits)
    {
        ASSERT_TRUE(prepareTable(kAccountTableName, kAccountColumns)) << m_lastSetupError;
        m_preparedTableName = std::string(kAccountTableName);

        std::unique_ptr<ConnectionPool> pool = makePool(2);
        {
            OrmQuery<IntegrationAccountRow> insertQuery(*pool);
            ASSERT_EQ(1, insertQuery.insert(IntegrationAccountRow{.id = 1, .name = "锁靶", .balance = 0.0, .note = std::nullopt, .active = true}))
                    << "写不进锁靶行，后面的判据都无从谈起";
        }

        Transaction                              holder(*pool);
        const std::vector<IntegrationAccountRow> held = OrmQuery<IntegrationAccountRow>(holder).forUpdate().toList();
        ASSERT_EQ(held.size(), 1U) << "带行锁的 SELECT 没读到那一行";

        // 聚合路径不带锁：标志没丢掉的话这里会送出一句 COUNT(*) … FOR UPDATE
        EXPECT_EQ(OrmQuery<IntegrationAccountRow>(holder).forUpdate().count(), 1);

        {
            PooledConnection challenger = pool->acquire();
            ASSERT_TRUE(challenger);
            ASSERT_TRUE(challenger->execute("SET SESSION innodb_lock_wait_timeout = 1") != nullptr) << challenger->lastError();

            const std::unique_ptr<DatabaseResult> blocked = challenger->execute("SELECT id FROM Asyn_Mysql_Account WHERE id = 1 FOR UPDATE");
            EXPECT_EQ(blocked, nullptr) << "A 还持着行锁，B 却读到了：那句 FOR UPDATE 没真的锁行";
            EXPECT_NE(challenger->lastError().find("timeout"), std::string::npos) << challenger->lastError();
        }

        ASSERT_TRUE(holder.commit());

        // 提交之后同一句立刻拿得到：挡住 B 的是那把行锁而不是别的东西
        PooledConnection afterCommit = pool->acquire();
        ASSERT_TRUE(afterCommit);
        ASSERT_TRUE(afterCommit->execute("SET SESSION innodb_lock_wait_timeout = 1") != nullptr) << afterCommit->lastError();
        const std::unique_ptr<DatabaseResult> granted = afterCommit->execute("SELECT id FROM Asyn_Mysql_Account WHERE id = 1 FOR UPDATE");
        ASSERT_TRUE(granted != nullptr) << "A 已提交而 B 仍等不到锁：" << afterCommit->lastError();
        ASSERT_TRUE(granted->next());
    }


    /**
     * @brief 验证只读事务里的写语句由服务端拒，且拒绝之后数据没变
     * @details 判据 2 的 MySQL 那一格。这一格刻意交给服务端回答：驱动要预判「这条语句是不是写」
     *          就得自己解析 SQL，而 SELECT … FOR UPDATE、INSERT … SELECT 这类形态都会算写，
     *          猜一次就会把能跑的语句拦死。报错里带错误码 1792，那是引擎自己的答复。
     * @note 证伪：把事务对象取只读语句那一步换成普通开启语句，UPDATE 会成功，这条红。
     */
    TEST_F(MySqlIntegrationTest, ReadOnlyTransactionRejectsWritesOnTheServer)
    {
        ASSERT_TRUE(prepareTable(kAccountTableName, kAccountColumns)) << m_lastSetupError;
        m_preparedTableName = std::string(kAccountTableName);

        std::unique_ptr<ConnectionPool> pool = makePool(2);
        {
            OrmQuery<IntegrationAccountRow> insertQuery(*pool);
            ASSERT_EQ(1, insertQuery.insert(IntegrationAccountRow{.id = 1, .name = "只读靶", .balance = 1.0, .note = std::nullopt, .active = true}));
        }

        Transaction readOnlyTransaction(*pool, TransactionIsolationLevel::Default, TransactionAccessMode::ReadOnly);
        ASSERT_TRUE(readOnlyTransaction.isActive());

        // 同一笔事务里读得到：只读不是「读不到」
        EXPECT_EQ(OrmQuery<IntegrationAccountRow>(readOnlyTransaction).count(), 1);

        DatabaseConnection                   &holder  = readOnlyTransaction.connection();
        const std::unique_ptr<DatabaseResult> written = holder.execute("UPDATE Asyn_Mysql_Account SET balance = 99 WHERE id = 1");
        EXPECT_EQ(written, nullptr) << "只读事务里写成功了——那句 READ ONLY 没落到服务端";
        EXPECT_NE(holder.lastError().find("1792"), std::string::npos) << "报错没带 MySQL 的那个错误码：" << holder.lastError();

        ASSERT_TRUE(readOnlyTransaction.rollback());
        const std::vector<IntegrationAccountRow> rows = OrmQuery<IntegrationAccountRow>(*pool).toList();
        ASSERT_EQ(rows.size(), 1U);
        EXPECT_EQ(rows[0].balance, 1.0) << "被拒的写还是改了数据";
    }

} // namespace AsynGyanis::Database
