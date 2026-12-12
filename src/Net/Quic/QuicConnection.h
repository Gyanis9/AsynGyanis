/**
 * @file QuicConnection.h
 * @brief 一条 QUIC 连接：把自研状态机 `QuicConnectionCore` 接到 UDP 套接字与事件循环上
 * @author Gyanis
 * @date 2026-09-19
 * @version 1.0.0
 * @copyright Copyright (c) . All rights reserved.
 *
 * @details 本类不含任何协议逻辑：报文进来交给状态机，产出的数据报写出去，定时器到点喂一个时刻。
 *          时间戳由单调时钟换算成「自本连接建立起多少微秒」，协议侧因此可以在单测里被完整复现，
 *          而这里只负责真实世界的那一层。流数据由 `QuicStreamLayer` 拷贝入队，交出后即可释放，
 *          不再有「指针必须活到对端确认」的那份跨层承诺。
 *
 * @note 能力边界之外刻意没有做几项：0-RTT、NEW_TOKEN 的存储与跨连接复用（方向校验已做）、版本协商包，以及 §9.6 的首选地址。
 *       路径迁移按 §9.3 应答（跟地址、验新路、退回旧路），但本端不主动发起迁移（§9.2 那一半）。
 *       来源地址表与 §9.3.3 的旧路复验探测成对做在 `handleDatagram` 与 `sendOutboundBatch` 上；
 *       无状态重置的识别在核心（§10.3.1），发送在服务端外壳（§10.3：目的标识不属于任何在册连接
 *       的短头报文换一条重置）。
 * @note 0-RTT 不做（这是决定，不是待办）：它要接受可重放的早期数据（RFC 9001 §9.2 明确列出
 *       重放面），而引擎无法替业务判断「这条请求重复执行一次是否安全」——在框架层默认接纳 0-RTT
 *       等于把反重放的责任推给每一位调用方，而漏判的表现是「写操作被执行两次」这类事后才发现的事故。
 *       要做也应当由业务显式开启并给出幂等凭据（例如一次性 token），落点在 `QuicServer` 的配置面
 *       加一个显式开关、而不是在这里默认打开。
 *       未验证连接与已验证连接共用同一份名额（`QuicServer::Configuration::maximumConnections`），
 *       不设「握手未完成单独占额」也是刻意的：握手有超时（PTO 与空闲两把钟都会收掉僵尸位）、
 *       未验证期的字节面另有 3× 放大帽压着（RFC 9000 §8.1），且这与 TCP 侧同一口径（那边连接
 *       同样在 TLS 完成前就占着名额）。要按验证状态归因，看 `QuicServer::handshakingConnectionCount()`
 *       与 `asyn_quic_handshaking_connections` 两条读数——归因看得见，配额有意不分家。
 *       协议侧的同一份清单见 `QuicConnectionCore.h` 的 @note。
 * @warning 线程契约与 TCP 侧一致：本对象只在其所属事件循环线程上创建、使用与销毁。
 * @note 建连接要用客户端首个 Initial 报文里的原始目的连接标识，因此没有空构造这一说，
 *       只能由 `accept()` 依报文建立；路由键是本端生成的连接标识。
 */

#pragma once

#include "AsynGyanisExport.h"

#include "Core/Coroutine/Task.h"
#include "Core/Tls/TlsPeerIdentity.h"
#include "Net/Quic/QuicOutboundDatagram.h"
#include "Net/Quic/Recovery/QuicCongestionAlgorithm.h"
#include "Platform/IO/Socket.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <openssl/types.h>

namespace AsynGyanis::Net
{
    class QuicConnectionCore;

    /// 状态机的配置结构（定义在 `QuicConnectionCore.h`）：本类只把它按引用传出去，不必把整个头拉进来
    struct QuicConnectionCoreConfiguration;

    /// 出站连接的身份设置（SNI、校验名、ALPN），定义在 `Crypto/QuicTlsContext.h`；这里只按引用交出去
    struct QuicClientTlsSettings;

