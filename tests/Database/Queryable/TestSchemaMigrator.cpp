// 覆盖场景（两个层次：离线 DDL 文本断言 + 内存 SQLite 端到端）：
// 离线：createTableStatement / dropTableStatement 的类型映射、可空规则、主键、标识符引用与 IF [NOT] EXISTS 开关
// 端到端：建表 → ORM 读写 → tableExists → dropTable 全链路；重复建表幂等，不带 IF NOT EXISTS 时对已存在表如实失败
// 二进制列专项：用 typeof() 断言存储类确实是 blob（声明成 BLOB 却按文本绑定会存成 text，只看 DDL 发现不了）、
//   零长载荷与 NULL 可区分、按二进制列做参数化条件查询；成功返回的调用清空出参（表不存在 vs 查询失败的判据）
// 自增主键专项：两副方言各按本引擎的语法给出列定义（关键字位置不同）、文本主键声明自增时在建表前就被拒绝、
//   SQLite 上「方言生成的 DDL → 省略主键的 INSERT → 读回生成的标识」整条链路成立
#include "Database/Common/BinaryBytes.h"
#include "Database/Common/ConnectionConfig.h"
#include "Database/Common/DatabaseFactory.h"
#include "Database/Dialect/MySqlDialect.h"
#include "Database/Dialect/SqliteDialect.h"
#include "Database/Pool/ConnectionPool.h"
#include "Database/Pool/PoolConfig.h"
#include "Database/Queryable/Column.h"
#include "Database/Queryable/Expression.h"
#include "Database/Queryable/Queryable.h"
#include "Database/Queryable/SchemaMigrator.h"
#include "Database/Queryable/TableSchema.h"
#include "ExpectedAssertions.h"
#include "AssertionSupport.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

// ========================================================================
// 测试用数据结构与 TableSchema 特化
// ========================================================================

namespace
{
    // 结构体在文件的 using 块之前定义，因此这里单独引入二进制载荷的别名，
    // 让下面两个结构体的成员声明能直接用 BinaryBytes
    using AsynGyanis::Database::BinaryBytes;

    /**
     * @brief 覆盖全部逻辑列类型的结构体（表名与列名都含空格，顺带验证标识符引用）
     * @details 八列各占一种逻辑列类型：定长整型、文本、可空文本、浮点、布尔、无符号整型，外加两种拼法的二进制。列类型映射与 NOT NULL
     * 判定都压在这一张表上，所以表名与列名特意带空格，顺带把标识符引用那条路也一起测了。
     */
    struct MigratedAccountRow
    {
        std::int64_t               id;         ///< 主键（Int64 → NOT NULL + PRIMARY KEY）
        std::string                name;       ///< 文本列 → NOT NULL
        std::optional<std::string> note;       ///< 可空文本列 → 不加 NOT NULL
        double                     balance;    ///< 浮点列 → NOT NULL
        bool                       active;     ///< 布尔列 → NOT NULL（SQLite 用 INTEGER，MySQL 用 TINYINT(1)）
        std::uint64_t              sequence;   ///< 无符号整型列 → NOT NULL
        BinaryBytes                payload;    ///< 二进制列（规范拼法）→ NOT NULL
        std::vector<std::byte>     rawPayload; ///< 二进制列（等价拼法）→ 落到同一个列类型
    };

    /**
     * @brief 端到端用例的结构体：三列，够验证「建表 → ORM 读写 → 删表」这条链路
     * @details 三列刚好够跑完「建表 → ORM 读写 → 删表」这条链路；户名用中文，保证文本往返不是靠 ASCII 兜底才过的。
     */
    struct MigratedUserRow
    {
        std::int64_t               id;   ///< 主键
        std::string                name; ///< 户名（含中文）
        std::optional<std::string> note; ///< 备注，可空
    };

    /**
     * @brief 二进制列端到端用例的结构体：两种拼法各占一列，另加一列可空二进制
     * @details payload 与 rawPayload 是同一逻辑列类型的两种拼法，另加一列可空二进制：零长载荷与 NULL 必须能分开，否则读回来分不清「空块」和「没值」。
     */
    struct MigratedBinaryRow
    {
        std::int64_t               id;         ///< 主键
        BinaryBytes                payload;    ///< 二进制列（规范拼法，NOT NULL）
        std::vector<std::byte>     rawPayload; ///< 二进制列（等价拼法，NOT NULL）
        std::optional<BinaryBytes> note;       ///< 可空二进制列：用于区分「零长载荷」与「NULL」
    };

    /**
     * @brief 主键列名与 kColumns 中的列名拼写不一致的结构体
     * @details 只有一列 id，但特化里把 kPrimaryKey 写成 "Id"：大小写对不上，建表前就该被拒，而不是拖到查询时才炸。
     */
    struct BrokenPrimaryKeyRow
    {
        std::int64_t id; ///< 列名是 "id"
    };

    /**
     * @brief 未填表名的结构体：kTableName 保持主模板的空串
     * @details kTableName 显式留空：完全特化不继承主模板的默认值，忘填表名时必须报错，不能生成 CREATE TABLE "" 这种空名字的语句。
     */
    struct MissingTableNameRow
    {
        std::int64_t id; ///< 唯一一列
    };

    /**
     * @brief 表名带库/模式前缀的结构体：迁移器只在连接的默认库内建表，这种写法必须被拒
     * @details 表名带 shop. 前缀：存在性检查只看默认库，而查询侧会把表名逐段引用成 "shop"."migrated"，两边对不上，所以这种写法在建表前就该拒。
     */
    struct QualifiedTableNameRow
    {
        std::int64_t id; ///< 唯一一列
    };

    /**
     * @brief 列名带点号的结构体：DDL 会建成一个叫 "user.name" 的列，而读写侧按「表.列」分段引用
     * @details 列名写成 "user.name"：DDL 会建出一个带点号的列，读写侧却按「表.列」分段解析，两套解释对不上，必须在建表前拒掉。
     */
    struct DottedColumnNameRow
    {
        std::int64_t id;   ///< 主键列
        std::string  name; ///< 列名写成 "user.name"，用于验证建表前就被拒
    };

} // namespace

