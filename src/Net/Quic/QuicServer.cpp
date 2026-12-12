#include "Net/Quic/QuicServer.h"
#include "Net/Quic/QuicOpenSslError.h"

#include "Base/Exception/InvalidArgumentException.h"
#include "Core/Crypto/Random.h"
#include "Base/Exception/SystemException.h"
#include "Base/Log/LogMacros.h"
#include "Base/Log/LogThrottle.h"
#include "Core/Coroutine/Scheduler.h"
#include "Core/EventLoop/TimerQueue.h"
#include "Core/Tls/SessionTicketKeyRing.h"
#include "Core/Tls/TlsPolicy.h"
#include "Net/Http/Routing/Router.h"
#include "Net/Quic/Codec/QuicPacketHeader.h"
#include "Net/Quic/QuicAddressValidationToken.h"
#include "Net/Quic/QuicConnectionCore.h"
#include "Net/Quic/QuicPacketBuilder.h"
#include "Platform/IO/DatagramSocket.h"
#include "Platform/System/PlatformError.h"

#include <algorithm>
#include <expected>
#include <memory>
#include <mutex>
#include <string>

#include <openssl/err.h>
#include <openssl/ssl.h>

namespace AsynGyanis::Net
{
    namespace
    {
        /// 同类读数报错的放行间隔：报文本里带着对端不可达的具体原因，逐条落盘会把日志刷满，
        /// 而这类错误的发生率本身就受对端控制（见收包循环里的说明）
        constexpr std::chrono::seconds kReceiveErrorLogWindow{10};

        /// 单来源限额拒绝的放行间隔：每个被拒的 Initial 一条就是一条报文一条日志，
        /// 而且被拒的连接不进别名索引，握手重传会以新 Initial 反复走到这里——不压就是远端可驱动的刷屏面
        constexpr std::chrono::seconds kPerIpRejectionLogWindow{10};

        /// 令牌验不过的放行间隔：与上面那格同一理由——洪水带着自造的令牌打到这一格，逐条落盘就是
        /// 远端可驱动的刷屏面，而量级已经在读数里了
        constexpr std::chrono::seconds kAddressValidationRejectionLogWindow{10};

        /// 服务端入口能接受的最小 Initial 数据报（RFC 9000 §14.1：UDP 负载小于 1200 字节的 Initial
        /// 必须丢弃）。与核心侧补足客户端 Initial 用的那个数同值，两处各管一个方向
        constexpr std::size_t kQuicMinimumInitialDatagramByteLength = 1200;

        /**
         * @brief 将收包协程排回所属循环，截断连续同步完成的调用栈
         * @details 收包循环在「本批还有报文」时会连续同步完成；不强制让出一轮，越多的突发报文就压出
         *          越深的同步调用栈，栈深等于交给对端控制。代价只是每批多一次调度往返。
         */
        struct ReceiveBatchYield
        {
            Core::Scheduler &m_scheduler; ///< 所属循环的调度器

            [[nodiscard]] static bool await_ready() noexcept
            {
                return false;
            }
            void await_suspend(const std::coroutine_handle<> handle) const
            {
                m_scheduler.schedule(handle);
            }
            static void await_resume() noexcept
            {
            }
        };

        /**
         * @brief 取一段密码学随机字节（Retry 的源连接标识与无状态重置的静态密钥都走它）
         * @details 随机失败没有安全的降级路径：拿一条可猜的标识回出去，旁观者就能提前把后续报文路由到
         *          它自己想去的地方；拿一把可猜的密钥算令牌，那条令牌就成了人人可用的掐线指令。
         *          失败交回空 vector 由调用方处置（丢包或当场拒启）
         */
        std::vector<std::uint8_t> randomConnectionIdBytes(const std::size_t byteLength)
        {
            // 本模块的统一口径：取不到就交回空 vector，由调用方丢包或当场拒启（这里的策略是
            // 「不接客端」而不是抛出）；取字节与报错文案都在 Core::Random 那一侧
            try
            {
                return Core::Random::bytes(byteLength);
            } catch (const Base::Exception &)
            {
                return {};
            }
        }

        /// 验不过的原因怎么说给运维：三格的措辞各自带着「下一步该查什么」，别合成一句「令牌不合」
        [[nodiscard]] std::string_view addressValidationTokenStatusText(const QuicAddressValidationTokenStatus status) noexcept
        {
            switch (status)
            {
                case QuicAddressValidationTokenStatus::Malformed:
                    return "格式或类别不合（不是本端签的那一类，或字段被截过）";
                case QuicAddressValidationTokenStatus::IntegrityFailed:
                    return "认证码不合（被改过、凭空造的，或本端换过密钥而旧密钥已不在窗口内）";
                case QuicAddressValidationTokenStatus::AddressMismatch:
                    return "令牌是从别的地址搬来的";
                case QuicAddressValidationTokenStatus::Expired:
                    return "令牌已过期或签发时刻在未来";
                case QuicAddressValidationTokenStatus::Absent:
                    return "报文没带令牌";
                case QuicAddressValidationTokenStatus::Valid:
                    return "已通过";
            }
            return "未知原因";
        }
    } // namespace

    namespace
    {
        /**
         * @brief 取来源地址的纯 IP 文本（不含端口），作为单来源限额的键
         * @details 带端口就等于按连接计数，限额永远碰不到（与 TcpServer 侧同一口径）
         * @param address 报文来源地址
         * @return std::optional<std::string> 可识别地址族的 IP 文本；地址族不认识时为空
         */
        [[nodiscard]] std::optional<std::string> peerIpKey(const Platform::SocketAddress &address)
        {
            switch (address.storage.ss_family)
            {
                case AF_INET:
                    return Core::InetAddress(*reinterpret_cast<const sockaddr_in *>(&address.storage)).ip();
                case AF_INET6:
                    return Core::InetAddress(*reinterpret_cast<const sockaddr_in6 *>(&address.storage)).ip();
                default:
                    // 地址族认不出来就不给键：硬编一个「未知」出来会把互不相干的来源并成一个名额，
                    // 比不按来源限制更糟
                    return std::nullopt;
            }
        }

        /// 本实现唯一服务的应用层协议名（RFC 9114 §3.2 登记的 ALPN）。配置里那一项、ALPN 回调那份
        /// 线格式列表与构造期的校验判据都取自它——三处各写一遍时，改一处就会造出「协商得出一个
        /// 没人解析的名字」或「日志报出一个没人协商的名字」这种现场
        constexpr std::string_view kQuicApplicationProtocolName = "h3";

        /**
         * @brief ALPN 选择回调：只接受 HTTP/3
         * @details 协商不出 h3 就按致命告警终止握手——放行别的协议会让后续按 h3 解析的字节流对不上，
         *          不如在握手期就明确拒绝。
         * @param out 出参：选中协议在线格式列表里的起始位置，由 SSL_select_next_proto 写入
         * @param outLength 出参：选中协议名的字节数，不含前面那一字节的长度字段
         * @param clientList 对端发来的线格式协议列表，由 OpenSSL 传入
         * @param clientListLength clientList 的字节数，同样由 OpenSSL 传入
         * @return 协商成功返回 SSL_TLSEXT_ERR_OK；匹配不上返回 SSL_TLSEXT_ERR_ALERT_FATAL，握手就此终止
         * @note 递给 SSL_select_next_proto 的服务端列表必须是线格式（首字节是长度、后面是协议名），
         *       只给裸 "h3" 一个字节串它永远匹配不上——握手会停在 ALPN 这一步
         */
        int selectApplicationProtocol(SSL *, const unsigned char **out, unsigned char *outLength, const unsigned char *clientList, const unsigned int clientListLength, void *)
        {
            // 线格式的服务端列表：{首字节＝长度, 名字逐字节}，名字取自那份唯一的常量
            static constexpr unsigned char kServerProtocols[] = {static_cast<unsigned char>(kQuicApplicationProtocolName.size()),
                                                                 static_cast<unsigned char>(kQuicApplicationProtocolName[0]),
                                                                 static_cast<unsigned char>(kQuicApplicationProtocolName[1])};
            if (SSL_select_next_proto(const_cast<unsigned char **>(out), outLength, kServerProtocols, sizeof(kServerProtocols), clientList, clientListLength) !=
                OPENSSL_NPN_NEGOTIATED)
            {
                return SSL_TLSEXT_ERR_ALERT_FATAL;
            }
            return SSL_TLSEXT_ERR_OK;
        }

        /**
         * @brief 把 TLS 策略落到 QUIC 服务端这份 SSL_CTX 上，并把版本钉在 TLS 1.3
         * @details 先施加策略再钉下限，顺序反过来会得到一份「策略说了话而没人听」的配置：策略里的
         *          安全等级、1.3 套件、命名曲线都还在，唯独版本被后面那一句覆盖掉。下限低于 1.3 时
         *          钉回 1.3 只会更严，不算对配置说谎；把上限压到 1.3 以下则是 QUIC 满足不了的
         *          要求，这里当场拒掉而不是悄悄改回去——配置说的是「我最多说到 1.2」，实际却在 1.3 上
         *          服务，两边说法不一致，比启动失败难查得多。
         * @param context 目标 SSL_CTX，所有权不归本函数
         * @param policy 待施加的策略
         * @throws Base::SystemException 策略与 QUIC 的版本要求冲突，或 OpenSSL 拒绝了其中某一项
         */
        void applyTlsPolicyToQuicContext(SSL_CTX *const context, const Core::TlsPolicy &policy)
        {
            if (policy.maximumProtocolVersion == Core::TlsPolicy::ProtocolVersion::Tls1_2)
            {
                throw Base::SystemException("QUIC 服务端启动失败：TLS 策略把最高版本限定在 TLS 1.2，而 QUIC 只跑 TLS 1.3（RFC 9001）");
            }
            // 内置套件串传空：1.2 及以下的列表对一条只跑 1.3 的通路没有意义，
            // 套上去只会留下一份永远不会被用到的偏好
            Core::applyTlsPolicy(context, policy, nullptr);
            if (SSL_CTX_set_min_proto_version(context, TLS1_3_VERSION) != 1)
            {
                throw Base::SystemException("QUIC 服务端启动失败：无法把 TLS 最低版本限到 1.3（" + quicOpenSslErrorText() + "）");
            }
        }
    } // namespace

    QuicServer::QuicServer(Core::EventLoop &eventLoop, Configuration configuration) : QuicServer(eventLoop, std::move(configuration), std::nullopt)
    {
    }

    QuicServer::QuicServer(Core::EventLoop &eventLoop, Configuration configuration, Platform::DatagramSocket adoptedBoundSocket) :
        QuicServer(eventLoop, std::move(configuration), std::optional<Platform::DatagramSocket>{std::move(adoptedBoundSocket)})
    {
    }