    /**
     * @brief 一条 QUIC 连接的外壳
     *
     * @details 与 TCP 侧 `TcpStream` 的位置对应：只管这一条连接的收发与生命周期。握手字节、TLS、
     *          流量控制、丢包恢复全在 `QuicConnectionCore` 里，本类只做三件事——喂报文、写数据报、
     *          把流数据与流的收口转交给应用层（HTTP/3）。
     */
    class ASYN_NET_API QuicConnection
    {
    public:
        /// 本端连接标识的长度。对端报文里的目的连接标识就是这个长度——而短头报文不携带 DCID
        /// 长度字段，解这种报文时必须把本长度告诉状态机，否则它会按别的长度去截，解出来的
        /// 「目的连接标识」里混进包号字段，永远命不中路由表
        static constexpr std::size_t kSourceConnectionIdLength = 18;

        /// 发送一条报文的出口：由服务端提供（内部就是 AsyncUdpSocket::asyncSendTo）
        /// 核心产出的那条待发数据报（报文体 + 这一条要带的 ECN 标记），本层的出口按它交出去
        using OutboundDatagram = QuicOutboundDatagram;

        using DatagramSender = std::function<Core::Task<bool>(const Platform::SocketAddress &peerAddress, const std::uint8_t *data, std::size_t length, std::uint8_t ecnCodepoint)>;

        /**
         * @brief 一次交出一批报文的出口：一轮 flush 攒出的多个报文由此一次交给内核
         * @param peerAddress 目标地址（一条连接只有一个对端，整批同归一处）
         * @param datagrams 本批报文，按编帧顺序给出；每条自带「这一条要标的 ECN 取值」，
         *        所以同一批里可以混着标与不标（本端刚转出 ECN 状态时就会这样）
         * @return true 表示整批都交给了内核；false 表示这一路发不出去（连接据此收口）
         * @note 每条报文的生命周期只到本回调返回为止：实现要在返回前把它交出去或拷走
         */
        using DatagramBatchSender = std::function<Core::Task<bool>(const Platform::SocketAddress &peerAddress, std::span<const OutboundDatagram> datagrams)>;

        /**
         * @brief 收到流数据时的回调
         * @param connection 数据所属的连接（回调可能要在这条连接上开流或回写）
         * @param streamId QUIC 流号
         * @param data 本段数据
         * @param isEndStream 对端在本段之后收尾
         */
        using StreamDataHandler = std::function<void(QuicConnection &connection, std::int64_t streamId, std::span<const std::uint8_t> data, bool isEndStream)>;

