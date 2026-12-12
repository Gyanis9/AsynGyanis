// TestQuicTlsContext.cpp —— QUIC 的 TLS 胶水（RFC 9001 §4.1）用例
//
// 覆盖六块：
//   1) 内存里跑完整握手：两端各一个上下文，把 TLS 记录按级别互相搬运，不碰 socket、不起网络，因此
//      结果与调度无关；轮数有上限，收敛不了就是失败而不是挂住；
//   2) 方向与级别：断言「服务端的写密钥 == 客户端的读密钥」（三个字段逐字节比），以及第一条
//      产出记录属于 Initial 级别。OpenSSL 的 crypto_send 回调不带级别参数，级别只能跟着
//      密钥切换自己维护（写方向定产出级别、读方向定入站缓冲），这两条断言正是钉住那个跟踪的；
//   3) transport parameters 原样往返：本类不解释其语义，只保证交回来的字节与对端设进去的一致；
//   4) 失败路径：喂进状态机不接受的消息要判 Failed（而不是继续等数据），且能拿到 TLS 告警码；
//   5) 参数所有权：交进来的参数缓冲在构造之后销毁也要能握手——OpenSSL 只记指针，副本必须由本类留；
//   6) OCSP 装订：客户端开启对端校验并请求状态时，装订的 GOOD 响应放行、REVOKED 响应拒握手。
// 证书用仓库内的自签夹具（与 HTTPS 用例同一份）；OCSP 用例的叶证书在运行期由该夹具签发，同样不碰外部服务。

#include "Net/Quic/Crypto/QuicTlsContext.h"

#include "ExpectedAssertions.h"
#include "NetTestSupport.h"
#include "Tls/OcspTestSupport.h"

#include <gtest/gtest.h>