    QuicServer::QuicServer(Core::EventLoop &eventLoop, Configuration configuration, std::optional<Platform::DatagramSocket> adoptedBoundSocket) :
        m_eventLoop(eventLoop), m_configuration(std::move(configuration)),
        // 限额的生效份在这里定一次：没给就用默认档那份 shared_ptr，此后 setLimits() 整体换掉它
        m_serverLimits(m_configuration.serverLimits == nullptr ? std::make_shared<const HttpServerLimits>() : m_configuration.serverLimits),
        m_parserLimits(m_configuration.parserLimits), m_adoptedSocket(std::move(adoptedBoundSocket)), m_expiryTicker(eventLoop)
    {
        // 不合格就抛，且这一判据排在创建 TLS 上下文之前：构造期抛出之后析构不会跑，而这份上下文
        // 一旦 release() 交接给成员就没人认领了（实测把本判据挪到那句交接之后，容器 LSan 报出
        // SSL_CTX_new 那一块 1784 字节的直接泄漏）。空对象的两种来历指向同一件事——调用方手里的
        // bindTo 或 adopt 已经失败
        if (m_adoptedSocket.has_value() && !m_adoptedSocket->isValid())
        {
            throw Base::InvalidArgumentException("QUIC 服务端接手数据报套接字失败：交来的套接字无效。自己绑的那一份大概是绑定就失败了"
                                                 "（bindTo 交回空对象），跨进程接手的那一份要走 Platform::DatagramSocket::adopt，"
                                                 "它会区分「描述符无效」「不是套接字」「不是 SOCK_DGRAM」「还没 bind」四种不合格");
        }

        // 这一项不是「可以改的口径」：ALPN 回调只认 h3（那份线格式列表就是由同一个常量铺出来的），
        // 配成别的值不会改变协商结果，只会让启动日志报出一个没人协商的协议名——日志与现场各说一套。
        // 判据排在 TLS 上下文建立之前，理由见上面那段（构造期抛出后析构不跑）
        if (m_configuration.applicationProtocol != kQuicApplicationProtocolName)
        {
            throw Base::InvalidArgumentException("QUIC 服务端配置无效：本实现只服务 h3（RFC 9114 §3.2 登记的 ALPN），"
                                                 "applicationProtocol 配成「" +
                                                 m_configuration.applicationProtocol + "」不会改变协商结果，只会让启动日志说谎；请写 h3");
        }

        // 两把密钥（地址验证令牌的签发器、无状态重置的静态密钥）在建 TLS 上下文之前定死，
        // 理由见各自那一格：构造期抛出后析构不跑，排在后面就会留下没人认领的 SSL_CTX 或 /metrics 把手
        resolveProtocolKeys();

        // 上下文（连带证书、策略、ALPN 与票据密钥）由那一份唯一的构建函数交出。失败仍然当场抛：
        // 构造没有错误通道，而「在监听却谁也不应答」比启动失败难查得多
        auto built = buildTlsContext(m_configuration);
        if (!built.has_value())
        {
            throw Base::SystemException("QUIC 服务端启动失败：" + built.error());
        }
        m_tlsContext = std::move(*built);

        // 收包与发包两侧的账在构造时就登记，不等第一次读数才出现（与 ACME、TLS 握手、worker 崩溃那几族同形）。
        // 排在两道构造期校验之后：构造抛出后析构不跑，登记放在会留下没人认领的把手
        m_metricHandles = {
                Core::ProcessMetricsRegistry::registerMetric("asyn_quic_datagram_batches_total", "QUIC 服务端批次收包的调用数（Linux 一次 recvmmsg 算一次）",
                                                             Core::ProcessMetricKind::Counter, Core::ProcessMetricMerge::Sum,
                                                             [this] { return m_datagramBatchCount.load(std::memory_order_relaxed); }),
                Core::ProcessMetricsRegistry::registerMetric("asyn_quic_datagrams_received_total", "QUIC 服务端收到的数据报条数（与上一条相除就是「一次就绪收了几条」）",
                                                             Core::ProcessMetricKind::Counter, Core::ProcessMetricMerge::Sum,
                                                             [this] { return m_datagramCount.load(std::memory_order_relaxed); }),
                Core::ProcessMetricsRegistry::registerMetric("asyn_quic_datagram_batches_sent_total", "QUIC 服务端批次发包的调用数（一轮 flush 攒出的报文分窗交出，每窗一次）",
                                                             Core::ProcessMetricKind::Counter, Core::ProcessMetricMerge::Sum,
                                                             [this] { return m_datagramBatchSendCount.load(std::memory_order_relaxed); }),
                Core::ProcessMetricsRegistry::registerMetric("asyn_quic_datagrams_sent_total", "QUIC 服务端交给内核的数据报条数（与上一条相除就是「一次调用交了几条」）",
                                                             Core::ProcessMetricKind::Counter, Core::ProcessMetricMerge::Sum,
                                                             [this] { return m_datagramSentCount.load(std::memory_order_relaxed); }),
                Core::ProcessMetricsRegistry::registerMetric("asyn_quic_version_negotiations_sent_total",
                                                             "QUIC 服务端交出去的版本协商包条数（RFC 9000 §6.1：对端用的版本本端不支持时礼貌地拒，而不是静默丢）。"
                                                             "它在涨而连接数不动，说明来的是别的版本的探测流量——这一格与「名额已满」的账分开，两者对运维是两个问题",
                                                             Core::ProcessMetricKind::Counter, Core::ProcessMetricMerge::Sum,
                                                             [this] { return m_versionNegotiationSentCount.load(std::memory_order_relaxed); }),
                Core::ProcessMetricsRegistry::registerMetric("asyn_quic_retries_sent_total",
                                                             "QUIC 服务端交出去的 Retry 条数（RFC 9000 §8.1.2：不给它建任何状态，先让它证明自己能收到回包）。"
                                                             "开了地址验证而这一格不涨，说明来的每个 Initial 都已经带令牌；与「验不过」那格合起来就是这条端口上的握手画像",
                                                             Core::ProcessMetricKind::Counter, Core::ProcessMetricMerge::Sum,
                                                             [this] { return m_retrySentCount.load(std::memory_order_relaxed); }),
                Core::ProcessMetricsRegistry::registerMetric("asyn_quic_retry_tokens_rejected_total",
                                                             "QUIC 服务端验不过的地址验证令牌条数（RFC 9000 §8.1.2：带令牌而来但被改过、从别处搬来、"
                                                             "或已过期）。它在涨而 Retry 数不动，多半是多份进程各自随机自造了密钥——先查 addressValidationKey 有没有共享",
                                                             Core::ProcessMetricKind::Counter, Core::ProcessMetricMerge::Sum,
                                                             [this] { return m_retryTokenRejectedCount.load(std::memory_order_relaxed); }),
                Core::ProcessMetricsRegistry::registerMetric(
                        "asyn_quic_handshaking_connections",
                        "此刻在册但尚未完成握手的 QUIC 连接数（与 asyn_quic 连接总数之差给已验证的那部分归因）。"
                        "它在涨而在线数不动，说明来的是只发 Initial 不推进握手的流量；两类连接共用同一份 maximumConnections 是刻意的（见 QuicConnection.h 的清单）",
                        Core::ProcessMetricKind::Gauge, Core::ProcessMetricMerge::Sum, [this] { return handshakingConnectionCount(); }),
                Core::ProcessMetricsRegistry::registerMetric(
                        "asyn_quic_stateless_resets_sent_total",
                        "QUIC 服务端交出去的无状态重置条数（RFC 9000 §10.3：目的标识不属于任何在册连接时，以随机字节加 16 字节令牌让对端立刻收场）。"
                        "它在涨说明端口上有人在敲已经不在的连接；多进程 worker 各自一把 statelessResetKey 时，撞上别人旧连接的那一份会少了这条记录",
                        Core::ProcessMetricKind::Counter, Core::ProcessMetricMerge::Sum, [this] { return m_statelessResetSentCount.load(std::memory_order_relaxed); }),
        };
    }

    void QuicServer::wireAliasConnectionIdCallbacks(QuicConnection::Configuration &configuration)
    {
        // 标识一上线就可能出现在下一包的短头里，而路由表只认「本端签发的标识」：签发的每一条都
        // 按别名登记（登记早于上线，见核心的签发通知），对端 RETIRE 之后即摘除
        configuration.onConnectionIdIssued = [this](QuicConnection &connection, const std::span<const std::uint8_t> connectionId)
        { m_connectionsByAliasConnectionId.emplace(std::string(reinterpret_cast<const char *>(connectionId.data()), connectionId.size()), &connection); };
        configuration.onConnectionIdRetired = [this](QuicConnection &, const std::span<const std::uint8_t> connectionId)
        { m_connectionsByAliasConnectionId.erase(std::string(reinterpret_cast<const char *>(connectionId.data()), connectionId.size())); };
    }

    void QuicServer::resolveProtocolKeys()
    {
        // 地址验证这一项的开关与密钥：令牌的签发器一旦配错就当场抛，而构造期抛出后析构不跑——
        // 排在 TLS 上下文建立之后就会留下一份没人认领的 SSL_CTX
        if (m_configuration.addressValidationTokenLifetime > std::chrono::seconds{0})
        {
            if (m_configuration.addressValidationKey.empty())
            {
                m_addressValidation = QuicAddressValidationTokenCodec::createWithRandomKey(m_configuration.addressValidationTokenLifetime);
                if (m_addressValidation == nullptr)
                {
                    throw Base::SystemException("QUIC 服务端配置无效：地址验证令牌要随机自造密钥，而系统的随机源取不到字节："
                                                "没有密钥签出的令牌谁都验不过，这项保护就成了纯粹的丢包器");
                }
                LOG_WARN("QuicServer: 地址验证已开启但没配 addressValidationKey，本次启动随机自造了一把："
                         "多进程 worker 各自一把时，客户端带着别的进程签的令牌撞过来必然验不过——请按部署共享同一份密钥");
            } else
            {
                m_addressValidation = std::make_unique<QuicAddressValidationTokenCodec>(std::span<const std::uint8_t>(m_configuration.addressValidationKey),
                                                                                        m_configuration.addressValidationTokenLifetime);
            }
        }

        // 无状态重置的静态密钥：留空＝本实例随机自造一把（多进程 worker 不共享时，撞上别家旧连接只能继续不理，
        // 见配置里那一格）。这一格必须在这里定死：每条连接签发的令牌都从它派生（§10.3.2）
        if (m_configuration.statelessResetKey.empty())
        {
            m_statelessResetKey = randomConnectionIdBytes(32);
            if (m_statelessResetKey.empty())
            {
                throw Base::SystemException("QUIC 服务端配置无效：无状态重置的密钥要随机自造，而系统的随机源取不到字节："
                                            "拿一把可猜的密钥算令牌，那条令牌就成了人人可用的掐线指令");
            }
            LOG_WARN("QuicServer: 没配 statelessResetKey，本次启动随机自造了一把：多进程 worker 各自一把时，"
                     "撞到别的工作进程那份旧连接的报文只能继续不理——客户端认不出「连接没了」，要等它自己的空闲超时");
        } else if (m_configuration.statelessResetKey.size() < kQuicMinimumStatelessResetKeyByteLength)
        {
            throw Base::InvalidArgumentException("QUIC 服务端配置无效：statelessResetKey 短于 16 字节（RFC 9000 §8.1.4 的「难猜」口径）");
        } else
        {
            m_statelessResetKey = m_configuration.statelessResetKey;
        }
    }

    QuicServer::~QuicServer()
    {
        // 连接先于 SSL_CTX 销毁：连接析构里还要用上下文里的会话对象。
        // HTTP/3 会话内部指向各自的连接，别名索引持有的是裸指针——两者都要先于连接表清掉
        m_http3Sessions.clear();
        m_connectionsByAliasConnectionId.clear();
        m_connections.clear();
        // 这里只是放下本类那一份引用：在途连接的 SSL 各持一份 OpenSSL 内部的引用，
        // 最后一批收尾时这份上下文才真正被释放
        m_tlsContext.reset();
    }