        /**
         * @brief 连接配置（服务端级共享的那几项）
         * @details 只装「同一台服务端上多条连接完全相同」的东西：TLS 上下文、报文出口与几个回调。
         *          按连接各异的部分（地址、身份设置、流层额度）刻意不在这里，走构造参数——放进来
         *          就要为每条连接复制一份带指针的大结构，而指针字段一多，拷贝时漏改一个就是踩空。
         *          两个发送出口只需给一个（只给 sendDatagram 就逐条发，给批次出口则一轮一 system call），
         *          两个都空时构造直接报「配置不完整」，而不是发第一包时才发现
         */
        struct Configuration
        {
            SSL_CTX       *tlsContext{nullptr}; ///< 已配好证书与 ALPN 的上下文，生命周期须覆盖本连接
            DatagramSender sendDatagram;        ///< 报文出口
            /**
             * @brief 可选的批次报文出口：设置后一轮 flush 攒出的多个报文一次交出去
             * @details 没设置时走 `sendDatagram` 逐条发（客户端与单连接探针都留在这一档）。
             *          两者只需给一个：本类的构造在两个都为空时报「配置不完整」。
             * @note 一条连接一轮攒出的报文常见是 2~5 个（ACK + 加密握手包 + 若干流数据帧），
             *       逐条发就是每个包一次系统调用；QUIC 的包大小不齐，因此这一批走 `sendmmsg`
             *       而不是 GSO——`UDP_SEGMENT` 要整批等长（末段除外），为了凑等长去补 PADDING
             *       是把系统调用省在发包侧、把字节加在线路上，本层不做这笔交换。
             */
            DatagramBatchSender sendDatagramBatch;
            StreamDataHandler   onStreamData; ///< 流数据回调（HTTP/3 层接在这里）
            /**
             * @brief 对端打断了某条请求流（RESET_STREAM / STOP_SENDING）时的通知
             * @details 上层的 HTTP/3 会话据此回收该流的请求与响应状态。只对请求流触发（流号低两位为 0，
             *          即客户端发起的双向流，两种角色都是这一类）——控制流与 QPACK 流另有自己的一套规矩
             *          （RFC 9114 §6.2.1）。错误码与形状一并交出去：h3 那边「服务端没做任何应用层处理就拒了
             *          这条请求」只能靠 RESET_STREAM 的应用层错误码认（RFC 9114 §7 的 H3_REQUEST_REJECTED），
             *          而 STOP_SENDING 说的是「对端不再收」，不带这个保证
             * @param connection 该流所属的连接
             * @param streamId QUIC 流号
             * @param applicationErrorCode 对端给的应用层错误码
             * @param isResetByPeer true 是 RESET_STREAM（对端不再发），false 是 STOP_SENDING（对端不再收）
             */
            std::function<void(QuicConnection &connection, std::int64_t streamId, std::uint64_t applicationErrorCode, bool isResetByPeer)> onPeerStreamClosed;
            /// 待发队列被编帧掏空一些时的通知：上层（HTTP/3）因队列到上界而留下的那段字节据此续交。
            /// 没有它，「对端只给窗口不发数据」的连接上生产者会一直挂在背压闸门上（丢唤醒）
            std::function<void(QuicConnection &connection)> onSendSpaceAvailable;
            std::chrono::milliseconds                       idleTimeout{30000}; ///< 空闲超时，也是本端宣告的 max_idle_timeout
            /**
             * @brief 这条连接的套接字有没有设上「发出的数据报不要在 IP 层分片」
             * @details 由外壳按 `Core::AsyncUdpSocket::enableDoNotFragment()` 的结果填。路径 MTU 探测只有
             *          在 DF 设上之后才成立（RFC 9000 §14 的 MUST，理由见核心配置里同名那一格），设不上
             *          就不探，尺寸停在 1200。缺省给真是因为有单测直接造这份配置模拟设上了的套接字，
             *          外壳一律显式填
             */
            bool pathMtuProbeAllowed{true};
            /**
             * @brief 这条连接用哪一家拥塞控制算法（透传给传输状态机）
             * @details 缺省 NewReno（与这一格落地之前的部署逐字一致）；CUBIC 见 RFC 9438。
             *          完整语义与理由见 `QuicConnectionCoreConfiguration::congestionAlgorithm`
             */
            QuicCongestionAlgorithmKind congestionAlgorithm{QuicCongestionAlgorithmKind::NewReno};
            /**
             * @brief 无状态重置令牌的派生密钥（RFC 9000 §10.3.2）；留空＝本连接随机取一把
             * @details 服务端要把同一把喂给它的每条连接：令牌按「密钥 + 标识」派生，而一条连接
             *          没了之后，指望的是另一个进程或下一次启动能替它算出同一个值——每连接一把随机
             *          密钥时那个值谁都算不出来，本端发出去的重置也就没人认（见 `QuicServer` 同名配置）
             */
            std::vector<std::uint8_t> statelessResetKey{};
            /**
             * @brief 本端签发一条新连接标识时的通知（RFC 9000 §5.1.1）
             * @details 服务端一侧拿它把这条标识登记进路由表：标识一上线就可能出现在下一包的短头里，
             *          路由表必须在那一包到达之前就认它。核心在造出标识的那一刻回调，早于它被
             *          编进 NEW_CONNECTION_ID 上线，因此登记永远来得及
             * @param connection 这条标识所属的连接
             * @param connectionId 新签发的标识字节
             */
            std::function<void(QuicConnection &connection, std::span<const std::uint8_t> connectionId)> onConnectionIdIssued;
            /**
             * @brief 对端撤回一条本端签发的标识时的通知（RFC 9000 §5.1.1 的另一半）
             * @details 服务端据此把它从路由表摘掉：撤回之后本端不再接受落在它上面的报文。
             *          与上一条成对，外壳不必去猜本端此刻有哪些标识在册
             * @param connection 这条标识所属的连接
             * @param connectionId 被撤回的标识字节
             */
            std::function<void(QuicConnection &connection, std::span<const std::uint8_t> connectionId)> onConnectionIdRetired;
        };