/**
 * @brief MigratedAccountRow 的表定义：表名与列名都带空格
 * @details 八列的顺序与结构体成员一致；DDL 与 DML 共用这一份列定义，引用符一旦分叉，建出来的表就查不动。
 */
template<>
struct AsynGyanis::Database::Queryable::TableSchema<MigratedAccountRow>
{
    // 表名与列名都含空格：DDL 与 DML 的引用规则必须一致，否则建出来的表根本查不动
    static constexpr std::string_view kTableName = "migrated accounts";
    static constexpr auto             kColumns   = std::tuple{
            Column(&MigratedAccountRow::id, "id"),
            Column(&MigratedAccountRow::name, "full name"),
            Column(&MigratedAccountRow::note, "note text"),
            Column(&MigratedAccountRow::balance, "balance"),
            Column(&MigratedAccountRow::active, "active"),
            Column(&MigratedAccountRow::sequence, "sequence"),
            Column(&MigratedAccountRow::payload, "payload bytes"),
            Column(&MigratedAccountRow::rawPayload, "raw payload"),
    };
    static constexpr std::string_view kPrimaryKey = "id";
};

/**
 * @brief MigratedUserRow 的表定义：三列，列名与成员名一一对应
 * @details 只用最朴素的列名，好在端到端用例里排除表名/列名特殊写法的干扰。
 */
template<>
struct AsynGyanis::Database::Queryable::TableSchema<MigratedUserRow>
{
    static constexpr std::string_view kTableName = "migrated users";
    static constexpr auto             kColumns   = std::tuple{
            Column(&MigratedUserRow::id, "id"),
            Column(&MigratedUserRow::name, "name"),
            Column(&MigratedUserRow::note, "note"),
    };
    static constexpr std::string_view kPrimaryKey = "id";
};

/**
 * @brief MigratedBinaryRow 的表定义：两列二进制加一列可空二进制
 * @details raw_payload 用下划线拼法，与 payload 并列，验证两种拼法落到同一个列类型。
 */
template<>
struct AsynGyanis::Database::Queryable::TableSchema<MigratedBinaryRow>
{
    static constexpr std::string_view kTableName = "migrated binary";
    static constexpr auto             kColumns   = std::tuple{
            Column(&MigratedBinaryRow::id, "id"),
            Column(&MigratedBinaryRow::payload, "payload"),
            Column(&MigratedBinaryRow::rawPayload, "raw_payload"),
            Column(&MigratedBinaryRow::note, "note"),
    };
    static constexpr std::string_view kPrimaryKey = "id";
};

/**
 * @brief BrokenPrimaryKeyRow 的表定义：主键名大小写与列名不一致
 * @details kColumns 里是 "id"，kPrimaryKey 写成 "Id"：这条不一致正是用例要拒的输入。
 */
template<>
struct AsynGyanis::Database::Queryable::TableSchema<BrokenPrimaryKeyRow>
{
    static constexpr std::string_view kTableName = "broken primary key";
    static constexpr auto             kColumns   = std::tuple{
            Column(&BrokenPrimaryKeyRow::id, "id"),
    };
    // 大小写不一致：kColumns 里是 "id"，这里写成 "Id"
    static constexpr std::string_view kPrimaryKey = "Id";
};

/**
 * @brief MissingTableNameRow 的表定义：表名留空
 * @details 完全特化不会继承主模板默认值，这里显式写空串，让「忘填表名」成为一个可以摆到用例里的状态。
 */
template<>
struct AsynGyanis::Database::Queryable::TableSchema<MissingTableNameRow>
{
    // 显式留空：完全特化不会继承主模板的默认值，忘填表名时建表必须失败而不是生成 "CREATE TABLE """
    static constexpr std::string_view kTableName = "";
    static constexpr auto             kColumns   = std::tuple{
            Column(&MissingTableNameRow::id, "id"),
    };
    static constexpr std::string_view kPrimaryKey = "id";
};

/**
 * @brief QualifiedTableNameRow 的表定义：表名带库/模式前缀
 * @details 迁移器只在连接的默认库内建表，这个前缀会让存在性检查与实际建表落到两个地方。
 */
template<>
struct AsynGyanis::Database::Queryable::TableSchema<QualifiedTableNameRow>
{
    // 带库/模式前缀：查询侧会逐段引用成 "shop"."migrated"，而存在性检查只看默认库
    static constexpr std::string_view kTableName = "shop.migrated";
    static constexpr auto             kColumns   = std::tuple{
            Column(&QualifiedTableNameRow::id, "id"),
    };
    static constexpr std::string_view kPrimaryKey = "id";
};

/**
 * @brief DottedColumnNameRow 的表定义：第二列名字里带点号
 * @details 点号在「表.列」分段引用里是分隔符，用作列名必须被拒。
 */
template<>
struct AsynGyanis::Database::Queryable::TableSchema<DottedColumnNameRow>
{
    static constexpr std::string_view kTableName = "dotted column";
    static constexpr auto             kColumns   = std::tuple{
            Column(&DottedColumnNameRow::id, "id"),
            Column(&DottedColumnNameRow::name, "user.name"),
    };
    static constexpr std::string_view kPrimaryKey = "id";
};

namespace
{
    /**
     * @brief 自增主键行：id 由数据库生成，因此主键要声明成自增
     * @details id 由数据库生成：结构体给初值 0，表特化里打开 kIsAutoIncrementPrimaryKey 开关，用来验证两套引擎各自的自增写法。
     */
    struct AutoIncrementTicketRow
    {
        std::int64_t id    = 0;  ///< 由数据库生成的自增主键
        std::string  title = ""; ///< 标题列
    };