    std::expected<std::shared_ptr<SSL_CTX>, std::string> QuicServer::buildTlsContext(const Configuration &configuration)
    {
        // 构造期任一检查都要抛，而抛出去之后析构函数不会跑——调用方那份成员就此无人认领。
        // 所以先让局部守卫持有，只有全部检查过了才交接给成员（一份 SSL_CTX 连带证书与私钥约 35 KiB）
        // 一份 SSL_CTX 连带证书与私钥约 35 KiB：守卫换成 shared_ptr，失败值同样由它带走
        const std::shared_ptr<SSL_CTX> ownedTlsContext(SSL_CTX_new(TLS_server_method()), &SSL_CTX_free);
        if (ownedTlsContext == nullptr)
        {
            return std::unexpected("TLS 上下文创建失败（" + quicOpenSslErrorText() + "）");
        }
        SSL_CTX *const tlsContext = ownedTlsContext.get();

        // TLS 策略与「QUIC 只用 TLS 1.3」这一条钉在一起施加：低版本没有 QUIC 需要的握手接口
        applyTlsPolicyToQuicContext(tlsContext, configuration.tlsPolicy);
        if (SSL_CTX_use_certificate_chain_file(tlsContext, configuration.certificateFile.c_str()) != 1)
        {
            return std::unexpected("证书加载失败（" + configuration.certificateFile + "）：" + quicOpenSslErrorText());
        }
        if (SSL_CTX_use_PrivateKey_file(tlsContext, configuration.privateKeyFile.c_str(), SSL_FILETYPE_PEM) != 1)
        {
            return std::unexpected("私钥加载失败（" + configuration.privateKeyFile + "）：" + quicOpenSslErrorText());
        }
        if (SSL_CTX_check_private_key(tlsContext) != 1)
        {
            return std::unexpected("私钥与证书不匹配：" + quicOpenSslErrorText());
        }
        SSL_CTX_set_alpn_select_cb(tlsContext, selectApplicationProtocol, nullptr);

        // 校验模式落在 SSL_CTX 上：h3 的连接是数据报路由命中时才 SSL_new 出来的，没有「先建好连接再改
        // 校验模式」的位置，而 Configuration 本身就是构造期一次定（要改只能整台换）
        if (configuration.requireClientCertificates)
        {
            if (configuration.tlsPolicy.certificateAuthorityFile.empty() && configuration.tlsPolicy.certificateAuthorityPath.empty())
            {
                return std::unexpected("requireClientCertificates 开着，却没有给校验客户端证书用的 CA"
                                       "（tlsPolicy.certificateAuthorityFile 或 certificateAuthorityPath 至少要一项）");
            }
            // FAIL_IF_NO_PEER_CERT：对端不出示证书时立即终止握手，而不是退化成「可选校验」
            SSL_CTX_set_verify(tlsContext, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);
        }

        // 票据密钥与证书一样在构造期就位：装不上就是配置错误，当场抛（消息点名是哪一份文件），
        // 而不是悄悄退回「每个上下文一份随机密钥」——那种形态的代价只在恢复命中率上体现，查起来最费时间
        if (!configuration.sessionTicketKeyFiles.empty())
        {
            std::vector<std::string> ticketKeys;
            Core::SessionTicketKeyRing::readKeyFiles(configuration.sessionTicketKeyFiles, ticketKeys);
            Core::SessionTicketKeyRing::install(tlsContext, std::move(ticketKeys));
        }
        return ownedTlsContext;
    }

    bool QuicServer::reloadCertificate()
    {
        // 与构造期同一份装配判据：换上去的那份上下文必须照样带着策略、ALPN 与票据密钥，
        // 否则一次续期就把 h3 悄悄降级——少了票据密钥是恢复率归零，少了 ALPN 是整片握手失败
        auto rebuilt = buildTlsContext(m_configuration);
        if (!rebuilt.has_value())
        {
            // 这一条重读的是五处东西（证书、私钥、OCSP 装订、票据密钥、按名字登记的站点证书），
            // 只报一个 std::error_code 时运维分不清是哪一处读不到，因此把本轮的落点抄进正文
            LOG_ERROR_FMT("QuicServer: 证书重载失败，旧证书继续服务。本轮要读的证书是「{}」、私钥是「{}」，"
                          "另外还会重读 OCSP 装订、票据密钥与站点证书（任一处读不到都算这一条）。原因：{}",
                          m_configuration.certificateFile, m_configuration.privateKeyFile, rebuilt.error());
            return false;
        }

        {
            std::lock_guard guard(m_tlsContextMutex);
            m_tlsContext = std::move(*rebuilt);
        }
        LOG_INFO_FMT("QuicServer: 已换用 {} 与 {} 里的新证书，此后新建的 h3 连接用它", m_configuration.certificateFile, m_configuration.privateKeyFile);
        return true;
    }

    Core::Task<> QuicServer::listen(Core::InetAddress localAddress)
    {
        requireFreshStart();
        // 接手来的服务端不该再去 bind 一个端口：那会把交过来的套接字静默闲置，发往那个端口的报文一条
        // 也到不了，症状与「移交没做成」一模一样。两种顺序都说不通，协程一被驱动就指出来
        if (m_adoptedSocket.has_value())
        {
            throw Base::InvalidArgumentException("QUIC 服务端启动失败：这台服务端是接手构造出来的，端口已经定在交过来的那个套接字上；"
                                                 "请调用不带地址的 listen()，不要再让它自己绑定端口");
        }

        m_datagramSocket = Platform::DatagramSocket::bindTo(localAddress.platformAddress());
        if (!m_datagramSocket.isValid())
        {
            throw Base::SystemException("QUIC 服务端启动失败：UDP 端口绑定失败（套接字错误码 " + std::to_string(Platform::PlatformError::lastSocketErrorCode()) + "）");
        }

        co_await serveOnBoundSocket();
        co_return;
    }

    Core::Task<> QuicServer::listen()
    {
        requireFreshStart();
        // 与带地址的那条互斥：无参的 listen() 没有地址可问，而按地址构造的对象也没有别人交过来的套接字
        if (!m_adoptedSocket.has_value())
        {
            throw Base::InvalidArgumentException("QUIC 服务端启动失败：这台服务端不是接手构造出来的，没有可服务的套接字；"
                                                 "请按地址调用 listen(地址)，或在构造时把已 bind 的数据报套接字交进来");
        }

        m_datagramSocket = std::move(*m_adoptedSocket);
        m_adoptedSocket.reset();
        co_await serveOnBoundSocket();
        co_return;
    }

    void QuicServer::requireFreshStart() const
    {
        // 已在监听的服务端不许再启动一次：第二次 listen() 会把 m_socket 换成新的一份，而收报文协程与
        // 定时器协程都还挂在旧的那份上（事件循环里的注册对象归它），旧对象一被销毁，原先那个端口就再无
        // 人读——实测两侧都是「端口换了、原服务不再应答」。换端口没有「原地重来」的用法：新建一台即可
        const std::uint16_t currentPort = m_listeningPort.load(std::memory_order_acquire);
        if (currentPort != 0U)
        {
            throw Base::InvalidArgumentException("QUIC 服务端启动失败：这台服务端已经在 UDP 端口 " + std::to_string(currentPort) +
                                                 " 上监听，不能再次 listen()；要换个端口请新建一台服务端");
        }
    }

    void QuicServer::applyDatagramSocketOptions()
    {
        // 先申请「把收到报文的 ECN 字段交上来」：读到才报计数，读不到就按 §13.4.1 不报。
        // 失败不是错误（Windows 就没有这个入口），所以只记一次结论，不改控制流
        m_isEcnFieldVisible = m_socket->enableEcnFieldVisibility();
        // QUIC 的数据报不得在 IP 层分片（RFC 9000 §14 的 MUST，IPv4 要设 DF 位）。设上了才允许各条连接
        // 发路径 MTU 探针；设不上就停在 1200 那一档——探测的证据链没有 DF 就不成立（理由见配置里那一格）
        m_isDoNotFragmentSet = m_socket->enableDoNotFragment();
        if (!m_isDoNotFragmentSet)
        {
            LOG_WARN_FMT("QuicServer：套接字设不上「不要在 IP 层分片」（错误码 {}），本监听下的连接不做路径 MTU 探测，数据报尺寸停在 1200",
                         Platform::PlatformError::lastErrorCode());
        }
    }