        /**
         * @brief 本端对这条连接回过 Retry 之后，接受那份 Initial 时要用的两样凭据
         *
         * @details 走没走过 Retry 决定了本端标识与参数里的原始目的标识从哪来，理由见 `accept` 的同名说明。
         */
        struct ASYN_NET_API RetryContext
        {
            std::vector<std::uint8_t> retrySourceConnectionId{};         ///< 本端在 Retry 报文里给的源标识
            std::vector<std::uint8_t> originalDestinationConnectionId{}; ///< 从令牌里恢复的、客户端第一个 Initial 的目的标识
        };

        /**
         * @brief 服务端接受一条新连接
         * @param configuration 连接配置
         * @param localAddress 本端地址
         * @param peerAddress 对端地址
         * @param clientInitial 客户端首个 Initial 报文，只用来取版本与两条连接标识
         * @param retryContext 本端对这条连接回过 Retry 时交那份凭据；空＝没走过 Retry，照旧自造本端标识
         * @return std::unique_ptr<QuicConnection> 新连接；报文不可接受（非 Initial、版本不支持等）
         *         时返回 nullptr。首包本身不在这里交付，调用方随后照常调 `handleDatagram`
         * @details 走过 Retry 之后有两处要换个来源：本端签发的标识就是 Retry 里给出去的那一条——客户端
         *          此后所有包都按它路由，自造一条新的会让这封重传的 Initial 认不回来；而参数里的原始目的
         *          标识要的是客户端第一个 Initial 里那个值，它由令牌恢复，不再取自此刻报文里的目的标识
         *          （§17.2.5.2 之后两者已经不同，RFC 9000 §18.2 认的是前者，Initial 的密钥认的是前者）。
         */
        [[nodiscard]] static std::unique_ptr<QuicConnection> accept(const Configuration &configuration, const Platform::SocketAddress &localAddress,
                                                                    const Platform::SocketAddress &peerAddress, std::span<const std::uint8_t> clientInitial,
                                                                    const std::optional<RetryContext> &retryContext = std::nullopt);

        /**
         * @brief 作客户端起一条新连接
         * @details 与 `accept` 相对的那一半：本端先出声。两条随机连接标识都在这里造好——本端签发的源标识
         *          仍是 `kSourceConnectionIdLength` 字节（短头不携带长度字段，收包侧要靠它定长），
         *          第一个 Initial 的目的标识由本端自造（RFC 9000 §7.2 建议至少 8 字节以免撞车），
         *          Initial 的密钥与参数里的 ODCID 都由它算出。
         * @param configuration 连接配置（`tlsContext` 须是客户端角色、且已装好信任锚的上下文）
         * @param localAddress 本端地址（随发的数据报由 socket 决定实际源地址，这里只作日志与后续路由用）
         * @param peerAddress 服务端地址
         * @param clientTlsSettings 这条连接的身份设置：SNI、证书校验名与要提供的 ALPN 列表
         * @return std::unique_ptr<QuicConnection> 起不来时返回空（配置不完整、随机数不可用、TLS 会话建不起来）；
         *         成功只表示状态机已就绪，还没发出任何字节——调用方随后调 `drive`/`flush` 才开始握手
         */
        [[nodiscard]] static std::unique_ptr<QuicConnection> connect(const Configuration &configuration, const Platform::SocketAddress &localAddress,
                                                                     const Platform::SocketAddress &peerAddress, const QuicClientTlsSettings &clientTlsSettings);

        /**
         * @brief 析构：释放 TLS 会话、流层与发送队列，不发任何帧也不向对端道别
         * @details 收尾一律走显式的 close / drive 路径：在这里阻塞等握手或发 CONNECTION_CLOSE
         *          会把 I/O 塞进析构，而析构可能发生在事件循环已经拆掉之后。因此析构只做内存回收，
         *          对端看到的是「这条连接不再有包」，由它自己的空闲超时判死（RFC 9000 §10.1）
         */
        ~QuicConnection();