    /**
     * @brief 文本主键却声明自增的行：覆盖「这套引擎给不出自增写法」那条拒绝路径
     * @details 主键是文本列却开着自增开关：这套引擎给不出「文本自增」的写法，必须走拒绝路径，而不是默默降级成普通主键。
     */
    struct TextKeyAutoIncrementRow
    {
        std::string code = ""; ///< 文本主键，两个引擎都不能把它建成自增列
        std::string note = ""; ///< 备注列
    };
} // namespace

/**
 * @brief AutoIncrementTicketRow 的表定义：主键声明为自增
 * @details 打开自增开关后，两套引擎各自给出该引擎的写法，用例按文本钉住。
 */
template<>
struct AsynGyanis::Database::Queryable::TableSchema<AutoIncrementTicketRow>
{
    static constexpr std::string_view kTableName = "generated tickets";
    static constexpr auto             kColumns   = std::tuple{
            Column(&AutoIncrementTicketRow::id, "id"),
            Column(&AutoIncrementTicketRow::title, "title"),
    };
    static constexpr std::string_view kPrimaryKey                = "id";
    static constexpr bool             kIsAutoIncrementPrimaryKey = true;
};

/**
 * @brief TextKeyAutoIncrementRow 的表定义：文本主键却开着自增开关
 * @details 这份定义本身是自洽的，错在组合：文本主键没有自增写法，引擎必须拒绝而不是忽略开关。
 */
template<>
struct AsynGyanis::Database::Queryable::TableSchema<TextKeyAutoIncrementRow>
{
    static constexpr std::string_view kTableName = "text keyed";
    static constexpr auto             kColumns   = std::tuple{
            Column(&TextKeyAutoIncrementRow::code, "code"),
            Column(&TextKeyAutoIncrementRow::note, "note"),
    };
    static constexpr std::string_view kPrimaryKey                = "code";
    static constexpr bool             kIsAutoIncrementPrimaryKey = true;
};

// ========================================================================
// 离线：DDL 文本断言
// ========================================================================

namespace
{
    using AsynGyanis::Database::ConnectionConfig;
    using AsynGyanis::Database::ConnectionPool;
    using AsynGyanis::Database::DatabaseFactory;
    using AsynGyanis::Database::DatabaseResult;
    using AsynGyanis::Database::MySqlDialect;
    using AsynGyanis::Database::PoolConfig;
    using AsynGyanis::Database::PooledConnection;
    using AsynGyanis::Database::SqliteDialect;
    using AsynGyanis::Database::SqlStatement;
    using AsynGyanis::Database::Queryable::asc;
    using AsynGyanis::Database::Queryable::Column;
    using AsynGyanis::Database::Queryable::Queryable;
    using AsynGyanis::Database::Queryable::SchemaMigrator;
} // namespace

/**
 * @brief 验证 SQLite 建表语句的类型映射、可空规则、主键与标识符引用
 */
TEST(SchemaMigratorOffline, SqliteCreateTableStatementMapsTypesAndConstraints)
{
    const SqliteDialect dialect;
    const SqlStatement  statement = SchemaMigrator::createTableStatement<MigratedAccountRow>(dialect);

    // 逐项对照：optional 列不加 NOT NULL，其余列 NOT NULL；主键列加 PRIMARY KEY；
    // 布尔与无符号整数在 SQLite 上都落在 INTEGER（没有对应的独立存储类）；
    // 两种二进制成员拼法（vector<uint8_t> / vector<byte>）都落到 BLOB
    EXPECT_EQ(statement.sql, "CREATE TABLE IF NOT EXISTS \"migrated accounts\" ("
                             "\"id\" INTEGER NOT NULL PRIMARY KEY, "
                             "\"full name\" TEXT NOT NULL, "
                             "\"note text\" TEXT, "
                             "\"balance\" REAL NOT NULL, "
                             "\"active\" INTEGER NOT NULL, "
                             "\"sequence\" INTEGER NOT NULL, "
                             "\"payload bytes\" BLOB NOT NULL, "
                             "\"raw payload\" BLOB NOT NULL)");

    // DDL 不含任何字段值，参数列表必须为空（列定义全是标识符与类型名，没有外部数据）
    EXPECT_TRUE(statement.parameters.empty());
}

/**
 * @brief 验证 MySQL 建表语句的类型映射与 SQLite 的差异（引用符、位宽、无符号、布尔）
 */
TEST(SchemaMigratorOffline, MySqlCreateTableStatementMapsTypesAndConstraints)
{
    const MySqlDialect dialect;
    const SqlStatement statement = SchemaMigrator::createTableStatement<MigratedAccountRow>(dialect);

    // 与 SQLite 的三处关键差异：反引号引用、整数按位宽分家、无符号整数用 BIGINT UNSIGNED、
    // 布尔用官方惯例的 TINYINT(1)；二进制用 LONGBLOB（上限 4 GiB）
    EXPECT_EQ(statement.sql, "CREATE TABLE IF NOT EXISTS `migrated accounts` ("
                             "`id` BIGINT NOT NULL PRIMARY KEY, "
                             "`full name` TEXT NOT NULL, "
                             "`note text` TEXT, "
                             "`balance` DOUBLE NOT NULL, "
                             "`active` TINYINT(1) NOT NULL, "
                             "`sequence` BIGINT UNSIGNED NOT NULL, "
                             "`payload bytes` LONGBLOB NOT NULL, "
                             "`raw payload` LONGBLOB NOT NULL)");
    EXPECT_TRUE(statement.parameters.empty());
}

/**
 * @brief 验证 ifNotExists / ifExists 开关能关掉对应的可选子句
 */
