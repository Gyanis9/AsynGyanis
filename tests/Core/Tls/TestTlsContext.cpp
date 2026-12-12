// TlsContext 单元测试：证书与 CA 加载、SSL 对象创建，以及协议加固后的握手行为（使用仓库预生成证书）

#include "Core/Tls/TlsContext.h"
#include "Core/Tls/TlsPolicy.h"
#include "Core/Tls/TlsSocket.h"

#include "Base/Exception/Exception.h"
#include "Base/Exception/InvalidArgumentException.h"
#include "Core/Coroutine/Task.h"
#include "Core/EventLoop/EventLoop.h"
#include "Core/Exception/CoreException.h"
#include "Core/Socket/AsyncSocket.h"
#include "Platform/IO/FileDescriptor.h"
#include "Platform/System/ProcessInfo.h"

#include "CoreTestSupport.h"
#include "SharedFormGuards.h"

#include <gtest/gtest.h>

#include <openssl/err.h>
#include <openssl/ocsp.h>
#include <openssl/ssl.h>
#include <openssl/tls1.h>
#include <openssl/x509v3.h>

#include <cstddef>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <functional>
#include <string_view>
#include <thread>

namespace AsynGyanis::Core
{
    namespace
    {
        /// 仓库内预生成的自签测试证书（CN=asyngyanis-test，有效期至 2036）
        const std::filesystem::path kTestCertificatePath = std::filesystem::path(TEST_FIXTURES_DIR) / "test_cert.pem";

        /// 仓库内预生成的配套私钥
        const std::filesystem::path kTestKeyPath = std::filesystem::path(TEST_FIXTURES_DIR) / "test_key.pem";

        /// 客户端提供 ALPN 时的线上格式：长度字节 + "http/1.1"
        constexpr unsigned char kHttp11AlpnWireFormat[] = {8, 'h', 't', 't', 'p', '/', '1', '.', '1'};

        /// 交替推进两端的轮数上限：一次握手只要数个来回，超出上限说明是环境异常而非被测语义
        constexpr int kMaximumHandshakeRounds = 64;

        /**
         * @brief 握手结果快照：只保留断言需要的信息，不持有任何 OpenSSL 对象
         * @details 失败当时就把 OpenSSL 错误串与校验结果抄进来：错误栈是线程局部的、读取即清空，
         *           断言失败提前返回时没法再查一次；因此快照用值语义存文本与数字，不存 SSL/X509 指针
         */
        struct HandshakeOutcome
        {
            bool        serverCompleted{false};            ///< 服务端是否完成握手
            bool        clientCompleted{false};            ///< 客户端是否完成握手
            bool        setupFailed{false};                ///< 内存 BIO 对或 SSL 对象创建失败（环境问题，非被测语义）
            bool        alpnListAccepted{false};           ///< 客户端是否成功登记了 ALPN 列表
            bool        clientCertificateInstalled{false}; ///< 客户端是否成功装载了证书与私钥
            std::string serverErrorText;                   ///< 服务端失败时的 OpenSSL 错误串
            std::string clientErrorText;                   ///< 客户端失败时的 OpenSSL 错误串
            long        clientVerifyResult{0};             ///< 客户端对服务端证书的校验结果（X509_V_OK 为 0）
            int         clientErrorReason{0};              ///< 客户端失败原因码（ERR_GET_REASON）
            std::string protocolVersion;                   ///< 服务端视角协商出的协议版本
            std::string serverAlpn;                        ///< 服务端视角的 ALPN 协商结果
            std::string clientAlpn;                        ///< 客户端视角的 ALPN 协商结果
            long        serverVerifyResult{0};             ///< 服务端对客户端证书的校验结果（X509_V_OK 为 0）
            std::string stapledOcspResponse;               ///< 客户端请求并收到的 OCSP 装订响应（未装订时为空串）
            bool        sessionApplied{false};             ///< SSL_set_session 登记成功（仅带会话重连时有意义）
            bool        clientReused{false};               ///< 客户端视角本次握手命中了会话恢复
            bool        serverReused{false};               ///< 服务端视角本次握手命中了会话恢复
        };

        /**
         * @brief SSL 对象释放器，供 unique_ptr 在断言提前返回时也不泄漏
         * @details 只调 SSL_free：会话、证书等由它按引用计数处理，这里不重复释放；operator() 标 noexcept，
         *           断言提前返回触发栈展开时也不会在析构路径上再抛
         */
        struct SslDeleter
        {
            void operator()(SSL *sslHandle) const noexcept
            {
                SSL_free(sslHandle);
            }
        };

        /**
         * @brief 取出 OpenSSL 错误栈里最近一条错误描述。
         * @return std::string 错误描述文本，错误栈为空时返回空串
         */
        std::string lastOpenSslErrorText()
        {
            if (ERR_peek_last_error() == 0)
            {
                return {};
            }
            char buffer[256];
            ERR_error_string_n(ERR_peek_last_error(), buffer, sizeof(buffer));
            return buffer;
        }

        /**
         * @brief 断言动作按指定类型抛出，并交回原因正文供调用方核对
         * @tparam ExceptionType 期望的异常类型
         * @tparam Action 应当抛出的动作
         * @param action 被测动作
         * @param context 失败时附在断言后面的上下文（哪个取值、哪一步）
         * @return std::string 异常正文；没有抛出或类型不符时为空（已记失败）
         */
        template<typename ExceptionType, typename Action>
        std::string requireThrowReason(Action &&action, const std::string &context)
        {
            try
            {
                action();
            } catch (const ExceptionType &failure)
            {
                return failure.what();
            } catch (const std::exception &unexpected)
            {
                ADD_FAILURE() << context << "：抛出的异常类型不符：" << unexpected.what();
                return {};
            }
            ADD_FAILURE() << context << "：本该抛出异常，却正常返回了";
            return {};
        }

        /**
         * @brief 交替推进服务端与客户端到终态，并把过程快照写进 outcome
         * @details 内存 BIO 对的写端不阻塞，因此两端各调一次 SSL_accept/SSL_connect 交替推进即可：
         *          返回 WANT_READ 只表示还在等对端产出数据，无需套接字与事件循环，也不受时序影响。
         * @param serverSsl 服务端 SSL 对象
         * @param clientSsl 客户端 SSL 对象
         * @param outcome 出参，写入两端的完成状态与错误文本
         */
        void driveBothToTerminal(SSL *serverSsl, SSL *clientSsl, HandshakeOutcome &outcome)
        {
            bool serverTerminal = false;
            bool clientTerminal = false;
            for (int round = 0; round < kMaximumHandshakeRounds && !(serverTerminal && clientTerminal); ++round)
            {
                if (!serverTerminal)
                {
                    const int result = SSL_accept(serverSsl);
                    if (result == 1)
                    {
                        outcome.serverCompleted = true;
                        serverTerminal          = true;
                    } else if (const int error = SSL_get_error(serverSsl, result); error != SSL_ERROR_WANT_READ && error != SSL_ERROR_WANT_WRITE)
                    {
                        // 非「等对端数据」的错误即为终态失败：记下原因，清栈以免污染后续断言
                        outcome.serverErrorText = lastOpenSslErrorText();
                        ERR_clear_error();
                        serverTerminal = true;
                    }
                }

                if (!clientTerminal)
                {
                    const int result = SSL_connect(clientSsl);
                    if (result == 1)
                    {
                        outcome.clientCompleted = true;
                        clientTerminal          = true;
                    } else if (const int error = SSL_get_error(clientSsl, result); error != SSL_ERROR_WANT_READ && error != SSL_ERROR_WANT_WRITE)
                    {
                        outcome.clientErrorText   = lastOpenSslErrorText();
                        outcome.clientErrorReason = ERR_GET_REASON(ERR_peek_last_error());
                        ERR_clear_error();
                        clientTerminal = true;
                    }
                }
            }
        }

        /**
         * @brief 在单进程内用一对内存 BIO 驱动服务端与客户端完成一次握手。
         * @param serverContext 服务端上下文，通常是被测 TlsContext 的 nativeHandle()
         * @param clientContext 客户端上下文，协议版本与安全等级由调用方按场景设定
         * @param clientOffersAlpn true 时客户端登记 http/1.1，false 时完全不提供 ALPN
         * @param clientPresentsCertificate true 时客户端用仓库夹具证书/私钥作为客户端证书
         * @param clientAlpnWireFormat ALPN 线格式字节
         * @param clientAlpnWireFormatLength ALPN 线格式字节数
         * @param clientRequestsOcspStatus true 时客户端在 ClientHello 里请求 OCSP 状态（status_request）
         * @param clientServerName 非空时作为 SNI 发给服务端
         * @return HandshakeOutcome 两端的完成情况、错误文本与协商结果
         */
        HandshakeOutcome runInProcessHandshake(SSL_CTX *serverContext, SSL_CTX *clientContext, const bool clientOffersAlpn, const bool clientPresentsCertificate,
                                               const unsigned char *clientAlpnWireFormat     = kHttp11AlpnWireFormat,
                                               const unsigned int clientAlpnWireFormatLength = sizeof(kHttp11AlpnWireFormat), const bool clientRequestsOcspStatus = false,
                                               const std::filesystem::path &clientCertificatePath = kTestCertificatePath, const std::filesystem::path &clientKeyPath = kTestKeyPath,
                                               const char *clientServerName = nullptr)
        {
            HandshakeOutcome outcome;

            // 用内存 BIO 对代替真实套接字：用例不占端口、不依赖网络与事件循环，重复运行结果一致
            BIO *clientBio = nullptr;
            BIO *serverBio = nullptr;
            if (BIO_new_bio_pair(&clientBio, 0, &serverBio, 0) != 1)
            {
                outcome.setupFailed = true;
                return outcome;
            }

            const std::unique_ptr<SSL, SslDeleter> serverSsl(SSL_new(serverContext));
            const std::unique_ptr<SSL, SslDeleter> clientSsl(SSL_new(clientContext));
            if (serverSsl == nullptr || clientSsl == nullptr)
            {
                // SSL_new 失败时 BIO 还没交出去，这里自行释放，避免唯一一次失败的调用漏内存
                BIO_free(clientBio);
                BIO_free(serverBio);
                outcome.setupFailed = true;
                return outcome;
            }

            // BIO 所有权交给 SSL：同一个 BIO 兼作读/写端，传两次即可，由 SSL_free 释放
            SSL_set_bio(serverSsl.get(), serverBio, serverBio);
            SSL_set_bio(clientSsl.get(), clientBio, clientBio);

            if (clientServerName != nullptr)
            {
                // 让服务端走到 SNI 选站回调
                static_cast<void>(SSL_set_tlsext_host_name(clientSsl.get(), clientServerName));
            }

            if (clientOffersAlpn)
            {
                // 返回值 0 表示列表被接受；记录下来，避免「客户端其实没提 ALPN」被误判成协商成功
                outcome.alpnListAccepted = SSL_set_alpn_protos(clientSsl.get(), clientAlpnWireFormat, clientAlpnWireFormatLength) == 0;
            }
            if (clientPresentsCertificate)
            {
                // 客户端证书安装在 SSL 对象上：默认夹具证书自签且已在服务端信任库中，可被验通；
                // 路径参数化的场合由调用方保证同一条前提（指纹名单用例要换一张链上同样有效的证书）
                const int certificateResult = SSL_use_certificate_file(clientSsl.get(), clientCertificatePath.string().c_str(), SSL_FILETYPE_PEM);
                const int keyResult         = SSL_use_PrivateKey_file(clientSsl.get(), clientKeyPath.string().c_str(), SSL_FILETYPE_PEM);
                // 记下装载结果：夹具缺失时让用例以「客户端根本没证书」失败，而不是伪装成服务端拒绝
                outcome.clientCertificateInstalled = certificateResult == 1 && keyResult == 1;
            }
            if (clientRequestsOcspStatus)
            {
                // 请求 OCSP 状态：服务端应在 status_request 扩展的回应中携带装订响应
                SSL_set_tlsext_status_type(clientSsl.get(), TLSEXT_STATUSTYPE_ocsp);
            }

            driveBothToTerminal(serverSsl.get(), clientSsl.get(), outcome);

            if (clientRequestsOcspStatus)
            {
                // 取回装订响应：未装订时 OpenSSL 返回 -1，此时保持空串与「未收到」同义
                unsigned char *stapledResponse = nullptr;
                const long     stapledLength   = SSL_get_tlsext_status_ocsp_resp(clientSsl.get(), &stapledResponse);
                if (stapledLength > 0 && stapledResponse != nullptr)
                {
                    outcome.stapledOcspResponse.assign(reinterpret_cast<const char *>(stapledResponse), static_cast<std::size_t>(stapledLength));
                }
            }

            outcome.protocolVersion = SSL_get_version(serverSsl.get());
            // 校验结果由服务端视角给出：mTLS 用例据此断言对端证书确实被验过
            outcome.serverVerifyResult = SSL_get_verify_result(serverSsl.get());
            // 客户端那一侧同样要读：吊销用例判的是「客户端有没有认出这张证书被吊销」，
            // 只看握手成不成功分不出「没吊销」与「列表没查到所以直接放行」
            outcome.clientVerifyResult = SSL_get_verify_result(clientSsl.get());

            const unsigned char *selectedProtocol = nullptr;
            unsigned int         selectedLength   = 0;
            SSL_get0_alpn_selected(serverSsl.get(), &selectedProtocol, &selectedLength);
            if (selectedProtocol != nullptr && selectedLength > 0)
            {
                outcome.serverAlpn.assign(reinterpret_cast<const char *>(selectedProtocol), selectedLength);
            }
            SSL_get0_alpn_selected(clientSsl.get(), &selectedProtocol, &selectedLength);
            if (selectedProtocol != nullptr && selectedLength > 0)
            {
                outcome.clientAlpn.assign(reinterpret_cast<const char *>(selectedProtocol), selectedLength);
            }

            return outcome;
        }

        /**
         * @brief SSL_CTX 释放器，客户端上下文在断言提前返回时也不会泄漏
         * @details 只调 SSL_CTX_free；与 SslDeleter 分开是因为两者管的是不同层级的对象，混用会误释父上下文
         */
        struct SslContextDeleter
        {
            void operator()(SSL_CTX *context) const noexcept
            {
                SSL_CTX_free(context);
            }
        };

        using SslContextPointer = std::unique_ptr<SSL_CTX, SslContextDeleter>;

        /**
         * @brief 创建一个默认设置的客户端上下文。
         * @return SslContextPointer 客户端上下文，协议版本、安全等级与套件由调用方按场景追加设定
         */
        SslContextPointer createClientContext()
        {
            return SslContextPointer(SSL_CTX_new(TLS_client_method()));
        }
    } // namespace

    /**
     * @brief 构造即创建好 SSL_CTX：nativeHandle() 非空，后续才能加载证书
     */
    TEST(TlsContext, ConstructionInitializesNativeHandle)
    {
        const TlsContext tlsContext;
        EXPECT_NE(tlsContext.nativeHandle(), nullptr);
    }

    /**
     * @brief 构造失败以句柄为空表达而非抛异常：本类不把构造路径作为错误上报口
     */
    TEST(TlsContext, ConstructionDoesNotThrow)
    {
        EXPECT_NO_THROW([]() { TlsContext tlsContext; }());
    }

    /**
     * @brief 仓库预生成的证书/私钥对能被加载并返回 true（夹具由 TEST_FIXTURES_DIR 提供，不依赖外部服务）
     */
    TEST(TlsContext, LoadCertificateAcceptsPreGeneratedFixturePair)
    {
        const TlsContext tlsContext;

        ASSERT_TRUE(std::filesystem::exists(kTestCertificatePath));
        ASSERT_TRUE(std::filesystem::exists(kTestKeyPath));
        EXPECT_TRUE(tlsContext.loadCertificate(kTestCertificatePath.string(), kTestKeyPath.string()));
    }

    /**
     * @brief 拒绝面：证书或私钥文件不存在时返回 false，而不是崩溃或抛异常
     */
    TEST(TlsContext, LoadCertificateFailsWithNonexistentFiles)
    {
        const TlsContext tlsContext;
        EXPECT_FALSE(tlsContext.loadCertificate("/nonexistent/cert.pem", "/nonexistent/key.pem"));
    }

    /**
     * @brief 站点证书能登记，名字按大小写/端口外的写法归一（同名不同写法是替换不是多开一条规则）
     */
    TEST(TlsContext, LoadCertificateForHostAcceptsFixturePairAndNormalizesName)
    {
        const TlsContext tlsContext;

        ASSERT_TRUE(std::filesystem::exists(kTestCertificatePath));
        ASSERT_TRUE(std::filesystem::exists(kTestKeyPath));
        EXPECT_TRUE(tlsContext.loadCertificateForHost("API.Example.COM.", kTestCertificatePath.string(), kTestKeyPath.string()));
        // 归一化后同一个键：重复登记就地替换那张上下文，登记表里不会留着一条永不命中的旧条目
        EXPECT_TRUE(tlsContext.loadCertificateForHost(" api.example.com ", kTestCertificatePath.string(), kTestKeyPath.string()));
    }

    /**
     * @brief 站点证书的拒绝面与默认证书同口径：读不出来或不配对都返回 false
     * @details 配对这一步不能省：把 A 站的证书配 B 站的私钥装上，握手时才报「解密失败」，
     *          现场看不出是配置串了行
     */
    TEST(TlsContext, LoadCertificateForHostReportsUnreadableOrMismatchedMaterial)
    {
        const TlsContext tlsContext;
        EXPECT_FALSE(tlsContext.loadCertificateForHost("api.example.com", "/nonexistent/cert.pem", "/nonexistent/key.pem"));

        const std::filesystem::path localhostCertificatePath = std::filesystem::path(TEST_FIXTURES_DIR) / "test_localhost_cert.pem";
        ASSERT_TRUE(std::filesystem::exists(localhostCertificatePath));
        // 名字与私钥都不属于同一张证书：必须判失败
        EXPECT_FALSE(tlsContext.loadCertificateForHost("api.example.com", localhostCertificatePath.string(), kTestKeyPath.string()));
    }

    /**
     * @brief 不是一个可比对的 SNI 键的名字当场拒绝：收下等于登记一条永不命中的规则
     */
    TEST(TlsContext, LoadCertificateForHostRejectsNamesThatCannotBeServerNames)
    {
        const TlsContext tlsContext;

        for (const std::string_view unusable: {"", "   ", "*", "*.example.com", "api.example.com:443", "a b.example.com"})
        {
            const std::string reason = requireThrowReason<Base::InvalidArgumentException>(
                    [&] { static_cast<void>(tlsContext.loadCertificateForHost(std::string(unusable), kTestCertificatePath.string(), kTestKeyPath.string())); },
                    "「" + std::string(unusable) + "」");
            EXPECT_NE(reason.find("SNI 站点名"), std::string::npos) << "原因没有点明被拒的是站点名：「" << unusable << "」→" << reason;
            if (!unusable.empty() && unusable.find_first_of(" \t") == std::string_view::npos)
            {
                EXPECT_NE(reason.find(unusable), std::string::npos) << "原因没有点名被拒的取值：" << reason;
            }
        }
    }

    /**
     * @brief 客户端上下文不能登记站点证书：那一侧根本不对外出示身份
     */
    TEST(TlsContext, LoadCertificateForHostRejectsClientRoleContext)
    {
        const TlsContext  clientContext(TlsPolicy{}, TlsContext::Role::Client);
        const std::string reason = requireThrowReason<Base::InvalidArgumentException>(
                [&] { static_cast<void>(clientContext.loadCertificateForHost("api.example.com", kTestCertificatePath.string(), kTestKeyPath.string())); }, "客户端上下文");
        EXPECT_NE(reason.find("只有服务端上下文"), std::string::npos) << "原因没有点明角色不对：" << reason;
    }

    /**
     * @brief 证书就绪后可为有效描述符创建 SSL 对象（非空），且创建出的对象由调用方负责 SSL_free
     */
    TEST(TlsContext, CreateSslReturnsNonNullForValidDescriptor)
    {
        TlsContext tlsContext;
        ASSERT_TRUE(std::filesystem::exists(kTestCertificatePath));
        ASSERT_TRUE(tlsContext.loadCertificate(kTestCertificatePath.string(), kTestKeyPath.string()));

        int localDescriptor = -1;
        int peerDescriptor  = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(localDescriptor, peerDescriptor));

        SSL *ssl = tlsContext.createSSL(localDescriptor);
        EXPECT_NE(ssl, nullptr);