        QuicConnection(const QuicConnection &)            = delete;
        QuicConnection &operator=(const QuicConnection &) = delete;

        /**
         * @brief 取本端连接标识（路由键：报文里的目的连接标识就是它）
         * @return std::string 连接标识的字节串
         */
        [[nodiscard]] const std::string &sourceConnectionId() const noexcept;

        /**
         * @brief 取对端地址文本，形如 "IP:Port"（IPv6 侧带方括号）
         * @return std::string 地址文本；本连接还没收到过任何带来源的报文时为空串
         * @details 与其它传输层的 `Connection::remoteAddress()` 同一形状、同一取值口径，因此 h1/h2/h3
         *          三条通道交给业务的来源地址不需要按协议分叉（见 HttpRequest::remoteAddress()）。
         * @note 服务端一侧读的是当前那份对端地址：QUIC 允许来源随 NAT 重绑而变化（§9.3，
         *       handleDatagram 会跟随更新），所以两次调用之间取值可能不同；客户端一侧只认配置里
         *       那个服务端地址（§9 的 MUST：陌生服务端地址的报文一律丢弃）。HTTP/3 会话按连接缓存
         *       一次，业务因此在一批请求里读到的是同一个来源，不会半批换 IP
         */
        [[nodiscard]] std::string remoteAddress() const;

        /**
         * @brief 取对端证书身份快照
         * @return 握手完成后读取；对端没出示证书或握手未完成时为空
         */
        [[nodiscard]] Core::TlsPeerIdentityPtr peerIdentity() const;

        /**
         * @brief 开一条本端发起的单向流并返回流号
         * @details HTTP/3 的控制流与两条 QPACK 流都是本端发起的单向流，写之前必须先开出来。
         * @return std::int64_t 新流号；连接已收口或对端的单向流额度用尽时为 -1
         */
        [[nodiscard]] std::int64_t openUnidirectionalStream();

        /**
         * @brief 开一条本端发起的双向流并返回流号
         * @details 出站 HTTP/3 一条请求一条双向流（RFC 9000 §1.3），这条路只有作客户端时才用得到：
         *          服务端一侧的请求流都是对端发起的。额度来自对端参数的 `initial_max_streams_bidi`，
         *          参数还没到手之前一条也开不出来（§4.6）
         * @return std::int64_t 新流号；连接已收口、对端参数未到或双向流额度用尽时为 -1
         */
        [[nodiscard]] std::int64_t openBidirectionalStream();

        /**
         * @brief 归还接收额度：把应用已经消费掉的字节数写回流量控制窗口
         * @param streamId 流号（必须是对端发起的流）
         * @param consumedByteCount 本次消费掉的字节数
         * @note 流级与连接级两本账都要还。漏还的后果很隐蔽：对端此后被流控卡住，而本端看不出任何
         *       异常——只是「数据不再来了」，正文一大就必现
         */
        void extendReceiveWindow(std::int64_t streamId, std::size_t consumedByteCount);

        /**
         * @brief 把一条收到的报文交给本连接处理，并把由此产生的待发字节写出去
         * @param peerAddress 来源地址，按值收：本协程惰性启动，参数要到首次恢复才被读，
         *                     按引用接调用方的临时量会在恢复之前失效
         * @param datagram 报文净字节，指向调用方的收包缓冲；调用方必须让它活到本协程完成，
         *                 本层不复制它
         * @return Core::Task<> 处理并写出完成
         */
        /**
         * @brief 收一条数据报
         * @param peerAddress 来源地址
         * @param datagram 数据报字节
         * @param ecnCodepoint 这条数据报的 IP ECN 字段；空表示本端读不到（规则见核心的同名参数）
         * @return 与不带这一格时同义
         */
        [[nodiscard]] Core::Task<> handleDatagram(const Platform::SocketAddress peerAddress, std::span<const std::uint8_t> datagram,
                                                  std::optional<std::uint8_t> ecnCodepoint = std::nullopt);