TEST(SchemaMigratorOffline, OptionalClausesRespectTheirFlags)
{
    const SqliteDialect dialect;

    const SqlStatement plainCreate = SchemaMigrator::createTableStatement<MigratedUserRow>(dialect, false);
    EXPECT_EQ(plainCreate.sql, "CREATE TABLE \"migrated users\" (\"id\" INTEGER NOT NULL PRIMARY KEY, "
                               "\"name\" TEXT NOT NULL, \"note\" TEXT)");

    const SqlStatement guardedDrop = SchemaMigrator::dropTableStatement<MigratedUserRow>(dialect);
    EXPECT_EQ(guardedDrop.sql, "DROP TABLE IF EXISTS \"migrated users\"");
    EXPECT_TRUE(guardedDrop.parameters.empty());

    const SqlStatement plainDrop = SchemaMigrator::dropTableStatement<MigratedUserRow>(dialect, false);
    EXPECT_EQ(plainDrop.sql, "DROP TABLE \"migrated users\"");

    // MySQL 侧的删表语句同样只差引用符
    const MySqlDialect mySqlDialect;
    EXPECT_EQ(SchemaMigrator::dropTableStatement<MigratedUserRow>(mySqlDialect).sql, "DROP TABLE IF EXISTS `migrated users`");
}

/**
 * @brief 验证表结构不合法时抛出可读的中文逻辑错误
 */
TEST(SchemaMigratorOffline, InvalidSchemaIsRejectedWithLocalizedReason)
{
    const SqliteDialect dialect;

    // 主键列名在 kColumns 里不存在：静默建出无主键表会让「按主键更新/删除」在运行期才暴露
    try
    {
        static_cast<void>(SchemaMigrator::createTableStatement<BrokenPrimaryKeyRow>(dialect));
        FAIL() << "主键列名与任何列名都不一致，应当抛出 std::logic_error";
    } catch (const std::logic_error &error)
    {
        const std::string message = error.what();
        EXPECT_NE(message.find("Id"), std::string::npos) << message;
        EXPECT_NE(message.find("主键"), std::string::npos) << message;
    }

    // 未特化 kTableName：生成 "CREATE TABLE """ 毫无意义，必须在生成之前就失败
    AsynGyanis::TestSupport::expectFailure<AsynGyanis::Base::LogicException>([&] { static_cast<void>(SchemaMigrator::createTableStatement<MissingTableNameRow>(dialect)); },
                                                                             "kTableName 为空", "建表缺表名");
    AsynGyanis::TestSupport::expectFailure<AsynGyanis::Base::LogicException>([&] { static_cast<void>(SchemaMigrator::dropTableStatement<MissingTableNameRow>(dialect)); },
                                                                             "kTableName 为空", "删表缺表名");
}

/**
 * @brief 验证带库/模式前缀的表名进不了迁移器，无论建表还是删表
 *
 * @details 迁移器的三件事都锚在「本连接的默认库」上：存在性检查按 DATABASE()/sqlite_master 取，
 *          建表与删表也只有那一个落点。放行前缀会让同一张表在「查是否存在」「建到哪」「读哪张」
 *          三处得到三种答案，因此在建表前就拒，而不是启动纠偏反复重建。
 */
TEST(SchemaMigratorOffline, SchemaPrefixedTableNameIsRejected)
{
    const SqliteDialect dialect;

    try
    {
        static_cast<void>(SchemaMigrator::createTableStatement<QualifiedTableNameRow>(dialect));
        FAIL() << "带前缀的表名应当在生成 DDL 之前就被拒绝";
    } catch (const std::logic_error &error)
    {
        const std::string message = error.what();
        EXPECT_NE(message.find("点号"), std::string::npos) << message;
        EXPECT_NE(message.find("shop.migrated"), std::string::npos) << message;
    }

    // 删表同一判据：只拒建表会留下「建不出来也删不掉」的名字
    AsynGyanis::TestSupport::expectFailure<AsynGyanis::Base::LogicException>([&] { static_cast<void>(SchemaMigrator::dropTableStatement<QualifiedTableNameRow>(dialect)); },
                                                                             "含点号", "带库前缀的表名");
}

/**
 * @brief 验证列名里的点号在建表前被拒：DDL 与读写侧对同一个名字的解释不一致
 *
 * @details 整块引用会建出一个真名叫 "user.name" 的列，而 INSERT 的列清单与读侧按「表.列」分段引用，
 *          那张表此后没有一行能写进这一列。限定名属于 where()/orderBy()，不该出现在 kColumns 里。
 */
TEST(SchemaMigratorOffline, DottedColumnNameIsRejectedBeforeDdl)
{
    const SqliteDialect dialect;

    try
    {
        static_cast<void>(SchemaMigrator::createTableStatement<DottedColumnNameRow>(dialect));
        FAIL() << "列名含点号应当在生成 DDL 之前就被拒绝";
    } catch (const std::logic_error &error)
    {
        const std::string message = error.what();
        EXPECT_NE(message.find("user.name"), std::string::npos) << message;
        EXPECT_NE(message.find("列名"), std::string::npos) << message;
    }
}

// ========================================================================
// 端到端：内存 SQLite
// ========================================================================

namespace
{
    /**
     * @brief 建表迁移的端到端测试夹具
     *
     * @details 内存库不跨连接共享，因此把池上限压到 1，保证整个用例复用同一条连接
     *          （即同一份内存库）。夹具不预建任何表：建表由 SchemaMigrator 负责。
     */
    class SchemaMigratorSqliteTest : public ::testing::Test
    {
    protected:
        void SetUp() override
        {
            PoolConfig poolConfiguration;
            poolConfiguration.maximumPoolSize = 1;

            m_pool = std::make_unique<ConnectionPool>(
                    []()
                    {
                        auto connection = DatabaseFactory::createSqlite(ConnectionConfig::sqliteDefault(":memory:"));
                        // 连接池的工厂契约要求交出「已经 connect() 完成」的连接
                        connection->connect();
                        return connection;
                    },
                    poolConfiguration);
        }

        std::unique_ptr<ConnectionPool> m_pool; ///< 用例独占的连接池
    };
} // namespace

/**
 * @brief 验证 createTable → ORM 读写 → tableExists → dropTable 全链路
 */