#include <openssl/ocsp.h>
#include <openssl/ssl.h>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace AsynGyanis::Net
{
    namespace
    {
        using AsynGyanis::Net::TestSupport::makeBytesFromHex;

        /**
         * @brief 夹具 SSL 上下文的持有者：作用域结束即释放，避免用例中途抛异常时漏掉
         * @details 用例的上下文只在一次握手期间活着，所以既不做引用计数也不共享：谁建谁释放。
         *          禁掉拷贝正是为了让「两个持有者各自 free 同一份 SSL_CTX」不可能发生，代价是
         *          静态工厂只能把持有者移动交回调用方。建失败时内部指针为 nullptr，由取用方
         *          自行判空，本类不做断言。
         */
        class FixtureContext
        {
        public:
            FixtureContext()                                  = default;
            FixtureContext(const FixtureContext &)            = delete;
            FixtureContext &operator=(const FixtureContext &) = delete;

            /**
             * @brief 允许把建好的上下文交回调用方：删掉拷贝之后没有移动构造就 return 不出来
             * @param other 交出所有权的持有者，接管后其内部指针被置空
             */
            FixtureContext(FixtureContext &&other) noexcept : m_context(other.m_context)
            {
                other.m_context = nullptr;
            }
            /**
             * @brief 释放持有的 SSL 上下文；指针为 nullptr（工厂失败）时什么都不做
             */
            ~FixtureContext()
            {
                if (m_context != nullptr)
                {
                    SSL_CTX_free(m_context);
                }
            }

            /**
             * @brief 建一个客户端用的上下文：夹具证书是自签的，关掉校验才能握上手
             * @return 持有新上下文的夹具对象；OpenSSL 分配失败时内部指针为 nullptr
             */
            [[nodiscard]] static FixtureContext client()
            {
                FixtureContext holder;
                holder.m_context = SSL_CTX_new(TLS_client_method());
                SSL_CTX_set_min_proto_version(holder.m_context, TLS1_3_VERSION);
                SSL_CTX_set_verify(holder.m_context, SSL_VERIFY_NONE, nullptr);
                return holder;
            }

            /**
             * @brief 建一个服务端用的上下文，装上仓库内的自签证书与私钥
             * @return 持有新上下文的夹具对象；证书或私钥装载失败时已释放上下文并置 nullptr
             */
            [[nodiscard]] static FixtureContext server()
            {
                FixtureContext holder;
                holder.m_context = SSL_CTX_new(TLS_server_method());
                SSL_CTX_set_min_proto_version(holder.m_context, TLS1_3_VERSION);
                const std::string certificatePath = (std::filesystem::path(TEST_FIXTURES_DIR) / "test_cert.pem").string();
                const std::string keyPath         = (std::filesystem::path(TEST_FIXTURES_DIR) / "test_key.pem").string();
                if (SSL_CTX_use_certificate_chain_file(holder.m_context, certificatePath.c_str()) != 1 ||
                    SSL_CTX_use_PrivateKey_file(holder.m_context, keyPath.c_str(), SSL_FILETYPE_PEM) != 1)
                {
                    SSL_CTX_free(holder.m_context);
                    holder.m_context = nullptr;
                }
                return holder;
            }

            /// 建一个装订了指定 OCSP 响应的服务端上下文：叶证书与响应由测试材料提供
            [[nodiscard]] static FixtureContext serverWithStapling(const AsynGyanis::TestSupport::OcspStaplingMaterial &material)
            {
                FixtureContext holder;
                holder.m_context = SSL_CTX_new(TLS_server_method());
                SSL_CTX_set_min_proto_version(holder.m_context, TLS1_3_VERSION);
                if (SSL_CTX_use_certificate_file(holder.m_context, material.leafCertificatePath.string().c_str(), SSL_FILETYPE_PEM) != 1 ||
                    SSL_CTX_use_PrivateKey_file(holder.m_context, material.leafPrivateKeyPath.string().c_str(), SSL_FILETYPE_PEM) != 1 ||
                    !AsynGyanis::TestSupport::installStapledResponse(holder.m_context, material.responseDer))
                {
                    SSL_CTX_free(holder.m_context);
                    holder.m_context = nullptr;
                }
                return holder;
            }

            /// 建一个校验对端证书并请求 OCSP 装订的客户端上下文：签发者作为信任锚装入
            [[nodiscard]] static FixtureContext clientVerifying(const std::filesystem::path &issuerPath)
            {
                FixtureContext holder;
                holder.m_context = SSL_CTX_new(TLS_client_method());
                SSL_CTX_set_min_proto_version(holder.m_context, TLS1_3_VERSION);
                SSL_CTX_set_tlsext_status_type(holder.m_context, TLSEXT_STATUSTYPE_ocsp);
                AsynGyanis::TestSupport::enableClientVerification(holder.m_context, issuerPath);
                return holder;
            }

            /**
             * @brief 取底层 OpenSSL 上下文，交给 TLS 层直接用
             * @return 持有的 SSL_CTX*，工厂失败时是 nullptr
             */
            [[nodiscard]] SSL_CTX *get() const noexcept
            {
                return m_context;
            }

        private:
            SSL_CTX *m_context{nullptr}; ///< 底层 OpenSSL 上下文
        };

        /**
         * @brief 拼一份最小可辨识的 transport parameters 字节
         * @details 本类把这段字节当作不透明扩展交给 TLS，因此只需要形状像样：每项是
         *          「参数标识 + 长度 + 值」，都是变长整数（RFC 9000 §18）。
         * @param parameterId 首项的参数标识
         * @param valueHex 首项的值（十六进制）
         * @return std::vector<std::uint8_t> 编码结果
         */
        std::vector<std::uint8_t> makeTransportParameters(const std::uint64_t parameterId, const std::string_view valueHex)
        {
            const auto                value = makeBytesFromHex(valueHex);
            std::vector<std::uint8_t> bytes{static_cast<std::uint8_t>(parameterId), static_cast<std::uint8_t>(value.size())};
            bytes.insert(bytes.end(), value.begin(), value.end());
            // 再挂一项 initial_max_data（标识 0x04），让参数不止一项，验证拼接不会只搬第一段
            const auto maximumData = makeBytesFromHex("40ffff");
            bytes.push_back(0x04);
            bytes.push_back(static_cast<std::uint8_t>(maximumData.size()));
            bytes.insert(bytes.end(), maximumData.begin(), maximumData.end());
            return bytes;
        }

        /**
         * @brief 两侧各推进一轮握手
         * @details 这里的返回值刻意不检查：收敛与失败由外面的断言判，本函数只负责「再走一步」。
         * @param first 一侧上下文
         * @param second 另一侧上下文
         */
        void pumpBoth(QuicTlsContext &first, QuicTlsContext &second)
        {
            static_cast<void>(first.drive());
            static_cast<void>(second.drive());
        }

        /**
         * @brief 把一侧产出的 TLS 记录按级别搬到另一侧的入站缓冲
         * @param from 产出方
         * @param to 接收方
         */
        void shuttle(QuicTlsContext &from, QuicTlsContext &to)
        {
            while (const auto record = from.takeOutboundRecord())
            {
                to.feedHandshakeData(record->level, record->data);
            }
        }
    } // namespace

    /**
     * @brief 内存里跑完一次握手：两侧都完成、无告警，且对端参数原样回来
     */
    TEST(QuicTlsContext, CompletesHandshakeInMemory)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr) << "夹具证书加载失败";
        ASSERT_NE(clientContext.get(), nullptr);

        const auto     serverParameters = makeTransportParameters(0x00, "8394c8f03e515708");
        const auto     clientParameters = makeTransportParameters(0x00, "f0eec687a7eb7f48");
        QuicTlsContext server(*serverContext.get(), true, serverParameters);
        QuicTlsContext client(*clientContext.get(), false, clientParameters);

        bool isBothCompleted = false;
        for (int round = 0; round < 20; ++round)
        {
            const QuicTlsProgress serverProgress = server.drive();
            const QuicTlsProgress clientProgress = client.drive();
            shuttle(client, server);
            shuttle(server, client);
            if (serverProgress == QuicTlsProgress::Failed || clientProgress == QuicTlsProgress::Failed)
            {
                break;
            }
            if (server.isHandshakeCompleted() && client.isHandshakeCompleted())
            {
                isBothCompleted = true;
                break;
            }
        }

        ASSERT_TRUE(isBothCompleted) << "握手没能在 20 轮内收敛，说明记录搬运或级别跟踪有问题";
        EXPECT_FALSE(server.alert().has_value());
        EXPECT_FALSE(client.alert().has_value());
        EXPECT_FALSE(server.peerTransportParameters().empty());
        // 本类只搬不解释：对端设进去的字节要原样回来
        EXPECT_EQ(std::vector<std::uint8_t>(server.peerTransportParameters().begin(), server.peerTransportParameters().end()), clientParameters);
        EXPECT_EQ(std::vector<std::uint8_t>(client.peerTransportParameters().begin(), client.peerTransportParameters().end()), serverParameters);
    }

    /**
     * @brief 写密钥与对端读密钥必须逐字节相同，且第一条产出记录属于 Initial 级别
     */
    TEST(QuicTlsContext, YieldsMatchingKeysPerLevelAndTracksTransmissionLevel)
    {
        const FixtureContext serverContext = FixtureContext::server();
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(serverContext.get(), nullptr);
        const auto     parameters = makeTransportParameters(0x00, "8394c8f03e515708");
        QuicTlsContext server(*serverContext.get(), true, parameters);
        QuicTlsContext client(*clientContext.get(), false, parameters);

        // 服务端第一条产出必然是 Initial：crypto_send 不带级别，级别由写方向的密钥切换驱动，
        // 若这个跟踪错位，第一个 Flight 会带着 Handshake 级别的密钥发出去，对端解不开
        static_cast<void>(client.drive());
        shuttle(client, server);
        const QuicTlsProgress firstProgress = server.drive();
        ASSERT_NE(firstProgress, QuicTlsProgress::Failed);
        const auto firstRecord = server.takeOutboundRecord();
        ASSERT_HAS_VALUE(firstRecord) << "服务端该产出首批握手数据";
        EXPECT_EQ(firstRecord->level, QuicEncryptionLevel::Initial);
        EXPECT_FALSE(firstRecord->data.empty());
        // 取走的那条也要交回去，否则客户端缺了 ServerHello，后面的循环再怎么搬也握不完
        client.feedHandshakeData(firstRecord->level, firstRecord->data);

        for (int round = 0; round < 20; ++round)
        {
            pumpBoth(server, client);
            shuttle(client, server);
            shuttle(server, client);
            if (server.isHandshakeCompleted() && client.isHandshakeCompleted())
            {
                break;
            }
        }
        ASSERT_TRUE(server.isHandshakeCompleted());
        ASSERT_TRUE(client.isHandshakeCompleted());
        ASSERT_TRUE(server.cipherSuite().has_value());
        EXPECT_EQ(*server.cipherSuite(), *client.cipherSuite());

        for (const QuicEncryptionLevel level: {QuicEncryptionLevel::Handshake, QuicEncryptionLevel::Application})
        {
            const QuicPacketKeys *serverWriting = server.keys(level, QuicKeyDirection::Writing);
            const QuicPacketKeys *clientReading = client.keys(level, QuicKeyDirection::Reading);
            ASSERT_NE(serverWriting, nullptr);
            ASSERT_NE(clientReading, nullptr);
            EXPECT_EQ(serverWriting->encryptionKey, clientReading->encryptionKey) << "级别 " << static_cast<int>(level);
            EXPECT_EQ(serverWriting->initializationVector, clientReading->initializationVector);
            EXPECT_EQ(serverWriting->headerProtectionKey, clientReading->headerProtectionKey);
            // 两个方向必须不同：若密钥槽位方向写反，上面的相等断言仍会成立而这条会红
            EXPECT_NE(serverWriting->encryptionKey, server.keys(level, QuicKeyDirection::Reading)->encryptionKey);
        }
    }

    /**
     * @brief 对端发来当前状态不接受的消息要判失败，而不是继续等数据
     */
    TEST(QuicTlsContext, FailsOnUnparsableHandshakeData)
    {
        const FixtureContext serverContext = FixtureContext::server();
        ASSERT_NE(serverContext.get(), nullptr);
        const auto     parameters = makeTransportParameters(0x00, "8394c8f03e515708");
        QuicTlsContext server(*serverContext.get(), true, parameters);

        // 一条 ServerHello（类型 0x02）：服务端在等 ClientHello，收到它就是 unexpected_message
        // 注意这里没有 TLS 记录头——本类的入站字节就是握手消息流本身
        server.feedHandshakeData(QuicEncryptionLevel::Initial, makeBytesFromHex("0200000403030000"));
        const QuicTlsProgress progress = server.drive();
        EXPECT_EQ(progress, QuicTlsProgress::Failed);
        EXPECT_TRUE(server.alert().has_value()) << "失败要靠告警码给收口原因，不能只报个失败";
        EXPECT_FALSE(server.isHandshakeCompleted());
    }

    /**
     * @brief 服务端装订的响应说叶证书已吊销：客户端必须拒绝这次握手，并给出 OCSP 原因
     */
    TEST(QuicTlsContext, RejectsRevokedStapledOcspResponse)
    {
        const auto material = AsynGyanis::TestSupport::makeOcspStaplingMaterial("quic_ocsp_revoked", V_OCSP_CERTSTATUS_REVOKED);
        ASSERT_TRUE(material.has_value()) << "OCSP 测试材料生成失败";
        const FixtureContext serverContext = FixtureContext::serverWithStapling(*material);
        const FixtureContext clientContext = FixtureContext::clientVerifying(material->issuerCertificatePath);
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        const auto                  serverParameters = makeTransportParameters(0x00, "8394c8f03e515708");
        const auto                  clientParameters = makeTransportParameters(0x00, "f0eec687a7eb7f48");
        QuicTlsContext              server(*serverContext.get(), true, serverParameters);
        const QuicClientTlsSettings clientSettings{.hostName = "asyngyanis-ocsp-leaf"};
        QuicTlsContext              client(*clientContext.get(), false, clientParameters, &clientSettings);

        for (int round = 0; round < 20; ++round)
        {
            static_cast<void>(server.drive());
            const QuicTlsProgress clientProgress = client.drive();
            shuttle(client, server);
            shuttle(server, client);
            if (clientProgress == QuicTlsProgress::Failed)
            {
                break;
            }
            if (server.isHandshakeCompleted() && client.isHandshakeCompleted())
            {
                break;
            }
        }

        EXPECT_FALSE(client.isHandshakeCompleted()) << "吊销装订被当成了有效握手";
        EXPECT_NE(client.failureReason().find("OCSP"), std::string::npos) << client.failureReason();
        EXPECT_EQ(client.alert(), std::optional<std::uint8_t>{SSL_AD_BAD_CERTIFICATE_STATUS_RESPONSE})
                << "吊销装订要补一个本地告警码，供连接层按 RFC 9001 §4.8 映射成 CRYPTO_ERROR";
    }

    /**
     * @brief 服务端装订的响应说叶证书状态正常：握手要完成，且不留下失败原因
     */
    TEST(QuicTlsContext, AcceptsGoodStapledOcspResponse)
    {
        const auto material = AsynGyanis::TestSupport::makeOcspStaplingMaterial("quic_ocsp_good", V_OCSP_CERTSTATUS_GOOD);
        ASSERT_TRUE(material.has_value()) << "OCSP 测试材料生成失败";
        const FixtureContext serverContext = FixtureContext::serverWithStapling(*material);
        const FixtureContext clientContext = FixtureContext::clientVerifying(material->issuerCertificatePath);
        ASSERT_NE(serverContext.get(), nullptr);
        ASSERT_NE(clientContext.get(), nullptr);

        const auto                  serverParameters = makeTransportParameters(0x00, "8394c8f03e515708");
        const auto                  clientParameters = makeTransportParameters(0x00, "f0eec687a7eb7f48");
        QuicTlsContext              server(*serverContext.get(), true, serverParameters);
        const QuicClientTlsSettings clientSettings{.hostName = "asyngyanis-ocsp-leaf"};
        QuicTlsContext              client(*clientContext.get(), false, clientParameters, &clientSettings);

        for (int round = 0; round < 20; ++round)
        {
            static_cast<void>(server.drive());
            static_cast<void>(client.drive());
            shuttle(client, server);
            shuttle(server, client);
            if (server.isHandshakeCompleted() && client.isHandshakeCompleted())
            {
                break;
            }
        }

        EXPECT_TRUE(client.isHandshakeCompleted()) << client.failureReason();
        EXPECT_TRUE(client.failureReason().empty()) << "GOOD 装订不该留下失败原因：" << client.failureReason();
    }

    /**
     * @brief 交进来的参数缓冲构造完就销毁，也要能正常产出 ClientHello
     * @details OpenSSL 的 `SSL_set_quic_tls_transport_params` 只记指针不拷内容，本类必须自己留一份副本；
     *          没副本时下面这一步会读到已释放的内存（ASan 实测过：栈停在 `custom_ext_add` 里）
     */
    TEST(QuicTlsContext, OwnsTheTransportParametersItWasGiven)
    {
        const FixtureContext clientContext = FixtureContext::client();
        ASSERT_NE(clientContext.get(), nullptr);

        std::optional<QuicTlsContext> client;
        {
            const std::vector<std::uint8_t> encoded = makeTransportParameters(0x00, "8394c8f03e515708");
            client.emplace(*clientContext.get(), false, std::span<const std::uint8_t>(encoded));
        }

        ASSERT_EQ(client->drive(), QuicTlsProgress::NeedData) << "客户端第一步就是发 ClientHello，正是在这里读参数";
        const auto record = client->takeOutboundRecord();
        ASSERT_HAS_VALUE(record);
        EXPECT_FALSE(record->data.empty());
    }
} // namespace AsynGyanis::Net