        /**
         * @brief 把待发字节写出去（ACK、握手、流数据都从这里走）
         * @return Core::Task<> 写完或出错退出（错误已记日志，连接随后会被收口）
         */
        [[nodiscard]] Core::Task<> flush();

        /**
         * @brief 下一个到期时刻（PTO、判丢定时器、空闲超时都靠它）
         * @return std::chrono::steady_clock::time_point 到期时刻；没有定时器时为 time_point::max()
         */
        [[nodiscard]] std::chrono::steady_clock::time_point nextExpiry() const noexcept;

        /**
         * @brief 处理到期定时器（由服务端的定时驱动调用）
         * @return Core::Task<> 处理完成
         */
        [[nodiscard]] Core::Task<> handleExpiry();

        /**
         * @brief 应用还在做事时替这条连接保活（把一条 PING 排进下一次出包）
         * @details 判据与「为什么不会把死连接保成僵尸」都写在 `QuicConnectionCore::requestKeepalive`。
         *          本层只多做一件事：让下一次 tick 的 flush 真的把这包带出去
         * @return true 欠下了一条探针，调用方应当接着刷这条连接的待发队列；false 什么都没做
         */
        bool requestKeepalive();

        /**
         * @brief 连接是否已收口（正常关闭、被重置或空闲超时）
         * @return true 已收口，服务端应把它摘出路由表
         */
        [[nodiscard]] bool isClosed() const noexcept;

        /**
         * @brief 握手是否已完成（1-RTT 密钥就位、对端身份已验）
         * @details 出站侧要靠它判断 `connect()` 能不能收场：状态机进入 Established 之后才能开流发数据。
         *          作服务端时这一判据由 `logHandshakeCompletionOnce()` 用同一处取值记日志，两型同源
         * @return true 已完成；连接已收口或还在握手中时为 false
         */
        [[nodiscard]] bool isHandshakeComplete() const noexcept;

        /**
         * @brief 协商出的 ALPN 协议名，握手完成前为空
         * @return std::string_view 出站侧要靠它确认对端真的愿意说 h3，而不是握手通了却谈错协议
         */
        [[nodiscard]] std::string_view selectedApplicationProtocol() const noexcept;

        /**
         * @brief 「有协程正拿着本连接」的记账守卫
         *
         * @details 收报文路径与定时循环都会 `co_await` 本连接的方法（handleDatagram / flush /
         *          handleExpiry 都可能在等网络时挂起）。挂起期间另一条路径可能把它判成「已收口」
         *          并摘除销毁——恢复后手里那份引用与迭代器就是悬垂的。持有守卫的整个区间内，
         *          服务端不得把它摘掉（见 QuicServer::reapClosedConnections()）。
         * @note 只归本连接所属的事件循环线程使用（计数不是原子量，两条路径都在该线程上）
         */
        class ActivityGuard
        {
        public:
            /**
             * @brief 记账 +1
             * @param connection 被记账的连接，其寿命必须覆盖本守卫
             */
            explicit ActivityGuard(QuicConnection &connection) noexcept : m_connection(&connection)
            {
                ++m_connection->m_activityCount;
            }

            /**
             * @brief 记账 -1
             */
            ~ActivityGuard()
            {
                --m_connection->m_activityCount;
            }

            ActivityGuard(const ActivityGuard &)            = delete;
            ActivityGuard &operator=(const ActivityGuard &) = delete;

        private:
            QuicConnection *m_connection{nullptr}; ///< 被记账的连接（非拥有）
        };

        /**
         * @brief 当前是否有协程正持有本连接（守卫计数不为零）
         * @return true 有在途动作，摘除必须推迟到它结束
         */
        [[nodiscard]] bool hasActivity() const noexcept
        {
            return m_activityCount != 0;
        }

        /**
         * @brief 从外部请求收口（例如会话层判定不可用时）
         * @details 只置标志：后续 handleDatagram()/flush() 不再产出，服务端的清理循环随后摘除本连接
         */
        void requestClose() noexcept;