TEST_F(SchemaMigratorSqliteTest, CreateTableThenOrmRoundTripThenDrop)
{
    std::string errorText;

    // 第一步：建表（表名与列名都含空格，DDL 的引用规则与 DML 共用同一份实现）
    ASSERT_TRUE(SchemaMigrator::createTable<MigratedUserRow>(*m_pool, true, &errorText)) << errorText;
    EXPECT_TRUE(errorText.empty()) << errorText;
    ASSERT_TRUE(SchemaMigrator::tableExists<MigratedUserRow>(*m_pool, &errorText)) << errorText;

    // 第二步：SchemaMigrator 建出来的表必须能被 ORM 直接读写（列名、类型、可空全部对齐）
    {
        Queryable<MigratedUserRow> insertQuery(*m_pool);
        ASSERT_EQ(1, insertQuery.insert(MigratedUserRow{1, "张三", std::string("首条")}));
        ASSERT_EQ(1, insertQuery.insert(MigratedUserRow{2, "Li Si", std::nullopt}));
    }

    {
        Queryable<MigratedUserRow>         query(*m_pool);
        const std::vector<MigratedUserRow> rows = query.orderBy(asc("id")).toList();

        ASSERT_EQ(rows.size(), 2U);
        EXPECT_EQ(rows[0].name, "张三");
        ASSERT_TRUE(rows[0].note.has_value());
        EXPECT_EQ(rows[0].note.value(), "首条");
        EXPECT_EQ(rows[1].name, "Li Si");
        EXPECT_FALSE(rows[1].note.has_value());
    }

    // 第三步：重复建表（IF NOT EXISTS）幂等——返回 true 且已写入的数据不受影响
    ASSERT_TRUE(SchemaMigrator::createTable<MigratedUserRow>(*m_pool)) << errorText;
    {
        Queryable<MigratedUserRow> countQuery(*m_pool);
        EXPECT_EQ(countQuery.count(), 2);
    }

    // 第四步：删表后表不存在；errorText 必须保持为空，表示「确实不存在」而不是查询失败
    ASSERT_TRUE(SchemaMigrator::dropTable<MigratedUserRow>(*m_pool, true, &errorText)) << errorText;
    EXPECT_FALSE(SchemaMigrator::tableExists<MigratedUserRow>(*m_pool, &errorText));
    EXPECT_TRUE(errorText.empty()) << errorText;

    // 再删一次（IF EXISTS）依旧算成功：目标状态已经达成
    EXPECT_TRUE(SchemaMigrator::dropTable<MigratedUserRow>(*m_pool)) << errorText;
}

/**
 * @brief 验证二进制列的端到端链路：真 BLOB 落库、两种拼法往返、空载荷与 NULL 可区分、可作条件
 *
 * @details 这条用例是二进制成员链路的验收核心。DDL 侧声明成 BLOB 只决定「列怎么声明」，
 *          值是否真的以 BLOB 存储取决于绑定方式（sqlite3_bind_blob）。因此这里用
 *          typeof() 断言存储类：列声明为 BLOB 却按文本绑定时，列的类型仍是 BLOB，
 *          但存储类会是 text——只看 DDL 是发现不了的。
 */
TEST_F(SchemaMigratorSqliteTest, BinaryColumnsRoundTripAndAreStoredAsRealBlob)
{
    std::string errorText;
    ASSERT_TRUE(SchemaMigrator::createTable<MigratedBinaryRow>(*m_pool, true, &errorText)) << errorText;

    // 载荷里同时有内嵌 '\0' 与单字节上界 0xFF，覆盖最容易在搬运中被截断或改写的两种形态
    const BinaryBytes            payload{0x5C, 0x00, 0x41, 0xFF};
    const std::vector<std::byte> rawPayload{std::byte{0x01}, std::byte{0x80}};

    {
        Queryable<MigratedBinaryRow> insertQuery(*m_pool);
        // 第 1 行：两个二进制成员都有值，note 是「有值且长度为 0」
        ASSERT_EQ(1, insertQuery.insert(MigratedBinaryRow{1, payload, rawPayload, BinaryBytes{}}));
        // 第 2 行：两个二进制成员都是零长，note 是 NULL——与上一行构成对照
        ASSERT_EQ(1, insertQuery.insert(MigratedBinaryRow{2, BinaryBytes{}, std::vector<std::byte>{}, std::nullopt}));
    }

    // 存储类必须是 blob：这是「按 BLOB 绑定」与「按文本绑定」的分水岭。
    // 顺带验证零长载荷没有被绑成 SQL NULL——列是 NOT NULL，绑成 NULL 会直接插入失败
    {
        PooledConnection                      connection  = m_pool->acquire();
        const std::unique_ptr<DatabaseResult> storedTypes = connection->execute("SELECT typeof(payload), typeof(raw_payload) FROM \"migrated binary\" WHERE id = 2");
        ASSERT_NE(storedTypes, nullptr) << connection->lastError();
        ASSERT_TRUE(storedTypes->next());

        const auto  payloadTypeValue = storedTypes->getValue(std::size_t{0});
        const auto  rawTypeValue     = storedTypes->getValue(std::size_t{1});
        const auto *payloadType      = std::get_if<std::string>(&payloadTypeValue);
        const auto *rawType          = std::get_if<std::string>(&rawTypeValue);
        ASSERT_NE(payloadType, nullptr) << "typeof(payload) 不是文本类型";
        ASSERT_NE(rawType, nullptr) << "typeof(raw_payload) 不是文本类型";
        EXPECT_EQ(*payloadType, "blob");
        EXPECT_EQ(*rawType, "blob");
    }

    Queryable<MigratedBinaryRow>         query(*m_pool);
    const std::vector<MigratedBinaryRow> rows = query.orderBy(asc("id")).toList();
    ASSERT_EQ(rows.size(), 2U);

    // 两种拼法都逐字节无损往返
    EXPECT_EQ(rows[0].payload, payload);
    EXPECT_EQ(rows[0].rawPayload, rawPayload);
    EXPECT_EQ(rows[1].payload, BinaryBytes{});
    EXPECT_EQ(rows[1].rawPayload, std::vector<std::byte>{});

    // 零长 BLOB 与 NULL 必须区分：前者是「有值且长度为 0」，后者是「没有值」
    ASSERT_TRUE(rows[0].note.has_value());
    EXPECT_TRUE(rows[0].note->empty());
    EXPECT_FALSE(rows[1].note.has_value());

    // 按二进制列做条件查询：这条路径走的是 QueryNode::ParameterValue → convertParameter，
    // 与写入路径是两套变体，只接通其中一条不会让这里通过
    const std::vector<MigratedBinaryRow> matched = query.where(Column(&MigratedBinaryRow::payload, "payload") == payload).toList();
    ASSERT_EQ(matched.size(), 1U);
    EXPECT_EQ(matched[0].id, 1);
    EXPECT_EQ(matched[0].payload, payload);
}

