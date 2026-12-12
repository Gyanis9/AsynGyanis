// 覆盖场景（真实 hiredis 驱动的离线路径；测试环境没有可用的 Redis 服务）：
// 未连接初值与配置：databaseType、五个配置字段原样回显、超时默认值与 setter 往返
// connect() 失败路径：空主机零网络往返、未监听端口有界失败、失败文本中文且点明 Redis 驱动
// 未连接时的执行入口：execute / executeCommand / selectDatabase / flushPipeline 一律返回 nullptr 并写原因
// 管道登记与丢弃：切词失败当场拒绝、未连接时 flush 不发送且丢弃缓冲、空管道不是错误
// disconnect() 在未连接与失败后都幂等，析构安全
// 键存活状态与扫描页的模型：三档各自是一个不同形状（不存在 / 永不过期 / 还剩多久），
//   SCAN 只认游标 "0" 为终止；两个新入口在未连接时一律「问不成 + 中文原因」而不是交回一个空档
// 需要真实服务端的语义（认证、命令往返、键空间选择）由 TestRedisIntegration.cpp 在真机侧覆盖；
// 超时取百毫秒量级并用 steady_clock 判定上界（回环未监听端口会立刻回 RST，超时只是防挂死的保险）。

#include "Database/Common/ConnectionConfig.h"
#include "Database/Common/DatabaseResult.h"
#include "Database/Common/DatabaseType.h"
#include "Database/Common/Decimal.h"
#include "Database/Redis/RedisConnection.h"
#include "DatabaseTestSupport.h"

#include "Core/Socket/InetAddress.h"
#include "Platform/IO/FileDescriptor.h"
#include "Platform/IO/Socket.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <limits>
#include <utility>
#include <vector>

namespace AsynGyanis::Database
{

    using TestSupport::containsLocalizedText;
    namespace
    {
#ifdef DATABASE_HAS_REDIS
        /// 当前构建是否编译了真实的 hiredis 驱动
        constexpr bool kRedisDriverCompiled = true;
#else
        /// 当前构建为报错桩：依赖真实驱动语义的用例据此跳过
        constexpr bool kRedisDriverCompiled = false;
#endif

        /// 基类 DatabaseConnection 声明的连接超时默认毫秒数
        constexpr int kDefaultConnectTimeoutMilliseconds = 5000;

        /// 基类 DatabaseConnection 声明的单条命令执行超时默认毫秒数
        constexpr int kDefaultQueryTimeoutMilliseconds = 30000;

        /// 离线建连用例使用的连接超时毫秒数：够短不拖慢测试，又够长不被调度抖动误判
        constexpr int kShortConnectTimeoutMilliseconds = 200;

        /// 单条离线网络用例允许的最长耗时毫秒数，是「不挂死」的硬上界
        constexpr long long kMaximumOfflineCallMilliseconds = 1000;

        /**
         * @brief 进程内占住一个「确定没有监听」的端口
         * @details 固定端口会在装了对应服务的机器上把拒绝用例变成假红；这里让内核挑一个空闲端口，
         *          并一直持有那条已 bind、未 listen 的套接字：别的进程拿不走它，连接它则被内核拒绝。
         *          析构才关闭，因此本进程里每个用例看到的都是同一个确定不可连的端口。
         */
        class OfflinePortReservation
        {
        public:
            /// 绑一个端口 0 的套接字取得内核分配的端口，只 bind 不 listen，随后一直持有它
            OfflinePortReservation()
            {
                if (!m_initialization.isValid())
                {
                    return;
                }
                m_descriptor = Platform::Socket::create(AF_INET, SOCK_STREAM);
                if (!Platform::FileDescriptor::isValid(m_descriptor))
                {
                    m_descriptor = Platform::FileDescriptor::kInvalid;
                    return;
                }
                const Core::InetAddress requestedAddress("127.0.0.1", 0);
                if (!Platform::Socket::bind(m_descriptor, requestedAddress.nativeAddress(), requestedAddress.nativeAddressLength()))
                {
                    Platform::FileDescriptor::close(m_descriptor);
                    m_descriptor = Platform::FileDescriptor::kInvalid;
                    return;
                }
                sockaddr_storage localStorage{};
                socklen_t        localLength = sizeof(localStorage);
                if (!Platform::Socket::localAddress(m_descriptor, reinterpret_cast<sockaddr *>(&localStorage), &localLength))
                {
                    Platform::FileDescriptor::close(m_descriptor);
                    m_descriptor = Platform::FileDescriptor::kInvalid;
                    return;
                }
                m_port = Core::InetAddress(localStorage, localLength).port();
            }

            /// 关闭保留的套接字：端口此时才交还内核，别的用例才有机会重新拿到它
            ~OfflinePortReservation()
            {
                if (Platform::FileDescriptor::isValid(m_descriptor))
                {
                    Platform::FileDescriptor::close(m_descriptor);
                }
            }