    Core::Task<> QuicServer::serveOnBoundSocket()
    {
        const Platform::SocketAddress boundAddress = m_datagramSocket.localAddress();
        // 端口从绑定后的地址里取：按 sockaddr_in 硬读只认得 IPv4 那种布局，而地址族跟着调用方给的
        // 地址走，IPv6 监听要按 sockaddr_in6 读
        const std::uint16_t boundPort = Core::InetAddress(boundAddress.storage, boundAddress.length).port();

        // 建连接时要拿本端地址写进回包，必须用绑定后的地址（端口给 0 时只有内核知道
        // 实际端口）。漏掉这一步日志与诊断里看到的就是一条全零地址
        m_localSocketAddress = boundAddress;

        m_socket = std::make_unique<Core::AsyncUdpSocket>(m_eventLoop, std::move(m_datagramSocket));

        // 端口最后发布：非 0 值就是「已经在监听」的唯一凭据，外部线程靠轮询它确认启动结果，
        // 因此读到非 0 时必须连带看到上面两项都已就位（release 与读侧 acquire 配对）
        m_listeningPort.store(boundPort, std::memory_order_release);
        LOG_INFO_FMT("QuicServer: 已在 UDP 端口 {} 上监听（ALPN {}）", boundPort, m_configuration.applicationProtocol);

        // 两个循环并发跑：收报文的与驱动定时器的。定时器不能只挂在收报文上，否则空闲期（对端在等超时）
        // 就没人推进 PTO/空闲超时。
        // 定时驱动就地起首拍，帧仅由本协程持有；收尾等待其退出，避免队列残留裸句柄
        Core::Task<> expiryTask = runExpiryTicker();
        expiryTask.handle().resume(); // 惰性协程：手动启动

        // 两项套接字选项在这里一次定论（ECN 字段可见性与不许 IP 层分片，理由见该方法）
        applyDatagramSocketOptions();

        // 一次批次收多少条：每槽一份「单条报文上限」的缓冲，条数上限来自 Platform 那层的常量。
        // 缓冲在循环外一次性备好（每条报文再分配一次就是本仓反复清掉的那类热路径开销）
        std::vector<std::uint8_t> receiveBuffers(Platform::DatagramSocket::kMaximumBatchSlotCount * Platform::DatagramSocket::kMaximumDatagramBytes);
        std::array<Platform::DatagramSocket::BatchSlot, Platform::DatagramSocket::kMaximumBatchSlotCount> slots{};
        for (std::size_t slotIndex = 0; slotIndex < slots.size(); ++slotIndex)
        {
            slots[slotIndex].buffer   = receiveBuffers.data() + slotIndex * Platform::DatagramSocket::kMaximumDatagramBytes;
            slots[slotIndex].capacity = Platform::DatagramSocket::kMaximumDatagramBytes;
        }

        while (!m_isStopped.load(std::memory_order_acquire))
        {
            // UDP 持续就绪时每次收发都可能同步完成；批间真正挂起，避免协程转移无限累积原生栈
            co_await ReceiveBatchYield{m_eventLoop.scheduler()};
            if (m_isStopped.load(std::memory_order_acquire))
            {
                break;
            }
            // 结果按值回来（惰性协程不往调用方的引用里写：实参可能比 await 先亡）
            const Core::AsyncUdpSocket::DatagramBatchReceiveResult received = co_await m_socket->asyncReceiveBatch(slots.data(), slots.size());
            if (received.receivedDatagramCount == 0)
            {
                // 「对端已经不在了」那一类 socket 错误（Windows 的 WSAECONNRESET、Linux 的
                // EHOSTUNREACH/ECONNREFUSED）是 ICMP 替某个已消失的对端捎来的回声：报文层面没改变本端
                // 任何状态，套接字还能用。这里必须继续读而不是退出——退出等于让一个消失的对端把整台
                // 服务器变成不再接受任何来源（端口还在、进程还在、只是没人再读报文）
                if (received.socketErrorCode != 0 && m_socket->isValid() && !m_isStopped.load(std::memory_order_acquire))
                {
                    if (auto &throttle = ASYN_LOG_THROTTLED(kReceiveErrorLogWindow); throttle.acquire())
                    {
                        LOG_WARN_FMT("QuicServer: 数据报读数报错（错误码 {}），已跳过这一次读数并继续监听"
                                     "（过去 {} 秒内另有 {} 条同类被压掉）",
                                     received.socketErrorCode, kReceiveErrorLogWindow.count(), throttle.droppedCount());
                    }
                    continue;
                }
                // 到这里就是「只是没数据且套接字已不可用」：描述符随事件循环停止或本对象析构一起被关掉，
                // 退出收循环，收尾交给析构
                break;
            }

            m_datagramBatchCount.fetch_add(1U, std::memory_order_relaxed);
            m_datagramCount.fetch_add(received.receivedDatagramCount, std::memory_order_relaxed);

            bool isAnyDatagramRouted = false;
            for (std::size_t slotIndex = 0; slotIndex < received.receivedDatagramCount; ++slotIndex)
            {
                const Platform::DatagramSocket::BatchSlot &slot = slots[slotIndex];
                if (slot.receivedByteCount == 0)
                {
                    // 空报文：QUIC 没有意义，丢掉即可（UDP 允许零长报文，收到它不算错误）
                    continue;
                }
                isAnyDatagramRouted = true;
                // 整条 UDP 数据报只有一个 IP 头，里面合包的各段 QUIC 报文共用这一格读数（§13.4.1）
                const std::optional<std::uint8_t> datagramEcnCodepoint = m_isEcnFieldVisible ? std::optional<std::uint8_t>{slot.ecnCodepoint} : std::nullopt;
                co_await routeDatagram(slot.peerAddress, std::span<const std::uint8_t>(static_cast<const std::uint8_t *>(slot.buffer), slot.receivedByteCount),
                                       datagramEcnCodepoint);
            }
            // 一批收完再回收一次：逐条收口时同批里后几条的活儿会被重复驱一遍
            if (isAnyDatagramRouted)
            {
                reapClosedConnections();
            }
        }

        // 等定时循环退出：它下一次醒来就看到停止标志并收尾。有意不是「直接销毁挂起中的帧」——那样
        // 本协程先结束、定时循环却还挂在某条连接的 flush 或某个定时器上，醒来时面对的是一条已经没有
        // 收报文循环的连接表；也呼应上面那句「就地跑第一拍」：帧从启动到退出都只由本协程拿着
        stop();
        co_await expiryTask;
        co_return;
    }

    void QuicServer::stop() noexcept
    {
        // 只置标记，不碰套接字与等待器：本方法可能从别的线程调用，而套接字与注册对象都只归
        // 所属事件循环线程。收尾由调用方的循环停止与随后的对象析构完成——两条路径都不需要
        // 在这里动描述符（在途探针还没收回来时销毁注册对象会让事件循环踩到已释放的对象）
        m_isStopped.store(true, std::memory_order_release);
    }

    Core::Task<> QuicServer::closeAllOpenConnections()
    {
        // 逐条带原因收口再统一摘除：closeNow() 会把 CONNECTION_CLOSE 刷出去（对端因此立刻知道
        // 连接没了，而不是等自己的空闲超时），真正的路由表清理靠 reapClosedConnections()
        // （它会跳过还有协程持有的连接）
        // 先取一份标识快照：每次 co_await 都可能挂起，而挂起期间收报文路径会摘掉已收口的连接
        std::vector<std::string> connectionKeys;
        connectionKeys.reserve(m_connections.size());
        for (const auto &connectionEntry: m_connections)
        {
            connectionKeys.push_back(connectionEntry.first);
        }

        for (const std::string &connectionKey: connectionKeys)
        {
            const auto connectionEntry = m_connections.find(connectionKey);
            if (connectionEntry == m_connections.end() || connectionEntry->second->isClosed())
            {
                continue; // 已经收口摘掉了
            }
            // 挂起期间它可能正被别的路径摘除：守卫让那次摘除推迟到本次收口结束
            const QuicConnection::ActivityGuard activityGuard(*connectionEntry->second);
            co_await connectionEntry->second->closeNow(0, "服务端正在收口");
        }
        reapClosedConnections();
    }

    Core::Task<> QuicServer::drain(const std::chrono::milliseconds drainTimeout)
    {
        // 第一步只挡新连接：不能直接 stop()——收报文那条循环会随之退出，在途请求的后续报文与
        // 对端的 ACK 就再也进不来，「等它做完」也就无从谈起
        m_isRefusingNewConnections.store(true, std::memory_order_release);

        try
        {
            // 给每条已有连接一次「告诉对端」的机会：h3 的收尾通告是控制流上的 GOAWAY。
            // 通告排进待发队列后立刻刷出去——关停路径上这是还能写字节的时刻
            for (auto &connectionEntry: m_connections)
            {
                QuicConnection &connection = *connectionEntry.second;
                if (connection.isClosed())
                {
                    continue;
                }
                if (Http3Session *const session = findHttp3Session(&connection); session != nullptr)
                {
                    static_cast<void>(session->beginGracefulShutdown());
                }
                // 挂起期间定时循环可能把这条连接判成收口并试图摘掉：守卫让那次摘除推迟到本迭代结束
                const QuicConnection::ActivityGuard activityGuard(connection);
                co_await connection.flush();
            }

            const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + drainTimeout;
            while (drainTimeout > std::chrono::milliseconds::zero())
            {
                // 先取一份连接标识快照再逐个查表：下面那次 await 期间收报文路径可能摘掉它们
                std::vector<std::string> openConnectionKeys;
                openConnectionKeys.reserve(m_connections.size());
                for (const auto &connectionEntry: m_connections)
                {
                    if (!connectionEntry.second->isClosed())
                    {
                        openConnectionKeys.push_back(connectionEntry.first);
                    }
                }

                std::size_t busyConnectionCount = 0;
                for (const std::string &connectionKey: openConnectionKeys)
                {
                    const auto connectionEntry = m_connections.find(connectionKey);
                    if (connectionEntry == m_connections.end())
                    {
                        continue; // 已经收口摘掉了
                    }
                    if (const Http3Session *session = findHttp3Session(connectionEntry->second.get()); session != nullptr && session->hasOutstandingWork())
                    {
                        ++busyConnectionCount;
                    }
                }
                // 没有在途工作就是排空完成，不必把等待额度耗满
                if (busyConnectionCount == 0)
                {
                    break;
                }
                if (std::chrono::steady_clock::now() >= deadline)
                {
                    LOG_INFO_FMT("QuicServer: 优雅收口等待超时，剩余 {} 条仍有在途工作的连接被强制关闭。等待时长 {}ms", busyConnectionCount, drainTimeout.count());
                    break;
                }
                // 等待期间的驱动不用本协程操心：定时循环只看 m_isStopped，它会继续刷包、
                // 继续按到期推进重传，业务协程也在同一个循环上被唤醒
                co_await m_expiryTicker.waitFor(kDrainPollInterval);
            }
        } catch (const std::exception &drainException)
        {
            // 本协程由调度器独立恢复：异常逃出去等于在事件循环线程上抛，会带走整个进程
            LOG_ERROR_EXCEPTION(drainException, "QuicServer: 优雅收口过程失败，已放弃等待并强制关闭剩余连接。原因：{}", drainException.what());
        } catch (...)
        {
            LOG_ERROR_FMT("QuicServer: 优雅收口过程失败，已放弃等待并强制关闭剩余连接。原因：非标准库异常");
        }

        // 三条出口（排空完成 / 到期 / 出错）的后置条件一样：本服务器不再留任何连接给调用方收尾
        stop();
        co_await closeAllOpenConnections();
    }

    void QuicServer::setStreamDataHandler(QuicConnection::StreamDataHandler handler)
    {
        m_streamDataHandler = std::move(handler);
    }

    void QuicServer::setRouter(Router &router) noexcept
    {
        m_router = &router;
    }

    void QuicServer::ensureStaticFileSettings()
    {
        // 兜底路由要有地方登记，而本服务端的路由器是外部交来的（不持有）：先 setRouter 再配静态
        // 目录是唯一说得清的顺序，这里当场拒而不是「配了但没人服务它」
        if (m_router == nullptr)
        {
            throw Base::InvalidArgumentException("QUIC 服务端配置失败：设置静态目录之前必须先 setRouter()——兜底路由要登记在那台路由器上，"
                                                 "而本服务端不持有路由器");
        }
        // 限额没配时取默认档那一个值：与 h3 其它配置项同一取舍（parserLimits 留空即取默认）。
        // Windows 上这份上限在 install() 里一律按关闭处理，POSIX 上它才是映射缓存的条数上限
        const std::size_t maximumMappedStaticFiles = m_serverLimits->maximumMappedStaticFiles;
        m_staticFiles.install(*m_router, maximumMappedStaticFiles);
    }

    void QuicServer::staticFileDir(const std::string &directoryPath)
    {
        ensureStaticFileSettings();
        m_staticFiles.setDirectory(directoryPath);
    }

    std::string QuicServer::staticFileDir() const
    {
        return m_staticFiles.directory();
    }

    void QuicServer::staticDirectoryListing(const bool enabled)
    {
        // 与 HttpServer/HttpsServer 同一条路：本体在 StaticFileService，这里只转发
        ensureStaticFileSettings();
        m_staticFiles.setDirectoryListing(enabled);
    }

    void QuicServer::setStaticFileCacheControl(const std::optional<std::string> cacheControl)
    {
        ensureStaticFileSettings();
        m_staticFiles.setCacheControl(cacheControl);
    }

    void QuicServer::staticPrecompressedVariants(const bool enabled)
    {
        // 与 HttpServer/HttpsServer 同一条路：本体在 StaticFileService，这里只转发
        ensureStaticFileSettings();
        m_staticFiles.setPrecompressedVariants(enabled);
    }

    void QuicServer::staticCompressionDictionary(const std::string &relativePath, const std::string &matchPattern)
    {
        // 与 HttpServer/HttpsServer 同一条路：本体在 StaticFileService（含配置期校验与哈希冻结）
        ensureStaticFileSettings();
        m_staticFiles.setCompressionDictionary(relativePath, matchPattern);
    }