/**
 * @brief 验证不带 IF NOT EXISTS 时对已存在的表如实失败并给出可读原因
 */
TEST_F(SchemaMigratorSqliteTest, CreateTableWithoutIfNotExistsFailsOnExistingTable)
{
    std::string errorText;
    ASSERT_TRUE(SchemaMigrator::createTable<MigratedUserRow>(*m_pool, false, &errorText)) << errorText;

    // 表已存在：SQLite 会直接报 "table ... already exists"，这里转成 false + 中文原因
    errorText.clear();
    EXPECT_FALSE(SchemaMigrator::createTable<MigratedUserRow>(*m_pool, false, &errorText));
    EXPECT_FALSE(errorText.empty());
    EXPECT_NE(errorText.find("DDL 执行失败"), std::string::npos) << errorText;
}

/**
 * @brief 验证 tableExists 对不存在的表返回 false 且不写入错误原因
 */
TEST_F(SchemaMigratorSqliteTest, TableExistsIsFalseForUnknownTable)
{
    std::string errorText;

    // 表从未建过：false 表示「确实不存在」，因此 errorText 必须留空
    EXPECT_FALSE(SchemaMigrator::tableExists<MigratedUserRow>(*m_pool, &errorText));
    EXPECT_TRUE(errorText.empty()) << errorText;

    // 建表后立刻变真，删表后立刻变假（同一连接、同一份内存库，不存在可见性延迟）
    ASSERT_TRUE(SchemaMigrator::createTable<MigratedUserRow>(*m_pool, true, &errorText)) << errorText;
    EXPECT_TRUE(SchemaMigrator::tableExists<MigratedUserRow>(*m_pool, &errorText)) << errorText;

    ASSERT_TRUE(SchemaMigrator::dropTable<MigratedUserRow>(*m_pool, true, &errorText)) << errorText;
    EXPECT_FALSE(SchemaMigrator::tableExists<MigratedUserRow>(*m_pool, &errorText));
    EXPECT_TRUE(errorText.empty()) << errorText;
}

/**
 * @brief 验证成功返回的调用会清空出参，不会把上一次失败的原因留给调用方
 *
 * @details 调用方复用同一个字符串跨多次调用时，若成功路径不清空出参，tableExists() 赖以
 *          区分「表不存在」与「查询失败」的判据就会失效——一次建表失败留下的原因会被误读
 *          成本次查询失败。
 */
TEST_F(SchemaMigratorSqliteTest, SuccessfulCallClearsStaleErrorFromPreviousFailure)
{
    std::string errorText;

    // 先制造一次真实失败：不带 IF NOT EXISTS 建表两次，第二次必然失败并写入原因
    ASSERT_TRUE(SchemaMigrator::createTable<MigratedUserRow>(*m_pool, false, &errorText)) << errorText;
    EXPECT_FALSE(SchemaMigrator::createTable<MigratedUserRow>(*m_pool, false, &errorText));
    ASSERT_FALSE(errorText.empty());

    // 随后的成功调用必须把上一次的原因清掉，否则调用方无法凭出参判断本次结果
    ASSERT_TRUE(SchemaMigrator::dropTable<MigratedUserRow>(*m_pool, true, &errorText)) << errorText;
    EXPECT_TRUE(errorText.empty()) << errorText;

    // 于是「表确实不存在」这一路径上，出参为空才真正代表「查询成功但没有这张表」
    EXPECT_FALSE(SchemaMigrator::tableExists<MigratedUserRow>(*m_pool, &errorText));
    EXPECT_TRUE(errorText.empty()) << errorText;
}

/**
 * @brief 验证自增主键在两副方言上各按本引擎的语法生成（关键字位置完全不同）
 * @details 只断言主键那一列的片段：其余列的定义由既有用例覆盖，整串精确相等会让本用例
 *          随任何无关排版改动而红。
 */
TEST(SchemaMigratorOffline, AutoIncrementPrimaryKeyUsesTheEngineOwnSyntax)
{
    const SqliteDialect sqlite;
    const std::string   sqliteDdl = SchemaMigrator::createTableStatement<AutoIncrementTicketRow>(sqlite).sql;
    // SQLite：类型必须正好写成 INTEGER，且 AUTOINCREMENT 只能跟在 PRIMARY KEY 之后
    EXPECT_NE(sqliteDdl.find("\"id\" INTEGER PRIMARY KEY AUTOINCREMENT"), std::string::npos) << sqliteDdl;
    // 反过来钉住「没有把 NOT NULL 也加上」：INTEGER PRIMARY KEY 本身就是 rowid 别名
    EXPECT_EQ(sqliteDdl.find("\"id\" INTEGER NOT NULL"), std::string::npos) << sqliteDdl;

    const MySqlDialect mySql;
    const std::string  mySqlDdl = SchemaMigrator::createTableStatement<AutoIncrementTicketRow>(mySql).sql;
    // MySQL：AUTO_INCREMENT 在 PRIMARY KEY 之前，且该列同时要求 NOT NULL
    EXPECT_NE(mySqlDdl.find("`id` BIGINT NOT NULL AUTO_INCREMENT PRIMARY KEY"), std::string::npos) << mySqlDdl;
}

