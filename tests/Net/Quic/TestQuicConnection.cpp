// QuicConnection 外壳的直测：这条壳不含协议逻辑，但它持有服务端全部的「什么时候该再刷一次、
// 什么时候可以摘掉」的判据——accept 的拒绝面、路由键长度、待刷标记、活动记账、到期时刻，
// 以及两种收口的分工（requestClose 只置标志、closeNow 必须先把收口报文交出去）。
// 报文出口用假实现，因此这些用例不碰套接字，也不依赖任何对端实现。
#include "Net/Quic/QuicConnection.h"

#include "Core/Coroutine/Task.h"
#include "Core/Socket/InetAddress.h"
#include "Net/Quic/Crypto/QuicTlsContext.h"
#include "Platform/IO/Socket.h"

#include <gtest/gtest.h>

#include <openssl/ssl.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace AsynGyanis::Net
{
    namespace
    {
        /// 本端签发标识的字节数：短头报文不携带目的标识长度，路由只能按这个定长截
        constexpr std::size_t kIssuedConnectionIdLength = QuicConnection::kSourceConnectionIdLength;

        /// 客户端自报的目的标识字节数：v1 允许 20 字节以内，取 RFC 9001 附录里那个 8 字节的形状
        constexpr std::size_t kClientDestinationConnectionIdLength = 8;

        /// 用例统一采用的空闲超时：也用来核对 nextExpiry() 是不是按本端宣告的 idleTimeout 算
        constexpr std::chrono::milliseconds kIdleTimeout{5000};

        /// 只用于 TLS 会话创建的空上下文：外壳的用例不做握手，因此不需要证书与 ALPN
        std::unique_ptr<SSL_CTX, void (*)(SSL_CTX *)> makeBareTlsContext()
        {
            SSL_CTX *const rawContext = SSL_CTX_new(TLS_server_method());
            return {rawContext, [](SSL_CTX *context)
                    {
                        if (context != nullptr)
                        {
                            SSL_CTX_free(context);
                        }
                    }};
        }

        /**
         * @brief 造一条能过包头解码的客户端 Initial
         * @details 外壳只解明文头部（不 decrypt），因此载荷可以全零：首字节 0xC3 = 长头固定位 +
         *          Initial 类型 + 包号 4 字节，版本 1，两条 8 字节连接标识，零长 Token，
         *          Length=5（包号 4 字节 + 1 字节载荷）。
         * @param clientChosenDestinationId 客户端凭空造的目的标识，Initial 密钥由它推导
         * @return std::vector<std::uint8_t> 一条完整的 Initial 数据报
         */
        std::vector<std::uint8_t> makeClientInitial(const std::uint8_t clientChosenDestinationId = 0xA5)
        {
            std::vector<std::uint8_t> datagram{
                    0xC3, 0x00, 0x00, 0x00, 0x01, static_cast<std::uint8_t>(kClientDestinationConnectionIdLength),
            };
            datagram.reserve(30U);
            for (std::size_t byteIndex = 0; byteIndex < kClientDestinationConnectionIdLength; ++byteIndex)
            {
                datagram.push_back(static_cast<std::uint8_t>(clientChosenDestinationId + byteIndex));
            }
            // 源连接标识：客户端自己的临时标识，8 字节
            datagram.push_back(8);
            for (std::uint8_t byteIndex = 0; byteIndex < 8; ++byteIndex)
            {
                datagram.push_back(static_cast<std::uint8_t>(0x10 + byteIndex));
            }
            datagram.push_back(0x00); // Token 长度
            datagram.push_back(0x05); // Length：包号 4 字节 + 载荷 1 字节
            datagram.resize(datagram.size() + 5U, 0x00);
            return datagram;
        }

        /**
         * @brief 一份可直接交给 accept() 的连接配置，报文出口把写出的长度记进台账
         * @param tlsContext 供会话创建用的上下文（生命周期由调用方持有）
         * @param sentDatagramLengths 出参：每次交给发送口的报文字节数
         * @param sentDestinationAddresses 出参（可空）：每次交给发送口的目的地址文本，与长度台账逐条对应
         * @return QuicConnection::Configuration 填好的配置
         */
        QuicConnection::Configuration makeConfiguration(SSL_CTX &tlsContext, std::vector<std::size_t> &sentDatagramLengths,
                                                        std::vector<std::string> *sentDestinationAddresses = nullptr)
        {
            QuicConnection::Configuration configuration;
            configuration.tlsContext   = &tlsContext;
            configuration.idleTimeout  = kIdleTimeout;
            configuration.sendDatagram = [&sentDatagramLengths, sentDestinationAddresses](const Platform::SocketAddress &destination, const std::uint8_t *,
                                                                                          const std::size_t              length, const std::uint8_t) -> Core::Task<bool>
            {
                sentDatagramLengths.push_back(length);
                if (sentDestinationAddresses != nullptr)
                {
                    sentDestinationAddresses->push_back(Core::InetAddress(destination.storage, destination.length).toString());
                }
                co_return true;
            };
            return configuration;
        }

        /// 造一个回环 IPv4 地址（外壳只把它当对端地址搬运，不做任何网络动作）
        Platform::SocketAddress makeLoopbackAddress(const std::uint16_t port)
        {
            Platform::SocketAddress address;
            sockaddr_in             addressV4{};
            addressV4.sin_family      = AF_INET;
            addressV4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            addressV4.sin_port        = htons(port);
            std::memcpy(&address.storage, &addressV4, sizeof(addressV4));
            address.length = sizeof(addressV4);
            return address;
        }

        /**
         * @brief 一条已接受连接的夹具：持有 TLS 上下文、发送台账与被测连接
         *
         * @details 报文出口是假实现，因此协程不会真的挂起——`runToCompletion()` 用一次 resume
         *          就能跑到底，用例全程单线程，不需要事件循环。
         */
        class AcceptedConnectionFixture
        {
        public:
            explicit AcceptedConnectionFixture(const std::uint8_t clientChosenDestinationId = 0xA5) :
                m_tlsContext(makeBareTlsContext()), m_configuration(makeConfiguration(*m_tlsContext, m_sentDatagramLengths, &m_sentDestinationAddresses)),
                m_connection(QuicConnection::accept(m_configuration, makeLoopbackAddress(4433), makeLoopbackAddress(55000), makeClientInitial(clientChosenDestinationId)))
            {
            }

            AcceptedConnectionFixture(const AcceptedConnectionFixture &)            = delete;
            AcceptedConnectionFixture &operator=(const AcceptedConnectionFixture &) = delete;

            /**
             * @brief 取被测的那条已接受连接，供用例驱动收发
             * @return 连接对象引用；调用前必须先用 accepted() 确认它建起来了，否则会解空指针
             */
            [[nodiscard]] QuicConnection &connection() const
            {
                return *m_connection;
            }

            /**
             * @brief 询问 accept() 是否真的交出了一条连接
             * @details 夹具在构造时就跑完 accept()，客户端 Initial 不合规时这里会是 nullptr；用例先问
             *          这一句再取 connection()，把「握手没被接受」和「接受后行为不对」分开。
             * @return true 表示连接已建立
             */
            [[nodiscard]] bool accepted() const noexcept
            {
                return m_connection != nullptr;
            }

            /**
             * @brief 把这条连接的 flush() 跑到底
             * @details 假发送口不会真的挂起，因此一次 resume 就该到底；跑不完说明这条链上出现了
             *          没被满足的等待，那本身就是待查的问题。
             */
            void flushUntilSettled()
            {
                const Core::Task<> flushTask = m_connection->flush();
                flushTask.handle().resume();
                EXPECT_TRUE(flushTask.handle().done()) << "flush 没跑完：假发送口上出现了不该有的挂起";
            }

            /**
             * @brief 把一段字节交给 handleDatagram() 跑到底
             * @param datagram 待交付的数据报
             */
            void deliver(const std::vector<std::uint8_t> &datagram)
            {
                deliverFrom(makeLoopbackAddress(55000), datagram);
            }

            /**
             * @brief 把一段字节从指定来源地址交给 handleDatagram() 跑到底
             * @param fromAddress 这条报文看起来来自哪里（迁移用例要造「来源变了」的局面）
             * @param datagram 待交付的数据报
             */
            void deliverFrom(const Platform::SocketAddress &fromAddress, const std::vector<std::uint8_t> &datagram)
            {
                const Core::Task<> handlingTask = m_connection->handleDatagram(fromAddress, std::span<const std::uint8_t>(datagram));
                handlingTask.handle().resume();
                EXPECT_TRUE(handlingTask.handle().done()) << "handleDatagram 没跑完";
            }

            /// 已经交给发送口的报文条数
            [[nodiscard]] std::size_t sentDatagramCount() const noexcept
            {
                return m_sentDatagramLengths.size();
            }

            /// 最近一次交给发送口的目的地址文本；从没发过就是空串
            [[nodiscard]] std::string lastSentDestinationAddress() const
            {
                return m_sentDestinationAddresses.empty() ? std::string{} : m_sentDestinationAddresses.back();
            }

        private:
            std::vector<std::size_t>                      m_sentDatagramLengths{};      ///< 发送台账：每条报文的字节数
            std::vector<std::string>                      m_sentDestinationAddresses{}; ///< 发送台账：每条报文的目的地址文本，与上面逐条对应
            std::unique_ptr<SSL_CTX, void (*)(SSL_CTX *)> m_tlsContext;                 ///< 会话上下文，须比连接活得久
            QuicConnection::Configuration                 m_configuration;              ///< 交给 accept 的配置副本
            std::unique_ptr<QuicConnection>               m_connection;                 ///< 被测连接
        };
    } // namespace

    TEST(QuicConnection, DoesNotBuildAStateMachineForUnacceptableDatagrams)
    {
        auto                                tlsContext = makeBareTlsContext();
        std::vector<std::size_t>            sentLengths;
        const QuicConnection::Configuration configuration = makeConfiguration(*tlsContext, sentLengths);

        // 一条都不该被接受：解不出头部、不是长头、版本不对、类型是 Retry/Handshake/0-RTT、
        // 标识长度越过 v1 上限、Length 与实际字节数不符
        const std::vector<std::pair<const char *, std::vector<std::uint8_t>>> rejectedCases = {
                {"空数据报", {}},
                {"只有首字节与版本", {0xC3, 0x00, 0x00, 0x00, 0x01}},
                {"固定位为 0 的长头", {0x83, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00}},
                {"版本 2", {0xC3, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00}},
                {"版本为 0 的协商报文", {0xC3, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}},
                {"Retry 类型", {0xCD, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00}},
        };
        for (const auto &[caseName, datagram]: rejectedCases)
        {
            EXPECT_EQ(QuicConnection::accept(configuration, makeLoopbackAddress(4433), makeLoopbackAddress(55000), datagram), nullptr) << "被拒的那条没生效：" << caseName;
        }

        // 头部形状合法、但 Length 字段与实际字节数不符的两条：一条声明得比实收长，一条声明为 0
        std::vector<std::uint8_t> overClaiming = makeClientInitial();
        overClaiming.back()                    = 0x7F;
        overClaiming.resize(overClaiming.size() - 3U);
        EXPECT_EQ(QuicConnection::accept(configuration, makeLoopbackAddress(4433), makeLoopbackAddress(55000), overClaiming), nullptr)
                << "Length 超出实收字节的数据报被当成了合法 Initial";

        // 目的标识长度越过 v1 的 20 字节上限：放行会让路由键长度失控
        std::vector<std::uint8_t> oversizedConnectionId = makeClientInitial();
        oversizedConnectionId[5]                        = 21;
        oversizedConnectionId.resize(oversizedConnectionId.size() + 13U, 0x00);
        EXPECT_EQ(QuicConnection::accept(configuration, makeLoopbackAddress(4433), makeLoopbackAddress(55000), oversizedConnectionId), nullptr)
                << "目的标识 21 字节的数据报被当成了合法 Initial";
        EXPECT_TRUE(sentLengths.empty()) << "接受阶段的判定不该碰发送口";
    }

    TEST(QuicConnection, RefusesToAcceptWithoutACompleteConfiguration)
    {
        auto                     tlsContext = makeBareTlsContext();
        std::vector<std::size_t> sentLengths;

        // 缺 TLS 上下文：连会话都建不起来，不该往下走
        QuicConnection::Configuration missingTlsContext = makeConfiguration(*tlsContext, sentLengths);
        missingTlsContext.tlsContext                    = nullptr;
        EXPECT_EQ(QuicConnection::accept(missingTlsContext, makeLoopbackAddress(4433), makeLoopbackAddress(55000), makeClientInitial()), nullptr);

        // 缺报文出口：握手字节能解出去却没有地方写，等价于建一条必然卡死的连接
        QuicConnection::Configuration missingSender = makeConfiguration(*tlsContext, sentLengths);
        missingSender.sendDatagram                  = nullptr;
        EXPECT_EQ(QuicConnection::accept(missingSender, makeLoopbackAddress(4433), makeLoopbackAddress(55000), makeClientInitial()), nullptr);
        EXPECT_TRUE(sentLengths.empty());
    }

    TEST(QuicConnection, IssuesAFixedLengthAndDistinctRoutingKeyPerConnection)
    {
        AcceptedConnectionFixture firstConnection;
        ASSERT_TRUE(firstConnection.accepted());
        AcceptedConnectionFixture secondConnection(0xB7);
        ASSERT_TRUE(secondConnection.accepted());

        // 长度必须是外壳自己声明的那个定长：入向短头按它截目的标识，短一分则路由不中、长一分则越界
        EXPECT_EQ(firstConnection.connection().sourceConnectionId().size(), kIssuedConnectionIdLength);

        // 两条连接的标识不能相同：路由表以它为键，撞车意味着一个客户端的报文被送给另一个的会话
        EXPECT_NE(firstConnection.connection().sourceConnectionId(), secondConnection.connection().sourceConnectionId());

        // 刚接受的连接既没收口也没有待发字节：服务端的定时拍因此不会为它空跑一次 flush
        EXPECT_FALSE(firstConnection.connection().isClosed());
        EXPECT_FALSE(firstConnection.connection().needsFlush());
        EXPECT_FALSE(firstConnection.connection().hasActivity());
    }

    /**
     * @brief 每个「攒下待发字节」的入口都要把待刷标记举起来
     * @details 收报文路径会顺手 flush，但业务协程可能在它之外写数据（先 await 了定时器或磁盘）：
     *          那时唯一的补刷通道就是服务端定时拍读到的这个标记。少举一次，响应就躺到下一次报文或
     *          PTO 才出去。
     */
    TEST(QuicConnection, EveryQueuingEntryPointRaisesThePendingFlushFlag)
    {
        AcceptedConnectionFixture fixture;
        ASSERT_TRUE(fixture.accepted());
        QuicConnection &connection = fixture.connection();

        // 对端的 transport parameters 还没到手，本端的开流额度按 0 算：此时开不出流是合规的
        EXPECT_EQ(connection.openUnidirectionalStream(), -1) << "对端额度未知就放行开流，等于无视 §18.2 的流数上限";

        // 后面的入口都挂在「对端发起的那条流」上：这类流不需要本端有额度就能记账
        constexpr std::int64_t peerInitiatedBidirectionalStreamId = 0;

        const std::string                   payload = "hello";
        const std::span<const std::uint8_t> payloadBytes(reinterpret_cast<const std::uint8_t *>(payload.data()), payload.size());
        EXPECT_EQ(connection.queueStreamData(peerInitiatedBidirectionalStreamId, payloadBytes, false), payload.size()) << "正文没被收下，后面的待刷判定就全是空转";
        EXPECT_TRUE(connection.needsFlush()) << "排进去的正文没被记成待发";

        // flush 之后标记归零：否则服务端的定时拍会每拍都为这条连接空跑一次
        fixture.flushUntilSettled();
        EXPECT_FALSE(connection.needsFlush()) << "flush 跑完仍报待发：这一条连接会被定时拍反复叫起来空转";

        // 归还接收额度：对端据此决定还发不发正文，漏刷的表现是「客户端安静地不再发数据」
        connection.extendReceiveWindow(peerInitiatedBidirectionalStreamId, payload.size());
        EXPECT_TRUE(connection.needsFlush()) << "归还的接收窗口没被记成待发";

        fixture.flushUntilSettled();
        EXPECT_FALSE(connection.needsFlush());

        // 收口一条流：RESET_STREAM 与 STOP_SENDING 都要发出去，否则对端只能干等
        connection.abortStream(peerInitiatedBidirectionalStreamId, 0x100);
        EXPECT_TRUE(connection.needsFlush()) << "作废一条流没被记成待发";

        fixture.flushUntilSettled();
        EXPECT_FALSE(connection.needsFlush());
    }

    TEST(QuicConnection, TracksHowManyCoroutinesAreHoldingTheConnection)
    {
        AcceptedConnectionFixture fixture;
        ASSERT_TRUE(fixture.accepted());
        QuicConnection &connection = fixture.connection();

        {
            const QuicConnection::ActivityGuard outerGuard(connection);
            EXPECT_TRUE(connection.hasActivity());
            {
                const QuicConnection::ActivityGuard innerGuard(connection);
                EXPECT_TRUE(connection.hasActivity());
            }
            // 计数不是布尔量：只归还不干净的那一半会在摘除时把还活着的协程丢在外面
            EXPECT_TRUE(connection.hasActivity());
        }
        EXPECT_FALSE(connection.hasActivity());
    }

    TEST(QuicConnection, StopsProducingOnceCloseIsRequested)
    {
        AcceptedConnectionFixture fixture;
        ASSERT_TRUE(fixture.accepted());
        QuicConnection &connection = fixture.connection();

        const std::string                   payload = "hello";
        const std::span<const std::uint8_t> payloadBytes(reinterpret_cast<const std::uint8_t *>(payload.data()), payload.size());
        static_cast<void>(connection.queueStreamData(0, payloadBytes, false));
        fixture.flushUntilSettled();
        const std::size_t datagramCountBeforeClose = fixture.sentDatagramCount();

        connection.requestClose();
        EXPECT_TRUE(connection.isClosed());

        // 只置标志、不发收口报文：这条连接此后再也不能往发送口交东西，也开不出新流
        fixture.flushUntilSettled();
        EXPECT_EQ(fixture.sentDatagramCount(), datagramCountBeforeClose) << "已请求收口的连接还在往发送口交报文";
        EXPECT_EQ(connection.openUnidirectionalStream(), -1) << "已收口的连接还能开流";
    }

    /**
     * @brief 钉住 closeNow()：收口报文先上线，本端才认自己已经收口
     * @details 它与 requestClose() 的分工就在这条报文上——服务端的优雅收口（摘除连接、排空后关流、
     *          h3 会话不可用）都指望远端立刻知道为什么这条连接没了，而不是等满一个空闲超时。
     *          源码里那句「顺序不能反」就是这条通道的全部含义：先把 m_isClosed 置上再 flush，
     *          flush 会因标志已置而一条都不交，远端什么也收不到，而本机日志与摘除判据照常——
     *          是一处看不见的退化。上一用例恰好证明 requestClose() 那一侧一条都不发，两半合起来才钉住分工。
     */
    TEST(QuicConnection, CloseNowHandsWithThePeerBeforeClosingItself)
    {
        AcceptedConnectionFixture fixture;
        ASSERT_TRUE(fixture.accepted());
        QuicConnection &connection = fixture.connection();

        // 反放大额度（RFC 9000 §8.1）按「收到的整条数据报」计，而收口报文自己也过这道闸：一条只被打
        // 进三十来字节的连接装不下一条收口报文。先让远端多打几拍，判据才落在「closeNow 发不发」上
        for (int round = 0; round < 20; ++round)
        {
            fixture.deliver(makeClientInitial());
        }

        // 先把接受阶段该产出的报文排干净：下面判的增量才是「收口这一次」写出去的
        fixture.flushUntilSettled();
        const std::size_t datagramCountBeforeClose = fixture.sentDatagramCount();

        const Core::Task<> closeTask = connection.closeNow(0x100, "服务端正在收口");
        closeTask.handle().resume();
        ASSERT_TRUE(closeTask.handle().done()) << "closeNow 在假发送口上挂住了：它没有理由等任何东西";

        EXPECT_GT(fixture.sentDatagramCount(), datagramCountBeforeClose) << "closeNow 没把收口报文交给发送口：远端只能等空闲超时，而这条通道存在的意义就是让它立刻知道";
        EXPECT_TRUE(connection.isClosed());

        const std::size_t datagramCountAfterClose = fixture.sentDatagramCount();
        fixture.flushUntilSettled();
        EXPECT_EQ(fixture.sentDatagramCount(), datagramCountAfterClose) << "已收口的连接还在补发报文";

        // 重复收口是一条报文都不补：第二次调用连状态机都不该再进
        const Core::Task<> secondClose = connection.closeNow(0x100, "再来一次");
        secondClose.handle().resume();
        ASSERT_TRUE(secondClose.handle().done());
        EXPECT_EQ(fixture.sentDatagramCount(), datagramCountAfterClose) << "重复收口又发了一条：远端会看到两条原因冲突的收口";
    }

    /**
     * @brief 钉住收口报文也受反放大额度约束：额度不够时宁可不发
     * @details 这不是漏发而是 §8.1 的要求：服务端在未验证地址归属前发出的字节不得超过收到字节的三倍，
     *          收口也不例外，否则一条只打了一个小 Initial 的伪造报文就能让我们回吐一整包。
     *          代价写在这里：这种现场远端收不到原因，只能等空闲超时——本端日志与摘除判据照常走。
     */
    TEST(QuicConnection, CloseNowStaysSilentWhenTheAmplificationBudgetCannotFitIt)
    {
        AcceptedConnectionFixture fixture;
        ASSERT_TRUE(fixture.accepted());
        QuicConnection &connection = fixture.connection();

        // 只打过一条 Initial 的连接：允许发出的字节比一条收口报文还少
        fixture.flushUntilSettled();
        ASSERT_EQ(fixture.sentDatagramCount(), 0U) << "这条连接在收口之前就已经交过报文，反放大的现场没造出来";

        const Core::Task<> closeTask = connection.closeNow(0x100, "额度不够");
        closeTask.handle().resume();
        ASSERT_TRUE(closeTask.handle().done());

        EXPECT_EQ(fixture.sentDatagramCount(), 0U) << "越过 §8.1 把收口报文发了出去：伪造一个小 Initial 就能让我们回吐一包";
        EXPECT_TRUE(connection.isClosed()) << "报文发不出去也要认这条连接已收口，否则服务端的表项永远摘不掉";
    }

    TEST(QuicConnection, NextExpiryFollowsTheAdvertisedIdleTimeout)
    {
        AcceptedConnectionFixture fixture;
        ASSERT_TRUE(fixture.accepted());
        const QuicConnection &connection = fixture.connection();

        const auto now = std::chrono::steady_clock::now();
        // 服务端的定时拍只在「到期时刻已过」时才去问这条连接该不该收口，因此一个没有截止时刻的连接
        // 等同于永远不被检查——它可能一个字节都没发出去过，也就没有任何重传定时器会来补这一刀
        const auto expiry = connection.nextExpiry();
        ASSERT_NE(expiry, (std::chrono::steady_clock::time_point::max())) << "新建连接没有截止时刻：只发过一份报文的对端可以把这条表项永久留在路由表里";
        EXPECT_GE(expiry, now + kIdleTimeout - std::chrono::seconds{1}) << "到期时刻比宣告的空闲超时早到太多";
        EXPECT_LE(expiry, now + kIdleTimeout + std::chrono::seconds{1}) << "到期时刻比宣告的空闲超时晚到太多";
    }

    /**
     * @brief 解不开的报文既不算活动、也不该让这条连接变成「无人可收」的表项
     * @details 反放大要求解不开的包不能拿来续命（RFC 9000 §10.1），但同一条规则的另一面是：
     *          这条表项必须仍然有收口的时候。两半合起来才是可接受的拒绝服务代价——
     *          只做到前一半，攻击者拿一份解不开的 Initial 就能占掉一个永久槽位。
     */
    TEST(QuicConnection, UndecryptableDatagramsNeitherExtendTheDeadlineNorClearIt)
    {
        AcceptedConnectionFixture fixture;
        ASSERT_TRUE(fixture.accepted());
        QuicConnection &connection = fixture.connection();

        const auto expiryAfterAccept = connection.nextExpiry();
        ASSERT_NE(expiryAfterAccept, (std::chrono::steady_clock::time_point::max()));

        // 载荷不是合法的受保护报文，解密一定失败：这类报文一条都不该被当成活动
        for (int round = 0; round < 20; ++round)
        {
            fixture.deliver(makeClientInitial());
        }

        EXPECT_FALSE(connection.isClosed());
        EXPECT_EQ(connection.nextExpiry(), expiryAfterAccept) << "解不开的报文给这条连接续了命";
    }

    /**
     * @brief 服务端一侧要跟来源地址的变化：回包要打到对端现在在用的地址上（RFC 9000 §9.3）
     * @details 发往哪条路最终由状态机按「编号最高的非探测包」定，外壳这一层先把「对端地址」
     *          这一格跟上——不然对端 NAT 重绑之后什么都收不到。客户端一侧的规矩相反，见下一条
     */
    /**
     * @brief 服务端不跟解不开的来源走：伪造来源的垃圾报文既不许拽走「对端地址」，也不许挤掉在用路径的登记
     * @details 迁移只认「解得开的非探测报文」（§9.3），而解不开的报文照样能折出一个合法形状的路径标识——
     *          无条件登记与跟随等于让离路攻击者把本连接的回包重定向到自己挑的地址（§21.5.4 的伪造迁移）。
     *          地址跟随的正面（认证过的迁移要跟）由真实握手的端到端用例与核心层的迁移用例钉住：
     *          服务端每一条出站报文都要按路径标识换回地址，登记错了它们全都发不出去。
     */
    TEST(QuicConnection, KeepsThePeerAddressWhenStrayUndecryptableSourcesFloodIt)
    {
        AcceptedConnectionFixture fixture;
        ASSERT_TRUE(fixture.accepted());
        QuicConnection &connection = fixture.connection();

        fixture.deliver(makeClientInitial());
        EXPECT_EQ(connection.remoteAddress(), "127.0.0.1:55000");

        // 旁观者从 24 个伪造来源端口各打一条解不开的短头形状报文：地址表只有 8 格，
        // 「对端地址」那一格也只有一格——任何一处被拽走，收口报文就打给了伪造来源
        const std::vector<std::uint8_t> strayDatagram{0x40U, 0x01U, 0x02U, 0x03U, 0x04U};
        for (std::uint16_t port = 56001; port < 56025; ++port)
        {
            fixture.deliverFrom(makeLoopbackAddress(port), strayDatagram);
        }
        EXPECT_EQ(connection.remoteAddress(), "127.0.0.1:55000") << "服务端跟着解不开的伪造来源换了地址（§21.5.4）";

        // 出站侧也要能换回地址：先把反放大额度垫够（§8.1 按整条数据报计，不看解不解得开），
        // 再收口——收口报文查不到登记时是静默丢弃，只留一条限流日志
        for (int round = 0; round < 20; ++round)
        {
            fixture.deliver(makeClientInitial());
        }
        fixture.flushUntilSettled();
        const std::size_t datagramCountBeforeClose = fixture.sentDatagramCount();

        const Core::Task<> closeTask = connection.closeNow(0x100, "服务端正在收口");
        closeTask.handle().resume();
        ASSERT_TRUE(closeTask.handle().done()) << "closeNow 在假发送口上挂住了：它没有理由等任何东西";
        ASSERT_GT(fixture.sentDatagramCount(), datagramCountBeforeClose) << "收口报文没走到发送口：在用路径的地址被伪造来源挤掉了";
        EXPECT_EQ(fixture.lastSentDestinationAddress(), "127.0.0.1:55000") << "收口报文打给了伪造来源";
    }

    /**
     * @brief 客户端一侧不跟：陌生服务端地址的报文连「对端地址」这一格都不许动（RFC 9000 §9 的 MUST）
     * @details 「客户端收到来自陌生服务端地址的报文一律丢弃」在外壳上的第一道效果就是这一格：
     *          地址一旦被拽走，本端此后所有重传都打给那个陌生地址，而服务端按规范根本不会迁移。
     *          把 connect() 里那个标志改成真，本条立刻变红
     */
    TEST(QuicConnection, KeepsTheConfiguredServerAddressWhenAStraySourceSendsToTheClient)
    {
        std::unique_ptr<SSL_CTX, void (*)(SSL_CTX *)> tlsContext(SSL_CTX_new(TLS_client_method()),
                                                                 [](SSL_CTX *context)
                                                                 {
                                                                     if (context != nullptr)
                                                                     {
                                                                         SSL_CTX_free(context);
                                                                     }
                                                                 });
        ASSERT_NE(tlsContext.get(), nullptr);
        std::vector<std::size_t>      sentDatagramLengths;
        QuicConnection::Configuration configuration = makeConfiguration(*tlsContext, sentDatagramLengths);

        QuicClientTlsSettings clientTlsSettings;
        clientTlsSettings.hostName                       = "localhost";
        clientTlsSettings.applicationProtocolIdentifiers = {std::string{"h3"}};
        std::unique_ptr<QuicConnection> client           = QuicConnection::connect(configuration, makeLoopbackAddress(44000), makeLoopbackAddress(4433), clientTlsSettings);
        ASSERT_NE(client, nullptr);
        const std::string configuredAddress = client->remoteAddress();
        ASSERT_FALSE(configuredAddress.empty());

        // 一条来自陌生地址的垃圾报文：解不开也要走一遍收包路径，地址那一格正是在那条路上写的
        const std::vector<std::uint8_t> strayDatagram{0x40U, 0x01U, 0x02U, 0x03U, 0x04U};
        const Core::Task<>              handlingTask = client->handleDatagram(makeLoopbackAddress(55099), std::span<const std::uint8_t>(strayDatagram));
        handlingTask.handle().resume();
        EXPECT_TRUE(handlingTask.handle().done());

        EXPECT_EQ(client->remoteAddress(), configuredAddress) << "客户端跟着陌生来源换了地址：此后重传全打给一个不该认的地址（§9 的 MUST）";
    }
} // namespace AsynGyanis::Net