            OfflinePortReservation(const OfflinePortReservation &)            = delete;
            OfflinePortReservation &operator=(const OfflinePortReservation &) = delete;

            /// 保留到的端口；保留失败时为 0
            [[nodiscard]] std::uint16_t port() const noexcept
            {
                return m_port;
            }

        private:
            Platform::Socket::Initialization m_initialization;                                 ///< Winsock 生命周期
            int                              m_descriptor{Platform::FileDescriptor::kInvalid}; ///< 已 bind 未 listen 的描述符
            std::uint16_t                    m_port{0};                                        ///< 内核选出的端口
        };

        /**
         * @brief 取本进程占住的那个不可连端口
         * @return std::uint16_t 端口号；占不到时为 0（连接仍然失败，但原因不再是拒绝）
         */
        std::uint16_t unmonitoredPort()
        {
            static const OfflinePortReservation reservation;
            return reservation.port();
        }

        /**
         * @brief 构造一份指向本机未监听端口的离线配置
         * @return ConnectionConfig host 为本机回环、port 为进程内保留的空闲端口
         */
        ConnectionConfig makeOfflineConfiguration()
        {
            ConnectionConfig configuration;
            configuration.host = "127.0.0.1";
            configuration.port = unmonitoredPort();
            return configuration;
        }

    } // namespace

    // ------------------------------------------------------------------------
    // 未连接状态的初值与配置
    // ------------------------------------------------------------------------

    /**
     * @brief 钉住 databaseType()/databaseTypeName() 不依赖连接状态，离线与桩构建下都返回 Redis
     */
    TEST(RedisConnection, ReportsRedisDatabaseType)
    {
        const RedisConnection connection(ConnectionConfig::redisDefault());

        // databaseType() 不依赖连接状态，桩构建下同样是这个语义
        EXPECT_EQ(connection.databaseType(), DatabaseType::Redis);
        EXPECT_STREQ(databaseTypeName(connection.databaseType()), "Redis");
    }

    /**
     * @brief 钉住构造阶段零 IO：五个配置字段原样回显，database 不被解析成整数
     */
    TEST(RedisConnection, ConfigurationEchoesConstructorArgument)
    {
        ConnectionConfig configuration;
        configuration.host     = "redis.internal";
        configuration.port     = 6380;
        configuration.userName = "acl-user";
        configuration.password = "p@ss%word";
        configuration.database = "3"; ///< Redis 把该字段解释为键空间编号

        const RedisConnection connection(configuration);

        // 构造阶段零 IO：五个字段原样回显，键空间编号不被解析成整数
        const ConnectionConfig &stored = connection.configuration();
        EXPECT_EQ(stored.host, "redis.internal");
        EXPECT_EQ(stored.port, 6380);
        EXPECT_EQ(stored.userName, "acl-user");
        EXPECT_EQ(stored.password, "p@ss%word");
        EXPECT_EQ(stored.database, "3");
    }

    /**
     * @brief 钉住未连接状态的三项初值：连接标志为假、无原生句柄、无残留错误文本
     */
    TEST(RedisConnection, StartsDisconnectedWithoutAnyErrorRecorded)
    {
        const RedisConnection connection(ConnectionConfig::redisDefault());

        // isConnected() 的双判据（标志 + 上下文）在构造后都应为假，且没有残留错误
        EXPECT_FALSE(connection.isConnected());
        EXPECT_EQ(connection.nativeHandle(), nullptr);
        EXPECT_TRUE(connection.lastError().empty());
    }

    /**
     * @brief 钉住基类声明的连接/查询超时默认值（5000/30000 毫秒）原样生效
     */
    TEST(RedisConnection, TimeoutsStartWithDocumentedDefaults)
    {
        const RedisConnection connection(ConnectionConfig::redisDefault());

        EXPECT_EQ(connection.connectTimeout(), kDefaultConnectTimeoutMilliseconds);
        EXPECT_EQ(connection.queryTimeout(), kDefaultQueryTimeoutMilliseconds);
    }

    /**
     * @brief 钉住连接超时 setter 在 connect() 之前的往返，含 0 与负值的如实回显
     */
    TEST(RedisConnection, ConnectTimeoutSetterRoundTripsBeforeConnect)
    {
        RedisConnection connection(ConnectionConfig::redisDefault());

        connection.setConnectTimeout(kShortConnectTimeoutMilliseconds);
        EXPECT_EQ(connection.connectTimeout(), kShortConnectTimeoutMilliseconds);

        // 0 与负值由驱动折算成「不设超时」，getter 仍如实回显写入值（校验发生在 connect 阶段）
        connection.setConnectTimeout(0);
        EXPECT_EQ(connection.connectTimeout(), 0);
        connection.setConnectTimeout(-1);
        EXPECT_EQ(connection.connectTimeout(), -1);
    }