/**
 * @brief 验证文本主键声明为自增时在建表语句生成阶段就被拒绝，而不是交给引擎报错
 * @details 两个引擎都不能把文本列建成自增列。方言给不出这段文本时若继续拼语句，失败会落在
 *          引擎的错误码上，排查的人看不出问题出在结构体声明里。
 */
TEST(SchemaMigratorOffline, NonIntegerAutoIncrementPrimaryKeyIsRejectedBeforeDdl)
{
    const SqliteDialect sqlite;

    std::string reasonText;
    try
    {
        static_cast<void>(SchemaMigrator::createTableStatement<TextKeyAutoIncrementRow>(sqlite));
    } catch (const std::logic_error &caught)
    {
        reasonText = caught.what();
    }

    EXPECT_FALSE(reasonText.empty()) << "文本主键声明为自增时应当拒绝生成建表语句";
    EXPECT_NE(reasonText.find("自增"), std::string::npos) << reasonText;
    EXPECT_NE(reasonText.find("code"), std::string::npos) << reasonText;
}

/**
 * @brief 验证自增主键端到端可用：建表带自增约束、INSERT 不写主键、生成的标识读得回来
 */
TEST_F(SchemaMigratorSqliteTest, AutoIncrementPrimaryKeyIsGeneratedAndReadBack)
{
    std::string errorText;
    ASSERT_TRUE((SchemaMigrator::createTable<AutoIncrementTicketRow>(*m_pool, true, &errorText))) << errorText;

    Queryable<AutoIncrementTicketRow> query(*m_pool);
    const std::int64_t                firstId  = query.insertAndGetGeneratedId(AutoIncrementTicketRow{0, "第一张"});
    const std::int64_t                secondId = query.insertAndGetGeneratedId(AutoIncrementTicketRow{7, "第二张"});

    // 主键字段被忽略：第二条虽然填了 7，生成的仍是紧接着的下一个标识
    EXPECT_EQ(firstId, 1);
    EXPECT_EQ(secondId, 2) << "INSERT 仍把主键写进了列清单：声明的自增主键没有真的被省略";

    // 普通 insert() 同样不写主键，且仍回报受影响行数
    EXPECT_EQ(query.insert(AutoIncrementTicketRow{0, "第三张"}), 1);

    const std::vector<AutoIncrementTicketRow> rows = query.orderBy(asc("id")).toList();
    ASSERT_EQ(rows.size(), 3U);
    // 读回来时主键必须在列清单里：省略只发生在写入侧，否则整表读出的 id 全是 0
    EXPECT_EQ(rows[0].id, 1);
    EXPECT_EQ(rows[1].id, 2);
    EXPECT_EQ(rows[2].id, 3);
    EXPECT_EQ(rows[2].title, "第三张");
}

// ========================================================================
// 端到端：按结构体补列（addMissingColumns）
// ========================================================================

namespace
{
    /**
     * @brief 表结构的第一版：只有两列
     * @details 演进用例的起点：表里只有 id 与 name 两列，先按这一版把表建出来，下一步再拿 V2 去补列。
     */
    struct EvolvedAccountV1
    {
        std::int64_t id;   ///< 主键
        std::string  name; ///< 户名
    };

    /**
     * @brief 表结构的第二版：多出一个可空列（新增成员按 std::optional 声明）
     * @details 比 V1 多一个可空 nickname：新增成员按 std::optional 声明，补列时旧行留 NULL 才算合法，这条对应迁移器的允许面。
     */
    struct EvolvedAccountV2
    {
        std::int64_t               id;       ///< 主键
        std::string                name;     ///< 户名
        std::optional<std::string> nickname; ///< 本次新增的列：可空，旧行留 NULL
    };

    /**
     * @brief 第二版的另一种写法：新增列不可空（必须被拒）
     * @details 新增列声明成不可空：已有行拿不出值可填，补列必须被拒，这条对应迁移器的拒绝面。
     */
    struct EvolvedAccountV2NotNull
    {
        std::int64_t id;     ///< 主键
        std::string  name;   ///< 户名
        std::int64_t visits; ///< 本次新增的列：不可空，已有行拿不出值可填
    };
} // namespace

/**
 * @brief EvolvedAccountV1 的表定义：目标表的初版结构
 * @details 与 V2 共用同一个表名，先按这版建表，才有「表已存在、结构体多出一列」的场景。
 */
template<>
struct AsynGyanis::Database::Queryable::TableSchema<EvolvedAccountV1>
{
    static constexpr std::string_view kTableName = "evolved accounts";
    static constexpr auto             kColumns   = std::tuple{
            AsynGyanis::Database::Queryable::Column(&EvolvedAccountV1::id, "id"),
            AsynGyanis::Database::Queryable::Column(&EvolvedAccountV1::name, "name"),
    };
    static constexpr std::string_view kPrimaryKey = "id";
};

/**
 * @brief EvolvedAccountV2 的表定义：同一张表多出可空列
 * @details 表名与 V1 相同，多出来的 nickname 可空，补列语句应当直接放行。
 */
template<>
struct AsynGyanis::Database::Queryable::TableSchema<EvolvedAccountV2>
{
    // 与 V1 同一张表：这条判据要的就是「表已存在、结构体多了一列」那个场景
    static constexpr std::string_view kTableName = "evolved accounts";
    static constexpr auto             kColumns   = std::tuple{
            AsynGyanis::Database::Queryable::Column(&EvolvedAccountV2::id, "id"),
            AsynGyanis::Database::Queryable::Column(&EvolvedAccountV2::name, "name"),
            AsynGyanis::Database::Queryable::Column(&EvolvedAccountV2::nickname, "nickname"),
    };
    static constexpr std::string_view kPrimaryKey = "id";
};

/**
 * @brief EvolvedAccountV2NotNull 的表定义：多出的列不可空
 * @details 表名仍与 V1 相同，新增列没有默认值可给旧行，补列必须被拒。
 */