    std::optional<std::string> QuicServer::staticFileCacheControl() const
    {
        // 本体在 StaticFileService，这里与 HttpServer/HttpsServer 那两份读口取的是同一个 settings 对象：
        // 读自己抄一份就会与写侧脱钩
        const std::shared_ptr<StaticFileSettings> settings = m_staticFiles.settings();
        return settings == nullptr ? std::nullopt : settings->cacheControl;
    }

    Http3Session &QuicServer::http3SessionFor(QuicConnection &connection)
    {
        if (Http3Session *const existing = findHttp3Session(&connection); existing != nullptr)
        {
            return *existing;
        }

        // 会话的口子都绑到这条连接上：开单向流、写流数据、归还接收额度、收口单条流、问对端地址。
        // 这里捕获裸指针而不是引用，是为了让「会话指向哪条连接」在代码里显式可见
        QuicConnection *const rawConnection = &connection;
        auto                  session       = std::make_unique<Http3Session>(
                [rawConnection] { return rawConnection->openUnidirectionalStream(); },
                [rawConnection](const std::int64_t streamId, const std::span<const std::uint8_t> data, const bool isEndStream)
                { return rawConnection->queueStreamData(streamId, data, isEndStream); },
                [rawConnection](const std::int64_t streamId, const std::size_t consumedByteCount) { rawConnection->extendReceiveWindow(streamId, consumedByteCount); },
                m_configuration.metricsCollector, m_configuration.memoryBudget, m_configuration.requestIdGenerator,
                [rawConnection](const std::int64_t streamId, const std::uint64_t applicationErrorCode) { rawConnection->abortStream(streamId, applicationErrorCode); },
                // h3 的会话没有套接字可问，来源只有这条 QUIC 连接认得：交一个出口下去，
                // 让业务在 h1/h2/h3 三条通道上读到同一个字段（HttpRequest::remoteAddress()）
                [rawConnection] { return rawConnection->remoteAddress(); },
                // 本端公布的能力交下去：连接层按这一份接 QPACK 两侧、限单帧缓冲、决定认不认扩展 CONNECT
                m_configuration.http3Settings);
        // h3 会话没有套接字可问循环；把承载层这条交下去，WebSocket 隧道才能挂 receiveFor 的超时定时器
        session->setEventLoop(m_eventLoop);
        // 对端证书身份在连接层握手时已经抓过一份；会话没有 SSL 对象，直接共享那个快照
        session->setTlsPeerIdentity(connection.peerIdentity());
        if (m_router != nullptr)
        {
            session->attachRouter(*m_router);
        }
        // 解析上限必须显式交给会话：默认构造的上限虽然安全，但调用方在 Configuration 里
        // 调过的值（例如放宽正文上限）必须真的生效，否则「配置了却不生效」更难排查
        session->setParserLimits(m_parserLimits);
        // 连接级限额同样要交下去：单连接请求条数到量后排空，靠的就是这一份
        session->setServerLimits(m_serverLimits);

        Http3Session &createdSession = *session;
        m_http3Sessions.emplace(rawConnection, std::move(session));
        return createdSession;
    }

    HttpServerStats QuicServer::stats() const
    {
        HttpServerStats snapshot;
        if (m_configuration.metricsCollector != nullptr)
        {
            snapshot = m_configuration.metricsCollector->snapshot();
        }
        // 在线连接数与 h1/h2 侧同一口径：取快照这一刻的连接数（这里是近似值，不做一致性保证）
        snapshot.activeConnectionCount                                  = static_cast<std::uint64_t>(connectionCount());
        const std::shared_ptr<PerIpConnectionLimiter> &admissionLimiter = m_configuration.perIpConnectionLimiter;
        // 分母与闸门总量一起并入，与 h1/h2 共用同一个入口：跨协议抓出来的读数必须同形
        applyAdmissionSnapshot(snapshot, maximumConnections(), admissionLimiter == nullptr ? std::size_t{0} : admissionLimiter->maximumConnectionsPerIp(),
                               admissionLimiter == nullptr ? 0U : admissionLimiter->rejectedConnectionCount());
        // 本监听器自身上限的满载：与 h1/h2 侧同一条读数，跨协议的容量告警不该分两种口径
        snapshot.overLimitRejectedConnectionCount = m_overLimitRejectedConnections.load(std::memory_order_relaxed);
        return snapshot;
    }

    Http3Session *QuicServer::findHttp3Session(const QuicConnection *const connection) noexcept
    {
        const auto existing = m_http3Sessions.find(connection);
        return existing != m_http3Sessions.end() ? existing->second.get() : nullptr;
    }

    Core::Task<> QuicServer::pumpHttp3For(QuicConnection &connection)
    {
        if (Http3Session *const session = findHttp3Session(&connection); session != nullptr)
        {
            if (session->isBroken() || !session->isUsable())
            {
                // 会话建不起来（控制流/QPACK 开不出）或已被判协议错误：这条连接上再也不会有
                // 请求能完成，留着只会让对端干等到空闲超时。收口后交给清理循环摘除
                LOG_WARN_FMT("QuicServer: HTTP/3 会话不可用（{}），连接按收口处理", session->isBroken() ? "已判协议错误" : "初始化失败");
                co_await connection.closeNow(0, "HTTP/3 会话不可用");
                co_return;
            }
            co_await session->pump();
            // 业务刚写下的响应此刻才排进连接的待发队列，必须再刷一次才会出网：
            // handleDatagram 里那次 flush 发生在业务之前（SETTINGS 那批因此出得去，
            // 而响应留在队列里等下一次定时器把它想起来——实测客户端就是干等超时）
            co_await connection.flush();
            // 已排空且手上没活：这条连接的使命结束了（对端早收到过 GOAWAY，不会再往它上面发新请求）。
            // 单连接请求条数到量、或调用方主动 drain 过一条连接，都从这里收口
            if (session->isDrainedAndFinished())
            {
                co_await connection.closeNow(0, "已排空且无在途请求");
            }
        }
        co_return;
    }

    void QuicServer::setLimits(HttpServerLimits limits)
    {
        // 换一份新对象而不是改写原的那份：会话按 shared_ptr 只读持有它，就地改会让在途会话读到
        // 半新半旧的组合（与 HttpServer::setLimits() 同一条理由、同一个形状）
        m_serverLimits = std::make_shared<const HttpServerLimits>(limits);
    }

    HttpServerLimits QuicServer::limits() const
    {
        return *m_serverLimits;
    }

    void QuicServer::setParserLimits(HttpParserLimits limits)
    {
        // 按值存：解析上限只在会话构造那一刻被取走一份副本，之后没有读者，不需要共享只读那套机制
        m_parserLimits = limits;
    }

    HttpParserLimits QuicServer::parserLimits() const
    {
        return m_parserLimits;
    }

    std::size_t QuicServer::connectionCount() const noexcept
    {
        // 读镜像而不是 m_connections.size()：那张表只归事件循环线程，采集端与探活工具在循环外读它
        // 就是数据竞争。这里用 relaxed：这个数只报「这一刻大约有多少条在册」，不承担「读到非零就
        // 确信别的东西也已就位」这类发布语义（那是 listeningPort() 的 acquire/release 配对）
        return m_connectionCountMirror.load(std::memory_order_relaxed);
    }

    std::size_t QuicServer::handshakingConnectionCount() const noexcept
    {
        // 与 connectionCount() 同一口径（relaxed 镜像）：只报「这一刻大约有多少条未验证」
        return m_handshakingConnectionCountMirror.load(std::memory_order_relaxed);
    }

    std::uint64_t QuicServer::datagramBatchCount() const noexcept
    {
        return m_datagramBatchCount.load(std::memory_order_relaxed);
    }

    std::uint64_t QuicServer::datagramCount() const noexcept
    {
        return m_datagramCount.load(std::memory_order_relaxed);
    }

    std::uint64_t QuicServer::datagramBatchSendCount() const noexcept
    {
        return m_datagramBatchSendCount.load(std::memory_order_relaxed);
    }

    std::uint64_t QuicServer::datagramSentCount() const noexcept
    {
        return m_datagramSentCount.load(std::memory_order_relaxed);
    }

    std::size_t QuicServer::maximumConnections() const noexcept
    {
        // 配置在构造后不再变（与 TcpServer 的 m_maxConnections 同一形状），读它不需要原子量
        return m_configuration.maximumConnections;
    }

    const std::shared_ptr<PerIpConnectionLimiter> &QuicServer::perIpConnectionLimiter() const noexcept
    {
        return m_configuration.perIpConnectionLimiter;
    }

    std::uint16_t QuicServer::listeningPort() const noexcept
    {
        // acquire 与写侧的 release 配对：读到非 0 就能确信本端地址与套接字封装都已就位
        return m_listeningPort.load(std::memory_order_acquire);
    }

    QuicServer::PerIpAdmission QuicServer::admitPerIpConnection(const Platform::SocketAddress &peerAddress)
    {
        PerIpAdmission admission;
        if (m_configuration.perIpConnectionLimiter == nullptr)
        {
            return admission;
        }
        const std::optional<std::string> ipKey = peerIpKey(peerAddress);
        if (!ipKey.has_value())
        {
            return admission;
        }
        admission.lease = m_configuration.perIpConnectionLimiter->tryAcquire(*ipKey);
        if (!admission.lease.has_value())
        {
            admission.isRefused = true;
            // 与 PROXY 那组同款的时间窗闸门（见 kPerIpRejectionLogWindow 的说明）：量级照旧可见，
            // 丢的只是同一条拒绝的重复条目
            if (auto &throttle = ASYN_LOG_THROTTLED(kPerIpRejectionLogWindow); throttle.acquire())
            {
                LOG_WARN_FMT("QuicServer: 来源 {} 的并发连接已达上限，新的 Initial 被拒绝（过去 {} 秒内另有 {} 条同类被压掉）", *ipKey, kPerIpRejectionLogWindow.count(),
                             throttle.droppedCount());
            }
        }
        return admission;
    }