        SSL_free(ssl);
        Platform::FileDescriptor::close(localDescriptor);
        Platform::FileDescriptor::close(peerDescriptor);
    }

    /**
     * @brief nativeHandle() 是纯访问器：多次调用返回同一个 SSL_CTX 指针，不会重建上下文
     */
    TEST(TlsContext, NativeHandleReturnsSamePointerAcrossCalls)
    {
        const TlsContext tlsContext;
        SSL_CTX         *first  = tlsContext.nativeHandle();
        SSL_CTX         *second = tlsContext.nativeHandle();
        ASSERT_NE(first, nullptr);
        EXPECT_EQ(first, second);
    }

    /**
     * @brief 协议策略落在上下文本身上：最低版本 TLS 1.2、关闭压缩、安全等级至少 2
     * @details 三条加固项的配置面断言，握手面的行为由后续用例覆盖
     */
    TEST(TlsContext, ContextForbidsLegacyProtocolVersionsAndCompression)
    {
        const TlsContext tlsContext;
        SSL_CTX         *context = tlsContext.nativeHandle();
        ASSERT_NE(context, nullptr);

        // 最低版本 TLS 1.2：TLS 1.0/1.1 已由 RFC 8996 列为废弃
        EXPECT_EQ(SSL_CTX_get_min_proto_version(context), TLS1_2_VERSION);
        // CRIME 侧信道依赖压缩，服务端必须显式关闭压缩
        EXPECT_TRUE((SSL_CTX_get_options(context) & SSL_OP_NO_COMPRESSION) != 0UL);
        // 安全等级至少 2：拒绝 1024 位以下密钥与 SHA-1 签名（夹具证书为 2048 位 RSA + SHA-256）
        EXPECT_GE(SSL_CTX_get_security_level(context), 2);
    }

    /**
     * @brief 客户端策略未显式给下限时落 TLS 1.2，而不是交给 OpenSSL 的发行版默认档
     */
    TEST(TlsContext, ClientDefaultMinimumVersionIsTls12)
    {
        TlsContext client(TlsPolicy{}, TlsContext::Role::Client);
        EXPECT_EQ(SSL_CTX_get_min_proto_version(client.nativeHandle()), TLS1_2_VERSION);
    }

    /**
     * @brief 显式下限优先于默认档：策略点名 1.3 时客户端上下文不得停在 1.2
     */
    TEST(TlsContext, ClientExplicitMinimumVersionWins)
    {
        TlsPolicy policy;
        policy.minimumProtocolVersion = TlsPolicy::ProtocolVersion::Tls1_3;
        const TlsContext client(policy, TlsContext::Role::Client);
        EXPECT_EQ(SSL_CTX_get_min_proto_version(client.nativeHandle()), TLS1_3_VERSION);
    }

    /**
     * @brief 服务端不接受重协商：客户端发起的重握手是一条按单条连接放大的 CPU 消耗通道
     * @details 断言落在配置面（与本文件其余加固项同一层次）：选项位挂在 SSL_CTX 上，
     *          构造与热轮换两条创建路径因此共用同一份加固。TLS 1.3 本身没有重协商，
     *          这条只管住 1.2 及更早——而最低版本又被限制在 1.2，正是它还有用的地方。
     */
    TEST(TlsContext, ContextDisablesRenegotiation)
    {
        const TlsContext tlsContext;
        SSL_CTX         *context = tlsContext.nativeHandle();
        ASSERT_NE(context, nullptr);

        EXPECT_TRUE((SSL_CTX_get_options(context) & SSL_OP_NO_RENEGOTIATION) != 0UL)
                // 关掉这一位，一条已建立的连接就能被反复要求重做密钥交换：服务端每次都要付
                // 完整的非对称运算，而客户端只花几个包
                << "服务端没有关掉重协商：单个客户端可以在一条连接上按包比例放大服务端的 CPU 开销";
    }

    /**
     * @brief 生效的候选套件里没有 3DES/RC4/MD5/NULL/单 DES/匿名/导出级套件，且列表不为空
     * @details 断言 ctx 里最终生效的套件列表：既挡住弱算法，也挡住「把列表配空」这种
     *          看似更严、实则连握手都做不成的写法
     */
    TEST(TlsContext, ContextCipherListExcludesWeakSuites)
    {
        const TlsContext tlsContext;
        STACK_OF(SSL_CIPHER) *ciphers = SSL_CTX_get_ciphers(tlsContext.nativeHandle());
        ASSERT_NE(ciphers, nullptr);
        ASSERT_GT(sk_SSL_CIPHER_num(ciphers), 0);

        for (int index = 0; index < sk_SSL_CIPHER_num(ciphers); ++index)
        {
            const std::string cipherName = SSL_CIPHER_get_name(sk_SSL_CIPHER_value(ciphers, index));
            EXPECT_EQ(cipherName.find("3DES"), std::string::npos) << "弱套件未排除：" << cipherName;
            EXPECT_EQ(cipherName.find("CBC3"), std::string::npos) << "弱套件未排除：" << cipherName;
            EXPECT_EQ(cipherName.find("DES-CBC"), std::string::npos) << "弱套件未排除：" << cipherName;
            EXPECT_EQ(cipherName.find("RC4"), std::string::npos) << "弱套件未排除：" << cipherName;
            EXPECT_EQ(cipherName.find("MD5"), std::string::npos) << "弱套件未排除：" << cipherName;
            EXPECT_EQ(cipherName.find("NULL"), std::string::npos) << "弱套件未排除：" << cipherName;
            EXPECT_EQ(cipherName.find("ADH"), std::string::npos) << "匿名套件未排除：" << cipherName;
            EXPECT_EQ(cipherName.find("AECDH"), std::string::npos) << "匿名套件未排除：" << cipherName;
            EXPECT_EQ(cipherName.find("EXP"), std::string::npos) << "导出级套件未排除：" << cipherName;
        }
    }

    /**
     * @brief 加固后的上下文仍能与 TLS 1.2 客户端完成握手
     * @details 同时钉住「安全等级 2 不会拦掉 2048 位 RSA + SHA-256 的仓库夹具证书」，
     *          这正是安全等级取 2 而不降到 1 的依据
     */
    TEST(TlsContext, HardenedContextCompletesTls12Handshake)
    {
        ASYN_SKIP_IF_TLS_HARNESS_IS_CROSS_INSTANCE();
        TlsContext tlsContext;
        ASSERT_TRUE(tlsContext.loadCertificate(kTestCertificatePath.string(), kTestKeyPath.string()));

        SslContextPointer clientContext = createClientContext();
        ASSERT_NE(clientContext, nullptr);
        ASSERT_NE(SSL_CTX_set_max_proto_version(clientContext.get(), TLS1_2_VERSION), 0);

        const HandshakeOutcome outcome = runInProcessHandshake(tlsContext.nativeHandle(), clientContext.get(), false, false);

        ASSERT_FALSE(outcome.setupFailed);
        EXPECT_TRUE(outcome.serverCompleted) << outcome.serverErrorText;
        EXPECT_TRUE(outcome.clientCompleted) << outcome.clientErrorText;
        EXPECT_EQ(outcome.protocolVersion, "TLSv1.2");
    }

    /**
     * @brief 只支持 TLS 1.0 的客户端握手必须失败，且拒绝来自服务端
     * @details 客户端安全等级降到 0 才发得出 TLS 1.0 的 ClientHello，否则失败会发生在客户端本地，
     *          测不到服务端的最低版本策略；客户端收到 protocol_version 告警即证明是服务端拒绝的
     */
    TEST(TlsContext, Tls10OnlyClientHandshakeIsRejected)
    {
        ASYN_SKIP_IF_TLS_HARNESS_IS_CROSS_INSTANCE();
        TlsContext tlsContext;
        ASSERT_TRUE(tlsContext.loadCertificate(kTestCertificatePath.string(), kTestKeyPath.string()));

        SslContextPointer clientContext = createClientContext();
        ASSERT_NE(clientContext, nullptr);
        SSL_CTX_set_security_level(clientContext.get(), 0);
        ASSERT_NE(SSL_CTX_set_cipher_list(clientContext.get(), "DEFAULT:@SECLEVEL=0"), 0);
        ASSERT_NE(SSL_CTX_set_min_proto_version(clientContext.get(), TLS1_VERSION), 0);
        ASSERT_NE(SSL_CTX_set_max_proto_version(clientContext.get(), TLS1_VERSION), 0);

        const HandshakeOutcome outcome = runInProcessHandshake(tlsContext.nativeHandle(), clientContext.get(), false, false);

        ASSERT_FALSE(outcome.setupFailed);
        EXPECT_FALSE(outcome.serverCompleted) << "服务端不应接受只支持 TLS 1.0 的客户端";
        EXPECT_FALSE(outcome.serverErrorText.empty()) << "服务端应给出拒绝原因";
        EXPECT_FALSE(outcome.clientCompleted) << "客户端也不应完成握手";
        EXPECT_EQ(outcome.clientErrorReason, SSL_R_TLSV1_ALERT_PROTOCOL_VERSION) << outcome.clientErrorText;
    }

    /**
     * @brief 显式套件列表没有把协议版本封死在 1.2：TLS 1.3 客户端仍能完成握手
     */
    TEST(TlsContext, Tls13ClientHandshakeStillSucceeds)
    {
        ASYN_SKIP_IF_TLS_HARNESS_IS_CROSS_INSTANCE();
        TlsContext tlsContext;
        ASSERT_TRUE(tlsContext.loadCertificate(kTestCertificatePath.string(), kTestKeyPath.string()));

        SslContextPointer clientContext = createClientContext();
        ASSERT_NE(clientContext, nullptr);
        ASSERT_NE(SSL_CTX_set_min_proto_version(clientContext.get(), TLS1_3_VERSION), 0);
        ASSERT_NE(SSL_CTX_set_max_proto_version(clientContext.get(), TLS1_3_VERSION), 0);

        const HandshakeOutcome outcome = runInProcessHandshake(tlsContext.nativeHandle(), clientContext.get(), false, false);

        ASSERT_FALSE(outcome.setupFailed);
        EXPECT_TRUE(outcome.serverCompleted) << outcome.serverErrorText;
        EXPECT_TRUE(outcome.clientCompleted) << outcome.clientErrorText;
        EXPECT_EQ(outcome.protocolVersion, "TLSv1.3");
    }

    /**
     * @brief 客户端提供 http/1.1 时 ALPN 协商结果就是 http/1.1（本框架不做 HTTP/2）
     */
    TEST(TlsContext, AlpnNegotiatesHttp11WhenClientOffersIt)
    {
        ASYN_SKIP_IF_TLS_HARNESS_IS_CROSS_INSTANCE();
        TlsContext tlsContext;
        ASSERT_TRUE(tlsContext.loadCertificate(kTestCertificatePath.string(), kTestKeyPath.string()));

        SslContextPointer clientContext = createClientContext();
        ASSERT_NE(clientContext, nullptr);
        ASSERT_NE(SSL_CTX_set_max_proto_version(clientContext.get(), TLS1_2_VERSION), 0);

        const HandshakeOutcome outcome = runInProcessHandshake(tlsContext.nativeHandle(), clientContext.get(), true, false);

        ASSERT_FALSE(outcome.setupFailed);
        // 前提校验：客户端确实登记了 ALPN 列表，否则协商结果无从谈起
        ASSERT_TRUE(outcome.alpnListAccepted) << "客户端未能登记 ALPN 列表";
        EXPECT_TRUE(outcome.serverCompleted) << outcome.serverErrorText;
        EXPECT_TRUE(outcome.clientCompleted) << outcome.clientErrorText;
        EXPECT_EQ(outcome.serverAlpn, "http/1.1");
        EXPECT_EQ(outcome.clientAlpn, "http/1.1");
    }

    /**
     * @brief 客户端不提供 ALPN 时握手照常完成，且两端都没有协商结果
     * @details 钉住 NOACK 分支：不能因为对端没提 ALPN 就拒绝连接
     */
    TEST(TlsContext, AlpnIsSkippedWhenClientDoesNotOfferIt)
    {
        ASYN_SKIP_IF_TLS_HARNESS_IS_CROSS_INSTANCE();
        TlsContext tlsContext;
        ASSERT_TRUE(tlsContext.loadCertificate(kTestCertificatePath.string(), kTestKeyPath.string()));

        SslContextPointer clientContext = createClientContext();
        ASSERT_NE(clientContext, nullptr);
        ASSERT_NE(SSL_CTX_set_max_proto_version(clientContext.get(), TLS1_2_VERSION), 0);

        const HandshakeOutcome outcome = runInProcessHandshake(tlsContext.nativeHandle(), clientContext.get(), false, false);

        ASSERT_FALSE(outcome.setupFailed);
        EXPECT_TRUE(outcome.serverCompleted) << outcome.serverErrorText;
        EXPECT_TRUE(outcome.clientCompleted) << outcome.clientErrorText;
        EXPECT_TRUE(outcome.serverAlpn.empty());
        EXPECT_TRUE(outcome.clientAlpn.empty());
    }

    /**
     * @brief CA 文件不存在时 loadClientCertificateAuthority() 返回 false，而不是抛异常或静默成功
     */
    TEST(TlsContext, LoadingClientCertificateAuthorityRejectsMissingFile)
    {
        const TlsContext tlsContext;
        EXPECT_FALSE(tlsContext.loadClientCertificateAuthority("/nonexistent/ca.pem"));
    }

    /**
     * @brief 加载仓库夹具证书作为 CA 成功后，可以开启客户端证书校验（校验模式被置位）
     */
    TEST(TlsContext, LoadingClientCertificateAuthorityAcceptsFixtureCertificate)
    {
        TlsContext tlsContext;
        ASSERT_TRUE(std::filesystem::exists(kTestCertificatePath));
        ASSERT_TRUE(tlsContext.loadClientCertificateAuthority(kTestCertificatePath.string()));

        EXPECT_NO_THROW(tlsContext.setClientCertificateRequired(true));
        EXPECT_EQ(SSL_CTX_get_verify_mode(tlsContext.nativeHandle()), SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT);
    }

    /**
     * @brief 没有可用 CA 就要求客户端证书时必须拒绝，且文案指出修复方式
     * @details 覆盖两种「没有 CA」的情形：从未加载过，以及加载失败过（失败不算已加载）；
     *          传 false 关闭校验则不依赖 CA，任何状态下都接受
     */
    TEST(TlsContext, RequiringClientCertificateWithoutAuthorityThrows)
    {
        TlsContext tlsContext;

        try
        {
            tlsContext.setClientCertificateRequired(true);
            FAIL() << "未加载 CA 时要求客户端证书应当抛出 CoreException";
        } catch (const CoreException &exception)
        {
            // 文案要能指导修复：先加载 CA，或改传 false 关闭校验
            const std::string message = exception.what();
            EXPECT_NE(message.find("loadClientCertificateAuthority"), std::string::npos) << message;
            EXPECT_NE(message.find("setClientCertificateRequired(false)"), std::string::npos) << message;
        }

        // 异常类型要落在框架基类上，调用方能用一条 catch 兜住；文案仍要指向修复动作
        const std::string baseReason = requireThrowReason<Base::Exception>([&] { tlsContext.setClientCertificateRequired(true); }, "基类捕获");
        EXPECT_NE(baseReason.find("loadClientCertificateAuthority"), std::string::npos) << "原因没有给修复动作：" << baseReason;

        // 加载失败同样不算「已加载」：此后依然必须拒绝
        EXPECT_FALSE(tlsContext.loadClientCertificateAuthority("/nonexistent/ca.pem"));
        const std::string unloadedReason = requireThrowReason<CoreException>([&] { tlsContext.setClientCertificateRequired(true); }, "CA 加载失败之后");
        EXPECT_NE(unloadedReason.find("尚未加载"), std::string::npos) << "原因没有点明缺少信任库：" << unloadedReason;

        // 关闭校验不需要 CA：任何状态下调用都应当被接受
        EXPECT_NO_THROW(tlsContext.setClientCertificateRequired(false));
    }

    /**
     * @brief 要求客户端证书后，不带证书的连接在握手阶段就被拒绝
     */
    TEST(TlsContext, RequiredClientCertificateRejectsClientWithoutCertificate)
    {
        ASYN_SKIP_IF_TLS_HARNESS_IS_CROSS_INSTANCE();
        TlsContext tlsContext;
        ASSERT_TRUE(tlsContext.loadCertificate(kTestCertificatePath.string(), kTestKeyPath.string()));
        ASSERT_TRUE(tlsContext.loadClientCertificateAuthority(kTestCertificatePath.string()));
        tlsContext.setClientCertificateRequired(true);

        SslContextPointer clientContext = createClientContext();
        ASSERT_NE(clientContext, nullptr);
        ASSERT_NE(SSL_CTX_set_max_proto_version(clientContext.get(), TLS1_2_VERSION), 0);

        const HandshakeOutcome outcome = runInProcessHandshake(tlsContext.nativeHandle(), clientContext.get(), false, false);

        ASSERT_FALSE(outcome.setupFailed);
        EXPECT_FALSE(outcome.serverCompleted) << "要求客户端证书时不得放过未出示证书的连接";
        EXPECT_FALSE(outcome.serverErrorText.empty());
        EXPECT_FALSE(outcome.clientCompleted) << outcome.clientErrorText;
    }

    /**
     * @brief 要求客户端证书时，出示受信证书的连接握手成功，且服务端确实做了链校验
     * @details 夹具证书自签且已作为 CA 加载，因此对端出示它即可被验通；校验结果为
     *          X509_V_OK（0）说明走的是真实校验路径，而不是跳过校验放行
     */
    TEST(TlsContext, RequiredClientCertificateAcceptsClientPresentingTrustedCertificate)
    {
        ASYN_SKIP_IF_TLS_HARNESS_IS_CROSS_INSTANCE();
        TlsContext tlsContext;
        ASSERT_TRUE(tlsContext.loadCertificate(kTestCertificatePath.string(), kTestKeyPath.string()));
        ASSERT_TRUE(tlsContext.loadClientCertificateAuthority(kTestCertificatePath.string()));
        tlsContext.setClientCertificateRequired(true);

        SslContextPointer clientContext = createClientContext();
        ASSERT_NE(clientContext, nullptr);
        ASSERT_NE(SSL_CTX_set_max_proto_version(clientContext.get(), TLS1_2_VERSION), 0);

        const HandshakeOutcome outcome = runInProcessHandshake(tlsContext.nativeHandle(), clientContext.get(), false, true);

        ASSERT_FALSE(outcome.setupFailed);
        // 前提校验：客户端确实装了证书与私钥，否则下面的校验结果无从谈起
        ASSERT_TRUE(outcome.clientCertificateInstalled) << "客户端未能装载夹具证书/私钥";
        EXPECT_TRUE(outcome.serverCompleted) << outcome.serverErrorText;
        EXPECT_TRUE(outcome.clientCompleted) << outcome.clientErrorText;
        EXPECT_EQ(outcome.serverVerifyResult, X509_V_OK);
    }

    namespace
    {
        /// 临时文件路径工厂在文件更靠下处定义（与其它临时件共用一份命名规则）：这里先声明后引用
        [[nodiscard]] std::filesystem::path makeUniqueTemporaryPath(std::string_view tag);

        /**
         * @brief 计算一份 PEM 证书的 SHA-256 指纹（64 位小写十六进制；与名单格式同一口径）
         * @param certificatePath 证书文件路径
         * @return 指纹文本；读不出证书时为空串
         */
        [[nodiscard]] std::string sha256FingerprintOfCertificateFile(const std::filesystem::path &certificatePath)
        {
            std::ifstream source(certificatePath, std::ios::binary);
            if (!source)
            {
                return {};
            }
            // 逐行读齐（PEM 是 ASCII 文本；不引 <iterator> 只为免一处多余依赖）
            std::string pemText;
            std::string line;
            while (std::getline(source, line))
            {
                pemText += line;
                pemText.push_back('\n');
            }
            const std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new_mem_buf(pemText.data(), static_cast<int>(pemText.size())), &BIO_free);
            if (bio == nullptr)
            {
                return {};
            }
            const std::unique_ptr<X509, decltype(&X509_free)> certificate(PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr), &X509_free);
            if (certificate == nullptr)
            {
                return {};
            }
            unsigned char digest[EVP_MAX_MD_SIZE] = {};
            unsigned int  digestLength            = 0;
            if (X509_digest(certificate.get(), EVP_sha256(), digest, &digestLength) != 1)
            {
                return {};
            }
            std::string fingerprint;
            fingerprint.reserve(64);
            constexpr char kHexDigits[] = "0123456789abcdef";
            for (unsigned int index = 0; index < digestLength; ++index)
            {
                fingerprint.push_back(kHexDigits[digest[index] >> 4U]);
                fingerprint.push_back(kHexDigits[digest[index] & 0x0FU]);
            }
            return fingerprint;
        }

        /**
         * @brief 把若干份 PEM 证书按序拼成一份临时 CA 包（信任库支持一文件多证书）
         * @param sourcePaths 待拼接的证书文件
         * @return std::filesystem::path 临时文件路径；任一源读不出时为空
         */
        [[nodiscard]] std::filesystem::path makeCertificateBundleFile(const std::vector<std::filesystem::path> &sourcePaths)
        {
            std::string bundle;
            for (const std::filesystem::path &sourcePath: sourcePaths)
            {
                std::ifstream source(sourcePath, std::ios::binary);
                if (!source)
                {
                    return {};
                }
                std::string line;
                while (std::getline(source, line))
                {
                    bundle += line;
                    bundle.push_back('\n');
                }
            }
            const std::filesystem::path bundlePath = makeUniqueTemporaryPath("ca_bundle");
            std::ofstream               output(bundlePath, std::ios::binary);
            if (!output)
            {
                return {};
            }
            output << bundle;
            output.close();
            return bundlePath;
        }

        /**
         * @brief 临时设置一个环境变量，析构时恢复原值
         * @details OpenSSL 的默认信任库路径读 SSL_CERT_FILE/SSL_CERT_DIR；用例把
         *          SSL_CERT_FILE 指到仓库夹具，判据就不依赖机器装了什么根证书
         */
        class ScopedEnvironmentVariable
        {
        public:
            ScopedEnvironmentVariable(const char *name, const std::string &value) : m_name(name)
            {
                if (const std::optional<std::string> previous = Platform::ProcessInfo::environmentVariable(name); previous.has_value())
                {
                    m_previous = *previous;
                }
#if ASYN_PLATFORM_WIN32
                static_cast<void>(_putenv_s(name, value.c_str()));
#else
                static_cast<void>(::setenv(name, value.c_str(), 1));
#endif
            }

            /**
             * @brief 还原构造时记下的变量值；原来不存在就重新抹掉
             * @details Windows 上 _putenv_s 只能置空串、无法删变量，因此「原来没有」这一支与 POSIX 的 unsetenv 不等价，
             *           测试里用到的变量本来就不该依赖这个差别
             */
            ~ScopedEnvironmentVariable()
            {
#if ASYN_PLATFORM_WIN32
                static_cast<void>(_putenv_s(m_name.c_str(), m_previous.has_value() ? m_previous->c_str() : ""));
#else
                if (m_previous.has_value())
                {
                    static_cast<void>(::setenv(m_name.c_str(), m_previous->c_str(), 1));
                } else
                {
                    static_cast<void>(::unsetenv(m_name.c_str()));
                }
#endif
            }

            ScopedEnvironmentVariable(const ScopedEnvironmentVariable &)            = delete;
            ScopedEnvironmentVariable &operator=(const ScopedEnvironmentVariable &) = delete;

        private:
            std::string                m_name;
            std::optional<std::string> m_previous;
        };
    } // namespace

    /**
     * @brief 指纹名单的两端：链上有效且被点名的放行，链上有效但未被点名的拒绝
     * @details 判别力的关键在对照组：先不设名单跑一次同样链上有效的未点名证书，它必须握手成功——
     *          这才证明后面的拒绝来自名单，而不是链校验顺手把它挡了。证书对用「同一信任库里两张自签
     *          证书」构造：信任库装一份两证书的 CA 包，客户端分别出示 `test_cert.pem`（被点名）与
     *          `test_localhost_cert.pem`（未点名）。
     */
    TEST(TlsContext, PeerFingerprintAllowlistAcceptsListedAndRejectsUnlistedCertificate)
    {
        ASYN_SKIP_IF_TLS_HARNESS_IS_CROSS_INSTANCE();
        const std::filesystem::path unlistedCertificatePath = std::filesystem::path(TEST_FIXTURES_DIR) / "test_localhost_cert.pem";
        const std::filesystem::path unlistedKeyPath         = std::filesystem::path(TEST_FIXTURES_DIR) / "test_localhost_key.pem";
        const std::string           listedFingerprint       = sha256FingerprintOfCertificateFile(kTestCertificatePath);
        ASSERT_EQ(listedFingerprint.size(), 64U) << "被点名证书的指纹没算出来：用例前提不成立";

        const std::filesystem::path bundlePath = makeCertificateBundleFile({kTestCertificatePath, unlistedCertificatePath});
        ASSERT_FALSE(bundlePath.empty()) << "CA 包没造出来：用例前提不成立";

        // 对照组：不设名单时，未点名的那张证书链上有效，握手必须成功
        {
            TlsContext withoutList;
            ASSERT_TRUE(withoutList.loadCertificate(kTestCertificatePath.string(), kTestKeyPath.string()));
            ASSERT_TRUE(withoutList.loadClientCertificateAuthority(bundlePath.string()));
            withoutList.setClientCertificateRequired(true);

            SslContextPointer clientContext = createClientContext();
            ASSERT_NE(clientContext, nullptr);
            ASSERT_NE(SSL_CTX_set_max_proto_version(clientContext.get(), TLS1_2_VERSION), 0);
            const HandshakeOutcome outcome = runInProcessHandshake(withoutList.nativeHandle(), clientContext.get(), false, true, kHttp11AlpnWireFormat,
                                                                   sizeof(kHttp11AlpnWireFormat), false, unlistedCertificatePath, unlistedKeyPath);
            ASSERT_FALSE(outcome.setupFailed);
            ASSERT_TRUE(outcome.clientCertificateInstalled) << "对照组客户端未能装载证书/私钥：用例前提不成立";
            ASSERT_TRUE(outcome.serverCompleted) << "对照组：链上有效的未点名证书在未设名单时也必须通过，否则后面的拒绝证明不了是名单干的：" << outcome.serverErrorText;
        }

        TlsContext withList;
        ASSERT_TRUE(withList.loadCertificate(kTestCertificatePath.string(), kTestKeyPath.string()));
        ASSERT_TRUE(withList.loadClientCertificateAuthority(bundlePath.string()));
        withList.setClientCertificateRequired(true);
        ASSERT_NO_THROW(withList.setPeerFingerprintAllowlist({listedFingerprint}));

        // 被点名的那张：放行
        {
            SslContextPointer clientContext = createClientContext();
            ASSERT_NE(clientContext, nullptr);
            ASSERT_NE(SSL_CTX_set_max_proto_version(clientContext.get(), TLS1_2_VERSION), 0);
            const HandshakeOutcome outcome = runInProcessHandshake(withList.nativeHandle(), clientContext.get(), false, true);
            ASSERT_FALSE(outcome.setupFailed);
            EXPECT_TRUE(outcome.serverCompleted) << "被点名的客户端证书被拒了：" << outcome.serverErrorText;
            EXPECT_EQ(outcome.serverVerifyResult, static_cast<long>(X509_V_OK));
        }

        // 链上有效但未被点名的那张：拒绝（对照组的成功证明这个拒绝来自名单）
        {
            SslContextPointer clientContext = createClientContext();
            ASSERT_NE(clientContext, nullptr);
            ASSERT_NE(SSL_CTX_set_max_proto_version(clientContext.get(), TLS1_2_VERSION), 0);
            const HandshakeOutcome outcome = runInProcessHandshake(withList.nativeHandle(), clientContext.get(), false, true, kHttp11AlpnWireFormat, sizeof(kHttp11AlpnWireFormat),
                                                                   false, unlistedCertificatePath, unlistedKeyPath);
            ASSERT_FALSE(outcome.setupFailed);
            EXPECT_FALSE(outcome.serverCompleted) << "链上有效但未被点名的证书握手成功了：名单没有生效";
        }

        std::filesystem::remove(bundlePath);
    }

    /**
     * @brief 钉住：指纹名单在 SNI 换到站点上下文之后仍然生效——被点名的放行、未点名的拒绝
     * @details 校验回调挂在 SSL 对象上，但查名单时按「当前 SSL_CTX」的登记；站点上下文
     *          没有这份登记时，回调会 fail-closed，把所有 SNI 连接拒掉。
     */
    TEST(TlsContext, PeerFingerprintAllowlistSurvivesServerNameSwitch)
    {
        ASYN_SKIP_IF_TLS_HARNESS_IS_CROSS_INSTANCE();
        const std::filesystem::path unlistedCertificatePath = std::filesystem::path(TEST_FIXTURES_DIR) / "test_localhost_cert.pem";
        const std::filesystem::path unlistedKeyPath         = std::filesystem::path(TEST_FIXTURES_DIR) / "test_localhost_key.pem";
        const std::string           listedFingerprint       = sha256FingerprintOfCertificateFile(kTestCertificatePath);
        ASSERT_EQ(listedFingerprint.size(), 64U) << "被点名证书的指纹没算出来：用例前提不成立";

        const std::filesystem::path bundlePath = makeCertificateBundleFile({kTestCertificatePath, unlistedCertificatePath});
        ASSERT_FALSE(bundlePath.empty()) << "CA 包没造出来：用例前提不成立";

        TlsContext server;
        ASSERT_TRUE(server.loadCertificate(kTestCertificatePath.string(), kTestKeyPath.string()));
        ASSERT_TRUE(server.loadClientCertificateAuthority(bundlePath.string()));
        server.setClientCertificateRequired(true);
        // 先登记站点、再设名单：站点上下文的登记要在 setter 里同步拿到新名单
        ASSERT_TRUE(server.loadCertificateForHost("api.example.com", kTestCertificatePath.string(), kTestKeyPath.string()));
        ASSERT_NO_THROW(server.setPeerFingerprintAllowlist({listedFingerprint}));

        // 被点名 + SNI：放行
        {
            SslContextPointer clientContext = createClientContext();
            ASSERT_NE(clientContext, nullptr);
            ASSERT_NE(SSL_CTX_set_max_proto_version(clientContext.get(), TLS1_2_VERSION), 0);
            const HandshakeOutcome outcome = runInProcessHandshake(server.nativeHandle(), clientContext.get(), false, true, kHttp11AlpnWireFormat, sizeof(kHttp11AlpnWireFormat),
                                                                   false, kTestCertificatePath, kTestKeyPath, "api.example.com");
            ASSERT_FALSE(outcome.setupFailed);
            EXPECT_TRUE(outcome.serverCompleted) << "SNI 切换后名单把被点名的证书拒了：" << outcome.serverErrorText;
        }

        // 未点名 + SNI：拒绝（证明名单没有因切换上下文而失效）
        {
            SslContextPointer clientContext = createClientContext();
            ASSERT_NE(clientContext, nullptr);
            ASSERT_NE(SSL_CTX_set_max_proto_version(clientContext.get(), TLS1_2_VERSION), 0);
            const HandshakeOutcome outcome = runInProcessHandshake(server.nativeHandle(), clientContext.get(), false, true, kHttp11AlpnWireFormat, sizeof(kHttp11AlpnWireFormat),
                                                                   false, unlistedCertificatePath, unlistedKeyPath, "api.example.com");
            ASSERT_FALSE(outcome.setupFailed);
            EXPECT_FALSE(outcome.serverCompleted) << "SNI 切换后未点名的证书被放行了：名单没有生效";
        }

        std::filesystem::remove(bundlePath);
    }

    /**
     * @brief 握手在途时并发更新指纹名单是安全的（TSan 档的固定观察点）
     * @details 校验回调在握手线程上读名单，setPeerFingerprintAllowlist 在配置线程上整体替换——
     *          名单放进 SSL_CTX 的共享登记（读持共享锁、换持独占锁）之后，这条用例用「一条线程
     *          反复握手 × 主线程反复换名单」把两面拉到重叠：TSan 档下这里固定口径观测数据竞争，
     *          本档（ASan/LSan）断言不崩、终态语义仍成立
     */
    TEST(TlsContext, ConcurrentHandshakeAndAllowlistUpdatesRemainSafeWithSharedRegistry)
    {
        ASYN_SKIP_IF_TLS_HARNESS_IS_CROSS_INSTANCE();
        TlsContext tlsContext;
        ASSERT_TRUE(tlsContext.loadCertificate(kTestCertificatePath.string(), kTestKeyPath.string()));
        ASSERT_TRUE(tlsContext.loadClientCertificateAuthority(kTestCertificatePath.string()));
        tlsContext.setClientCertificateRequired(true);

        const std::string listedFingerprint = sha256FingerprintOfCertificateFile(kTestCertificatePath);
        ASSERT_EQ(listedFingerprint.size(), 64U) << "被点名证书的指纹没算出来：用例前提不成立";
        tlsContext.setPeerFingerprintAllowlist({listedFingerprint});

        std::atomic<bool> stopHandshakes{false};
        std::atomic<int>  completedHandshakes{0};
        std::thread       handshakeLoop(
                [&]
                {
                    while (!stopHandshakes.load(std::memory_order_relaxed))
                    {
                        SslContextPointer clientContext = createClientContext();
                        if (clientContext == nullptr)
                        {
                            continue;
                        }
                        static_cast<void>(SSL_CTX_set_max_proto_version(clientContext.get(), TLS1_2_VERSION));
                        const HandshakeOutcome outcome = runInProcessHandshake(tlsContext.nativeHandle(), clientContext.get(), false, true);
                        if (!outcome.setupFailed && outcome.serverCompleted)
                        {
                            completedHandshakes.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                });

        // 主线程反复换代名单（点名 → 清空 → 再点名）：与在途握手的校验回调持续重叠。
        // 窗口至少要覆盖「握手线程跑成一条」——慢 runner（Windows 两核）上 150 轮换代几毫秒
        // 就结束了，而首条握手的冷启动（新建 SSL_CTX + 逐轮推进）更慢：因此至少换 150 轮，
        // 且一直换到出现第一条完成为止（有界 10 秒；超时仍为零则断言自然变红）
        const auto stopAfter = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        int        rounds    = 0;
        while (rounds < 150 || completedHandshakes.load(std::memory_order_relaxed) == 0)
        {
            tlsContext.setPeerFingerprintAllowlist({});
            tlsContext.setPeerFingerprintAllowlist({listedFingerprint});
            ++rounds;
            if (std::chrono::steady_clock::now() >= stopAfter)
            {
                break;
            }
        }
        stopHandshakes.store(true, std::memory_order_relaxed);
        handshakeLoop.join();

        EXPECT_GT(completedHandshakes.load(), 0) << "一条握手都没跑成：用例没把两面拉到重叠";

        // 终态语义：名单回到「点名」，一次全新握手仍放行
        SslContextPointer finalClient = createClientContext();
        ASSERT_NE(finalClient, nullptr);
        static_cast<void>(SSL_CTX_set_max_proto_version(finalClient.get(), TLS1_2_VERSION));
        const HandshakeOutcome finalOutcome = runInProcessHandshake(tlsContext.nativeHandle(), finalClient.get(), false, true);
        ASSERT_FALSE(finalOutcome.setupFailed);
        EXPECT_TRUE(finalOutcome.serverCompleted) << "并发换代之后终态名单没有生效：" << finalOutcome.serverErrorText;
    }

    /**
     * @brief 名单项的形态与就绪顺序都在设置那一刻当场拒绝，不留一份不会执行的判据
     */
    TEST(TlsContext, PeerFingerprintAllowlistRejectsMalformedEntriesAndWrongOrder)
    {
        ASYN_SKIP_IF_TLS_HARNESS_IS_CROSS_INSTANCE();
        TlsContext tlsContext;
        ASSERT_TRUE(tlsContext.loadCertificate(kTestCertificatePath.string(), kTestKeyPath.string()));
        ASSERT_TRUE(tlsContext.loadClientCertificateAuthority(kTestCertificatePath.string()));

        const std::string validFingerprint = sha256FingerprintOfCertificateFile(kTestCertificatePath);
        ASSERT_EQ(validFingerprint.size(), 64U);

        // 顺序：校验没开时名单一次都不会执行——当场拒，而不是埋一份死判据
        try
        {
            tlsContext.setPeerFingerprintAllowlist({validFingerprint});
            FAIL() << "未开启客户端证书校验时设置名单本该被拒";
        } catch (const CoreException &failure)
        {
            const std::string message = failure.what();
            EXPECT_NE(message.find("setClientCertificateRequired"), std::string::npos) << message;
        }

        tlsContext.setClientCertificateRequired(true);
        ASSERT_NO_THROW(tlsContext.setPeerFingerprintAllowlist({validFingerprint}));

        // 形态：大写、短一截、非十六进制都当场拒，文案点名格式与取指纹的命令
        for (const std::string &malformed: {std::string(64, 'A'), validFingerprint.substr(0, 63), std::string("zz") + validFingerprint.substr(2)})
        {
            try
            {
                tlsContext.setPeerFingerprintAllowlist({malformed});
                FAIL() << "形态不合法的名单项本该被拒";
            } catch (const CoreException &failure)
            {
                EXPECT_NE(std::string(failure.what()).find("64 位小写十六进制"), std::string::npos) << failure.what();
            }
        }

        // 反向：名单还在时不许关校验（关了它就成死判据）；清空名单后可以关
        const std::string allowlistReason = requireThrowReason<CoreException>([&] { tlsContext.setClientCertificateRequired(false); }, "名单仍在时关闭校验");
        EXPECT_NE(allowlistReason.find("指纹名单"), std::string::npos) << "原因没有点明是哪项配置挡着：" << allowlistReason;
        EXPECT_NE(allowlistReason.find("setPeerFingerprintAllowlist"), std::string::npos) << "原因没有给修复动作：" << allowlistReason;
        ASSERT_NO_THROW(tlsContext.setPeerFingerprintAllowlist({}));
        EXPECT_NO_THROW(tlsContext.setClientCertificateRequired(false));
    }

    /**
     * @brief 显式关闭客户端证书校验后，即使 CA 已加载也不要求对端出示证书
     * @details 钉住「加载了 CA」与「开启了校验」是两件事：传 false 必须回到不校验的状态
     */
    TEST(TlsContext, DisablingClientCertificateRequirementAllowsAnonymousClient)
    {
        ASYN_SKIP_IF_TLS_HARNESS_IS_CROSS_INSTANCE();
        TlsContext tlsContext;
        ASSERT_TRUE(tlsContext.loadCertificate(kTestCertificatePath.string(), kTestKeyPath.string()));
        ASSERT_TRUE(tlsContext.loadClientCertificateAuthority(kTestCertificatePath.string()));
        tlsContext.setClientCertificateRequired(false);
        EXPECT_EQ(SSL_CTX_get_verify_mode(tlsContext.nativeHandle()), SSL_VERIFY_NONE);

        SslContextPointer clientContext = createClientContext();
        ASSERT_NE(clientContext, nullptr);
        ASSERT_NE(SSL_CTX_set_max_proto_version(clientContext.get(), TLS1_2_VERSION), 0);

        const HandshakeOutcome outcome = runInProcessHandshake(tlsContext.nativeHandle(), clientContext.get(), false, false);

        ASSERT_FALSE(outcome.setupFailed);
        EXPECT_TRUE(outcome.serverCompleted) << outcome.serverErrorText;
        EXPECT_TRUE(outcome.clientCompleted) << outcome.clientErrorText;
    }

    /**
     * @brief 客户端只提供 h2 时协商结果就是 h2（本框架已支持 HTTP/2）
     * @details 钉住两点：h2 属于本端支持的协议，且选择只在客户端提供过的名字里进行。
     *          协商失败（例如只提 http/1.0）的情形由 AlpnRejectsClientOfferingOnlyUnsupportedProtocols 覆盖。
     */
    TEST(TlsContext, AlpnNegotiatesH2WhenClientOnlyOffersH2)
    {
        ASYN_SKIP_IF_TLS_HARNESS_IS_CROSS_INSTANCE();
        TlsContext tlsContext;
        ASSERT_TRUE(tlsContext.loadCertificate(kTestCertificatePath.string(), kTestKeyPath.string()));

        SslContextPointer clientContext = createClientContext();
        ASSERT_NE(clientContext, nullptr);

        // 线格式是「长度前缀 + 协议名」：这里只提供 h2
        const unsigned char    h2OnlyAlpn[] = {2, 'h', '2'};
        const HandshakeOutcome outcome =
                runInProcessHandshake(tlsContext.nativeHandle(), clientContext.get(), true, false, h2OnlyAlpn, static_cast<unsigned int>(sizeof(h2OnlyAlpn)));

        ASSERT_FALSE(outcome.setupFailed);
        ASSERT_TRUE(outcome.alpnListAccepted) << "客户端未能登记 ALPN 列表";
        EXPECT_TRUE(outcome.serverCompleted) << outcome.serverErrorText;
        EXPECT_TRUE(outcome.clientCompleted) << outcome.clientErrorText;
        EXPECT_EQ(outcome.serverAlpn, "h2");
        EXPECT_EQ(outcome.clientAlpn, "h2");
    }

    /**
     * @brief 客户端把 h2 与 http/1.1 都提出来时优先选 h2，且与客户端的排列顺序无关
     * @details 钉住偏好顺序：本端按 h2 → http/1.1 的次序挑，不是「客户端先提谁就选谁」。
     */
    TEST(TlsContext, AlpnPrefersH2WhenClientOffersBoth)
    {
        ASYN_SKIP_IF_TLS_HARNESS_IS_CROSS_INSTANCE();
        TlsContext tlsContext;
        ASSERT_TRUE(tlsContext.loadCertificate(kTestCertificatePath.string(), kTestKeyPath.string()));

        // 两种排列各跑一次：h2 在前与 http/1.1 在前都必须选出 h2
        const std::vector<std::vector<unsigned char>> alpnLists = {
                {2, 'h', '2', 8, 'h', 't', 't', 'p', '/', '1', '.', '1'},
                {8, 'h', 't', 't', 'p', '/', '1', '.', '1', 2, 'h', '2'},
        };
        for (const std::vector<unsigned char> &alpnList: alpnLists)
        {
            SslContextPointer clientContext = createClientContext();
            ASSERT_NE(clientContext, nullptr);

            const HandshakeOutcome outcome =
                    runInProcessHandshake(tlsContext.nativeHandle(), clientContext.get(), true, false, alpnList.data(), static_cast<unsigned int>(alpnList.size()));

            ASSERT_FALSE(outcome.setupFailed);
            ASSERT_TRUE(outcome.alpnListAccepted) << "客户端未能登记 ALPN 列表";
            EXPECT_TRUE(outcome.serverCompleted) << outcome.serverErrorText;
            EXPECT_TRUE(outcome.clientCompleted) << outcome.clientErrorText;
            EXPECT_EQ(outcome.serverAlpn, "h2") << "两个协议都提时必须优先 h2";
            EXPECT_EQ(outcome.clientAlpn, "h2");
        }
    }

    /**
     * @brief 客户端只提本端不支持的协议（http/1.0）时协商失败，且失败原因是没得选
     *
     * @details 钉住「只能选客户端提供过的名字」的另一半：一个都不匹配时必须回
     *          no_application_protocol 终止握手，而不是替对端选一个它没提过的协议名。
     */
    TEST(TlsContext, AlpnRejectsClientOfferingOnlyUnsupportedProtocols)
    {
        ASYN_SKIP_IF_TLS_HARNESS_IS_CROSS_INSTANCE();
        TlsContext tlsContext;
        ASSERT_TRUE(tlsContext.loadCertificate(kTestCertificatePath.string(), kTestKeyPath.string()));

        SslContextPointer clientContext = createClientContext();
        ASSERT_NE(clientContext, nullptr);

        // 线格式是「长度前缀 + 协议名」：这里只提供 http/1.0，本端不支持
        const unsigned char    http10OnlyAlpn[] = {8, 'h', 't', 't', 'p', '/', '1', '.', '0'};
        const HandshakeOutcome outcome =
                runInProcessHandshake(tlsContext.nativeHandle(), clientContext.get(), true, false, http10OnlyAlpn, static_cast<unsigned int>(sizeof(http10OnlyAlpn)));

        ASSERT_FALSE(outcome.setupFailed);
        EXPECT_FALSE(outcome.serverCompleted) << "服务端替客户端选了一个它没提供过的协议名";
        EXPECT_FALSE(outcome.clientCompleted) << "客户端接受了从未提供过的协议名";
        EXPECT_NE(outcome.clientAlpn, "http/1.1") << "协商结果不该是客户端没提过的 http/1.1";
    }
    // ============================================================================
    // 证书热轮换（TlsContext::reloadCertificate）
    // ============================================================================

    namespace
    {
        /// 临时文件名里的自增序号：同一进程内多次调用也不撞名
        std::atomic<unsigned> g_temporaryFileSequence{0};

        /**
         * @brief 造一个唯一的临时文件路径
         * @param tag 用途标签，便于在临时目录里辨认
         * @return std::filesystem::path 唯一的文件路径
         * @note 名字里必须带「唯一」的成分：用例是并行跑的，两个用例撞名就会互相覆盖文件
         *       （本仓库吃过这类亏），因此时间戳、线程号、自增序号三者都放进去
         */
        [[nodiscard]] std::filesystem::path makeUniqueTemporaryPath(const std::string_view tag)
        {
            const auto     ticks      = std::chrono::steady_clock::now().time_since_epoch().count();
            const auto     threadHash = std::hash<std::thread::id>{}(std::this_thread::get_id());
            const unsigned sequence   = g_temporaryFileSequence.fetch_add(1);
            return std::filesystem::temp_directory_path() /
                   ("asyngyanis_" + std::string(tag) + "_" + std::to_string(ticks) + "_" + std::to_string(threadHash) + "_" + std::to_string(sequence) + ".pem");
        }

        /**
         * @brief 取上下文将要出示的证书的序列号（十六进制文本）
         * @param context 目标上下文
         * @return std::string 序列号；上下文里还没有证书时为空串
         * @note 读的是 SSL_CTX_get0_certificate()：新建 SSL 时会被装上去的就是这张证书，
         *       因此它变了就等于「新连接的握手换用另一张证书」
         */
        [[nodiscard]] std::string presentedCertificateSerialNumber(SSL_CTX *context)
        {
            X509 *certificate = SSL_CTX_get0_certificate(context);
            if (certificate == nullptr)
            {
                return {};
            }

            const std::unique_ptr<BIGNUM, decltype(&BN_free)> serialNumber(ASN1_INTEGER_to_BN(X509_get_serialNumber(certificate), nullptr), &BN_free);
            if (!serialNumber)
            {
                return {};
            }

            char       *hexText = BN_bn2hex(serialNumber.get());
            std::string result(hexText != nullptr ? hexText : "");
            OPENSSL_free(hexText);
            return result;
        }

        /**
         * @brief FILE* 的关闭器类型
         * @note 显式写出生效类型而不是 decltype(&std::fclose)：fclose 带 nonnull 属性，
         *       GCC 会对「把带属性的函数指针当模板实参」报 -Wignored-attributes
         */
        using FileCloser = int (*)(FILE *);

        /**
         * @brief 打开一个 std::FILE*（OpenSSL 的 PEM 读写接口收 FILE*，用不了流式接口）
         * @param filePath 文件路径
         * @param mode fopen 模式串
         * @return FILE* 失败返回 nullptr
         * @note MSVC 在 /W4 下把 fopen 判为弃用（C4996），Windows 侧改用 fopen_s
         */
        FILE *openFileStream(const std::filesystem::path &filePath, const char *mode) noexcept
        {
#if ASYN_PLATFORM_WIN32
            FILE *fileStream = nullptr;
            if (::fopen_s(&fileStream, filePath.string().c_str(), mode) != 0)
            {
                return nullptr;
            }
            return fileStream;
#else
            return ::fopen(filePath.string().c_str(), mode);
#endif
        }

        /**
         * @brief 用给定私钥另造一张自签证书并写成 PEM
         * @param keyFile 既有私钥路径（复用夹具私钥：不同 OpenSSL 版本生成密钥对的接口不一致，没必要碰）
         * @param outputFile 证书输出路径
         * @param serialNumber 序列号，用来与夹具证书区分
         * @return bool 写成功
         */
        bool writeSelfSignedCertificate(const std::filesystem::path &keyFile, const std::filesystem::path &outputFile, const long serialNumber)
        {
            const std::unique_ptr<FILE, FileCloser> keyStream(openFileStream(keyFile.string().c_str(), "rb"), &std::fclose);
            if (!keyStream)
            {
                return false;
            }

            const std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> privateKey(PEM_read_PrivateKey(keyStream.get(), nullptr, nullptr, nullptr), &EVP_PKEY_free);
            if (!privateKey)
            {
                return false;
            }

            const std::unique_ptr<X509, decltype(&X509_free)> certificate(X509_new(), &X509_free);
            if (!certificate)
            {
                return false;
            }

            // 版本号 2 对应 X.509 v3（OpenSSL 的版本号从 0 起算）
            X509_set_version(certificate.get(), 2);
            ASN1_INTEGER_set(X509_get_serialNumber(certificate.get()), serialNumber);
            X509_gmtime_adj(X509_getm_notBefore(certificate.get()), 0);
            X509_gmtime_adj(X509_getm_notAfter(certificate.get()), 24L * 60L * 60L);

            if (X509_set_pubkey(certificate.get(), privateKey.get()) != 1)
            {
                return false;
            }

            X509_NAME          *subjectName  = X509_get_subject_name(certificate.get());
            const unsigned char commonName[] = "asyngyanis-reload";
            if (X509_NAME_add_entry_by_txt(subjectName, "CN", MBSTRING_ASC, commonName, -1, -1, 0) != 1)
            {
                return false;
            }
            // 自签：签发者就是自己
            X509_set_issuer_name(certificate.get(), subjectName);

            if (X509_sign(certificate.get(), privateKey.get(), EVP_sha256()) == 0)
            {
                return false;
            }

            const std::unique_ptr<FILE, FileCloser> certificateStream(openFileStream(outputFile.string().c_str(), "wb"), &std::fclose);
            if (!certificateStream)
            {
                return false;
            }
            return PEM_write_X509(certificateStream.get(), certificate.get()) == 1;
        }

        /// 把仓库夹具证书复制到指定路径（模拟「证书就部署在这个路径上」的形态）
        bool copyFixtureCertificate(const std::filesystem::path &destination)
        {
            std::error_code errorCode;
            std::filesystem::copy_file(kTestCertificatePath, destination, std::filesystem::copy_options::overwrite_existing, errorCode);
            return !errorCode;
        }

        /**
         * @brief 把两份文本文件按顺序拼成一份（用来造「叶子 + 中间证书」的全链 PEM）
         * @param first  先写入的文件
         * @param second 后写入的文件
         * @param destination 拼接结果路径
         * @return bool 两份都读到且结果写出
         */
        bool concatenateTextFiles(const std::filesystem::path &first, const std::filesystem::path &second, const std::filesystem::path &destination)
        {
            std::ofstream stream(destination, std::ios::binary);
            if (!stream)
            {
                return false;
            }

            for (const std::filesystem::path &source: {first, second})
            {
                std::ifstream input(source, std::ios::binary);
                if (!input)
                {
                    return false;
                }
                stream << input.rdbuf();
                // 逐份补一个换行：PEM 的分段判定靠行首，源文件缺尾换行时不能把两段粘成一行
                stream << '\n';
            }

            stream.close();
            return static_cast<bool>(stream);
        }

        /**
         * @brief 上下文链栈里登记的证书张数（不含本机证书本身）
         * @param context 目标上下文
         * @return std::size_t 链栈大小；取不到链时返回 0
         */
        std::size_t chainCertificateCount(SSL_CTX *context)
        {
            STACK_OF(X509) *chain = nullptr;
            if (SSL_CTX_get0_chain_certs(context, &chain) != 1)
            {
                return 0;
            }
            return chain == nullptr ? 0 : static_cast<std::size_t>(sk_X509_num(chain));
        }
    } // namespace

    /**
     * @brief 全链证书文件里的中间证书要一并登记，本机证书仍是第一张
     * @details 钉住「部署用 fullchain.pem 时不会只出示叶子」这条契约：只信任根 CA 的对端拿不到
     *          中间证书就无法把证书串到根，缺链等于对一部分客户端不可用。判据取上下文的链栈大小，
     *          单证书文件为 0、两证书文件为 1；顺带钉住「单张证书文件仍合法」。
     */
    TEST(TlsContext, LoadsIntermediateCertificatesFromCertificateChainFile)
    {
        const std::filesystem::path leafOnlyPath  = makeUniqueTemporaryPath("chain_leaf");
        const std::filesystem::path extraCertPath = makeUniqueTemporaryPath("chain_extra");
        const std::filesystem::path chainFilePath = makeUniqueTemporaryPath("chain_full");
        ASSERT_TRUE(copyFixtureCertificate(leafOnlyPath));
        ASSERT_TRUE(writeSelfSignedCertificate(kTestKeyPath, extraCertPath, 0x1234L));
        ASSERT_TRUE(concatenateTextFiles(leafOnlyPath, extraCertPath, chainFilePath));

        // 对照组：同一张叶子单独成文件时应能加载，且链里什么都没有
        const std::size_t leafOnlyChainCount = [&leafOnlyPath]
        {
            const TlsContext context;
            EXPECT_TRUE(context.loadCertificate(leafOnlyPath.string(), kTestKeyPath.string())) << "单张证书文件必须继续可用；OpenSSL 错误：" << lastOpenSslErrorText();
            return chainCertificateCount(context.nativeHandle());
        }();
        EXPECT_EQ(leafOnlyChainCount, 0U) << "只有一张证书时不该凭空多出链证书";

        const TlsContext context;
        ASSERT_TRUE(context.loadCertificate(chainFilePath.string(), kTestKeyPath.string())) << "全链文件应当被接受；OpenSSL 错误：" << lastOpenSslErrorText();

        // 顺序契约：第一张才是本机证书，中间证书不许顶替它
        const std::string fixtureSerialNumber = [&leafOnlyPath]
        {
            const TlsContext reference;
            return reference.loadCertificate(leafOnlyPath.string(), kTestKeyPath.string()) ? presentedCertificateSerialNumber(reference.nativeHandle()) : std::string{};
        }();
        ASSERT_FALSE(fixtureSerialNumber.empty());
        EXPECT_EQ(presentedCertificateSerialNumber(context.nativeHandle()), fixtureSerialNumber) << "出示的本机证书应当仍是文件里的第一张";

        // 这一条是本次契约的核心：链上那张中间证书必须被登记，之后才会随握手一并出示
        EXPECT_EQ(chainCertificateCount(context.nativeHandle()), 1U) << "全链文件里除本机证书之外的证书必须进链，否则对端只信任根 CA 时建不出可信路径";
    }

    /**
     * @brief 轮换后的新上下文同样带上链证书：链不是只在首次加载时才登记
     * @details reloadCertificate() 与 loadCertificate() 共用同一份安装代码，这条钉住「换代后
     *          中间证书没丢」——丢链的轮换会让原本正常的对端在下次握手时突然验不过。
     */
    TEST(TlsContext, ReloadedContextKeepsTheCertificateChain)
    {
        const std::filesystem::path leafOnlyPath  = makeUniqueTemporaryPath("reload_chain_leaf");
        const std::filesystem::path extraCertPath = makeUniqueTemporaryPath("reload_chain_extra");
        const std::filesystem::path chainFilePath = makeUniqueTemporaryPath("reload_chain_full");
        ASSERT_TRUE(copyFixtureCertificate(leafOnlyPath));
        ASSERT_TRUE(writeSelfSignedCertificate(kTestKeyPath, extraCertPath, 0x1235L));
        ASSERT_TRUE(concatenateTextFiles(leafOnlyPath, extraCertPath, chainFilePath));

        TlsContext context;
        ASSERT_TRUE(context.loadCertificate(chainFilePath.string(), kTestKeyPath.string()));
        ASSERT_EQ(chainCertificateCount(context.nativeHandle()), 1U);

        const SSL_CTX *const previousContext = context.nativeHandle();
        ASSERT_NE(previousContext, nullptr);

        ASSERT_TRUE(context.reloadCertificate()) << "路径上的证书未变，轮换应当成功；OpenSSL 错误：" << lastOpenSslErrorText();
        EXPECT_NE(context.nativeHandle(), previousContext) << "换代语义：新证书挂在新的 SSL_CTX 上";
        EXPECT_EQ(chainCertificateCount(context.nativeHandle()), 1U) << "换代后链上的中间证书不能丢";
    }

    /**
     * @brief 钉住：路径上的证书被换掉后 reloadCertificate() 换代成功，且出示的证书真的换了
     */
    TEST(TlsContext, ReloadCertificateSwapsThePresentedCertificate)
    {
        const std::filesystem::path certificatePath = makeUniqueTemporaryPath("reload_cert");
        ASSERT_TRUE(copyFixtureCertificate(certificatePath));

        TlsContext context;
        ASSERT_TRUE(context.loadCertificate(certificatePath.string(), kTestKeyPath.string()));

        SSL_CTX *const previousContext = context.nativeHandle();
        ASSERT_NE(previousContext, nullptr);
        const std::string previousSerialNumber = presentedCertificateSerialNumber(previousContext);
        ASSERT_FALSE(previousSerialNumber.empty()) << "夹具证书应能读出序列号";

        // 换代的语义要覆盖「在途连接」：先造一个绑定在旧上下文上的 SSL，稍后验证它没被牵连
        int localDescriptor = -1;
        int peerDescriptor  = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(localDescriptor, peerDescriptor));
        SSL *const inFlightSsl = context.createSSL(localDescriptor);

        // 覆盖到原路径：这正是 ACME 客户端/续期脚本的行为（路径不变，内容换新）
        ASSERT_TRUE(writeSelfSignedCertificate(kTestKeyPath, certificatePath, 0x5EEDL));

        EXPECT_TRUE(context.reloadCertificate()) << "路径上已是合法的新证书，轮换应当成功；OpenSSL 错误：" << lastOpenSslErrorText();

        // 换代而不是就地改：上下文必须换人，否则并发创建 SSL 时等于边改边用同一个 SSL_CTX
        EXPECT_NE(context.nativeHandle(), previousContext);
        EXPECT_NE(presentedCertificateSerialNumber(context.nativeHandle()), previousSerialNumber) << "换过之后出示的证书序列号应当变化";

        // 在途连接仍绑在旧上下文上（它的 SSL 持有旧上下文的引用），因此握手中与已通连的连接不受影响。
        // 紧接着的 SSL_free 会走到旧上下文上：若实现把旧上下文提前释放了，ASan 会在这里直接报出来
        EXPECT_EQ(SSL_get_SSL_CTX(inFlightSsl), previousContext);
        SSL_free(inFlightSsl);

        Platform::FileDescriptor::close(localDescriptor);
        Platform::FileDescriptor::close(peerDescriptor);
        std::error_code errorCode;
        std::filesystem::remove(certificatePath, errorCode);
    }

    /**
     * @brief 钉住：新证书坏了就整体失败，旧证书继续服务（不能因为一次轮换失败而掉线）
     */
    TEST(TlsContext, ReloadCertificateKeepsServingOldCertificateWhenNewOneIsBroken)
    {
        const std::filesystem::path certificatePath = makeUniqueTemporaryPath("broken_cert");
        ASSERT_TRUE(copyFixtureCertificate(certificatePath));

        TlsContext context;
        ASSERT_TRUE(context.loadCertificate(certificatePath.string(), kTestKeyPath.string()));

        SSL_CTX *const    previousContext      = context.nativeHandle();
        const std::string previousSerialNumber = presentedCertificateSerialNumber(previousContext);

        // 往证书路径写垃圾：模拟「续期只写了一半」「文件传坏」
        {
            const std::unique_ptr<FILE, FileCloser> stream(openFileStream(certificatePath.string().c_str(), "wb"), &std::fclose);
            ASSERT_TRUE(stream != nullptr);
            // 判据用 fwrite 的返回值：fputs 只承诺「非负」，MSVC 下成功也返回 0
            const char brokenCertificateText[] = "-----BEGIN CERTIFICATE-----\nnot a certificate\n";
            ASSERT_EQ(std::fwrite(brokenCertificateText, 1, sizeof(brokenCertificateText) - 1, stream.get()), sizeof(brokenCertificateText) - 1);
        }

        EXPECT_FALSE(context.reloadCertificate()) << "加载不了的新证书必须让本次轮换整体失败";
        // 关键：失败不碰旧上下文——指针与证书都没变，正在服务的连接完全不受影响
        EXPECT_EQ(context.nativeHandle(), previousContext);
        EXPECT_EQ(presentedCertificateSerialNumber(context.nativeHandle()), previousSerialNumber);

        std::error_code errorCode;
        std::filesystem::remove(certificatePath, errorCode);
    }

    /**
     * @brief 钉住：从未加载过证书时轮换直接失败，而不是把上下文换成空壳
     */
    TEST(TlsContext, ReloadCertificateFailsBeforeAnyCertificateWasLoaded)
    {
        TlsContext context;

        EXPECT_FALSE(context.reloadCertificate());
        EXPECT_NE(context.nativeHandle(), nullptr) << "失败的轮换不该破坏原有上下文";
    }

    /**
     * @brief 钉住：轮换必须复现 mTLS 配置——不能因为续期把对端证书校验悄悄关掉
     */
    TEST(TlsContext, ReloadCertificatePreservesClientCertificateVerification)
    {
        const std::filesystem::path certificatePath = makeUniqueTemporaryPath("mtls_cert");
        ASSERT_TRUE(copyFixtureCertificate(certificatePath));

        TlsContext context;
        ASSERT_TRUE(context.loadCertificate(certificatePath.string(), kTestKeyPath.string()));
        // 自签证书本身就是可信锚点，拿它当校验对端证书的 CA 用
        ASSERT_TRUE(context.loadClientCertificateAuthority(kTestCertificatePath.string()));
        context.setClientCertificateRequired(true);

        const int verifyModeBeforeReload = SSL_CTX_get_verify_mode(context.nativeHandle());
        ASSERT_NE(verifyModeBeforeReload & SSL_VERIFY_PEER, 0);

        ASSERT_TRUE(writeSelfSignedCertificate(kTestKeyPath, certificatePath, 0x5EEEL));
        ASSERT_TRUE(context.reloadCertificate());

        // 复现到位：新上下文同样要求并校验对端证书，而不是退回「不校验」的默认模式
        const int verifyModeAfterReload = SSL_CTX_get_verify_mode(context.nativeHandle());
        EXPECT_NE(verifyModeAfterReload & SSL_VERIFY_PEER, 0) << "轮换后丢失了对端证书校验要求";
        EXPECT_NE(verifyModeAfterReload & SSL_VERIFY_FAIL_IF_NO_PEER_CERT, 0) << "轮换后退化成了「对端可不带证书」";

        std::error_code errorCode;
        std::filesystem::remove(certificatePath, errorCode);
    }

    /**
     * @brief 钉住只读查询：判据是客户端角色当前生效的校验模式
     */
    TEST(TlsContext, ReportsClientPeerVerificationFromTheActiveContext)
    {
        TlsContext client(TlsPolicy{}, TlsContext::Role::Client);
        EXPECT_FALSE(client.isClientPeerVerificationEnabled()) << "客户端上下文默认未开校验，查询却报已开";

        client.enableClientPeerVerification();
        EXPECT_TRUE(client.isClientPeerVerificationEnabled()) << "enableClientPeerVerification() 之后查询仍报未开";

        TlsContext server;
        ASSERT_TRUE(server.loadCertificate(kTestCertificatePath.string(), kTestKeyPath.string()));
        ASSERT_TRUE(server.loadClientCertificateAuthority(kTestCertificatePath.string()));
        server.setClientCertificateRequired(true);
        EXPECT_FALSE(server.isClientPeerVerificationEnabled()) << "服务端角色要求客户端证书不是出站校验，查询不该报已开";
    }

    /**
     * @brief 钉住：客户端角色经 enableClientPeerVerification() 开出的对端校验，轮换后不能丢
     */
    TEST(TlsContext, ReloadCertificatePreservesClientPeerVerification)
    {
        const std::filesystem::path certificatePath = makeUniqueTemporaryPath("client_peer_verify_cert");
        ASSERT_TRUE(copyFixtureCertificate(certificatePath));

        TlsContext context(TlsPolicy{}, TlsContext::Role::Client);
        ASSERT_TRUE(context.loadCertificate(certificatePath.string(), kTestKeyPath.string()));
        context.enableClientPeerVerification();
        ASSERT_TRUE(context.isClientPeerVerificationEnabled());
        ASSERT_NE(SSL_CTX_get_verify_mode(context.nativeHandle()) & SSL_VERIFY_PEER, 0);

        ASSERT_TRUE(writeSelfSignedCertificate(kTestKeyPath, certificatePath, 0x5EF0L));
        ASSERT_TRUE(context.reloadCertificate());

        EXPECT_TRUE(context.isClientPeerVerificationEnabled()) << "轮换后查询读到的校验模式丢了";
        EXPECT_NE(SSL_CTX_get_verify_mode(context.nativeHandle()) & SSL_VERIFY_PEER, 0) << "客户端上下文轮换后丢失了对端证书校验";

        std::error_code errorCode;
        std::filesystem::remove(certificatePath, errorCode);
    }

    /**
     * @brief 钉住：客户端上下文轮换后仍带系统信任库，出站握手能验通服务端
     * @details enableClientPeerVerification() 在策略未接管信任库时会补系统信任库；
     *          轮换只复现校验模式、不补信任锚时，新上下文会在握手里报找不到签发者。
     */
    TEST(TlsContext, ReloadCertificateRestoresClientSystemTrustStore)
    {
        // 把系统信任库指到仓库夹具：这条判据不依赖机器上装了什么根证书
        const ScopedEnvironmentVariable trustAnchorOverride("SSL_CERT_FILE", kTestCertificatePath.string());

        TlsContext client(TlsPolicy{}, TlsContext::Role::Client);
        ASSERT_TRUE(client.loadCertificate(kTestCertificatePath.string(), kTestKeyPath.string()));
        client.enableClientPeerVerification();
        ASSERT_TRUE(client.reloadCertificate()) << "证书路径未变，轮换应当成功";

        TlsContext server;
        ASSERT_TRUE(server.loadCertificate(kTestCertificatePath.string(), kTestKeyPath.string()));

        const HandshakeOutcome outcome = runInProcessHandshake(server.nativeHandle(), client.nativeHandle(), false, false);
        ASSERT_FALSE(outcome.setupFailed);
        EXPECT_TRUE(outcome.clientCompleted) << "轮换后的客户端没有信任锚，验不过服务端证书：" << outcome.clientErrorText;
        EXPECT_EQ(outcome.clientVerifyResult, static_cast<long>(X509_V_OK));
    }

    // ============================================================================
    // 会话恢复（session tickets / 内部缓存）
    // ============================================================================

    namespace
    {
        /**
         * @brief 会话恢复的一次尝试：同一客户端上下文跑两次握手，第二次携带第一次的会话
         * @details 两次握手必须共用同一个客户端上下文：会话缓存挂在上下文上，换个上下文就算给了 session 也命中不了；
         *           因此这里同时留下两次快照，用来分辨「第二次自己失败了」与「本就没恢复」
         */
        struct ResumptionOutcome
        {
            HandshakeOutcome first;                        ///< 第一次（全量）握手
            HandshakeOutcome second;                       ///< 第二次（携带会话重连）握手
            bool             firstSessionResumable{false}; ///< 第一次握手后客户端取到了可恢复会话
            bool             firstSetupFailed{false};      ///< 第一次握手的环境失败（BIO/SSL 创建）
            bool             secondSetupFailed{false};     ///< 第二次握手的环境失败
        };

        /**
         * @brief 一次握手的结果：快照 + 可选的客户端会话（新引用，析构自动释放）
         * @details SSL_get1_session 交出的是加过引用的新会话，必须配 SSL_SESSION_free；写成 unique_ptr 加自定义删除器，
         *           断言提前返回时也不会泄漏
         */
        struct HandshakeWithSession
        {
            HandshakeOutcome                                          outcome;                             ///< 握手快照
            bool                                                      setupFailed{false};                  ///< BIO 对或 SSL 对象创建失败
            bool                                                      sessionResumable{false};             ///< 客户端取到了可恢复会话
            std::unique_ptr<SSL_SESSION, decltype(&SSL_SESSION_free)> session{nullptr, &SSL_SESSION_free}; ///< 客户端会话
        };

        /**
         * @brief 完成一次内存 BIO 握手，并在结束后取回客户端侧的可恢复会话
         * @details TLS 1.3 的 NewSessionTicket 在握手完成之后才到达，必须再读一轮让客户端把它
         *          处理掉，SSL_get1_session 拿到的会话才可恢复；BIO 写端不阻塞，读到 WANT_READ
         *          即表示待处理的记录已收齐。
         * @param serverContext 服务端上下文
         * @param clientContext 客户端上下文
         * @param clientPresentsCertificate 客户端是否出示证书（mTLS 场景）
         * @param sessionToResume 第二次握手时携带的会话；nullptr 表示全量握手
         * @return HandshakeWithSession 快照与会话；会话只在可恢复时非空
         */
        HandshakeWithSession completeHandshakeWithSession(SSL_CTX *serverContext, SSL_CTX *clientContext, const bool clientPresentsCertificate,
                                                          SSL_SESSION *sessionToResume = nullptr)
        {
            HandshakeWithSession result;

            BIO *clientBio = nullptr;
            BIO *serverBio = nullptr;
            if (BIO_new_bio_pair(&clientBio, 0, &serverBio, 0) != 1)
            {
                result.setupFailed = true;
                return result;
            }

            const std::unique_ptr<SSL, SslDeleter> serverSsl(SSL_new(serverContext));
            const std::unique_ptr<SSL, SslDeleter> clientSsl(SSL_new(clientContext));
            if (serverSsl == nullptr || clientSsl == nullptr)
            {
                BIO_free(clientBio);
                BIO_free(serverBio);
                result.setupFailed = true;
                return result;
            }

            SSL_set_bio(serverSsl.get(), serverBio, serverBio);
            SSL_set_bio(clientSsl.get(), clientBio, clientBio);

            if (clientPresentsCertificate)
            {
                SSL_use_certificate_file(clientSsl.get(), kTestCertificatePath.string().c_str(), SSL_FILETYPE_PEM);
                SSL_use_PrivateKey_file(clientSsl.get(), kTestKeyPath.string().c_str(), SSL_FILETYPE_PEM);
            }
            if (sessionToResume != nullptr)
            {
                // 只是登记候选会话：命不命中由握手本身决定，没命中就退回一次全量握手
                result.outcome.sessionApplied = SSL_set_session(clientSsl.get(), sessionToResume) == 1;
            }

            driveBothToTerminal(serverSsl.get(), clientSsl.get(), result.outcome);

            // 恢复判定两端各看一次：只信一侧可能把「服务端发了票据但客户端没用上」误判成恢复
            result.outcome.clientReused    = SSL_session_reused(clientSsl.get()) == 1;
            result.outcome.serverReused    = SSL_session_reused(serverSsl.get()) == 1;
            result.outcome.protocolVersion = SSL_get_version(serverSsl.get());

            if (result.outcome.clientCompleted)
            {
                // 读一轮处理握手后的 NewSessionTicket；非应用数据被 SSL_read 就地消费，最后以 WANT_READ 收尾
                char                       ignoredByte = 0;
                [[maybe_unused]] const int readResult  = SSL_read(clientSsl.get(), &ignoredByte, 1);
                ERR_clear_error();

                // 礼仪式关闭：SSL_free 会把「未发过 close_notify」的连接当坏会话，顺手把其当前
                // 会话标记成不可恢复（ssl_clear_bad_session）。对「导出会话供下次连接复用」的用法，
                // 必须在销毁前发一次 close_notify——这也是真实客户端复用会话的标准姿势
                SSL_shutdown(clientSsl.get());
                ERR_clear_error();

                SSL_SESSION *session    = SSL_get1_session(clientSsl.get());
                result.sessionResumable = session != nullptr && SSL_SESSION_is_resumable(session) == 1;
                if (!result.sessionResumable && session != nullptr)
                {
                    SSL_SESSION_free(session);
                    session = nullptr;
                }
                result.session.reset(session);
            }
            return result;
        }

        /**
         * @brief 同一客户端上下文连跑两次握手：第一次取会话，第二次带上会话验证恢复命中
         * @param serverContext 服务端上下文
         * @param clientContext 客户端上下文
         * @param clientPresentsCertificate 客户端是否出示证书（mTLS 场景）
         * @return ResumptionOutcome 两次握手的快照与恢复命中情况
         */
        ResumptionOutcome runResumptionHandshake(SSL_CTX *serverContext, SSL_CTX *clientContext, const bool clientPresentsCertificate)
        {
            ResumptionOutcome result;

            HandshakeWithSession first   = completeHandshakeWithSession(serverContext, clientContext, clientPresentsCertificate);
            result.first                 = first.outcome;
            result.firstSetupFailed      = first.setupFailed;
            result.firstSessionResumable = first.sessionResumable;
            if (first.setupFailed || !first.sessionResumable)
            {
                return result; // 第二次无从进行：调用方先按第一次的断言定位
            }

            HandshakeWithSession second = completeHandshakeWithSession(serverContext, clientContext, clientPresentsCertificate, first.session.get());
            result.second               = second.outcome;
            result.secondSetupFailed    = second.setupFailed;
            return result;
        }
    } // namespace

    /**
     * @brief 钉住：TLS 1.3 下第二次连接携带会话票据即命中恢复（两端视角都验证）
     */
    TEST(TlsContext, SessionResumptionHitsOnTls13)
    {
        TlsContext tlsContext;
        ASSERT_TRUE(tlsContext.loadCertificate(kTestCertificatePath.string(), kTestKeyPath.string()));

        // 不限定版本：加固服务端与默认客户端会协商到 TLS 1.3（下面用前置断言钉住这一前提）
        SslContextPointer clientContext = createClientContext();
        ASSERT_NE(clientContext, nullptr);

        const ResumptionOutcome outcome = runResumptionHandshake(tlsContext.nativeHandle(), clientContext.get(), false);

        ASSERT_FALSE(outcome.firstSetupFailed);
        ASSERT_TRUE(outcome.first.serverCompleted) << outcome.first.serverErrorText;
        ASSERT_TRUE(outcome.first.clientCompleted) << outcome.first.clientErrorText;
        ASSERT_EQ(outcome.first.protocolVersion, "TLSv1.3") << "本用例的前提是协商到 TLS 1.3";
        ASSERT_TRUE(outcome.firstSessionResumable) << "握手后客户端没有取到可恢复的会话票据";

        ASSERT_FALSE(outcome.secondSetupFailed);
        EXPECT_TRUE(outcome.second.sessionApplied) << "SSL_set_session 登记失败";
        ASSERT_TRUE(outcome.second.serverCompleted) << outcome.second.serverErrorText;
        ASSERT_TRUE(outcome.second.clientCompleted) << outcome.second.clientErrorText;
        EXPECT_TRUE(outcome.second.clientReused) << "第二次握手客户端视角没有命中恢复";
        EXPECT_TRUE(outcome.second.serverReused) << "第二次握手服务端视角没有命中恢复";
    }

    /**
     * @brief 钉住：TLS 1.2 下会话恢复（票据/内部缓存）同样命中
     */
    TEST(TlsContext, SessionResumptionHitsOnTls12)
    {
        TlsContext tlsContext;
        ASSERT_TRUE(tlsContext.loadCertificate(kTestCertificatePath.string(), kTestKeyPath.string()));

        SslContextPointer clientContext = createClientContext();
        ASSERT_NE(clientContext, nullptr);
        ASSERT_NE(SSL_CTX_set_max_proto_version(clientContext.get(), TLS1_2_VERSION), 0);

        const ResumptionOutcome outcome = runResumptionHandshake(tlsContext.nativeHandle(), clientContext.get(), false);

        ASSERT_FALSE(outcome.firstSetupFailed);
        ASSERT_TRUE(outcome.first.serverCompleted) << outcome.first.serverErrorText;
        ASSERT_TRUE(outcome.first.clientCompleted) << outcome.first.clientErrorText;
        ASSERT_EQ(outcome.first.protocolVersion, "TLSv1.2");
        ASSERT_TRUE(outcome.firstSessionResumable) << "握手后客户端没有取到可恢复的会话";

        ASSERT_FALSE(outcome.secondSetupFailed);
        EXPECT_TRUE(outcome.second.sessionApplied) << "SSL_set_session 登记失败";
        ASSERT_TRUE(outcome.second.serverCompleted) << outcome.second.serverErrorText;
        ASSERT_TRUE(outcome.second.clientCompleted) << outcome.second.clientErrorText;
        EXPECT_TRUE(outcome.second.clientReused) << "第二次握手客户端视角没有命中恢复";
        EXPECT_TRUE(outcome.second.serverReused) << "第二次握手服务端视角没有命中恢复";
    }

    /**
     * @brief 钉住：要求客户端证书的部署同样能恢复会话
     * @details OpenSSL 在启用对端校验（SSL_VERIFY_PEER）且未设置 session id context 时会拒绝
     *          TLS 1.2 的会话恢复；本用例的 reused 断言就是那条设置的判据——去掉它即变红
     *          （客户端会静默退回一次全量握手，两端 reused 均为假）。
     */
    TEST(TlsContext, SessionResumptionHitsWithRequiredClientCertificate)
    {
        TlsContext tlsContext;
        ASSERT_TRUE(tlsContext.loadCertificate(kTestCertificatePath.string(), kTestKeyPath.string()));
        ASSERT_TRUE(tlsContext.loadClientCertificateAuthority(kTestCertificatePath.string()));
        tlsContext.setClientCertificateRequired(true);

        SslContextPointer clientContext = createClientContext();
        ASSERT_NE(clientContext, nullptr);
        ASSERT_NE(SSL_CTX_set_max_proto_version(clientContext.get(), TLS1_2_VERSION), 0);

        const ResumptionOutcome outcome = runResumptionHandshake(tlsContext.nativeHandle(), clientContext.get(), true);

        ASSERT_FALSE(outcome.firstSetupFailed);
        ASSERT_TRUE(outcome.first.serverCompleted) << outcome.first.serverErrorText;
        ASSERT_TRUE(outcome.first.clientCompleted) << outcome.first.clientErrorText;
        ASSERT_TRUE(outcome.firstSessionResumable) << "握手后客户端没有取到可恢复的会话";

        ASSERT_FALSE(outcome.secondSetupFailed);
        EXPECT_TRUE(outcome.second.sessionApplied) << "SSL_set_session 登记失败";
        ASSERT_TRUE(outcome.second.serverCompleted) << outcome.second.serverErrorText;
        ASSERT_TRUE(outcome.second.clientCompleted) << outcome.second.clientErrorText;
        EXPECT_TRUE(outcome.second.clientReused) << "mTLS 部署下第二次握手没有命中恢复（客户端视角）";
        EXPECT_TRUE(outcome.second.serverReused) << "mTLS 部署下第二次握手没有命中恢复（服务端视角）";
    }

    // ============================================================================
    // 会话票据密钥（跨上下文共享与轮换）
    // ============================================================================

    namespace
    {
        /// AES-128 布局的密钥长度：名 16 + HMAC 16 + AES 16
        constexpr std::size_t kAes128TicketKeyBytes = 48;

        /// AES-256 布局的密钥长度：名 16 + HMAC 32 + AES 32
        constexpr std::size_t kAes256TicketKeyBytes = 80;

        /**
         * @brief 在临时目录里写一份内容确定的票据密钥文件
         * @param directory 用例独占的临时目录
         * @param fileName 文件名
         * @param seed 密钥内容种子：同 seed 得到同一份密钥（跨上下文共享就是这么建模的），
         *             异 seed 得到互不相同的密钥
         * @param length 密钥长度，取 48 或 80 两种合法布局之一
         * @return std::string 文件路径文本
         * @details 字节内容走共享夹具 makeBytePattern()，落盘走 writeBinaryFile()——后者是必须的：
         *          密钥里有 0x0A，文本模式在 Windows 上会翻成 CRLF，长度当场就错，
         *          而错的长度正是本组用例要拒的东西。不用随机数是为了可复现：随机内容下
         *          「两个上下文恰好生成了同一份密钥」这种极端情形会让对照组偶发假绿
         */
        std::string writeTicketKeyFile(const AsynGyanis::TestSupport::TemporaryDirectory &directory, const std::string &fileName, const unsigned int seed,
                                       const std::size_t length = kAes128TicketKeyBytes)
        {
            EXPECT_TRUE(directory.writeBinaryFile(fileName, AsynGyanis::TestSupport::makeBytePattern(seed, length))) << "密钥文件写不出来：" << fileName;
            return (directory.path() / fileName).string();
        }

        /**
         * @brief 就地给上下文装上仓库夹具证书
         * @param context 目标上下文
         * @note TlsContext 既禁拷贝也没有移动构造，因此只能由调用方构造好再装载，
         *       不能做成「返回一个装好的上下文」的工厂
         */
        void installFixtureCertificate(TlsContext &context)
        {
            ASSERT_TRUE(context.loadCertificate(kTestCertificatePath.string(), kTestKeyPath.string()));
        }
    } // namespace

    /**
     * @brief 钉住：两个上下文装载同一份密钥后，A 签的票据 B 解得开
     * @details 多进程 worker 各有一份 TlsContext，而 SO_REUSEPORT 不保证第二次连接落回同一个进程。
     *          本用例把「落到另一个进程」直接建模成「换一个 SSL_CTX 握手」——这正是共享密钥要解决的场景
     */
    TEST(TlsContext, SharedTicketKeyLetsAnotherContextResumeTheSession)
    {
        AsynGyanis::TestSupport::TemporaryDirectory directory("TicketKeyShared");
        const std::string                           keyFile = writeTicketKeyFile(directory, "ticket.key", 1);

        TlsContext issuingContext;
        installFixtureCertificate(issuingContext);
        issuingContext.loadSessionTicketKeys({keyFile});

        TlsContext resumingContext;
        installFixtureCertificate(resumingContext);
        resumingContext.loadSessionTicketKeys({keyFile});

        SslContextPointer clientContext = createClientContext();
        ASSERT_NE(clientContext, nullptr);

        const HandshakeWithSession first = completeHandshakeWithSession(issuingContext.nativeHandle(), clientContext.get(), false);
        ASSERT_FALSE(first.setupFailed);
        ASSERT_TRUE(first.outcome.serverCompleted) << first.outcome.serverErrorText;
        ASSERT_TRUE(first.outcome.clientCompleted) << first.outcome.clientErrorText;
        ASSERT_TRUE(first.sessionResumable) << "第一次握手后客户端没有取到可恢复的票据";

        const HandshakeWithSession second = completeHandshakeWithSession(resumingContext.nativeHandle(), clientContext.get(), false, first.session.get());
        ASSERT_FALSE(second.setupFailed);
        ASSERT_TRUE(second.outcome.serverCompleted) << second.outcome.serverErrorText;
        ASSERT_TRUE(second.outcome.clientCompleted) << second.outcome.clientErrorText;
        EXPECT_TRUE(second.outcome.clientReused) << "换了一个上下文就没认出来：票据密钥没有跨上下文共享";
        EXPECT_TRUE(second.outcome.serverReused) << "服务端视角没有命中恢复";
    }

    /**
     * @brief 对照组：不装载密钥时，换上下文必然恢复不了
     * @details 上一条用例的证伪判据。没有它，「命中恢复」可能只是同一进程里 OpenSSL 自己的会话缓存
     *          凑巧生效，把一条恒绿的用例当成共享密钥已经work的证据
     */
    TEST(TlsContext, ResumptionMissesAcrossContextsWithoutSharedTicketKey)
    {
        TlsContext issuingContext;
        installFixtureCertificate(issuingContext);
        TlsContext resumingContext;
        installFixtureCertificate(resumingContext);

        SslContextPointer clientContext = createClientContext();
        ASSERT_NE(clientContext, nullptr);

        const HandshakeWithSession first = completeHandshakeWithSession(issuingContext.nativeHandle(), clientContext.get(), false);
        ASSERT_FALSE(first.setupFailed);
        ASSERT_TRUE(first.sessionResumable) << "第一次握手后客户端没有取到可恢复的票据";

        const HandshakeWithSession second = completeHandshakeWithSession(resumingContext.nativeHandle(), clientContext.get(), false, first.session.get());
        ASSERT_FALSE(second.setupFailed);
        ASSERT_TRUE(second.outcome.clientCompleted) << second.outcome.clientErrorText;

        // 每个上下文各有一份随机密钥，因此票据解不开：退回全量握手，而不是恢复
        EXPECT_FALSE(second.outcome.clientReused) << "没共享密钥却命中了恢复，说明本组用例判不出共享语义";
        EXPECT_FALSE(second.outcome.serverReused);
    }

    /**
     * @brief 轮换：新密钥插到首位、旧的留在环里时，旧密钥签的票据仍解得开
     */
    TEST(TlsContext, RotatedTicketKeyStillDecryptsTicketsFromPreviousKey)
    {
        AsynGyanis::TestSupport::TemporaryDirectory directory("TicketKeyRotated");
        const std::string                           previousKeyFile = writeTicketKeyFile(directory, "previous.key", 2);
        const std::string                           currentKeyFile  = writeTicketKeyFile(directory, "current.key", 3);

        TlsContext issuingContext;
        installFixtureCertificate(issuingContext);
        issuingContext.loadSessionTicketKeys({previousKeyFile});

        // 轮换后的形状：首份是当前密钥（用它签发），上一份留着只用于解开旧票据
        TlsContext rotatedContext;
        installFixtureCertificate(rotatedContext);
        rotatedContext.loadSessionTicketKeys({currentKeyFile, previousKeyFile});

        SslContextPointer clientContext = createClientContext();
        ASSERT_NE(clientContext, nullptr);

        const HandshakeWithSession first = completeHandshakeWithSession(issuingContext.nativeHandle(), clientContext.get(), false);
        ASSERT_FALSE(first.setupFailed);
        ASSERT_TRUE(first.sessionResumable) << "第一次握手后客户端没有取到可恢复的票据";

        const HandshakeWithSession second = completeHandshakeWithSession(rotatedContext.nativeHandle(), clientContext.get(), false, first.session.get());
        ASSERT_FALSE(second.setupFailed);
        ASSERT_TRUE(second.outcome.clientCompleted) << second.outcome.clientErrorText;
        EXPECT_TRUE(second.outcome.clientReused) << "轮换把旧票据一起废掉了：环里的旧密钥没被用来解密";
    }

    /**
     * @brief 密钥对不上时按「不认这张票据」处理：恢复不命中，但握手必须照常完成
     * @details 回调在这里回的是「婉拒」而不是「致命错误」。写成致命错误的表现是客户端带来一张
     *          过期或别处签的票据就连不上——那是把加速手段变成了可用性依赖
     */
    TEST(TlsContext, UnknownTicketKeyIsDeclinedWithoutBreakingHandshake)
    {
        AsynGyanis::TestSupport::TemporaryDirectory directory("TicketKeyUnknown");
        const std::string                           firstKeyFile  = writeTicketKeyFile(directory, "first.key", 4);
        const std::string                           secondKeyFile = writeTicketKeyFile(directory, "second.key", 5);

        TlsContext issuingContext;
        installFixtureCertificate(issuingContext);
        issuingContext.loadSessionTicketKeys({firstKeyFile});

        TlsContext unrelatedContext;
        installFixtureCertificate(unrelatedContext);
        unrelatedContext.loadSessionTicketKeys({secondKeyFile});

        SslContextPointer clientContext = createClientContext();
        ASSERT_NE(clientContext, nullptr);

        const HandshakeWithSession first = completeHandshakeWithSession(issuingContext.nativeHandle(), clientContext.get(), false);
        ASSERT_FALSE(first.setupFailed);
        ASSERT_TRUE(first.sessionResumable);

        const HandshakeWithSession second = completeHandshakeWithSession(unrelatedContext.nativeHandle(), clientContext.get(), false, first.session.get());
        ASSERT_FALSE(second.setupFailed);
        ASSERT_TRUE(second.outcome.serverCompleted) << second.outcome.serverErrorText;
        ASSERT_TRUE(second.outcome.clientCompleted) << second.outcome.clientErrorText;
        EXPECT_FALSE(second.outcome.clientReused) << "密钥不同却命中了恢复";
    }

    /**
     * @brief 证书换代要把票据密钥一起带到新上下文
     * @details 换代是「整台新建 SSL_CTX 再换掉」，任何一项配置没复现就等于被换代悄悄清掉。
     *          这里的判据是换代之后签的票据仍能被装载同一份密钥的另一个上下文解开
     */
    TEST(TlsContext, ReloadCertificateReplaysTicketKeys)
    {
        AsynGyanis::TestSupport::TemporaryDirectory directory("TicketKeyReload");
        const std::string                           keyFile = writeTicketKeyFile(directory, "ticket.key", 6);

        TlsContext reloadedContext;
        installFixtureCertificate(reloadedContext);
        reloadedContext.loadSessionTicketKeys({keyFile});
        ASSERT_TRUE(reloadedContext.reloadCertificate()) << "证书换代本身失败了，本用例的前提不成立";

        TlsContext resumingContext;
        installFixtureCertificate(resumingContext);
        resumingContext.loadSessionTicketKeys({keyFile});

        SslContextPointer clientContext = createClientContext();
        ASSERT_NE(clientContext, nullptr);

        const HandshakeWithSession first = completeHandshakeWithSession(reloadedContext.nativeHandle(), clientContext.get(), false);
        ASSERT_FALSE(first.setupFailed);
        ASSERT_TRUE(first.sessionResumable) << "换代后的上下文没有签发票据";

        const HandshakeWithSession second = completeHandshakeWithSession(resumingContext.nativeHandle(), clientContext.get(), false, first.session.get());
        ASSERT_FALSE(second.setupFailed);
        ASSERT_TRUE(second.outcome.clientCompleted) << second.outcome.clientErrorText;
        EXPECT_TRUE(second.outcome.clientReused) << "证书换代把票据密钥丢了：新上下文退回内部随机密钥";
    }

    /**
     * @brief AES-256 布局（80 字节）同样能签能解
     * @details 只校验长度是不够的：长度对了但 HMAC/AES 段切错，表现是签发正常而解密恒失败。
     *          因此这里跑完整一轮跨上下文恢复，而不是只断言装载返回 true
     */
    TEST(TlsContext, ResumesWithAes256TicketKey)
    {
        AsynGyanis::TestSupport::TemporaryDirectory directory("TicketKeyAes256");
        const std::string                           keyFile = writeTicketKeyFile(directory, "ticket256.key", 7, kAes256TicketKeyBytes);

        TlsContext issuingContext;
        installFixtureCertificate(issuingContext);
        issuingContext.loadSessionTicketKeys({keyFile});

        TlsContext resumingContext;
        installFixtureCertificate(resumingContext);
        resumingContext.loadSessionTicketKeys({keyFile});

        SslContextPointer clientContext = createClientContext();
        ASSERT_NE(clientContext, nullptr);

        const HandshakeWithSession first = completeHandshakeWithSession(issuingContext.nativeHandle(), clientContext.get(), false);
        ASSERT_FALSE(first.setupFailed);
        ASSERT_TRUE(first.sessionResumable) << "第一次握手后客户端没有取到可恢复的票据";

        const HandshakeWithSession second = completeHandshakeWithSession(resumingContext.nativeHandle(), clientContext.get(), false, first.session.get());
        ASSERT_FALSE(second.setupFailed);
        ASSERT_TRUE(second.outcome.clientCompleted) << second.outcome.clientErrorText;
        EXPECT_TRUE(second.outcome.clientReused) << "80 字节密钥签的票据解不开";
    }

    /**
     * @brief 长度不对的密钥当场拒绝，而不是静默降级成「一张票据都不发」
     * @details 长度决定 HMAC 段与 AES 段怎么切：写错了要么恢复命中率莫名归零，要么按错误偏移读密钥。
     *          两种都不该沉默，因此这里与「非正的 worker 配置在构造期就被拒」同口径
     */
    TEST(TlsContext, RejectsTicketKeyFileWithWrongLength)
    {
        AsynGyanis::TestSupport::TemporaryDirectory directory("TicketKeyWrongLength");
        const std::string                           tooShort = writeTicketKeyFile(directory, "short.key", 8, kAes128TicketKeyBytes - 1);
        const std::string                           tooLong  = writeTicketKeyFile(directory, "long.key", 9, kAes256TicketKeyBytes + 1);
        // 64 字节夹在两种合法布局中间，最容易被当成「差不多就行」放过
        const std::string inBetween = writeTicketKeyFile(directory, "middle.key", 10, 64);

        TlsContext context;
        installFixtureCertificate(context);
        for (const std::string &wrongLength: {tooShort, tooLong, inBetween})
        {
            const std::string reason = requireThrowReason<CoreException>([&] { context.loadSessionTicketKeys({wrongLength}); }, wrongLength);
            EXPECT_NE(reason.find(std::filesystem::path(wrongLength).filename().string()), std::string::npos) << "原因没有点名是哪一份文件：" << reason;
            EXPECT_NE(reason.find("只接受 48（AES-128）或 80（AES-256）"), std::string::npos) << "原因没有给出合法长度：" << reason;
        }

        // 列表里有一份不对就整批拒绝：半份生效的密钥环比不生效更难排查
        const std::string valid       = writeTicketKeyFile(directory, "valid.key", 11);
        const std::string batchReason = requireThrowReason<CoreException>([&] { context.loadSessionTicketKeys({valid, inBetween}); }, "合法与非法混在一张表里");
        EXPECT_NE(batchReason.find("middle.key"), std::string::npos) << "整批拒绝时没有点名坏的那一份：" << batchReason;
    }

    /**
     * @brief 空列表是配置错误：它会关掉发票据的能力，而不是「取消共享」
     */
    TEST(TlsContext, RejectsEmptyTicketKeyFileList)
    {
        TlsContext context;
        installFixtureCertificate(context);
        const std::string reason = requireThrowReason<CoreException>([&] { context.loadSessionTicketKeys({}); }, "空列表");
        EXPECT_NE(reason.find("列表为空"), std::string::npos) << "原因没有点明列表为空：" << reason;
    }

    /**
     * @brief 文件读不出来时当场抛，且消息点名是哪一份
     * @details 与证书、OCSP 的「返回 false + OpenSSL 错误栈可查」不同口径：文件读不出来在 OpenSSL 那边
     *          没有记录，只回 false 等于什么都不说。这类配置的失败表现是恢复命中率莫名归零，
     *          所以告状必须能直接指到那份文件
     */
    TEST(TlsContext, NamesTheTicketKeyFileItCannotRead)
    {
        AsynGyanis::TestSupport::TemporaryDirectory directory("TicketKeyMissing");
        const std::string                           missingPath = (directory.path() / "missing.key").string();

        TlsContext context;
        installFixtureCertificate(context);

        try
        {
            context.loadSessionTicketKeys({missingPath});
            FAIL() << "读不出来的密钥文件应当当场抛，而不是悄悄不装";
        } catch (const Base::Exception &failure)
        {
            const std::string message = failure.what();
            EXPECT_TRUE(message.find("missing.key") != std::string::npos) << "消息没点名是哪一份文件：" << message;
        }

        // 空文件同样算读不出来：判据是「读到了且非空」，长度 0 既不是 48 也不是 80
        const std::string emptyPath = (directory.path() / "empty.key").string();
        std::ofstream     emptyFile(directory.path() / "empty.key", std::ios::out | std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(emptyFile.is_open());
        emptyFile.close();
        const std::string emptyReason = requireThrowReason<CoreException>([&] { context.loadSessionTicketKeys({emptyPath}); }, "空文件");
        EXPECT_NE(emptyReason.find("empty.key"), std::string::npos) << "原因没有点名是哪一份文件：" << emptyReason;
        EXPECT_NE(emptyReason.find("读不出内容"), std::string::npos) << "原因没有点明读取失败：" << emptyReason;
    }

    // ============================================================================
    // OCSP 装订（stapling）
    // ============================================================================

    namespace
    {
        /// 载入仓库夹具证书（OCSP 用例的签发者）
        std::unique_ptr<X509, decltype(&X509_free)> loadFixtureCertificate()
        {
            const std::unique_ptr<FILE, FileCloser> stream(openFileStream(kTestCertificatePath.string().c_str(), "rb"), &std::fclose);
            if (!stream)
            {
                return {nullptr, &X509_free};
            }
            return {PEM_read_X509(stream.get(), nullptr, nullptr, nullptr), &X509_free};
        }

        /// 载入仓库夹具私钥（复用为叶证书密钥与签名密钥，避免另生成密钥的版本差异）
        std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> loadFixturePrivateKey()
        {
            const std::unique_ptr<FILE, FileCloser> stream(openFileStream(kTestKeyPath.string().c_str(), "rb"), &std::fclose);
            if (!stream)
            {
                return {nullptr, &EVP_PKEY_free};
            }
            return {PEM_read_PrivateKey(stream.get(), nullptr, nullptr, nullptr), &EVP_PKEY_free};
        }

        /// 载入任意 PEM 证书文件
        std::unique_ptr<X509, decltype(&X509_free)> loadCertificateFrom(const std::filesystem::path &file)
        {
            const std::unique_ptr<FILE, FileCloser> stream(openFileStream(file.string().c_str(), "rb"), &std::fclose);
            if (!stream)
            {
                return {nullptr, &X509_free};
            }
            return {PEM_read_X509(stream.get(), nullptr, nullptr, nullptr), &X509_free};
        }

        /**
         * @brief 造一张由夹具证书签发的叶证书并写成 PEM
         * @details 装订用例必须避开自签名的叶证书：OpenSSL 3.x 对自签名叶证书直接跳过 OCSP 装订
         *          （策略），而仓库夹具是自签的。这里复用夹具私钥、把 subject 换成叶名字、issuer
         *          指向夹具证书，得到一张「subject ≠ issuer」的叶证书。
         * @param outputFile 叶证书输出路径
         * @param serialNumber 序列号（换证用例靠它区分新旧）
         * @return bool 写成功
         */
        bool writeCaSignedLeafCertificate(const std::filesystem::path &outputFile, const long serialNumber)
        {
            const auto issuerCertificate = loadFixtureCertificate();
            const auto issuerKey         = loadFixturePrivateKey();
            if (!issuerCertificate || !issuerKey)
            {
                return false;
            }

            const std::unique_ptr<X509, decltype(&X509_free)> leaf(X509_new(), &X509_free);
            if (!leaf)
            {
                return false;
            }

            // 版本号 2 对应 X.509 v3（OpenSSL 的版本号从 0 起算）
            X509_set_version(leaf.get(), 2);
            ASN1_INTEGER_set(X509_get_serialNumber(leaf.get()), serialNumber);
            X509_gmtime_adj(X509_getm_notBefore(leaf.get()), 0);
            X509_gmtime_adj(X509_getm_notAfter(leaf.get()), 24L * 60L * 60L);

            if (X509_set_pubkey(leaf.get(), issuerKey.get()) != 1)
            {
                return false;
            }

            X509_NAME          *subjectName  = X509_get_subject_name(leaf.get());
            const unsigned char commonName[] = "asyngyanis-leaf";
            if (X509_NAME_add_entry_by_txt(subjectName, "CN", MBSTRING_ASC, commonName, -1, -1, 0) != 1)
            {
                return false;
            }
            // 非自签的关键：issuer 是夹具证书，而不是叶证书自己
            if (X509_set_issuer_name(leaf.get(), X509_get_subject_name(issuerCertificate.get())) != 1)
            {
                return false;
            }
            if (X509_sign(leaf.get(), issuerKey.get(), EVP_sha256()) == 0)
            {
                return false;
            }

            const std::unique_ptr<FILE, FileCloser> stream(openFileStream(outputFile.string().c_str(), "wb"), &std::fclose);
            if (!stream)
            {
                return false;
            }
            return PEM_write_X509(stream.get(), leaf.get()) == 1;
        }

        /**
         * @brief 造一张由夹具 CA 签发的证书，可按需带上「这是一张 CA」的关键扩展
         * @details 吊销用例需要一条「根 → 中间 → 叶」的三级链，才分得出「只查对端那一张」与
         *          「整条链都查」两种口径；writeCaSignedLeafCertificate 不带任何扩展，做不出中间 CA
         *          （OpenSSL 3 的链校验会把没有 basicConstraints 的 v3 签发者判成 invalid CA）。
         * @param outputFile 证书输出路径
         * @param serialNumber 序列号（CRL 按它点名吊销哪一张）
         * @param commonName 主题名（也是下一级证书的 issuer 名，两张 CRL 靠它区分）
         * @param isCertificateAuthority 为真时加 critical 的 basicConstraints CA:TRUE
         * @param issuerCertificatePath 签发者证书；默认是仓库夹具那张自签根，传中间证书就得到三级链
         * @return bool 写成功
         */
        bool writeCertificateSignedByFixture(const std::filesystem::path &outputFile, const long serialNumber, const std::string &commonName, const bool isCertificateAuthority,
                                             const std::filesystem::path &issuerCertificatePath = kTestCertificatePath)
        {
            const auto issuerCertificate = loadCertificateFrom(issuerCertificatePath);
            // 签名密钥一律是夹具私钥：本文件造出的每一张证书用的都是它，链的建路靠名字串起来
            const auto issuerKey = loadFixturePrivateKey();
            if (!issuerCertificate || !issuerKey)
            {
                return false;
            }

            const std::unique_ptr<X509, decltype(&X509_free)> certificate(X509_new(), &X509_free);
            if (!certificate)
            {
                return false;
            }
            X509_set_version(certificate.get(), 2);
            ASN1_INTEGER_set(X509_get_serialNumber(certificate.get()), serialNumber);
            X509_gmtime_adj(X509_getm_notBefore(certificate.get()), 0);
            X509_gmtime_adj(X509_getm_notAfter(certificate.get()), 24L * 60L * 60L);
            if (X509_set_pubkey(certificate.get(), issuerKey.get()) != 1)
            {
                return false;
            }

            X509_NAME *subjectName = X509_get_subject_name(certificate.get());
            if (X509_NAME_add_entry_by_txt(subjectName, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char *>(commonName.c_str()), -1, -1, 0) != 1)
            {
                return false;
            }
            if (X509_set_issuer_name(certificate.get(), X509_get_subject_name(issuerCertificate.get())) != 1)
            {
                return false;
            }

            if (isCertificateAuthority)
            {
                const std::unique_ptr<X509_EXTENSION, decltype(&X509_EXTENSION_free)> basicConstraints(
                        X509V3_EXT_nconf_nid(nullptr, nullptr, NID_basic_constraints, "critical,CA:TRUE"), &X509_EXTENSION_free);
                if (!basicConstraints || X509_add_ext(certificate.get(), basicConstraints.get(), -1) != 1)
                {
                    return false;
                }
            }

            if (X509_sign(certificate.get(), issuerKey.get(), EVP_sha256()) == 0)
            {
                return false;
            }

            const std::unique_ptr<FILE, FileCloser> stream(openFileStream(outputFile.string().c_str(), "wb"), &std::fclose);
            if (!stream)
            {
                return false;
            }
            return PEM_write_X509(stream.get(), certificate.get()) == 1;
        }

        /**
         * @brief 造一份由指定签发者签发的吊销列表（CRL）并写成 PEM
         * @details OpenSSL 按签发者名字在存储里找 CRL：名字对不上就是「找不到列表」，与「列表里
         *          没有这一张」是两种不同的失败（前者是 X509_V_ERR_UNABLE_TO_GET_CRL，后者才是被吊销）。
         *          吊销用例两条都要能造得出来，所以签发者证书由参数给，序列号表可为空（空表＝谁都还没吊销）。
         * @param outputFile CRL 输出路径
         * @param issuerCertificatePath 签发者证书 PEM（提供 CRL 的名字与校验用的公钥）
         * @param revokedSerialNumbers 要列进去的序列号
         * @return bool 写成功
         */
        bool writeRevocationList(const std::filesystem::path &outputFile, const std::filesystem::path &issuerCertificatePath, const std::vector<long> &revokedSerialNumbers)
        {
            const auto issuerCertificate = loadCertificateFrom(issuerCertificatePath);
            // 签名密钥统一是夹具私钥：本文件造出的每一张证书用的都是它
            const auto issuerKey = loadFixturePrivateKey();
            if (!issuerCertificate || !issuerKey)
            {
                return false;
            }

            const std::unique_ptr<X509_CRL, decltype(&X509_CRL_free)> crl(X509_CRL_new(), &X509_CRL_free);
            if (!crl)
            {
                return false;
            }
            // CRL 版本号 1 对应 X.509 v2 CRL——唯一在用的那一档
            X509_CRL_set_version(crl.get(), 1);
            if (X509_CRL_set_issuer_name(crl.get(), X509_get_subject_name(issuerCertificate.get())) != 1)
            {
                return false;
            }

            const std::unique_ptr<ASN1_TIME, decltype(&ASN1_TIME_free)> thisUpdate(X509_gmtime_adj(nullptr, 0), &ASN1_TIME_free);
            const std::unique_ptr<ASN1_TIME, decltype(&ASN1_TIME_free)> nextUpdate(X509_gmtime_adj(nullptr, 60L * 60L * 24L), &ASN1_TIME_free);
            if (!thisUpdate || !nextUpdate)
            {
                return false;
            }
            if (X509_CRL_set1_lastUpdate(crl.get(), thisUpdate.get()) != 1 || X509_CRL_set1_nextUpdate(crl.get(), nextUpdate.get()) != 1)
            {
                return false;
            }

            for (const long serialNumber: revokedSerialNumbers)
            {
                // 不写成 const：add0 之后条目归 CRL 所有，唯一指针要 release() 放手，
                // 否则离开作用域时二次释放
                std::unique_ptr<X509_REVOKED, decltype(&X509_REVOKED_free)>       revoked(X509_REVOKED_new(), &X509_REVOKED_free);
                const std::unique_ptr<ASN1_INTEGER, decltype(&ASN1_INTEGER_free)> serial(ASN1_INTEGER_new(), &ASN1_INTEGER_free);
                if (!revoked || !serial)
                {
                    return false;
                }
                ASN1_INTEGER_set(serial.get(), serialNumber);
                if (X509_REVOKED_set_serialNumber(revoked.get(), serial.get()) != 1 || X509_REVOKED_set_revocationDate(revoked.get(), thisUpdate.get()) != 1)
                {
                    return false;
                }
                if (X509_CRL_add0_revoked(crl.get(), revoked.get()) != 1)
                {
                    return false;
                }
                static_cast<void>(revoked.release());
            }

            if (X509_CRL_sort(crl.get()) != 1)
            {
                return false;
            }
            // 成功时 OpenSSL 交回的是签名长度而不是 1（与 X509_sign 同一条口径）：按 != 1 判失败，
            // 会把每一份其实签成功的列表都打回「造不出来」
            if (X509_CRL_sign(crl.get(), issuerKey.get(), EVP_sha256()) <= 0)
            {
                return false;
            }

            const std::unique_ptr<FILE, FileCloser> stream(openFileStream(outputFile.string().c_str(), "wb"), &std::fclose);
            if (!stream)
            {
                return false;
            }
            return PEM_write_X509_CRL(stream.get(), crl.get()) == 1;
        }

        /**
         * @brief 按一份 TLS 策略建出「会校验对端证书」的客户端上下文
         * @details 吊销检查生效的前提是客户端真的去验：SSL_VERIFY_PEER 不设，OpenSSL 连存储都不查，
         *          那份 CRL 就成了摆设。用例一律从这里建客户端，免得某一条漏设而假绿。
         * @param policy 待施加的策略（信任库与吊销列表都在里面）
         * @return SslContextPointer 客户端上下文；施加策略失败时抛出（CoreException）
         */
        SslContextPointer createVerifyingClientContext(const TlsPolicy &policy)
        {
            SslContextPointer context = createClientContext();
            EXPECT_NE(context, nullptr);
            applyTlsPolicy(context.get(), policy, nullptr);
            SSL_CTX_set_verify(context.get(), SSL_VERIFY_PEER, nullptr);
            return context;
        }

        /**
         * @brief 用给定的服务端证书材料与一份 TLS 策略跑一次握手，取回两端的结论
         * @details 服务端固定用夹具私钥（本文件造出的每张证书都是这把钥匙），链文件按
         *          「本机证书在前、中间证书在后」的顺序摆，与部署形态一致。
         * @param serverCertificateChainPath 服务端出示的证书链 PEM
         * @param policy 客户端侧策略（信任库与吊销列表都在里面）
         * @return HandshakeOutcome 客户端是否完成握手、以及它对服务端证书的校验码
         */
        HandshakeOutcome runHandshakeAgainstPolicy(const std::filesystem::path &serverCertificateChainPath, const TlsPolicy &policy)
        {
            const TlsContext serverContext;
            EXPECT_TRUE(serverContext.loadCertificate(serverCertificateChainPath.string(), kTestKeyPath.string()))
                    << "服务端证书材料没装上去；OpenSSL 错误：" << lastOpenSslErrorText();
            const SslContextPointer clientContext = createVerifyingClientContext(policy);
            return runInProcessHandshake(serverContext.nativeHandle(), clientContext.get(), false, false);
        }

        /**
         * @brief 造一份与给定叶证书匹配的 OCSP 响应（DER 字节）
         * @details 服务端装订前会按「序列号 + 签发者名哈希」把响应与叶证书对上（OpenSSL 3.x），
         *          因此用例必须造真实匹配的响应；服务端不验签，但这里照样签名保持结构真实。
         * @param leafCertificate 叶证书
         * @param issuerCertificate 签发者证书
         * @param issuerKey 签发者私钥
         * @param certificateStatus 叶证书状态（GOOD 或 REVOKED），吊销用例靠它造出「签名有效但状态为拒」的响应
         * @param certificateIdDigest CertID 的摘要算法（默认 SHA-1）；真实 responder 用哪种，响应就带哪种
         * @return std::string DER 字节；任一步失败返回空串
         */
        std::string makeMatchingOcspResponseDer(X509 *leafCertificate, X509 *issuerCertificate, EVP_PKEY *issuerKey, const int certificateStatus = V_OCSP_CERTSTATUS_GOOD,
                                                const EVP_MD *certificateIdDigest = EVP_sha1())
        {
            const std::unique_ptr<OCSP_BASICRESP, decltype(&OCSP_BASICRESP_free)> basic(OCSP_BASICRESP_new(), &OCSP_BASICRESP_free);
            const std::unique_ptr<OCSP_CERTID, decltype(&OCSP_CERTID_free)>       certificateId(OCSP_cert_to_id(certificateIdDigest, leafCertificate, issuerCertificate),
                                                                                                &OCSP_CERTID_free);
            const std::unique_ptr<ASN1_TIME, decltype(&ASN1_TIME_free)>           thisUpdate(ASN1_TIME_set(nullptr, std::time(nullptr)), &ASN1_TIME_free);
            const std::unique_ptr<ASN1_TIME, decltype(&ASN1_TIME_free)>           nextUpdate(ASN1_TIME_adj(nullptr, std::time(nullptr), 0, 3600), &ASN1_TIME_free);
            if (!basic || !certificateId || !thisUpdate || !nextUpdate)
            {
                return {};
            }

            // 吊销状态必须带撤销时间，GOOD 状态则不允许带：OCSP_basic_add1_status 按状态校验这一项
            ASN1_TIME *const revocationTime = certificateStatus == V_OCSP_CERTSTATUS_REVOKED ? thisUpdate.get() : nullptr;
            if (OCSP_basic_add1_status(basic.get(), certificateId.get(), certificateStatus, 0, revocationTime, thisUpdate.get(), nextUpdate.get()) == nullptr)
            {
                return {};
            }
            if (OCSP_basic_sign(basic.get(), issuerCertificate, issuerKey, EVP_sha256(), nullptr, 0) != 1)
            {
                return {};
            }

            // OCSP_response_create 会把 basic 打包复制进响应，basic 的所有权仍在调用方
            const std::unique_ptr<OCSP_RESPONSE, decltype(&OCSP_RESPONSE_free)> response(OCSP_response_create(OCSP_RESPONSE_STATUS_SUCCESSFUL, basic.get()), &OCSP_RESPONSE_free);
            if (!response)
            {
                return {};
            }

            unsigned char *der       = nullptr;
            const int      derLength = i2d_OCSP_RESPONSE(response.get(), &der);
            if (derLength <= 0 || der == nullptr)
            {
                return {};
            }
            std::string bytes(reinterpret_cast<const char *>(der), static_cast<std::size_t>(derLength));
            OPENSSL_free(der);
            return bytes;
        }

        /**
         * @brief 造一份只有响应状态、没有 basicResponse 的 OCSP 响应（DER 字节）
         * @details 用来验证「响应状态不是 successful」这条拒绝面：服务端装订前只解析 DER，
         *          不查状态，因此这种响应能原样送到客户端。
         * @param responseStatus OCSP_RESPONSE_STATUS_* 取值
         * @return std::string DER 字节；失败返回空串
         */
        std::string makeOcspResponseDerWithStatus(const int responseStatus)
        {
            const std::unique_ptr<OCSP_RESPONSE, decltype(&OCSP_RESPONSE_free)> response(OCSP_response_create(responseStatus, nullptr), &OCSP_RESPONSE_free);
            if (!response)
            {
                return {};
            }
            unsigned char *der       = nullptr;
            const int      derLength = i2d_OCSP_RESPONSE(response.get(), &der);
            if (derLength <= 0 || der == nullptr)
            {
                return {};
            }
            std::string bytes(reinterpret_cast<const char *>(der), static_cast<std::size_t>(derLength));
            OPENSSL_free(der);
            return bytes;
        }

        /// 把字节串写到指定路径（覆盖已有内容）；写失败返回 false
        bool overwriteBytes(const std::filesystem::path &path, const std::string &bytes)
        {
            std::ofstream stream(path, std::ios::out | std::ios::binary | std::ios::trunc);
            if (!stream)
            {
                return false;
            }
            stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            return static_cast<bool>(stream);
        }

        /**
         * @brief 把字节串写进唯一命名的临时文件（二进制）
         * @param tag 用途标签，便于在临时目录里辨认
         * @param bytes 文件内容
         * @return std::filesystem::path 文件路径；写失败返回空路径
         */
        std::filesystem::path writeTemporaryBytes(const std::string_view tag, const std::string &bytes)
        {
            const std::filesystem::path path = makeUniqueTemporaryPath(tag).replace_extension(".der");
            if (!overwriteBytes(path, bytes))
            {
                return {};
            }
            return path;
        }

        /**
         * @brief 一套装订测试材料：非自签叶证书与与之匹配的 OCSP 响应
         * @details 叶证书必须不是自签：自签时 OpenSSL 认定装订不适用，用例就测不到校验路径；响应按叶证书序列号造，
         *           所以除文件路径外还留一份 DER 字节，供需要直接喂内存的场景使用
         */
        struct StaplingTestMaterial
        {
            std::filesystem::path leafCertificatePath; ///< 叶证书 PEM（非自签）
            std::filesystem::path responsePath;        ///< 匹配响应的 DER 文件
            std::string           responseBytes;       ///< 匹配响应的字节
        };

        /**
         * @brief 造一套装订测试材料（叶证书 + 与之匹配的 OCSP 响应文件）
         * @param tag 临时文件用途标签
         * @param serialNumber 叶证书序列号
         * @param certificateStatus 响应里的叶证书状态（GOOD 或 REVOKED）
         * @param certificateIdDigest CertID 的摘要算法（默认 SHA-1）
         * @return StaplingTestMaterial 材料；任一步失败时路径为空
         */
        StaplingTestMaterial makeStaplingTestMaterial(const std::string_view tag, const long serialNumber, const int certificateStatus = V_OCSP_CERTSTATUS_GOOD,
                                                      const EVP_MD *certificateIdDigest = EVP_sha1())
        {
            StaplingTestMaterial material;
            material.leafCertificatePath = makeUniqueTemporaryPath(tag).replace_extension(".pem");
            if (!writeCaSignedLeafCertificate(material.leafCertificatePath, serialNumber))
            {
                return material;
            }

            const auto leaf      = loadCertificateFrom(material.leafCertificatePath);
            const auto issuer    = loadFixtureCertificate();
            const auto issuerKey = loadFixturePrivateKey();
            if (!leaf || !issuer || !issuerKey)
            {
                return material;
            }

            material.responseBytes = makeMatchingOcspResponseDer(leaf.get(), issuer.get(), issuerKey.get(), certificateStatus, certificateIdDigest);
            if (material.responseBytes.empty())
            {
                return material;
            }
            material.responsePath = writeTemporaryBytes(tag, material.responseBytes);
            return material;
        }

        /**
         * @brief 请求 OCSP 状态跑一次 TLS 1.2 握手（OCSP 用例的公共形态）
         * @details 固定锁 TLS 1.2：TLS 1.3 的状态请求走的是不同的扩展流程，这里的公共形态只覆盖 1.2 那条；
         *           客户端上下文每次现建，避免上一个用例留下的会话缓存把握手短路掉
         * @param serverContext 服务端上下文（证书与可选装订响应已装好）
         * @return HandshakeOutcome 两端结论；setupFailed 表示客户端上下文建不起来
         */
        HandshakeOutcome runHandshakeRequestingOcspStatus(SSL_CTX *serverContext)
        {
            SslContextPointer clientContext = createClientContext();
            if (clientContext == nullptr)
            {
                HandshakeOutcome failed;
                failed.setupFailed = true;
                return failed;
            }
            SSL_CTX_set_max_proto_version(clientContext.get(), TLS1_2_VERSION);
            return runInProcessHandshake(serverContext, clientContext.get(), false, false, kHttp11AlpnWireFormat, sizeof(kHttp11AlpnWireFormat), true);
        }

        /**
         * @brief 一次真实 TlsSocket 握手的结论：两端各自是否完成与失败原因
         * @details 与内存 BIO 版快照分开定义：这一版走真实描述符与 TlsSocket 的校验回调，失败原因来自 SSL_get_error
         *           而不是内存 BIO 的读写计数
         */
        struct TlsSocketHandshakeOutcome
        {
            bool        serverCompleted{false}; ///< 服务端握手是否完成
            bool        clientCompleted{false}; ///< 客户端握手是否完成（含装订校验）
            bool        setupFailed{false};     ///< 描述符或 SSL 对象建不起来（环境问题，非被测语义）
            std::string serverErrorText;        ///< 服务端失败原因
            std::string clientErrorText;        ///< 客户端失败原因
        };

        /**
         * @brief 用一对本机描述符跑真实 TlsSocket 握手，覆盖客户端在 SSL_connect 之后的校验路径
         * @param serverContext 服务端上下文（证书与可选装订响应已装好）
         * @param clientContext 客户端上下文（信任库与对端校验已开）
         * @return TlsSocketHandsh
         * @return TlsSocketHandshakeOutcome 两端结论；setupFailed 表示描述符或 SSL 建不起来
         */
        TlsSocketHandshakeOutcome runTlsSocketHandshake(TlsContext &serverContext, TlsContext &clientContext)
        {
            TlsSocketHandshakeOutcome outcome;

            int serverDescriptor = -1;
            int clientDescriptor = -1;
            if (!Platform::FileDescriptor::createPair(serverDescriptor, clientDescriptor))
            {
                outcome.setupFailed = true;
                return outcome;
            }

            SSL *serverHandle = nullptr;
            SSL *clientHandle = nullptr;
            try
            {
                serverHandle = serverContext.createSSL(serverDescriptor);
                clientHandle = clientContext.createSSL(clientDescriptor);
            } catch (const CoreException &failure)
            {
                if (clientHandle != nullptr)
                {
                    SSL_free(clientHandle);
                }
                if (serverHandle != nullptr)
                {
                    SSL_free(serverHandle);
                }
                Platform::FileDescriptor::close(serverDescriptor);
                Platform::FileDescriptor::close(clientDescriptor);
                outcome.setupFailed     = true;
                outcome.clientErrorText = failure.what();
                return outcome;
            }

            EventLoop loop;
            {
                TlsSocket serverSocket(serverHandle, loop, AsyncSocket(loop, serverDescriptor));
                TlsSocket clientSocket(clientHandle, loop, AsyncSocket(loop, clientDescriptor), TlsSocket::Role::Client);

                Task<> serverHandshake = serverSocket.handshake();
                Task<> clientHandshake = clientSocket.handshake();
                static_cast<void>(serverHandshake.handle().resume());
                static_cast<void>(clientHandshake.handle().resume());
                if (!TestSupport::advanceUntil(loop, [&serverHandshake, &clientHandshake] { return serverHandshake.isReady() && clientHandshake.isReady(); }))
                {
                    outcome.setupFailed = true;
                    return outcome;
                }

                try
                {
                    serverHandshake.handle().promise().result();
                    outcome.serverCompleted = true;
                } catch (const std::exception &failure)
                {
                    outcome.serverErrorText = failure.what();
                }
                try
                {
                    clientHandshake.handle().promise().result();
                    outcome.clientCompleted = true;
                } catch (const std::exception &failure)
                {
                    outcome.clientErrorText = failure.what();
                }
            }
            return outcome;
        }
    } // namespace

    /**
     * @brief 钉住：加载的 OCSP 响应在客户端请求时被原样装订
     * @details 用非自签的叶证书（夹具 CA 签发）：OpenSSL 3.x 对自签名叶证书跳过装订
     */
    TEST(TlsContext, OcspStaplingDeliversLoadedResponse)
    {
        const StaplingTestMaterial material = makeStaplingTestMaterial("ocsp_ok", 197L);
        ASSERT_FALSE(material.responsePath.empty()) << "装订测试材料构造失败（叶证书或 OCSP 响应）";

        TlsContext tlsContext;
        ASSERT_TRUE(tlsContext.loadCertificate(material.leafCertificatePath.string(), kTestKeyPath.string()));
        ASSERT_TRUE(tlsContext.loadOcspResponse(material.responsePath.string()));

        const HandshakeOutcome outcome = runHandshakeRequestingOcspStatus(tlsContext.nativeHandle());

        ASSERT_FALSE(outcome.setupFailed);
        EXPECT_TRUE(outcome.serverCompleted) << outcome.serverErrorText;
        EXPECT_TRUE(outcome.clientCompleted) << outcome.clientErrorText;
        EXPECT_EQ(outcome.stapledOcspResponse, material.responseBytes) << "装订响应与加载的字节不一致";

        std::error_code errorCode;
        std::filesystem::remove(material.leafCertificatePath, errorCode);
        std::filesystem::remove(material.responsePath, errorCode);
    }

    /**
     * @brief 客户端上下文默认请求 OCSP 装订：新建的 SSL 都带着 status_request 的类型
     */
    TEST(TlsContext, ClientContextRequestsOcspStapling)
    {
        const TlsContext client(TlsPolicy{}, TlsContext::Role::Client);

        int localDescriptor = -1;
        int peerDescriptor  = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(localDescriptor, peerDescriptor));
        SSL *ssl = client.createSSL(localDescriptor);
        ASSERT_NE(ssl, nullptr);
        EXPECT_EQ(SSL_get_tlsext_status_type(ssl), TLSEXT_STATUSTYPE_ocsp) << "客户端没有请求 OCSP 装订";

        SSL_free(ssl);
        Platform::FileDescriptor::close(localDescriptor);
        Platform::FileDescriptor::close(peerDescriptor);
    }

    /**
     * @brief 服务端装订有效响应时客户端完成握手
     * @details 叶证书由夹具根签发，客户端信任该根并开启对端校验；装订响应的签名、
     *          CertID、有效期与 GOOD 状态都真实有效，握手应原样完成。
     */
    TEST(TlsContext, ClientAcceptsValidStapledOcspResponse)
    {
        const StaplingTestMaterial material = makeStaplingTestMaterial("client_ocsp_good", 0x51L);
        ASSERT_FALSE(material.responsePath.empty()) << "装订测试材料构造失败（叶证书或 OCSP 响应）";

        TlsContext serverContext;
        ASSERT_TRUE(serverContext.loadCertificate(material.leafCertificatePath.string(), kTestKeyPath.string()));
        ASSERT_TRUE(serverContext.loadOcspResponse(material.responsePath.string()));

        TlsPolicy clientPolicy;
        clientPolicy.certificateAuthorityFile = kTestCertificatePath.string();
        clientPolicy.maximumProtocolVersion   = TlsPolicy::ProtocolVersion::Tls1_2;
        TlsContext clientContext(clientPolicy, TlsContext::Role::Client);
        clientContext.enableClientPeerVerification();

        const TlsSocketHandshakeOutcome outcome = runTlsSocketHandshake(serverContext, clientContext);

        ASSERT_FALSE(outcome.setupFailed) << outcome.clientErrorText;
        EXPECT_TRUE(outcome.serverCompleted) << outcome.serverErrorText;
        EXPECT_TRUE(outcome.clientCompleted) << "有效的装订响应被客户端拒了：" << outcome.clientErrorText;

        std::error_code errorCode;
        std::filesystem::remove(material.leafCertificatePath, errorCode);
        std::filesystem::remove(material.responsePath, errorCode);
    }

    /**
     * @brief 服务端装订「已吊销」响应时客户端拒握手，且原因指向 OCSP
     */
    TEST(TlsContext, ClientRejectsInvalidStapledOcspResponse)
    {
        const StaplingTestMaterial material = makeStaplingTestMaterial("client_ocsp_revoked", 0x52L, V_OCSP_CERTSTATUS_REVOKED);
        ASSERT_FALSE(material.responsePath.empty()) << "装订测试材料构造失败（叶证书或 OCSP 响应）";

        TlsContext serverContext;
        ASSERT_TRUE(serverContext.loadCertificate(material.leafCertificatePath.string(), kTestKeyPath.string()));
        ASSERT_TRUE(serverContext.loadOcspResponse(material.responsePath.string()));

        TlsPolicy clientPolicy;
        clientPolicy.certificateAuthorityFile = kTestCertificatePath.string();
        clientPolicy.maximumProtocolVersion   = TlsPolicy::ProtocolVersion::Tls1_2;
        TlsContext clientContext(clientPolicy, TlsContext::Role::Client);
        clientContext.enableClientPeerVerification();

        const TlsSocketHandshakeOutcome outcome = runTlsSocketHandshake(serverContext, clientContext);

        ASSERT_FALSE(outcome.setupFailed) << outcome.clientErrorText;
        EXPECT_FALSE(outcome.clientCompleted) << "状态为已吊销的装订响应没有被拒";
        EXPECT_NE(outcome.clientErrorText.find("OCSP"), std::string::npos) << "拒绝原因没有指向 OCSP：" << outcome.clientErrorText;
        EXPECT_NE(outcome.clientErrorText.find("REVOKED"), std::string::npos) << "拒绝原因没有点明状态为已吊销：" << outcome.clientErrorText;

        std::error_code errorCode;
        std::filesystem::remove(material.leafCertificatePath, errorCode);
        std::filesystem::remove(material.responsePath, errorCode);
    }

    /**
     * @brief 装订的 CertID 使用 SHA-256 时客户端必须接受
     * @details 真实 responder 常用的摘要算法不止 SHA-1。客户端若固定按 SHA-1 重算 CertID，
     *          这类响应就对不上任何条目，合法装订会被当成「没有当前叶证书的状态」拒绝。
     */
    TEST(TlsContext, ClientAcceptsSha256CertIdStapledOcspResponse)
    {
        const StaplingTestMaterial material = makeStaplingTestMaterial("client_ocsp_sha256", 0x54L, V_OCSP_CERTSTATUS_GOOD, EVP_sha256());
        ASSERT_FALSE(material.responsePath.empty()) << "装订测试材料构造失败（叶证书或 OCSP 响应）";

        TlsContext serverContext;
        ASSERT_TRUE(serverContext.loadCertificate(material.leafCertificatePath.string(), kTestKeyPath.string()));
        ASSERT_TRUE(serverContext.loadOcspResponse(material.responsePath.string()));

        TlsPolicy clientPolicy;
        clientPolicy.certificateAuthorityFile = kTestCertificatePath.string();
        clientPolicy.maximumProtocolVersion   = TlsPolicy::ProtocolVersion::Tls1_2;
        TlsContext clientContext(clientPolicy, TlsContext::Role::Client);
        clientContext.enableClientPeerVerification();

        const TlsSocketHandshakeOutcome outcome = runTlsSocketHandshake(serverContext, clientContext);

        ASSERT_FALSE(outcome.setupFailed) << outcome.clientErrorText;
        EXPECT_TRUE(outcome.serverCompleted) << outcome.serverErrorText;
        EXPECT_TRUE(outcome.clientCompleted) << "SHA-256 CertID 的有效装订响应被客户端拒了：" << outcome.clientErrorText;

        std::error_code errorCode;
        std::filesystem::remove(material.leafCertificatePath, errorCode);
        std::filesystem::remove(material.responsePath, errorCode);
    }

    /**
     * @brief 装订的响应状态不是 successful 时客户端拒握手
     * @details 服务端装订前只解析 DER、不查状态，tryLater 这类响应会被原样送到客户端；
     *          客户端必须按失败处理，而不是当成「没有可用状态」放行。
     */
    TEST(TlsContext, ClientRejectsStapledOcspResponseWithoutSuccessfulStatus)
    {
        const StaplingTestMaterial material = makeStaplingTestMaterial("client_ocsp_trylater", 0x55L);
        ASSERT_FALSE(material.responsePath.empty()) << "装订测试材料构造失败（叶证书或 OCSP 响应）";

        const std::string tryLaterBytes = makeOcspResponseDerWithStatus(OCSP_RESPONSE_STATUS_TRYLATER);
        ASSERT_FALSE(tryLaterBytes.empty());
        const std::filesystem::path tryLaterPath = writeTemporaryBytes("client_ocsp_trylater_resp", tryLaterBytes);
        ASSERT_FALSE(tryLaterPath.empty());

        TlsContext serverContext;
        ASSERT_TRUE(serverContext.loadCertificate(material.leafCertificatePath.string(), kTestKeyPath.string()));
        ASSERT_TRUE(serverContext.loadOcspResponse(tryLaterPath.string()));

        TlsPolicy clientPolicy;
        clientPolicy.certificateAuthorityFile = kTestCertificatePath.string();
        clientPolicy.maximumProtocolVersion   = TlsPolicy::ProtocolVersion::Tls1_2;
        TlsContext clientContext(clientPolicy, TlsContext::Role::Client);
        clientContext.enableClientPeerVerification();

        const TlsSocketHandshakeOutcome outcome = runTlsSocketHandshake(serverContext, clientContext);

        ASSERT_FALSE(outcome.setupFailed) << outcome.clientErrorText;
        EXPECT_FALSE(outcome.clientCompleted) << "响应状态不是 successful，客户端却完成了握手";
        EXPECT_NE(outcome.clientErrorText.find("OCSP"), std::string::npos) << "拒绝原因没有指向 OCSP：" << outcome.clientErrorText;

        std::error_code errorCode;
        std::filesystem::remove(material.leafCertificatePath, errorCode);
        std::filesystem::remove(material.responsePath, errorCode);
        std::filesystem::remove(tryLaterPath, errorCode);
    }

    /**
     * @brief 服务端不装订时客户端照常连接：没收到响应不等于吊销检查失败
     */
    TEST(TlsContext, ClientAllowsServerWithoutStapledOcspResponse)
    {
        const StaplingTestMaterial material = makeStaplingTestMaterial("client_ocsp_absent", 0x53L);
        ASSERT_FALSE(material.responsePath.empty()) << "装订测试材料构造失败（叶证书或 OCSP 响应）";

        TlsContext serverContext;
        ASSERT_TRUE(serverContext.loadCertificate(material.leafCertificatePath.string(), kTestKeyPath.string()));

        TlsPolicy clientPolicy;
        clientPolicy.certificateAuthorityFile = kTestCertificatePath.string();
        clientPolicy.maximumProtocolVersion   = TlsPolicy::ProtocolVersion::Tls1_2;
        TlsContext clientContext(clientPolicy, TlsContext::Role::Client);
        clientContext.enableClientPeerVerification();

        const TlsSocketHandshakeOutcome outcome = runTlsSocketHandshake(serverContext, clientContext);

        ASSERT_FALSE(outcome.setupFailed) << outcome.clientErrorText;
        EXPECT_TRUE(outcome.serverCompleted) << outcome.serverErrorText;
        EXPECT_TRUE(outcome.clientCompleted) << "服务端没装订时客户端不该拒握手：" << outcome.clientErrorText;

        std::error_code errorCode;
        std::filesystem::remove(material.leafCertificatePath, errorCode);
        std::filesystem::remove(material.responsePath, errorCode);
    }

    /**
     * @brief 钉住：客户端没有请求 OCSP 状态时服务端不装订
     */
    TEST(TlsContext, OcspStaplingIsSkippedWithoutClientRequest)
    {
        ASYN_SKIP_IF_TLS_HARNESS_IS_CROSS_INSTANCE();
        const StaplingTestMaterial material = makeStaplingTestMaterial("ocsp_noreq", 198L);
        ASSERT_FALSE(material.responsePath.empty()) << "装订测试材料构造失败（叶证书或 OCSP 响应）";

        TlsContext tlsContext;
        ASSERT_TRUE(tlsContext.loadCertificate(material.leafCertificatePath.string(), kTestKeyPath.string()));
        ASSERT_TRUE(tlsContext.loadOcspResponse(material.responsePath.string()));

        SslContextPointer clientContext = createClientContext();
        ASSERT_NE(clientContext, nullptr);
        ASSERT_NE(SSL_CTX_set_max_proto_version(clientContext.get(), TLS1_2_VERSION), 0);

        // 不请求 status_request：装订数据在上下文中，但不应随响应下发
        const HandshakeOutcome outcome = runInProcessHandshake(tlsContext.nativeHandle(), clientContext.get(), false, false);

        ASSERT_FALSE(outcome.setupFailed);
        EXPECT_TRUE(outcome.serverCompleted) << outcome.serverErrorText;
        EXPECT_TRUE(outcome.clientCompleted) << outcome.clientErrorText;
        EXPECT_TRUE(outcome.stapledOcspResponse.empty()) << "没被请求却下发了装订响应";

        std::error_code errorCode;
        std::filesystem::remove(material.leafCertificatePath, errorCode);
        std::filesystem::remove(material.responsePath, errorCode);
    }

    /**
     * @brief 钉住：未加载响应时客户端请求也不导致失败，只是不装订（NOACK 路径）
     */
    TEST(TlsContext, OcspStaplingIsSkippedWhenNothingLoaded)
    {
        TlsContext tlsContext;
        ASSERT_TRUE(tlsContext.loadCertificate(kTestCertificatePath.string(), kTestKeyPath.string()));

        const HandshakeOutcome outcome = runHandshakeRequestingOcspStatus(tlsContext.nativeHandle());

        ASSERT_FALSE(outcome.setupFailed);
        EXPECT_TRUE(outcome.serverCompleted) << outcome.serverErrorText;
        EXPECT_TRUE(outcome.clientCompleted) << outcome.clientErrorText;
        EXPECT_TRUE(outcome.stapledOcspResponse.empty()) << "没有加载响应却装订了内容";
    }

    /**
     * @brief 拒绝面：路径不存在、内容为空或不是合法 DER 都返回 false
     */
    TEST(TlsContext, LoadOcspResponseRejectsMissingEmptyOrGarbageFile)
    {
        const TlsContext tlsContext;
        EXPECT_FALSE(tlsContext.loadOcspResponse("/nonexistent/ocsp.der"));

        const std::filesystem::path emptyPath = writeTemporaryBytes("ocsp_empty", std::string{});
        ASSERT_FALSE(emptyPath.empty());
        EXPECT_FALSE(tlsContext.loadOcspResponse(emptyPath.string()));

        // 加载即做 DER 解析校验：坏文件在配置阶段就被挡掉，而不是服务期间静默不装订
        const std::filesystem::path garbagePath = writeTemporaryBytes("ocsp_garbage", "this is not a DER OCSP response");
        ASSERT_FALSE(garbagePath.empty());
        EXPECT_FALSE(tlsContext.loadOcspResponse(garbagePath.string()));

        std::error_code errorCode;
        std::filesystem::remove(emptyPath, errorCode);
        std::filesystem::remove(garbagePath, errorCode);
    }

    /**
     * @brief 钉住：证书热轮换后装订照旧（换代按原路径重读响应文件）
     * @details 续期的真实形态是证书与响应一起更新：新叶证书有新序列号，响应必须随之匹配。
     *          若实现沿用旧字节而不重读，旧响应与新证书对不上，装订会缺席——本用例即变红。
     */
    TEST(TlsContext, ReloadCertificateKeepsOcspStapling)
    {
        StaplingTestMaterial material = makeStaplingTestMaterial("ocsp_reload", 0xC6L);
        ASSERT_FALSE(material.responsePath.empty()) << "装订测试材料构造失败（叶证书或 OCSP 响应）";

        TlsContext context;
        ASSERT_TRUE(context.loadCertificate(material.leafCertificatePath.string(), kTestKeyPath.string()));
        ASSERT_TRUE(context.loadOcspResponse(material.responsePath.string()));

        // 证书与响应一起更新到原路径
        ASSERT_TRUE(writeCaSignedLeafCertificate(material.leafCertificatePath, 0xC7L));
        const auto newLeaf   = loadCertificateFrom(material.leafCertificatePath);
        const auto issuer    = loadFixtureCertificate();
        const auto issuerKey = loadFixturePrivateKey();
        ASSERT_TRUE(newLeaf && issuer && issuerKey);
        const std::string newResponseBytes = makeMatchingOcspResponseDer(newLeaf.get(), issuer.get(), issuerKey.get());
        ASSERT_FALSE(newResponseBytes.empty());
        ASSERT_TRUE(overwriteBytes(material.responsePath, newResponseBytes));

        ASSERT_TRUE(context.reloadCertificate());

        const HandshakeOutcome outcome = runHandshakeRequestingOcspStatus(context.nativeHandle());

        ASSERT_FALSE(outcome.setupFailed);
        EXPECT_TRUE(outcome.serverCompleted) << outcome.serverErrorText;
        EXPECT_TRUE(outcome.clientCompleted) << outcome.clientErrorText;
        EXPECT_EQ(outcome.stapledOcspResponse, newResponseBytes) << "轮换后的上下文没有按原路径重读最新响应";

        std::error_code errorCode;
        std::filesystem::remove(material.leafCertificatePath, errorCode);
        std::filesystem::remove(material.responsePath, errorCode);
    }

    /**
     * @brief 钉住：轮换时 OCSP 文件不可读 → 本次轮换整体失败，旧上下文继续服务
     */
    TEST(TlsContext, ReloadCertificateFailsWhenOcspFileDisappeared)
    {
        const std::filesystem::path certificatePath = makeUniqueTemporaryPath("ocsp_gone_cert");
        ASSERT_TRUE(copyFixtureCertificate(certificatePath));

        // 响应只需是合法 DER（本用例只验证「重读失败让轮换整体失败」）；用夹具自签证书自配一份
        const auto issuer    = loadFixtureCertificate();
        const auto issuerKey = loadFixturePrivateKey();
        ASSERT_TRUE(issuer && issuerKey);
        const std::string responseBytes = makeMatchingOcspResponseDer(issuer.get(), issuer.get(), issuerKey.get());
        ASSERT_FALSE(responseBytes.empty());
        const std::filesystem::path responsePath = writeTemporaryBytes("ocsp_gone", responseBytes);
        ASSERT_FALSE(responsePath.empty());

        TlsContext context;
        ASSERT_TRUE(context.loadCertificate(certificatePath.string(), kTestKeyPath.string()));
        ASSERT_TRUE(context.loadOcspResponse(responsePath.string()));

        SSL_CTX *const    previousContext      = context.nativeHandle();
        const std::string previousSerialNumber = presentedCertificateSerialNumber(previousContext);

        // 证书换新、但响应文件被清掉：重读失败必须让整次轮换失败，而不是悄悄装订一份过期响应
        ASSERT_TRUE(writeSelfSignedCertificate(kTestKeyPath, certificatePath, 0x5EED3L));
        std::error_code errorCode;
        std::filesystem::remove(responsePath, errorCode);

        EXPECT_FALSE(context.reloadCertificate()) << "OCSP 响应已不可读，轮换应当整体失败";
        EXPECT_EQ(context.nativeHandle(), previousContext);
        EXPECT_EQ(presentedCertificateSerialNumber(context.nativeHandle()), previousSerialNumber);

        std::filesystem::remove(certificatePath, errorCode);
    }

    // ============================================================================
    // 吊销检查（CRL）
    // ============================================================================

    /**
     * @brief 钉住：列表里点名吊销的那张证书要拒，没点名的要放行
     * @details 两条断言用的是同一张叶证书，只差那份列表的内容——于是「拒」不可能来自链本身
     *          验不过（同一张证书在空列表下能成），也不能来自「反正开了吊销就一律拒」。
     *          判据取客户端的校验码而不是「握手没成」：证书被吊销、找不到列表、名字对不上、主机名
     *          不符在握手层都是「没成」，只有校验码分得开是哪一种。
     */
    TEST(TlsContext, RevocationListRejectsTheCertificateItLists)
    {
        AsynGyanis::TestSupport::TemporaryDirectory directory("RevocationLeaf");
        constexpr long                              kLeafSerial     = 0xBEEFL;
        const std::filesystem::path                 leafPath        = directory.path() / "leaf.pem";
        const std::filesystem::path                 revokedListPath = directory.path() / "revoked.crl.pem";
        const std::filesystem::path                 emptyListPath   = directory.path() / "empty.crl.pem";
        ASSERT_TRUE(writeCertificateSignedByFixture(leafPath, kLeafSerial, "asyngyanis-crl-leaf", false));
        ASSERT_TRUE(writeRevocationList(revokedListPath, kTestCertificatePath, {kLeafSerial}));
        ASSERT_TRUE(writeRevocationList(emptyListPath, kTestCertificatePath, {}));

        TlsPolicy policy;
        policy.certificateAuthorityFile = kTestCertificatePath.string();
        policy.revocationListFile       = revokedListPath.string();

        const HandshakeOutcome revoked = runHandshakeAgainstPolicy(leafPath, policy);
        EXPECT_FALSE(revoked.clientCompleted) << "这张证书就在列表里被吊销了，握手却成了";
        EXPECT_EQ(revoked.clientVerifyResult, static_cast<long>(X509_V_ERR_CERT_REVOKED)) << "拒绝的理由应当是「证书已被吊销」，而不是别的校验失败：" << revoked.clientErrorText;

        policy.revocationListFile         = emptyListPath.string();
        const HandshakeOutcome notRevoked = runHandshakeAgainstPolicy(leafPath, policy);
        EXPECT_TRUE(notRevoked.clientCompleted) << "同一张证书、换成空列表就该放行：" << notRevoked.clientErrorText;
        EXPECT_EQ(notRevoked.clientVerifyResult, static_cast<long>(X509_V_OK));

        // 对照组二：整份策略不给列表时同样放行——说明上面那次拒绝来自列表内容，与「开了什么怪配置」无关
        TlsPolicy withoutRevocation;
        withoutRevocation.certificateAuthorityFile = kTestCertificatePath.string();
        const HandshakeOutcome noList              = runHandshakeAgainstPolicy(leafPath, withoutRevocation);
        EXPECT_TRUE(noList.clientCompleted) << "不查吊销时就是一次普通的验通：" << noList.clientErrorText;
    }

    /**
     * @brief 钉住：查不到发证 CA 的列表时是失败即关，而不是当作没吊销
     * @details 三级链（根 → 中间 → 叶）下只给根那份列表：叶的发证者是中间证书，存储里没有它的列表。
     *          OpenSSL 在这里报「unable to get certificate CRL」而不是放行，本仓库认为这个方向是对的
     *          ——「列表没同步到就被当作没吊销」比「同步断了先拒掉」危险，所以配置里不准备反向开关。
     *          对照组用同一套证书材料、只是不带列表：握手要成，否则这条测的就不是吊销而是链本身。
     */
    TEST(TlsContext, RevocationCheckingFailsClosedWhenTheIssuingAuthorityHasNoList)
    {
        AsynGyanis::TestSupport::TemporaryDirectory directory("RevocationFailClosed");
        constexpr long                              kIntermediateSerial = 0x1001L;
        constexpr long                              kLeafSerial         = 0x2002L;
        const std::filesystem::path                 intermediatePath    = directory.path() / "intermediate.pem";
        const std::filesystem::path                 leafPath            = directory.path() / "leaf.pem";
        const std::filesystem::path                 chainPath           = directory.path() / "chain.pem";
        const std::filesystem::path                 rootListPath        = directory.path() / "root.crl.pem";
        ASSERT_TRUE(writeCertificateSignedByFixture(intermediatePath, kIntermediateSerial, "asyngyanis-crl-intermediate", true));
        ASSERT_TRUE(writeCertificateSignedByFixture(leafPath, kLeafSerial, "asyngyanis-crl-leaf", false, intermediatePath));
        ASSERT_TRUE(concatenateTextFiles(leafPath, intermediatePath, chainPath));
        ASSERT_TRUE(writeRevocationList(rootListPath, kTestCertificatePath, {}));

        TlsPolicy policy;
        policy.certificateAuthorityFile = kTestCertificatePath.string();
        policy.revocationListFile       = rootListPath.string();

        const HandshakeOutcome missingList = runHandshakeAgainstPolicy(chainPath, policy);
        EXPECT_FALSE(missingList.clientCompleted) << "发证 CA 的列表查不到时不该放行";
        EXPECT_EQ(missingList.clientVerifyResult, static_cast<long>(X509_V_ERR_UNABLE_TO_GET_CRL))
                << "这条要的判据是「没有对应列表」，别的通知失败都不算：" << missingList.clientErrorText;

        policy.revocationListFile.clear();
        const HandshakeOutcome withoutChecking = runHandshakeAgainstPolicy(chainPath, policy);
        EXPECT_TRUE(withoutChecking.clientCompleted) << "同一套三级链不查吊销时应当验通，否则上一条测的就不是吊销：" << withoutChecking.clientErrorText;
    }

    /**
     * @brief 钉住：整条链都查与只查对端那一张是两种口径，中间证书被吊销时二者结论相反
     * @details 默认只查对端那一张（业界常见部署形态：链上每张都要有列表，实操里很容易因为漏同步而
     *          全线拒绝）。打开 revocationCoversWholeChain 之后，被吊销的中间证书也拦得住。
     *          两次握手用的是同一份列表文件（根的那份点名吊销中间证书 + 中间那份是空表），
     *          所以结论之差只能来自这个开关——这也是这条配置不是死开关的证明。
     */
    TEST(TlsContext, WholeChainRevocationCheckingAlsoRejectsARevokedIntermediateAuthority)
    {
        AsynGyanis::TestSupport::TemporaryDirectory directory("RevocationWholeChain");
        constexpr long                              kIntermediateSerial  = 0x3003L;
        constexpr long                              kLeafSerial          = 0x4004L;
        const std::filesystem::path                 intermediatePath     = directory.path() / "intermediate.pem";
        const std::filesystem::path                 leafPath             = directory.path() / "leaf.pem";
        const std::filesystem::path                 chainPath            = directory.path() / "chain.pem";
        const std::filesystem::path                 rootListPath         = directory.path() / "root.crl.pem";
        const std::filesystem::path                 intermediateListPath = directory.path() / "intermediate.crl.pem";
        const std::filesystem::path                 bothListsPath        = directory.path() / "both.crl.pem";
        ASSERT_TRUE(writeCertificateSignedByFixture(intermediatePath, kIntermediateSerial, "asyngyanis-chain-intermediate", true));
        ASSERT_TRUE(writeCertificateSignedByFixture(leafPath, kLeafSerial, "asyngyanis-chain-leaf", false, intermediatePath));
        ASSERT_TRUE(concatenateTextFiles(leafPath, intermediatePath, chainPath));
        ASSERT_TRUE(writeRevocationList(rootListPath, kTestCertificatePath, {kIntermediateSerial}));
        ASSERT_TRUE(writeRevocationList(intermediateListPath, intermediatePath, {}));
        ASSERT_TRUE(concatenateTextFiles(rootListPath, intermediateListPath, bothListsPath));

        TlsPolicy policy;
        policy.certificateAuthorityFile = kTestCertificatePath.string();
        policy.revocationListFile       = bothListsPath.string();

        const HandshakeOutcome leafOnly = runHandshakeAgainstPolicy(chainPath, policy);
        EXPECT_TRUE(leafOnly.clientCompleted) << "只查对端那一张时，叶证书的列表是空的，中间证书被吊销不该牵连它：" << leafOnly.clientErrorText;

        policy.revocationCoversWholeChain = true;
        const HandshakeOutcome wholeChain = runHandshakeAgainstPolicy(chainPath, policy);
        EXPECT_FALSE(wholeChain.clientCompleted) << "整条链都查的时候，被吊销的中间证书必须拦下来";
        EXPECT_EQ(wholeChain.clientVerifyResult, static_cast<long>(X509_V_ERR_CERT_REVOKED)) << "拒绝的理由应当是「证书已被吊销」：" << wholeChain.clientErrorText;
    }

    /**
     * @brief 钉住：列表读不出来时策略施加当场抛，而不是「这项没生效但其它照旧」
     * @details 半生效的 TLS 策略比启动失败危险得多：一条写错路径的吊销配置如果只被静默忽略，
     *          运维看到的仍是「已开吊销检查」，而实际每条握手都在按没有列表放行。抛出的消息点名文件，
     *          配置错了能一眼看出是哪一行。
     */
    TEST(TlsContext, UnreadableRevocationListIsRejectedAtPolicyApplyTime)
    {
        AsynGyanis::TestSupport::TemporaryDirectory directory("RevocationBadList");
        const std::filesystem::path                 garbageListPath = directory.path() / "garbage.crl.pem";
        ASSERT_TRUE(overwriteBytes(garbageListPath, "this is not a CRL at all"));

        for (const std::filesystem::path &candidate: {directory.path() / "missing.crl.pem", garbageListPath})
        {
            TlsPolicy policy;
            policy.certificateAuthorityFile = kTestCertificatePath.string();
            policy.revocationListFile       = candidate.string();

            const SslContextPointer context = createClientContext();
            ASSERT_NE(context, nullptr);
            const std::string reason = requireThrowReason<CoreException>([&] { applyTlsPolicy(context.get(), policy, nullptr); }, candidate.string());
            EXPECT_NE(reason.find(candidate.filename().string()), std::string::npos) << "原因没有点名读不出来的文件：" << reason;
        }

        // 消息要点名是哪一份文件（同一个循环里两份文件时，光说「加载不了」分不出是哪一步）
        TlsPolicy policy;
        policy.revocationListFile       = garbageListPath.string();
        const SslContextPointer context = createClientContext();
        ASSERT_NE(context, nullptr);
        try
        {
            applyTlsPolicy(context.get(), policy, nullptr);
            FAIL() << "读不出来的列表本该抛出";
        } catch (const CoreException &failure)
        {
            EXPECT_NE(std::string{failure.what()}.find("garbage.crl.pem"), std::string::npos) << "消息没点名是哪一份文件：" << failure.what();
        }
    }
} // namespace AsynGyanis::Core