    /**
     * @brief 钉住连接与查询两个超时是彼此独立的存储，改一个不影响另一个
     */
    TEST(RedisConnection, QueryTimeoutSetterRoundTripsIndependently)
    {
        RedisConnection connection(ConnectionConfig::redisDefault());

        connection.setQueryTimeout(750);

        // 两个超时是彼此独立的存储，改一个不应影响另一个
        EXPECT_EQ(connection.queryTimeout(), 750);
        EXPECT_EQ(connection.connectTimeout(), kDefaultConnectTimeoutMilliseconds);
    }

    /** @brief 钉住未连接时改查询超时是空操作：不碰尚未建立的上下文，也不报任何错 */
    TEST(RedisConnection, QueryTimeoutChangeBeforeConnectTouchesNoHandle)
    {
        RedisConnection connection(ConnectionConfig::redisDefault());

        // 基类 setter 现在会立刻把新值通知驱动去应用；未连接与「没有 hiredis 的降级桩」都必须安静返回，
        // 建连时再由 connect() 按最新值配置上下文
        connection.setQueryTimeout(750);

        EXPECT_EQ(connection.queryTimeout(), 750);
        EXPECT_EQ(connection.nativeHandle(), nullptr);
        EXPECT_TRUE(connection.lastError().empty()) << connection.lastError();
    }

    // ------------------------------------------------------------------------
    // connect() 的离线失败路径
    // ------------------------------------------------------------------------

    /**
     * @brief 钉住空主机在本地校验处被拒：有界返回、不产生网络往返、原因中文
     */
    TEST(RedisConnection, ConnectWithEmptyHostFailsWithoutServerContact)
    {
        ConnectionConfig configuration = makeOfflineConfiguration();
        configuration.host             = "";

        RedisConnection connection(configuration);
        connection.setConnectTimeout(kShortConnectTimeoutMilliseconds);

        // 空主机在真实驱动里被挡在 redisConnectWithTimeout 之前，桩构建里更是直接失败
        const auto startedAt = std::chrono::steady_clock::now();
        EXPECT_FALSE(connection.connect());
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - startedAt);