    Core::Task<> QuicServer::routeDatagram(const Platform::SocketAddress peerAddress, const std::span<const std::uint8_t> datagram, const std::optional<std::uint8_t> ecnCodepoint)
    {
        if (m_isStopped.load(std::memory_order_acquire))
        {
            co_return;
        }

        // 路由键是报文里的目的连接标识；解不出来（太短、版本协商报文等）就丢掉。最后一个参数是
        // 短头报文的 DCID 长度：短头不带这个长度字段，必须告诉解码器本端自己的连接标识有多长，
        // 否则它会把包号的头几字节也算进标识，从 1-RTT 起每条报文都命不中路由表
        const QuicDecodeExpected<QuicPacketHeader> decodedHeader = decodeQuicPacketHeader(datagram, QuicConnection::kSourceConnectionIdLength);
        if (!decodedHeader.has_value())
        {
            // 解不开不等于该丢：版本不合的长头要按 §6.1 回一条版本协商包（连两条连接标识都取不出来的
            // 报文除外）。取不出来的仍走下面这条静默丢的出口
            co_await respondToUnsupportedVersion(peerAddress, datagram);
            co_return;
        }
        // §14.1：UDP 负载不足 1200 字节的 Initial 必须整条丢弃——不建状态、不回包。判据排在查连接表
        // 之前：规范按「收到的那条数据报」论处，重传的 Initial 也不例外；放行这一档，不补齐的对端
        // 照样拿得到回包，§14.1 要保的那份最小 MTU 凭据随之作废
        if (decodedHeader->isLongHeader && decodedHeader->longPacketType == QuicLongPacketType::Initial && datagram.size() < kQuicMinimumInitialDatagramByteLength)
        {
            co_return;
        }
        // 用视图查表：两张表都是透明比较（std::less<>），而本端连接标识固定 18 字节、超过
        // 小字符串优化阈值——每个入向报文都为它分配一次 std::string 是白付的拷贝
        const std::string_view destinationConnectionId(reinterpret_cast<const char *>(decodedHeader->destinationConnectionId.data()),
                                                       decodedHeader->destinationConnectionId.size());
        if (const auto existing = m_connections.find(destinationConnectionId); existing != m_connections.end())
        {
            co_await serveMatchedConnection(*existing->second, peerAddress, datagram, ecnCodepoint);
            co_return;
        }

        // 别名索引：客户端重传 Initial 时，报文里的 DCID 仍是它最初选的那个（RFC 9000 §7.2 规定
        // 首包的目的标识固定到服务端回话为止），而按本端标识建的键这时对不上——少了这一路，每条
        // 重传都会被当成新连接（实测：一个客户端握手却建出 8 条连接，握手因此永远收不了口）
        if (const auto byAliasConnectionId = m_connectionsByAliasConnectionId.find(destinationConnectionId); byAliasConnectionId != m_connectionsByAliasConnectionId.end())
        {
            co_await serveMatchedConnection(*byAliasConnectionId->second, peerAddress, datagram, ecnCodepoint);
            co_return;
        }

        // 两条表都没命中，报文又长得像 1-RTT：对端在找一条本端已经不存在的连接（连接收口了、进程
        // 重启过、或这个标识本就无主）。按 §10.3 回一条无状态重置，让对端立刻收场而不是等自己的超时。
        // 长头和「连包头都解不开」那两档都不回：§10.3 明写那时的令牌还没发给对端，静静扔掉同样有效
        if (!decodedHeader->isLongHeader)
        {
            co_await sendStatelessReset(peerAddress, datagram, decodedHeader->destinationConnectionId);
            co_return;
        }

        if (!admitsNewConnection(m_connections.size(), m_configuration.maximumConnections))
        {
            // 满载按跳变报（每空出一次名额再撞满各一条），并留一条累计读数进 /metrics：
            // 只对 Initial 报一次的语义在握手重传场景下会把同一条连接报成多条
            m_overLimitRejectedConnections.fetch_add(1U, std::memory_order_relaxed);
            if (!m_overLimitAlerted)
            {
                m_overLimitAlerted = true;
                LOG_WARN_FMT("QuicServer: 在线连接已达上限 {}，新连接被拒绝（累计 {} 条）：这是整机容量到顶，"
                             "要扩容量请加 worker 进程或抬 maximum_connections",
                             m_configuration.maximumConnections, m_overLimitRejectedConnections.load(std::memory_order_relaxed));
            }
            co_return;
        }

        // 还有名额：让下一次撞满重新报一条
        m_overLimitAlerted = false;

        // 排空期间不再接手新连接：对端会按 GOAWAY 或握手失败另找一台。这里只丢弃，
        // 不回 CONNECTION_CLOSE——本端还不认识这条连接，回什么都得先造一套密钥
        if (m_isRefusingNewConnections.load(std::memory_order_acquire))
        {
            co_return;
        }

        co_await acceptNewConnection(peerAddress, destinationConnectionId, *decodedHeader, datagram, ecnCodepoint);
    }

    Core::Task<> QuicServer::acceptNewConnection(const Platform::SocketAddress peerAddress, const std::string_view destinationConnectionId, const QuicPacketHeader header,
                                                 const std::span<const std::uint8_t> datagram, const std::optional<std::uint8_t> ecnCodepoint)
    {
        // 地址验证排在单来源名额之前：这一档的判定不花任何 per-connection 成本，而名额一旦拿走就得
        // 连着连接一起还（见下面那句注释），先用一条不建状态的 Retry 把人挡在外面更省
        // 三档出口的语义见 validateNewConnectionAddress
        QuicConnection::RetryContext retryContext{};
        switch (co_await validateNewConnectionAddress(peerAddress, header, retryContext))
        {
            case QuicAddressValidationDecision::RetrySent:
                co_return;
            case QuicAddressValidationDecision::TokenRejected:
                co_return;
            case QuicAddressValidationDecision::Proceed:
                break;
        }
        // 只有走过 Retry 的那条连接才带凭据进来：本端标识与参数里的原始目的标识都由它定
        const std::optional<QuicConnection::RetryContext> acceptedRetryContext =
                m_addressValidation != nullptr && !retryContext.retrySourceConnectionId.empty() ? std::optional<QuicConnection::RetryContext>(retryContext) : std::nullopt;

        // 先占单来源名额再建连接：名额拿不到就不建，避免「建了又拆」白付一次握手成本
        PerIpAdmission perIpAdmission = admitPerIpConnection(peerAddress);
        if (perIpAdmission.isRefused)
        {
            co_return;
        }
        std::optional<PerIpConnectionLimiter::Lease> perIpLease = std::move(perIpAdmission.lease);

        // 配置与各个发送出口在这一处摆好
        const QuicConnection::Configuration connectionConfiguration = configurationForAcceptedConnection();

        std::unique_ptr<QuicConnection> connection = QuicConnection::accept(connectionConfiguration, m_localSocketAddress, peerAddress, datagram, acceptedRetryContext);
        if (connection == nullptr)
        {
            co_return;
        }

        const std::string sourceConnectionId = connection->sourceConnectionId();
        QuicConnection   *rawConnection      = connection.get();
        m_connections.emplace(sourceConnectionId, std::move(connection));
        // 键是本端刚生成的 SCID，走到这里必然真的插进去一条（同一报文在更上面就按已有连接认走了），
        // 因此这一侧无条件 +1，与摘除侧的 -1 成对；镜像与表的偏差只会来自漏掉一处，不会来自重复计数
        m_connectionCountMirror.fetch_add(1, std::memory_order_relaxed);
        // 名额凭据与连接同寿命：摘连接时必须一起摘，否则那个来源的计数只增不减（等价于把
        // 限额变成了一次性配额）
        if (perIpLease.has_value())
        {
            m_perIpConnectionLeases.emplace(sourceConnectionId, std::move(*perIpLease));
        }
        // 同时按「客户端最初选的 DCID」登记一份：重传的 Initial 靠这一路认回同一条连接。
        // 这里存裸指针是因为连接的所有权仍在上面那张表里，本表只是别名查找索引
        m_connectionsByAliasConnectionId.emplace(destinationConnectionId, rawConnection);
        co_await serveMatchedConnection(*rawConnection, peerAddress, datagram, ecnCodepoint);
    }

    void QuicServer::rotateAddressValidationKey(const std::span<const std::uint8_t> newSigningKey)
    {
        if (m_addressValidation == nullptr)
        {
            throw Base::InvalidArgumentException("QUIC 服务端轮换地址验证密钥失败：这台服务端没开地址验证"
                                                 "（address_validation_token_lifetime_seconds 为 0），它一张令牌也不签，轮换无从谈起");
        }
        m_addressValidation->rotateSigningKey(newSigningKey);
        LOG_INFO_FMT("QuicServer: 已换用新的地址验证令牌密钥，旧密钥签出的令牌还会被认 {} 秒", m_addressValidation->lifetime().count());
    }

    Core::Task<QuicServer::QuicAddressValidationDecision> QuicServer::validateNewConnectionAddress(const Platform::SocketAddress &peerAddress, const QuicPacketHeader &header,
                                                                                                   QuicConnection::RetryContext &retryContext)
    {
        if (m_addressValidation == nullptr)
        {
            co_return QuicAddressValidationDecision::Proceed;
        }

        const QuicAddressValidationTokenExpected<QuicAddressValidationTokenContent> verified =
                m_addressValidation->verify(header.token, peerAddress, std::chrono::system_clock::now());
        if (verified.has_value())
        {
            // 令牌里恢复的原始目的标识才是参数与 Initial 密钥要的 ODCID；报文里那条目的标识已经是本端
            // 在 Retry 中给出去的标识，两件事各归一处（见 QuicConnection::accept 的那段说明）
            retryContext.originalDestinationConnectionId = verified->originalDestinationConnectionId;
            retryContext.retrySourceConnectionId.assign(header.destinationConnectionId.begin(), header.destinationConnectionId.end());
            co_return QuicAddressValidationDecision::Proceed;
        }

        if (verified.error() == QuicAddressValidationTokenStatus::Absent)
        {
            // 本端新挑一条标识回出去：客户端此后所有包都按它路由，而 accept 会把它认成本端标识，
            // 于是这条连接从 Retry 起就有一个固定的路由键（§17.2.5.1 的另一层作用：换标识本身就是
            // 「本端看过第一个 Initial」的凭据）。长度必须等于 kSourceConnectionIdLength，短头没有
            // 长度字段，收包侧按这个定长切标识，换了长度就再也认不回来
            const std::vector<std::uint8_t> retrySourceConnectionId = randomConnectionIdBytes(QuicConnection::kSourceConnectionIdLength);
            if (retrySourceConnectionId.empty())
            {
                LOG_ERROR("QuicServer: 生成 Retry 的源连接标识失败（随机数不可用），本条 Initial 已丢弃："
                          "没有一条没人用过的标识就不能宣称本端收下了这次握手");
                co_return QuicAddressValidationDecision::TokenRejected;
            }
            const std::vector<std::uint8_t> issuedToken = m_addressValidation->issue(peerAddress, header.destinationConnectionId, std::chrono::system_clock::now());
            if (issuedToken.empty())
            {
                LOG_ERROR("QuicServer: 地址验证令牌签发失败（HMAC 不可用），本条 Initial 已丢弃：发一张没有认证的令牌等于这项保护没开");
                co_return QuicAddressValidationDecision::TokenRejected;
            }

            std::string           packet;
            const QuicRetryPacket retryPacket{
                    .originalDestinationConnectionId = header.destinationConnectionId,
                    // 线上目的标识抄这条 Initial 的源标识（§17.2.5.1）：客户端按那一格认领回包，
                    // 它自报过标识却收到一条目的标识为空的 Retry，只会把这条当成无主报文丢掉
                    .destinationConnectionId = header.sourceConnectionId,
                    .sourceConnectionId      = std::span<const std::uint8_t>(retrySourceConnectionId),
                    .token                   = std::span<const std::uint8_t>(issuedToken),
            };
            appendQuicRetryPacket(packet, retryPacket);
            // Retry 没有包号也不进任何空间，本端不为这条数据报留状态，因此这一发不占反放大的账：
            // 收到的是一条补齐到 1200 字节的 Initial，回出去的不足一百字节，比值远在 §8.1 的三倍之内
            // 交不出去就按「丢弃」这一档回：读数只计真发出去的条数，否则运维看到的比线上多
            co_return co_await sendRetryPacket(peerAddress, std::vector<std::uint8_t>(packet.begin(), packet.end())) ? QuicAddressValidationDecision::RetrySent
                                                                                                                     : QuicAddressValidationDecision::TokenRejected;
        }

        // 带了令牌而验不过。这一格必须出声且可数：它既可能是洪水带着自造的令牌，也可能是多份进程
        // 各持一把密钥——两种成因要做的动作完全不同，静默丢弃会让运维只能猜
        m_retryTokenRejectedCount.fetch_add(1, std::memory_order_relaxed);
        if (auto &throttle = ASYN_LOG_THROTTLED(kAddressValidationRejectionLogWindow); throttle.acquire())
        {
            LOG_WARN_FMT("QuicServer: 一条 Initial 的地址验证没通过（{}），已丢弃；过去 {} 秒内另有 {} 条同类被压掉", addressValidationTokenStatusText(verified.error()),
                         kAddressValidationRejectionLogWindow.count(), throttle.droppedCount());
        }
        co_return QuicAddressValidationDecision::TokenRejected;
    }