        /**
         * @brief 带着原因收口：发一个 CONNECTION_CLOSE 再停手（RFC 9000 §10.2）
         * @details 与 `requestClose()` 的区别就是那一个报文：只置标志的话对端什么都收不到，
         *          只能等自己的空闲超时才发现连接已经没了。本方法把收口报文交给状态机排队，
         *          并当场刷出去（此刻还在所属循环上，能写字节的窗口就只有现在），因此调用之后
         *          本连接即视为已收口，服务端可以安全摘除。
         * @param errorCode 写进 CONNECTION_CLOSE 的错误码（应用协议错误取 0x100 以上；正常收口用 0）
         * @param reasonPhrase 供人读的收口原因（仅进日志与本端记录，线上是原样字节）
         * @return Core::Task<> 报文已交给发送口（发送失败也已记日志）后完成
         */
        [[nodiscard]] Core::Task<> closeNow(std::uint64_t errorCode, std::string_view reasonPhrase);

        /**
         * @brief 在一条流上排队一段待发数据（应用层用）
         * @param streamId 目标流号
         * @param data 数据；被收下的部分拷进待发队列，没被收下的仍归调用方
         * @param endStream 发完是否收尾这条流
         * @return std::size_t 被收下的字节数。小于 `data.size()` 即该流的待发队列到了上界
         *         （`QuicStreamLayer::kMaximumPendingSendByteCount`）或这条流已不可写：
         *         调用方必须留住余下的字节等 `onSendSpaceAvailable` 后再交，直接丢弃就是截断响应
         */
        std::size_t queueStreamData(std::int64_t streamId, std::span<const std::uint8_t> data, bool endStream);

        /**
         * @brief 收口一条流：本端不再发、也请对端别再发（RFC 9000 §3.5）
         * @details 双向流的两头是各管各的：只丢本端队列的话对端什么也收不到，只能干等。这里一次
         *          把 RESET_STREAM 与 STOP_SENDING 都排上，方向不合法的那一头由流层自己跳过。
         *          排完不刷：调用方所在的收报文路径与定时循环都会顺手 flush，这里再等一次反而把
         *          非协程的调用方挡在门外。
         * @param streamId 流号
         * @param applicationErrorCode 应用协议的错误码（HTTP/3 取 RFC 9114 §8.1 那一档）
         */
        void abortStream(std::int64_t streamId, std::uint64_t applicationErrorCode);

        /**
         * @brief 是否攒下了还没刷出去的字节
         * @return true 表示有待发字节等着 flush
         * @note 收报文那条路会顺手 flush，但业务协程可能在收报文路径之外写下响应（例如先 await
         *       了一个定时器或一次磁盘写）：那时没人替它刷，响应会一直躺在待发队列里等某个定时器
         *       把它想起来。服务端的定时循环据此补一刀
         */
        [[nodiscard]] bool needsFlush() const noexcept;

    private:
        /**
         * @brief 私有构造：只有 accept() 能建
         * @param configuration 连接配置
         */
        explicit QuicConnection(Configuration configuration);

        /// @return 自本连接建立起的微秒数，状态机要的那个时刻
        [[nodiscard]] std::chrono::microseconds currentTime() const noexcept;

        /**
         * @brief 把「这条路径的对端地址」记进表里（已在表里就挪到最新一格）
         * @details 表按来源地址记条目，键是 `Core::InetAddress::canonicalBytes()` 折出来的路径标识——
         *          状态机对地址不透明，产出的数据报只带标识，外壳靠这张表把它换回地址（§9.3）
         * @param pathKey 路径标识
         * @param address 该路径对应的对端地址
         */
        void rememberPathAddress(const QuicPathKey &pathKey, const Platform::SocketAddress &address);

        /// @return 路径标识对应的对端地址（拷一份返回：发送要 await，期间别的任务可能往表里加条目）；
        ///         标识是留空那一档（单路径）时就是本连接记着的对端地址；查不到为空
        [[nodiscard]] std::optional<Platform::SocketAddress> targetAddressFor(const QuicPathKey &pathKey) const;