template<>
struct AsynGyanis::Database::Queryable::TableSchema<EvolvedAccountV2NotNull>
{
    static constexpr std::string_view kTableName = "evolved accounts";
    static constexpr auto             kColumns   = std::tuple{
            AsynGyanis::Database::Queryable::Column(&EvolvedAccountV2NotNull::id, "id"),
            AsynGyanis::Database::Queryable::Column(&EvolvedAccountV2NotNull::name, "name"),
            AsynGyanis::Database::Queryable::Column(&EvolvedAccountV2NotNull::visits, "visits"),
    };
    static constexpr std::string_view kPrimaryKey = "id";
};

/**
 * @brief 钉住加列语句的文本与三档拒绝面
 * @details 期望文本写死（不复用被测拼接）：加列与建表共用同一份列定义出口，
 *          引用符与类型映射因此不可能分叉，而文本一漂移这里就红
 */
TEST(SchemaMigratorOffline, AddColumnStatementRendersTheEngineOwnAlter)
{
    const SqliteDialect sqlite;
    const MySqlDialect  mysql;

    const SqlStatement sqliteAlter = SchemaMigrator::addColumnStatement<EvolvedAccountV2>(sqlite, "nickname");
    EXPECT_EQ(sqliteAlter.sql, "ALTER TABLE \"evolved accounts\" ADD COLUMN \"nickname\" TEXT");
    EXPECT_TRUE(sqliteAlter.parameters.empty()) << "DDL 里没有字段值，不该带参数";

    const SqlStatement mysqlAlter = SchemaMigrator::addColumnStatement<EvolvedAccountV2>(mysql, "nickname");
    EXPECT_EQ(mysqlAlter.sql, "ALTER TABLE `evolved accounts` ADD COLUMN `nickname` TEXT");

    using AsynGyanis::Base::LogicException;

    // 不可空的新列：已有行没有值可填，两个引擎都会拒，这里在生成语句时就拒
    AsynGyanis::TestSupport::expectFailure<AsynGyanis::Base::LogicException>(
            [&] { static_cast<void>(SchemaMigrator::addColumnStatement<EvolvedAccountV2NotNull>(sqlite, "visits")); }, "不可空", "补不可空列");
    // 主键列不能后补
    AsynGyanis::TestSupport::expectFailure<AsynGyanis::Base::LogicException>([&] { static_cast<void>(SchemaMigrator::addColumnStatement<EvolvedAccountV2>(sqlite, "id")); },
                                                                             "不能后补", "补主键列");
    // kColumns 里没有这个名字
    AsynGyanis::TestSupport::expectFailure<AsynGyanis::Base::LogicException>([&] { static_cast<void>(SchemaMigrator::addColumnStatement<EvolvedAccountV2>(sqlite, "nosuch")); },
                                                                             "kColumns 里没有列", "不存在的列");
}

/**
 * @brief 端到端：给已有的表补上结构体新增的可空列，旧行读回来是 NULL
 * @details 这条钉的是「能力真的能用」：建 V1 的表、写一行、按 V2 补列，随后按 V2 读写；
 *          再跑一遍必须一列都不补（幂等）——不幂等就是列名比对错了，会去重复加列
 */
TEST_F(SchemaMigratorSqliteTest, AddMissingColumnsEvolvesAnExistingTable)
{
    std::string errorText;
    ASSERT_TRUE(SchemaMigrator::createTable<EvolvedAccountV1>(*m_pool, true, &errorText)) << errorText;

    Queryable<EvolvedAccountV1> legacy(*m_pool);
    ASSERT_EQ(legacy.insert(EvolvedAccountV1{1, "甲"}), 1);

    std::size_t addedCount = 99;
    ASSERT_TRUE(SchemaMigrator::addMissingColumns<EvolvedAccountV2>(*m_pool, &addedCount, &errorText)) << errorText;
    EXPECT_EQ(addedCount, 1U) << "结构体新增的可空列没被补上";

    Queryable<EvolvedAccountV2> evolved(*m_pool);
    const auto                  row = evolved.where(Column(&EvolvedAccountV2::id, "id") == std::int64_t{1}).first();
    ASSERT_HAS_VALUE(row) << "旧行没了：加列动到了已有数据";
    EXPECT_EQ(row->name, "甲");
    EXPECT_FALSE(row->nickname.has_value()) << "旧行的新列应当是 NULL，而不是被填成空串或 0";

    addedCount = 99;
    ASSERT_TRUE(SchemaMigrator::addMissingColumns<EvolvedAccountV2>(*m_pool, &addedCount, &errorText)) << errorText;
    EXPECT_EQ(addedCount, 0U) << "已有的列被当成缺的列：又是一次重复加列的写法";
}

/**
 * @brief 端到端：不可空的新列被拒并给出中文原因；表不存在时也出声
 * @details 拒绝面要有名字：只回 false 的调用方无法知道「是哪一列、为什么」，
 *          而这条判据最常见的触发场景就是「加了一列 int 忘了写 optional」
 */
TEST_F(SchemaMigratorSqliteTest, AddMissingColumnsReportsWhyItRefused)
{
    std::string errorText;
    ASSERT_TRUE(SchemaMigrator::createTable<EvolvedAccountV1>(*m_pool, true, &errorText)) << errorText;

    std::size_t addedCount = 99;
    EXPECT_FALSE(SchemaMigrator::addMissingColumns<EvolvedAccountV2NotNull>(*m_pool, &addedCount, &errorText));
    EXPECT_NE(errorText.find("visits"), std::string::npos) << errorText;
    EXPECT_NE(errorText.find("不可空"), std::string::npos) << errorText;
    EXPECT_EQ(addedCount, 0U) << "被拒的列不该被计成已补";

    // 表不存在：布尔出口也要给出中文指引，而不是只回一个 false
    errorText.clear();
    EXPECT_FALSE(SchemaMigrator::addMissingColumns<MigratedUserRow>(*m_pool, nullptr, &errorText));
    EXPECT_NE(errorText.find("不存在"), std::string::npos) << errorText;
}