    Core::Task<bool> QuicServer::sendRetryPacket(const Platform::SocketAddress peerAddress, std::vector<std::uint8_t> retryPacket)
    {
        if (m_socket == nullptr)
        {
            co_return false;
        }
        const ssize_t sentLength = co_await m_socket->asyncSendTo(peerAddress, retryPacket.data(), retryPacket.size(), 0);
        if (sentLength != static_cast<ssize_t>(retryPacket.size()))
        {
            co_return false;
        }
        m_retrySentCount.fetch_add(1, std::memory_order_relaxed);
        LOG_DEBUG_FMT("QuicServer: 已向一条 Initial 的来源回出 Retry（令牌 {} 字节），本端未为这条握手建任何状态", retryPacket.size());
        co_return true;
    }

    Core::Task<> QuicServer::sendStatelessReset(const Platform::SocketAddress peerAddress, const std::span<const std::uint8_t> datagram,
                                                const std::span<const std::uint8_t> destinationConnectionId)
    {
        if (m_socket == nullptr)
        {
            co_return;
        }
        // 尺寸三条判据一起看（§10.3 与 §10.3.3）：比触发报文小（减一字节即满足；循环里尺寸一路衰减，
        // 小到 21 字节以下就自然停住，本端因此不必为防循环维护任何状态）、不小于图 10 的下限 21 字节、
        // 也不超过本端的数据报基准尺寸（更大的触发报文不替对端放大字节）
        constexpr std::size_t kMinimumStatelessResetByteLength = 21; // 38 位不可预测位 + 128 位令牌（§10.3 图 10）
        if (datagram.size() <= kMinimumStatelessResetByteLength)
        {
            co_return; // 触发报文太短：装得下 21 字节就不比它小，两者无法同时满足——这一档只能靠对端自己的超时
        }
        const std::size_t resetByteLength = std::min(datagram.size() - 1, kQuicMaximumDatagramPayloadByteLength);

        // 令牌按「报文里那个目的标识 + 静态密钥」现算（§10.3.2 的「丢掉状态的一端照样算得出」）：
        // 对端手上那份是从本端签发的 NEW_CONNECTION_ID / 传输参数里来的，同一条标识同一个值
        const std::array<std::uint8_t, kQuicStatelessResetTokenByteLength> token =
                deriveQuicStatelessResetToken(std::span<const std::uint8_t>(m_statelessResetKey), destinationConnectionId);
        if (std::ranges::all_of(token, [](const std::uint8_t byte) { return byte == 0; }))
        {
            co_return; // 密钥算不出令牌（随机源自造那把时取不到字节）：全零令牌是一条人人可发的掐线指令
        }

        // 报文长得像一条普通短头包：首字节高两位固定为 0b01，其余全是不可预测位（§10.3 图 10 与随后一段：
        // 「The remainder of the first byte and an arbitrary number of bytes following it are set to
        // values that SHOULD be indistinguishable from random」）
        // 随机不可用时不发：拿不出不可预测位，可预测的重置会被旁观者一眼认出来（§10.3.3 的防循环
        // 也建立在「重置比触发它的报文小」这一条上，宁可不发）
        std::vector<std::uint8_t> reset;
        try
        {
            reset = Core::Random::bytes(resetByteLength);
        } catch (const Base::Exception &)
        {
            co_return;
        }
        reset.front() = static_cast<std::uint8_t>((reset.front() & 0x3FU) | 0x40U);
        std::copy(token.begin(), token.end(), reset.end() - static_cast<std::ptrdiff_t>(token.size()));

        const ssize_t sentLength = co_await m_socket->asyncSendTo(peerAddress, reset.data(), reset.size(), 0);
        if (sentLength != static_cast<ssize_t>(reset.size()))
        {
            co_return; // 没交出去就不计数：这条读数说的是「对端能据此认出连接没了」
        }
        m_statelessResetSentCount.fetch_add(1, std::memory_order_relaxed);
        LOG_DEBUG_FMT("QuicServer: 一条短头报文的目的标识（{} 字节）不属于任何在册连接，已按 RFC 9000 §10.3 回一条 {} 字节的无状态重置", destinationConnectionId.size(),
                      reset.size());
        co_return;
    }

    Core::Task<> QuicServer::respondToUnsupportedVersion(const Platform::SocketAddress peerAddress, const std::span<const std::uint8_t> datagram)
    {
        // 排空期间连新连接都不接，更不会去宣称「来我这建连」：与上面那格拒绝新连接同口径，静默丢
        if (m_isRefusingNewConnections.load(std::memory_order_acquire) || m_socket == nullptr)
        {
            co_return;
        }
        // 只有「长头 + 版本字段既不是 0（版本协商报文本身，§6.1 的 MUST NOT）也不是本端支持的版本」这一类
        // 该回话；判据与取字段都在编解码层，理由见 readQuicVersionNegotiationRequest
        const std::optional<QuicVersionNegotiationRequest> request = readQuicVersionNegotiationRequest(datagram);
        if (!request.has_value())
        {
            co_return;
        }

        // §17.2.1 的映射：回包的目的标识抄收到报文的源标识、回包的源标识抄收到报文的目的标识。
        // 两条一起回显是给客户端的凭据——只有一条对得上的话，一个没看见 Initial 的旁观者也造得出来
        const std::array<std::uint32_t, 1> supportedVersions{kQuicVersion1};
        const std::vector<std::uint8_t>    packet = buildQuicVersionNegotiationPacket(request->sourceConnectionId, request->destinationConnectionId, supportedVersions);
        // 版本协商报文不被确认也不带包号（§17.2.1），发与不发都不动本端状态：这条流量上我们没留任何东西。
        // ECN 取 0：这是一条无连接的应答，不参与任何拥塞控制
        const ssize_t sentLength = co_await m_socket->asyncSendTo(peerAddress, packet.data(), packet.size(), 0);
        if (sentLength != static_cast<ssize_t>(packet.size()))
        {
            // 没交出去就不计数：那条读数说的是「对端收到了礼貌的拒绝」，出不了门的包不算
            co_return;
        }
        m_versionNegotiationSentCount.fetch_add(1, std::memory_order_relaxed);
        LOG_DEBUG_FMT("QuicServer: 对端用的 QUIC 版本 0x{:08X} 本端不支持，已按 RFC 9000 §6.1 回一条版本协商包（本端支持 0x{:08X}）", request->version, kQuicVersion1);
        co_return;
    }

    Core::Task<> QuicServer::serveMatchedConnection(QuicConnection &connection, const Platform::SocketAddress peerAddress, const std::span<const std::uint8_t> datagram,
                                                    const std::optional<std::uint8_t> ecnCodepoint)
    {
        // 守卫是这一段的全部要点：下面两次 await 都可能在挂起中被定时循环判成「已收口」并试图摘掉这条
        // 连接（见 reapClosedConnections），而别名表里存的是裸指针——摘除会把这条一起抹掉。
        // 守卫让那次摘除推迟到本区间结束，引用与指针因此全程有效
        const QuicConnection::ActivityGuard activityGuard(connection);
        co_await connection.handleDatagram(peerAddress, datagram, ecnCodepoint);
        co_await pumpHttp3For(connection);
    }

    QuicConnection::Configuration QuicServer::configurationForAcceptedConnection()
    {
        QuicConnection::Configuration connectionConfiguration; // 与 reloadCertificate() 定序：取一份快照再往外传，连接建好之后它自己持有 OpenSSL 的引用
        SSL_CTX                      *tlsContextSnapshot = nullptr;
        {
            std::lock_guard guard(m_tlsContextMutex);
            tlsContextSnapshot = m_tlsContext.get();
        }
        connectionConfiguration.tlsContext  = tlsContextSnapshot;
        connectionConfiguration.idleTimeout = std::chrono::duration_cast<std::chrono::milliseconds>(m_configuration.idleTimeout);
        // DF 是这台套接字的事实，不是每条连接各自决定的：listen 时设一次，接进来的连接照它走
        connectionConfiguration.pathMtuProbeAllowed = m_isDoNotFragmentSet;
        connectionConfiguration.congestionAlgorithm = m_configuration.congestionAlgorithm;
        // 无状态重置的密钥是全实例一把：连接签发的令牌与「连接没了之后现算的令牌」必须是同一个值（§10.3.2）
        connectionConfiguration.statelessResetKey = m_statelessResetKey;
        // 每签发一条新标识就登记进别名索引：报文按它路由回来时才能认到这条连接（§5.1.1 的「签了就得认」）。
        // 摘除那一路反着来。两张表都只归收报文那条循环线程，这两个回调也从同一线程发出（核心在出包时回调）
        wireAliasConnectionIdCallbacks(connectionConfiguration);
        // 接上路由器就让 HTTP/3 接管：这时流里的字节是 h3 的帧，直通出口拿到的只会是看不懂的裸字节
        connectionConfiguration.onStreamData = [this](QuicConnection &connection, const std::int64_t streamId, const std::span<const std::uint8_t> data, const bool isEndStream)
        {
            if (m_router != nullptr)
            {
                http3SessionFor(connection).onStreamData(streamId, data, isEndStream);
                return;
            }
            if (m_streamDataHandler)
            {
                m_streamDataHandler(connection, streamId, data, isEndStream);
            }
        };
        // 对端取消了一条请求流（RESET_STREAM / STOP_SENDING）或传输层把它收尾了：h3 会话据此回收
        // 该流的状态。没有这一路的话，被取消的请求正文、流式等待者与隧道记录会一直留着
        connectionConfiguration.onPeerStreamClosed =
                [this](QuicConnection &connection, const std::int64_t streamId, const std::uint64_t applicationErrorCode, const bool isResetByPeer)
        {
            // 只查表不现建会话：连 h3 一个字节都没跑过的连接没有请求状态可回收，此刻新建会话
            // 反而会替一条正在收尾的连接开出三条单向流
            if (Http3Session *const session = findHttp3Session(&connection); session != nullptr)
            {
                session->cancelStreamByPeer(streamId, applicationErrorCode, isResetByPeer);
            }
        };
        // 待发队列被排空一些就催一次续交：h3 连接层留着的那段字节等的是「地方」而不是「对端发数据」，
        // 而只回窗口更新的连接不会触发任何接收回调
        connectionConfiguration.onSendSpaceAvailable = [this](QuicConnection &connection)
        {
            if (Http3Session *const session = findHttp3Session(&connection); session != nullptr)
            {
                session->flushPendingStreamData();
            }
        };
        connectionConfiguration.sendDatagramBatch = [this](const Platform::SocketAddress                          &targetAddress,
                                                           const std::span<const QuicConnection::OutboundDatagram> datagrams) -> Core::Task<bool>
        {
            // 一轮最多攒 64 个报文，而单次批次交 8 个：分窗交出去，最后一窗不满也照样交。
            // 每个窗口的条目摆在栈上（协程帧里放得下），不为热路径再引入一次分配
            bool isEveryWindowComplete = true;
            for (std::size_t beginIndex = 0; beginIndex < datagrams.size(); beginIndex += Platform::DatagramSocket::kMaximumBatchSlotCount)
            {
                const std::size_t windowLength = datagrams.size() - beginIndex < Platform::DatagramSocket::kMaximumBatchSlotCount
                                                         ? datagrams.size() - beginIndex
                                                         : Platform::DatagramSocket::kMaximumBatchSlotCount;

                std::array<Platform::DatagramSocket::BatchSendItem, Platform::DatagramSocket::kMaximumBatchSlotCount> items{};
                for (std::size_t windowIndex = 0; windowIndex < windowLength; ++windowIndex)
                {
                    // 一条连接只有一个对端，整批同归一处；报文由调用方的批次缓冲持有，活到本窗口交出为止
                    items[windowIndex].peerAddress = targetAddress;
                    items[windowIndex].buffer      = datagrams[beginIndex + windowIndex].bytes.data();
                    items[windowIndex].length      = datagrams[beginIndex + windowIndex].bytes.size();
                    // 标记按条带：这一批可能横跨本端 ECN 状态变化前后的两批报文
                    items[windowIndex].ecnCodepoint = datagrams[beginIndex + windowIndex].ecnCodepoint;
                }

                const Core::AsyncUdpSocket::DatagramBatchSendResult sent = co_await m_socket->asyncSendBatch(items.data(), windowLength);
                if (sent.sentDatagramCount > 0)
                {
                    m_datagramBatchSendCount.fetch_add(1U, std::memory_order_relaxed);
                    m_datagramSentCount.fetch_add(sent.sentDatagramCount, std::memory_order_relaxed);
                }
                if (!sent.isComplete)
                {
                    isEveryWindowComplete = false;
                    break;
                }
            }
            co_return isEveryWindowComplete;
        };

        connectionConfiguration.sendDatagram = [this](const Platform::SocketAddress &targetAddress, const std::uint8_t *data, const std::size_t length,
                                                      const std::uint8_t ecnCodepoint) -> Core::Task<bool>
        {
            // 出口只认「发出去多少字节」：整条发出为 true，出错（对端不可达、套接字已关）为 false
            const ssize_t sentLength = co_await m_socket->asyncSendTo(targetAddress, data, length, ecnCodepoint);
            co_return sentLength == static_cast<ssize_t>(length);
        };
        return connectionConfiguration;
    }