        EXPECT_LT(elapsed.count(), kMaximumOfflineCallMilliseconds);
        EXPECT_FALSE(connection.isConnected());
        EXPECT_EQ(connection.nativeHandle(), nullptr);
        EXPECT_FALSE(connection.lastError().empty());
        EXPECT_TRUE(containsLocalizedText(connection.lastError()));
    }

    /**
     * @brief 带参流式的基类口径：未实现该路径的驱动明确拒绝并点名，不悄悄退化成整份预读
     */
    TEST(RedisConnection, ParameterizedStreamingIsRejectedByNameInsteadOfMaterializing)
    {
        RedisConnection connection(ConnectionConfig::redisDefault());

        const std::unique_ptr<DatabaseResult> result = connection.executeStreaming("GET ?", std::vector<DatabaseValue>{std::string("key")});
        EXPECT_EQ(result, nullptr);
        EXPECT_TRUE(containsLocalizedText(connection.lastError()));
        EXPECT_NE(connection.lastError().find("Redis"), std::string::npos) << connection.lastError();
        EXPECT_NE(connection.lastError().find("带参数"), std::string::npos) << connection.lastError();
    }

    /**
     * @brief 钉住主机名里的内嵌 NUL 在本地就被拒：hiredis 按 C 字符串读地址，会把它截成前半截
     * @details 截断后连上的是另一个主机（这台机器上真跑着 Redis 时甚至能连成功），而报错看起来
     *          像 DNS 或认证问题。MySQL 驱动对连接配置的同一件事早有这道闸，两条驱动必须同一口径
     */
    TEST(RedisConnection, ConnectWithEmbeddedNulInHostFailsWithoutServerContact)
    {
        ConnectionConfig configuration = makeOfflineConfiguration();
        configuration.host             = std::string("127.0.0.1") + std::string(1U, '\0') + "ignored";
        ASSERT_EQ(configuration.host.find('\0'), 9U) << "用例自己得先真的把 NUL 喂进去，否则这条断言是空的";

        RedisConnection connection(configuration);
        connection.setConnectTimeout(kShortConnectTimeoutMilliseconds);

        const auto startedAt = std::chrono::steady_clock::now();
        EXPECT_FALSE(connection.connect());
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - startedAt);

        EXPECT_LT(elapsed.count(), kMaximumOfflineCallMilliseconds) << "本地就该拒掉，不许产生一次网络往返";
        EXPECT_FALSE(connection.isConnected());
        EXPECT_NE(connection.lastError().find("NUL"), std::string::npos) << connection.lastError();
    }

    /**
     * @brief 钉住未监听端口上的 connect() 有界失败且不进入已连接状态
     */
    TEST(RedisConnection, ConnectToUnmonitoredLocalPortFailsWithinTimeout)
    {
        RedisConnection connection(makeOfflineConfiguration());
        connection.setConnectTimeout(kShortConnectTimeoutMilliseconds);

        // 回环上没有监听端口即刻收到 RST；200 毫秒只是环境异常时的上界保险
        const auto startedAt = std::chrono::steady_clock::now();
        const bool connected = connection.connect();
        const auto elapsed   = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - startedAt);

        EXPECT_FALSE(connected);
        EXPECT_LT(elapsed.count(), kMaximumOfflineCallMilliseconds);
    }

    /**
     * @brief 钉住连接失败时 lastError() 是中文说明且点明 Redis 驱动名
     */
    TEST(RedisConnection, FailedConnectRecordsLocalizedReason)
    {
        RedisConnection connection(makeOfflineConfiguration());
        connection.setConnectTimeout(kShortConnectTimeoutMilliseconds);

        ASSERT_FALSE(connection.connect());

        // 失败必须给出看得见的原因：hiredis 的 errstr 会被包进中文说明并带上底层错误码。
        // 不断言具体端口或错误码文本：实现只保证「摘取 errstr + 错误码」，端口号不必然出现在文案里
        const std::string reason = connection.lastError();
        EXPECT_FALSE(reason.empty());
        EXPECT_TRUE(containsLocalizedText(reason)) << reason;
        EXPECT_NE(reason.find("Redis"), std::string::npos) << reason;

        // 文本与码必须成对落下（与 MySQL/SQLite 的 captureError 同一口径）：只把错误码拼进文本而
        // 不写进记录，lastNativeErrorCode() 就恒为 -1，按码判重试与抛 QueryExecutionException 的调用方
        // 读到的是「这条原因没配码」，而文本里明明写着（错误码 N）
        const std::int64_t nativeCode = connection.lastNativeErrorCode();
        EXPECT_NE(nativeCode, DatabaseConnection::ErrorRecord::kUnknownNativeCode) << reason;
        EXPECT_NE(reason.find(std::to_string(nativeCode)), std::string::npos) << "文本里的错误码必须与记录里的同一个：reason=" << reason;
    }

    /**
     * @brief 钉住失败路径先摘错误文本再释放上下文：不留半开连接与悬垂句柄
     */
    TEST(RedisConnection, FailedConnectLeavesNoContextBehind)
    {
        RedisConnection connection(makeOfflineConfiguration());
        connection.setConnectTimeout(kShortConnectTimeoutMilliseconds);

        ASSERT_FALSE(connection.connect());

        // 失败路径必须「先摘 errstr、再 redisFree」，不留半开上下文，也不留悬垂错误文本
        EXPECT_FALSE(connection.isConnected());
        EXPECT_EQ(connection.nativeHandle(), nullptr);
    }

    /**
     * @brief 钉住同一对象反复失败重连不积累状态：每次都是干净失败且都给出原因
     */
    TEST(RedisConnection, RepeatedFailedConnectStaysStable)
    {
        RedisConnection connection(makeOfflineConfiguration());
        connection.setConnectTimeout(kShortConnectTimeoutMilliseconds);

        // 同一对象反复尝试不应积累状态：每次都是干净失败，每次都有原因
        for (int round = 0; round < 3; ++round)
        {
            EXPECT_FALSE(connection.connect());
            EXPECT_FALSE(connection.isConnected());
            EXPECT_EQ(connection.nativeHandle(), nullptr);
            EXPECT_FALSE(connection.lastError().empty());
        }
    }

    // ------------------------------------------------------------------------
    // 未连接时的执行入口
    // ------------------------------------------------------------------------

    /**
     * @brief 钉住未连接时 execute() 按基类契约返回 nullptr 并写中文原因
     */
    TEST(RedisConnection, ExecuteWithoutConnectionReturnsNullResult)
    {
        RedisConnection connection(ConnectionConfig::redisDefault());

        const std::unique_ptr<DatabaseResult> result = connection.execute("GET mykey");

        // 基类契约：失败一律交回空指针，原因写进 lastError()
        EXPECT_EQ(result, nullptr);
        EXPECT_FALSE(connection.lastError().empty());
        EXPECT_TRUE(containsLocalizedText(connection.lastError()));
        EXPECT_NE(connection.lastError().find("Redis"), std::string::npos) << connection.lastError();
    }

    /**
     * @brief 钉住未连接时 executeCommand() 同样返回 nullptr 且原因点明 Redis
     */
    TEST(RedisConnection, ExecuteCommandWithoutConnectionReturnsNullResult)
    {
        RedisConnection connection(ConnectionConfig::redisDefault());

        const std::vector<std::string_view>   arguments{std::string_view("GET"), std::string_view("mykey")};
        const std::unique_ptr<DatabaseResult> result = connection.executeCommand(arguments);

        EXPECT_EQ(result, nullptr);
        EXPECT_FALSE(connection.lastError().empty());
        EXPECT_NE(connection.lastError().find("Redis"), std::string::npos) << connection.lastError();
    }

    /**
     * @brief 钉住空参数检查先于连接检查，无效命令不会去碰连接状态
     */
    TEST(RedisConnection, ExecuteCommandWithEmptyArgumentsReturnsNullResult)
    {
        RedisConnection connection(ConnectionConfig::redisDefault());

        const std::vector<std::string_view>   emptyArguments;
        const std::unique_ptr<DatabaseResult> result = connection.executeCommand(emptyArguments);

        // 参数为空的检查排在连接检查之前，两条路径都不发送任何字节
        EXPECT_EQ(result, nullptr);
        EXPECT_FALSE(connection.lastError().empty());
    }

    /**
     * @brief 钉住负的键空间编号在前置校验处被拒，不会作为非法命令发往服务端
     */
    TEST(RedisConnection, SelectDatabaseRejectsNegativeIndex)
    {
        RedisConnection connection(ConnectionConfig::redisDefault());

        // 负编号在前置校验处就被拒绝，不会变成一条服务端看不懂的错误命令
        EXPECT_FALSE(connection.selectDatabase(-1));
        EXPECT_FALSE(connection.lastError().empty());
        EXPECT_NE(connection.lastError().find("Redis"), std::string::npos) << connection.lastError();
    }

    /**
     * @brief 钉住合法键空间编号在未连接时仍失败并如实回传原因，连接状态不变
     */
    TEST(RedisConnection, SelectDatabaseWithoutConnectionFails)
    {
        RedisConnection connection(ConnectionConfig::redisDefault());

        // 合法编号也救不了未连接：走 executeCommand 的失败路径，原因如实回传
        EXPECT_FALSE(connection.selectDatabase(0));
        EXPECT_FALSE(connection.lastError().empty());
        EXPECT_FALSE(connection.isConnected());
    }

    // ------------------------------------------------------------------------
    // 管道缓冲区：登记与丢弃
    // ------------------------------------------------------------------------

    /**
     * @brief 钉住切词在登记阶段完成：引号未闭合当场拒绝并给出原因
     */
    TEST(RedisConnection, PipelineCommandRejectsUnclosedQuote)
    {
        RedisConnection connection(ConnectionConfig::redisDefault());

        // 切词在登记阶段完成：引号未闭合当场反馈，不会登记半个参数等到 flush 才发现
        EXPECT_FALSE(connection.pipelineCommand("SET mykey \"unclosed"));
        EXPECT_FALSE(connection.lastError().empty());
        EXPECT_NE(connection.lastError().find("Redis"), std::string::npos) << connection.lastError();
    }

    /**
     * @brief 钉住整行空白的命令被本地拒绝，不会作为零参数命令发往服务端
     */
    TEST(RedisConnection, PipelineCommandRejectsBlankCommand)
    {
        RedisConnection connection(ConnectionConfig::redisDefault());

        // 整行只有空白等价于零参数命令，Redis 侧只会得到一条 ERR，这里直接拒绝
        EXPECT_FALSE(connection.pipelineCommand("   \t "));
        EXPECT_FALSE(connection.lastError().empty());
    }

    /**
     * @brief 钉住命令词法错误只报命令名，不回显原文里可能带着的口令
     * @details 管道登记与带参 execute 都在连接检查之前切词，失败文本会被日志与监控拿走。
     *          AUTH 的口令就写在命令原文里，整段回显等于把凭据写进 lastError()。判据同时
     *          保留正向对照：命令名必须还在，否则修成「什么都不说」会让现场无从定位。
     */
    TEST(RedisConnection, MalformedCommandTextDoesNotEchoCredentials)
    {
        RedisConnection            connection(ConnectionConfig::redisDefault());
        constexpr std::string_view kPasswordMarker = "s3cr3t-marker-not-a-real-password";

        EXPECT_FALSE(connection.pipelineCommand("AUTH \"" + std::string(kPasswordMarker)));
        const std::string pipelineReason = connection.lastError();
        EXPECT_EQ(pipelineReason.find(kPasswordMarker), std::string::npos) << "管道登记错误回显了口令：" << pipelineReason;
        EXPECT_NE(pipelineReason.find("AUTH"), std::string::npos) << "命令名没保留，诊断失去定位：" << pipelineReason;

        const std::vector<DatabaseValue> noParameters;
        EXPECT_EQ(connection.execute("AUTH \"" + std::string(kPasswordMarker), std::span<const DatabaseValue>(noParameters)), nullptr);
        const std::string executeReason = connection.lastError();
        EXPECT_EQ(executeReason.find(kPasswordMarker), std::string::npos) << "带参执行错误回显了口令：" << executeReason;
        EXPECT_NE(executeReason.find("AUTH"), std::string::npos) << "命令名没保留，诊断失去定位：" << executeReason;

        EXPECT_FALSE(connection.pipelineCommand("SET \"unclosed"));
        EXPECT_NE(connection.lastError().find("SET"), std::string::npos) << "普通命令名也该保留：" << connection.lastError();
    }

    /**
     * @brief 钉住未连接时 flush 不发送任何字节、交出空列表并丢弃已登记命令
     */
    TEST(RedisConnection, FlushPipelineWithoutConnectionReturnsNoResults)
    {
        RedisConnection connection(ConnectionConfig::redisDefault());

        static_cast<void>(connection.pipelineCommand("GET mykey"));
        const std::vector<std::unique_ptr<DatabaseResult>> results = connection.flushPipeline();

        // 未连接时整批命令一个字节都不发，原因写清「均未发送」，列表为空而不是塞 nullptr
        EXPECT_TRUE(results.empty());
        EXPECT_FALSE(connection.lastError().empty());
        EXPECT_TRUE(containsLocalizedText(connection.lastError()));
        EXPECT_NE(connection.lastError().find("Redis"), std::string::npos) << connection.lastError();

        // 登记过的命令一律丢弃：第二次 flush 面对的是空缓冲区，不会把旧命令重放到新连接上
        EXPECT_TRUE(connection.flushPipeline().empty());
    }

    /**
     * @brief 钉住真实驱动的登记阶段零 IO：未连接也允许登记且不写错误
     */
    TEST(RedisConnection, PipelineRegistrationNeedsNoConnection)
    {
        if (!kRedisDriverCompiled)
        {
            GTEST_SKIP() << "报错桩里连登记都没有意义，本用例校验真实驱动的「登记阶段零 IO」";
        }

        RedisConnection connection(ConnectionConfig::redisDefault());

        // 登记只切词入队，真正的网络往返发生在 flushPipeline()，因此未连接也允许登记
        EXPECT_TRUE(connection.pipelineCommand("SET counter 1"));
        EXPECT_TRUE(connection.lastError().empty());
        EXPECT_FALSE(connection.isConnected());
    }

    /**
     * @brief 钉住空管道不是错误：交出空列表、不写原因、不触碰连接状态
     */
    TEST(RedisConnection, FlushEmptyPipelineIsNotAnError)
    {
        if (!kRedisDriverCompiled)
        {
            GTEST_SKIP() << "报错桩里所有入口都无条件写「驱动缺失」，本用例校验真实驱动的空管道语义";
        }

        RedisConnection connection(ConnectionConfig::redisDefault());

        const std::vector<std::unique_ptr<DatabaseResult>> results = connection.flushPipeline();

        // 空管道不是错误：交出空列表且不写任何原因，也不触碰连接状态
        EXPECT_TRUE(results.empty());
        EXPECT_TRUE(connection.lastError().empty());
        EXPECT_FALSE(connection.isConnected());
    }

    // ------------------------------------------------------------------------
    // disconnect() 与析构
    // ------------------------------------------------------------------------

    /**
     * @brief 钉住未连接时 disconnect() 是幂等空操作，析构路径依赖这一点
     */
    TEST(RedisConnection, DisconnectWithoutConnectionIsSafe)
    {
        RedisConnection connection(ConnectionConfig::redisDefault());

        // 未连接且无残留上下文时是安全的空操作，析构函数会无条件走这条路径
        EXPECT_NO_THROW(connection.disconnect());
        EXPECT_NO_THROW(connection.disconnect());
        EXPECT_NO_THROW(connection.disconnect());
        EXPECT_FALSE(connection.isConnected());
    }

    /**
     * @brief 钉住连接失败后再 disconnect() 幂等且句柄保持为空
     */
    TEST(RedisConnection, DisconnectAfterFailedConnectIsSafe)
    {
        RedisConnection connection(makeOfflineConfiguration());
        connection.setConnectTimeout(kShortConnectTimeoutMilliseconds);
        ASSERT_FALSE(connection.connect());

        // connect() 的失败路径内部已断开一次，调用方再断开必须是幂等的空操作
        EXPECT_NO_THROW(connection.disconnect());
        EXPECT_FALSE(connection.isConnected());
        EXPECT_EQ(connection.nativeHandle(), nullptr);
    }

    /**
     * @brief 钉住从未连接的对象带着未发送命令析构也不抛异常、不触发 IO
     */
    /**
     * @brief 钉住「一个数据库值 → 一个 Redis 参数」的口径
     * @details 期望值全部写死成字面量（不复用被测代码的算法），这样这条口径改动时必须有人
     *          显式决定；NULL 与两种复合类型必须拒，而不是被折成一个看着能用的形状
     */
    TEST(RedisConnection, ArgumentTextMapsScalarTypesAndRefusesTheRest)
    {
        std::string errorText;

        EXPECT_EQ(RedisConnection::argumentText(DatabaseValue(std::string("a b\nc")), errorText).value_or(""), "a b\nc");
        EXPECT_EQ(RedisConnection::argumentText(DatabaseValue(std::int64_t{-42}), errorText).value_or(""), "-42");
        EXPECT_EQ(RedisConnection::argumentText(DatabaseValue(true), errorText).value_or(""), "1");
        EXPECT_EQ(RedisConnection::argumentText(DatabaseValue(false), errorText).value_or(""), "0");
        // 双精度走最短可往返表示：不是 std::to_string(double) 那种固定六位小数
        EXPECT_EQ(RedisConnection::argumentText(DatabaseValue(1.5), errorText).value_or(""), "1.5");
        // 十进制按承载文本原样交出：期望值写死，尾零少一个都算红
        EXPECT_EQ(RedisConnection::argumentText(DatabaseValue(AsynGyanis::Database::Decimal::tryParse("0.1000").value()), errorText).value_or(""), "0.1000");
        EXPECT_EQ(RedisConnection::argumentText(DatabaseValue(std::vector<std::uint8_t>{0x00, 0xFF, 0x10}), errorText).value_or(""), std::string("\0\377\020", 3));

        // NULL：Redis 没有「一个 NULL 参数」这回事
        errorText.clear();
        EXPECT_FALSE(RedisConnection::argumentText(DatabaseValue{}, errorText).has_value());
        EXPECT_NE(errorText.find("NULL"), std::string::npos) << errorText;

        // 无穷大/NaN：没有十进制文本对应物
        errorText.clear();
        EXPECT_FALSE(RedisConnection::argumentText(DatabaseValue(std::numeric_limits<double>::infinity()), errorText).has_value());
        EXPECT_NE(errorText.find("无穷大"), std::string::npos) << errorText;

        // 复合类型（List / Hash）：按元素拆是另一件事，不能拼成一个参数
        errorText.clear();
        EXPECT_FALSE(RedisConnection::argumentText(DatabaseValue(std::vector<std::string>{"a", "b"}), errorText).has_value());
        EXPECT_NE(errorText.find("复合类型"), std::string::npos) << errorText;
    }

    /**
     * @brief 钉住参数化入口在 Redis 上不再是死路，且形状判据排在连接检查之前
     * @details 基类那一档原来只会回「该驱动暂不支持参数化查询（Redis）」，而 Redis 的命令行本来就是
     *          参数数组。接通之后，一条合法的调用要走到发送路径（本用例没连接，因此看到的必须是
     *          「未连接到 Redis」而不是那句拒绝）；而写占位符、给 NULL 这两种误用在发送之前就该被挡下
     */
    TEST(RedisConnection, ParameterizedExecuteReachesTheSendPathInsteadOfRefusing)
    {
        RedisConnection                  connection(ConnectionConfig::redisDefault());
        const std::vector<DatabaseValue> scalarParameters{DatabaseValue(std::string("k")), DatabaseValue(std::string("v"))};
        const std::vector<DatabaseValue> nullParameter{DatabaseValue{}};

        static_cast<void>(connection.execute("SET", scalarParameters));
        EXPECT_EQ(connection.lastError(), "未连接到 Redis，命令未执行") << "参数化入口没有走到发送那一步：它还是基类那句「该驱动暂不支持参数化查询」吗？";

        // 占位符：Redis 没有这个语法，静默发出去会写成一个名叫 "?" 的键
        static_cast<void>(connection.execute("SET ? ?", scalarParameters));
        EXPECT_NE(connection.lastError().find("Redis 没有占位符语法"), std::string::npos) << connection.lastError();

        // NULL 参数：在发送之前拒，不需要一条连接
        static_cast<void>(connection.execute("SET k", nullParameter));
        EXPECT_NE(connection.lastError().find("NULL"), std::string::npos) << connection.lastError();

        // 命令文本本身不合法（引号未闭合）：仍是切词那一条判据先出声
        static_cast<void>(connection.execute("SET \"unclosed", scalarParameters));
        EXPECT_NE(connection.lastError().find("命令不合法"), std::string::npos) << connection.lastError();
    }

    TEST(RedisConnection, DestroyingNeverConnectedConnectionIsSafe)
    {
        // 析构无条件调用 disconnect()：从未连接过的对象安静离场即可，不应抛任何异常。
        // 缓冲区里还留着一条已登记的命令，一并验证「丢弃未发送命令」不触发 IO
        EXPECT_NO_THROW({
            RedisConnection connection(ConnectionConfig::redisDefault());
            static_cast<void>(connection.pipelineCommand("GET mykey"));
        });
    }

    /**
     * @brief 折成「秒 + 微秒」的时限先钳进 int 能表达的格，而不是窄化成负数
     * @details `readPushReply(std::chrono::milliseconds)` 收的是 64 位毫秒，而这套换算是按 int 做的：
     *          2^31 毫秒（约 24.85 天）以上会折成负数，而「取值大于 0 才算自定义等待」那句判据用的
     *          是未窄化的数——负数照样进了 `redisSetTimeout`。钳位方向取「能表达的最长」：折成 0 在
     *          hiredis 的约定里是「不设超时」，那正是调用方要长等的反面。
     */
    TEST(RedisConnection, TimeoutPartsClampWaitsThatDoNotFitAnInt)
    {
        EXPECT_EQ(Detail::makeTimeoutParts(0), (std::pair<std::int64_t, std::int64_t>{0, 0}));
        EXPECT_EQ(Detail::makeTimeoutParts(1500), (std::pair<std::int64_t, std::int64_t>{1, 500000}));
        EXPECT_EQ(Detail::makeTimeoutParts(-5), (std::pair<std::int64_t, std::int64_t>{0, 0})) << "负数被原样折进了 tv_sec";

        const std::int64_t intMaxMilliseconds = std::numeric_limits<int>::max();
        EXPECT_EQ(Detail::makeTimeoutParts(intMaxMilliseconds), (std::pair<std::int64_t, std::int64_t>{intMaxMilliseconds / 1000, (intMaxMilliseconds % 1000) * 1000}))
                << "恰好能表达的那一格被钳掉了";

        for (const std::int64_t beyondReach: {intMaxMilliseconds + 1, std::numeric_limits<std::int64_t>::max()})
        {
            const auto [secondsPart, microsecondPart] = Detail::makeTimeoutParts(beyondReach);
            EXPECT_EQ(secondsPart, intMaxMilliseconds / 1000) << "越界的等待折成了别的长度";
            EXPECT_GE(microsecondPart, 0) << "剩余微秒数为负：这一次读取的时限不可解释";
            EXPECT_LT(microsecondPart, 1000000);
        }
    }

    /**
     * @brief 钉住键存活状态的三档各自是一个不同形状
     * @details 「键不存在」「键在但永不过期」「键在且还剩多久」在服务端是一个整数的三种含义。
     *          折成两档就把「这个键没人写过」与「链路坏了」混成一件事；折成一档更会把永不过期的键
     *          当成即将过期来处理。这里钉的是模型本身，真机那一侧怎么把 -1 / -2 交回来由
     *          `TestRedisIntegration.cpp` 的同一组判据兜住
     */
    TEST(RedisConnection, KeyLifetimeModelsTheThreeServerAnswersDistinctly)
    {
        const RedisKeyLifetime absent;
        EXPECT_FALSE(absent.keyExists);
        EXPECT_FALSE(absent.hasExpiry());

        RedisKeyLifetime neverExpires;
        neverExpires.keyExists = true;
        EXPECT_TRUE(neverExpires.keyExists);
        EXPECT_FALSE(neverExpires.remainingTime.has_value());
        EXPECT_FALSE(neverExpires.hasExpiry()) << "永不过期被当成了「马上要没了」";

        RedisKeyLifetime expiring;
        expiring.keyExists     = true;
        expiring.remainingTime = std::chrono::milliseconds{500};
        EXPECT_TRUE(expiring.hasExpiry());
        EXPECT_EQ(expiring.remainingTime, std::chrono::milliseconds(500));
    }

    /**
     * @brief 钉住 SCAN 只有游标回到 "0" 才算扫完，空游标与别的数字都不算
     * @details 游标是服务端的迭代状态，本类按字符串原样透传——把它当整数解析会静默截断成一个
     *          更早的轮次，而「已经归 0」的误判会让调用方漏掉整个后半段键空间
     */
    TEST(RedisConnection, ScanPageTreatsOnlyTheZeroCursorAsFinished)
    {
        RedisScanPage first;
        EXPECT_FALSE(first.isFinished()) << "默认构造的空游标不该被当成「已扫完」";

        first.nextCursor = "17";
        EXPECT_FALSE(first.isFinished());

        first.nextCursor = "0";
        EXPECT_TRUE(first.isFinished());
    }

    /**
     * @brief 钉住两个新入口在未连接时一律「问不成」而不是交回一个看起来像答案的空档
     * @details 与 `executeCommand` 那一族同一条口径：空值 + 中文原因。把未连接答成「键不存在」
     *          或「这一页没有键」，调用方会据此删掉自己的索引或跳过一整批键
     */
    TEST(RedisConnection, KeyLifetimeAndScanPageRefuseWithoutAConnection)
    {
        RedisConnection connection(ConnectionConfig::redisDefault());

        const std::optional<RedisKeyLifetime> lifetime = connection.keyLifetime("any-key");
        EXPECT_FALSE(lifetime.has_value()) << "没连上却交回了一个键状态";
        EXPECT_TRUE(containsLocalizedText(connection.lastError())) << connection.lastError();

        // 游标为空是调用方的错，这条判据排在连接检查之前：一条本来就不合法的请求不该等到网络状态才知道
        const std::optional<RedisScanPage> refused = connection.scanPage(std::string_view{}, std::string_view{}, std::nullopt);
        EXPECT_FALSE(refused.has_value());
        EXPECT_NE(connection.lastError().find("游标"), std::string::npos) << connection.lastError();

        const std::optional<RedisScanPage> page = connection.scanPage("0", std::string_view{}, std::nullopt);
        EXPECT_FALSE(page.has_value()) << "没连上却交回了一页扫描结果";
        EXPECT_TRUE(containsLocalizedText(connection.lastError())) << connection.lastError();
    }

} // namespace AsynGyanis::Database