        /// @return 路径标识对应的地址文本，供日志用；查不到时给一句固定的说明
        [[nodiscard]] std::string pathAddressText(const QuicPathKey &pathKey) const;

        /**
         * @brief 把核心的三条通知（标识签发/撤回、路径验证成败）接回本连接
         * @details 接线要等连接对象存在（回调要指回它），所以不能写在 `accept` 的配置填充段里；
         *          从中剥出来也是让 `accept` 那条主线（解报文 → 填配置 → 建状态机）读得完
         * @param coreConfiguration 待建状态机的配置，本函数就地补上各条回调
         */
        void wireCoreNotifications(QuicConnectionCoreConfiguration &coreConfiguration);

        /// 把状态机攒下的流交付与流收口挨个转交给配置里的回调
        void pumpStreamCallbacks();

        /**
         * @brief 把一轮攒出的报文交出去：配了批次出口就整批交，没配就逐条发
         * @details 两条出口的返回值口径一致（「是不是每条都发出去了」），调用方据此决定要不要收口。
         *          分窗、计数与「没发完就从下一条重交」都留在批次出口自己的封装里，本层不再重复。
         * @param outboundBatch 本轮从状态机待发队列掏出的报文，必须活到本方法 await 结束
         * @return Core::Task<bool> 全部发出为真，有一条没出去为假
         */
        [[nodiscard]] Core::Task<bool> sendOutboundBatch(const std::vector<OutboundDatagram> &outboundBatch);

        /**
         * @brief 握手完成时记一条日志（带协商出的 ALPN），一条连接只记一次
         * @details 状态机不碰日志——它要能在没有输出的条件下于内存里跑完，这条观测因此留在外壳这一侧
         */
        void logHandshakeCompletionOnce();

        /**
         * @brief 把「对端打断了这个请求流」告诉配置里的通知方
         * @param streamId 流号（只有请求流——流号低两位为 0——才转交，其余流静默忽略）
         * @param applicationErrorCode 对端给的应用层错误码
         * @param isResetByPeer true 是 RESET_STREAM，false 是 STOP_SENDING
         */
        void notifyPeerStreamClosed(std::int64_t streamId, std::uint64_t applicationErrorCode, bool isResetByPeer);

        Configuration                       m_configuration;      ///< 服务端共享的那几项
        std::unique_ptr<QuicConnectionCore> m_core{};             ///< 协议状态机，本连接唯一一份
        std::string                         m_sourceConnectionId; ///< 本端连接标识（路由键）
        Platform::SocketAddress             m_peerAddress{};      ///< 对端地址（当前发包目标；单路径与默认目标）
        Platform::SocketAddress             m_localAddress{};     ///< 本端地址
        /// 来源地址表：路径标识 → 对端地址。迁移期一个批次里可能同时装着两个目标（§9.3.3 的旧路径
        /// 复验），所以地址不只有「当前那个」。上界比状态机的在册路径数（至多 3 条）多一倍余量
        std::vector<std::pair<QuicPathKey, Platform::SocketAddress>> m_pathAddresses{};
        /// 来源地址变了要不要跟：服务端要跟（§9.3，报文最终由状态机按最高非探测包决定发往哪），
        /// 客户端不跟（§9 的 MUST：客户端收到陌生服务端地址的报文一律丢弃）
        bool                                  m_followsPeerAddressOnReceive{false};
        std::chrono::steady_clock::time_point m_timeOrigin{};             ///< 时刻换算的基准，协议侧只看相对量
        int                                   m_activityCount{0};         ///< 正持有本连接的协程数，见 ActivityGuard
        bool                                  m_isClosed{false};          ///< 本地判定的收口标志（致命写失败这类路径）
        bool                                  m_isFlushing{false};        ///< 是否已有 flush 在写这条连接
        bool                                  m_hasFlushRequest{false};   ///< flush 进行中又有人要求写：让在跑的那轮末再转一圈
        bool                                  m_needsFlush{false};        ///< 攒下了还没刷出去的字节
        bool                                  m_isHandshakeLogged{false}; ///< 「握手完成」那条日志是否已记，见 logHandshakeCompletionOnce()
    };
} // namespace AsynGyanis::Net