    void QuicServer::reapClosedConnections()
    {
        for (auto iterator = m_connections.begin(); iterator != m_connections.end();)
        {
            if (iterator->second->isClosed())
            {
                if (iterator->second->hasActivity())
                {
                    LOG_DEBUG_FMT("QuicServer: 连接已收口但仍有在途动作，推迟摘除");
                    ++iterator;
                    continue;
                }
                // HTTP/3 会话：传输层收口不逐条流发信号，挂在正文或隧道上的业务协程只能由这里叫醒。
                // 摘掉会话等于把它们的协程帧一起销毁（等待之后的收尾代码就不再执行），所以先把账
                // 清下去，再等它们跑完——本函数每拍重来一次，直到这条会话没有在途工作
                if (Http3Session *const session = findHttp3Session(iterator->second.get()); session != nullptr)
                {
                    session->abandonPendingStreams();
                    if (session->hasOutstandingWork())
                    {
                        LOG_DEBUG_FMT("QuicServer: 连接已收口但 h3 业务协程还没跑完，推迟摘除");
                        ++iterator;
                        continue;
                    }
                }
                // 还有协程拿着它（收报文路径或定时循环正停在它的某个 co_await 上）：此刻销毁，
                // 那条协程恢复后手里的引用与迭代器就是悬垂的。推迟到它的在途动作结束——下一次
                // 收报文或下一次清扫节拍会回到这里（两条路径都在收尾处调本函数）
                LOG_DEBUG_FMT("QuicServer: 连接已收口并从路由表摘除（剩 {} 条）", m_connections.size() - 1);
                // 四张表都要摘：别名索引存的是裸指针，HTTP/3 会话内部又指回这条连接，单来源名额
                // 则要随连接归还——漏掉任何一处，都会把已销毁的连接留在表里（悬空指针）或让计数只增不减
                const QuicConnection *closedConnection = iterator->second.get();
                m_http3Sessions.erase(closedConnection);
                // 第四张表：单来源名额随连接一起归还（凭据析构即释放计数）
                m_perIpConnectionLeases.erase(iterator->first);
                std::erase_if(m_connectionsByAliasConnectionId, [closedConnection](const auto &entry) { return entry.second == closedConnection; });
                iterator = m_connections.erase(iterator);
                // 与登记侧的 +1 成对：每次循环体真的摘掉一条才减一次（推迟摘除的那两条 continue 不动镜像）
                m_connectionCountMirror.fetch_sub(1, std::memory_order_relaxed);
                continue;
            }
            ++iterator;
        }
    }

    bool QuicServer::admitsNewConnection(const std::size_t onlineConnectionCount, const std::size_t maximumConnections) noexcept
    {
        // 0 = 不限：与 HTTP 侧那套配置的口径对齐（那边 0 就是不限）。把 0 当成「一个也不收」的形态
        // 极难自查——监听在跑、日志还会说「已达上限 0」，而配置者以为自己在设「不设限」
        return maximumConnections == 0 || onlineConnectionCount < maximumConnections;
    }

    std::chrono::steady_clock::time_point QuicServer::nextTickerWakePoint(const bool hasConnections, const std::chrono::steady_clock::time_point earliestExpiry,
                                                                          const std::chrono::steady_clock::time_point now, const std::chrono::milliseconds tickInterval)
    {
        // 一台没有在线连接的监听器没有任何到期要落实：这时按节拍轮询是纯白烧（实测空闲每秒 100 次唤醒，
        // 每次约两趟 epoll_wait）。退到空闲上界，新连接的头一拍最多延后这一档
        if (!hasConnections)
        {
            return now + kIdleTickerSleep;
        }
        // 节拍上限仍要留着：needsFlush 那一档补刀与 h3 请求的读时限都没有可查的截止时刻，只能靠轮询兜。
        // 节拍配成非正数时按「不设上限」处理，此时只剩各连接自己的截止时刻（armedDurationFor 会把
        // 已经过掉的时刻折成 1 毫秒，不会真的睡过去）
        if (tickInterval <= std::chrono::milliseconds::zero())
        {
            return earliestExpiry;
        }
        const std::chrono::steady_clock::time_point tickDeadline = now + tickInterval;
        if (earliestExpiry >= tickDeadline)
        {
            return tickDeadline;
        }
        // 早于节拍的截止按时到；已到期的（earliestExpiry <= now）留 now，由换算函数折成 1 毫秒的最近唤醒
        return earliestExpiry > now ? earliestExpiry : now;
    }

    std::chrono::steady_clock::time_point QuicServer::earliestConnectionExpiry() const
    {
        auto earliest = std::chrono::steady_clock::time_point::max();
        for (const auto &connectionEntry: m_connections)
        {
            if (const auto expiry = connectionEntry.second->nextExpiry(); expiry < earliest)
            {
                earliest = expiry;
            }
        }
        return earliest;
    }

    Core::Task<> QuicServer::runExpiryTicker()
    {
        while (!m_isStopped.load(std::memory_order_acquire))
        {
            // 先按当前状态算出这一觉睡到什么时候，再挂上去：唤醒点要么是所有连接里最早的交易截止，
            // 要么是配置的节拍（先到为准），零连接时退到空闲上界
            const std::chrono::steady_clock::time_point planningNow   = std::chrono::steady_clock::now();
            const std::chrono::milliseconds             sleepDuration = Core::Detail::armedDurationFor(
                    nextTickerWakePoint(!m_connections.empty(), earliestConnectionExpiry(), planningNow, m_configuration.expiryTickInterval), planningNow);
            co_await m_expiryTicker.waitFor(sleepDuration);
            if (m_isStopped.load(std::memory_order_acquire))
            {
                break;
            }

            const auto now = std::chrono::steady_clock::now();

            // 直接遍历连接表，不做标识快照：本循环里每一次挂起都被下面那枚守卫罩着，而摘除已收口
            // 的连接只有 reapClosedConnections() 一处、它见到守卫就跳过——这条因此不会在挂起期间被
            // 销毁；std::map 里别处摘除条目也不影响手里的迭代器。省下的是每拍一份快照：每条连接
            // 一次标识字符串分配，加一次按串的查表（空闲服务器上这项与流量无关，只随在线数走）
            for (const auto &connectionEntry: m_connections)
            {
                // 记账：下面几次 await 都可能挂起（flush 撞上发送缓冲满、handleExpiry 等回包），
                // 守卫把「本条连接的摘除」推迟到这次迭代结束
                const QuicConnection::ActivityGuard activityGuard(*connectionEntry.second);
                // 先按时限收口「收不全」的请求：h3 会话没有套接字可等，读时限只能靠这一拍落实。
                // 排在 flush 之前，被叫醒的处理器若因此产出了什么，这一拍就一起送出去
                if (Http3Session *const session = findHttp3Session(connectionEntry.second.get()); session != nullptr)
                {
                    session->expireStaleRequests(now);
                    // 有流还挂在产出预算里（处理器在跑、或正等可写）时，这段静默足以让两端按
                    // max_idle_timeout 把连接静默收掉：同一份慢处理器在 h1/h2 答得出来（那两路在处理器
                    // 相位把空闲截止刷成 writeTimeout），在 h3 却连响应带同连接上别的流一起丢。
                    // RFC 9000 §10.1.2 的合法解法就是顶一条 PING 让对端有东西可确认；谓词与不会把
                    // 死连接续成僵尸的理由分别见 Http3Session::hasArmedProduceDeadlines 与
                    // QuicConnectionCore::requestKeepalive。排在 flush 之前，这一拍就把它带出去
                    if (session->hasArmedProduceDeadlines())
                    {
                        static_cast<void>(connectionEntry.second->requestKeepalive());
                    }
                }
                // 业务协程可能在收报文路径之外写下响应（比如先 await 了一个定时器）：那时没人替它
                // flush，响应会一直躺在待发队列里。这里顺手补一刀，免得它一直等到下一次报文或定时器
                if (connectionEntry.second->needsFlush())
                {
                    co_await connectionEntry.second->flush();
                }
                if (connectionEntry.second->nextExpiry() <= now)
                {
                    co_await connectionEntry.second->handleExpiry();
                }
            }
            reapClosedConnections();

            // 名额归因镜像在本拍收尾处、摘除之后重算：握手完成点埋在状态机内部，在插入/摘除
            // 以外再散布加减迟早漏一处；排在摘除之后，最后一条离表当拍镜像就归零——放在拍首会让
            // 「已摘除但还没重算」的窗口里读到 1 而在线数已是 0（相减回绕成负值）
            {
                std::size_t handshakingCount = 0;
                for (const auto &connectionEntry: m_connections)
                {
                    if (!connectionEntry.second->isHandshakeComplete())
                    {
                        ++handshakingCount;
                    }
                }
                m_handshakingConnectionCountMirror.store(handshakingCount, std::memory_order_relaxed);
            }
        }
        co_return;
    }
} // namespace AsynGyanis::Net
