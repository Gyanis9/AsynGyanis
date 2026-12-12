/**
 * @file Http3Session.h
 * @brief 一条 QUIC 连接上的 HTTP/3 会话：接上自研的 HTTP/3 连接层，把 h3 请求映射到既有 HTTP 层
 * @author Gyanis
 * @date 2026-09-15
 * @version 1.0.0
 * @copyright Copyright (c) . All rights reserved.
 */

#pragma once

#include "AsynGyanisExport.h"

#include "Core/Coroutine/Cancelable.h"
#include "Core/Coroutine/Task.h"
#include "Core/Tls/TlsPeerIdentity.h"
#include "Net/Http/Message/HttpMemoryBudget.h"
#include "Net/Http/Message/HttpParserLimits.h"
#include "Net/Http/Message/HttpRequest.h"
#include "Net/Http/Message/HttpRequestBody.h"
#include "Net/Http/Message/HttpRequestId.h"
#include "Net/Http/Message/HttpResponse.h"
#include "Net/Http/Config/HttpServerLimits.h"
#include "Net/Http/Server/HttpServerStats.h"
#include "Net/Http/Message/HttpStreamBody.h"
#include "Net/Http3/Http3Connection.h"
#include "Net/Http3/Http3Error.h"
#include "Net/WebSocket/WebSocketHandshake.h"
#include "Net/WebSocket/WebSocketPeer.h"

#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace AsynGyanis::Core
{
    class EventLoop;
} // namespace AsynGyanis::Core

namespace AsynGyanis::Net
{
    class Router;
    class Http3Connection;

    /**
     * @brief 一条 QUIC 连接上的 HTTP/3 会话
     *
     * @details 与 HTTP/2 侧 `Http2Session` 的位置对应：都是「一条连接上的多路复用」，区别只是多路的
     *          载体从 TCP 帧换成了 QUIC 流。h3 这一层里，帧的组装与拆分、QPACK 的编解码都由本仓库的
     *          `Http3Connection` 负责，本类把它的通知接成业务：把收全的请求交给既有 `Router`——
     *          业务处理器与 h1/h2 完全同一份，不需要为 h3 另写一套。
     *
     * @note 控制流与 QPACK 编解码流都是本端发起的单向流：连接层在构造时就开出这三条流、发掉
     *       SETTINGS 并接上 QPACK 两侧（RFC 9114 §6.2.1），流号由传输层给（`StreamOpener`），本类不碰。
     * @warning 线程契约与连接一致：本对象只在其所属事件循环线程上使用。
     */
    class ASYN_NET_API Http3Session
    {
    public:
        /// 开一条本端发起的单向流并返回流号（由 QuicConnection 提供；失败返回 -1）
        using StreamOpener = std::function<std::int64_t()>;

        /// 待发流数据的出口（由 QuicConnection 提供，内部就是 queueStreamData）。
        /// 返回被接收的字节数，签名必须与 `Http3Connection::StreamWriter` 一致，否则传给连接层时编不过
        using StreamWriter = std::function<std::size_t(std::int64_t streamId, std::span<const std::uint8_t> data, bool endStream)>;

        /// 把已消费的字节归还给 QUIC 的接收窗口（参数：流号、本次可再收的字节数）
        using StreamCrediter = std::function<void(std::int64_t streamId, std::size_t consumedByteCount)>;

        /// 收口一条流：本端不再发、也请对端别再发（参数：流号、RFC 9114 §8.1 那一档的应用错误码）
        using StreamAborter = std::function<void(std::int64_t streamId, std::uint64_t applicationErrorCode)>;

        /// 对端地址文本的出口（"IP:Port"，给不出来源时回空串）：由承载层从那条 QUIC 连接上读
        using PeerAddressProvider = std::function<std::string()>;

        /// 时限判定用的时刻：与承载层节拍循环同一个时钟（steady_clock），用例因此能精确复现「过点」
        using Deadline = std::chrono::steady_clock::time_point;

        /**
         * @brief 一条正在流式写出响应的流（startChunkedResponse + writeChunk 那条路）
         * @details 用 shared_ptr 持有而不是像请求记录那样放进 map 里值语义保存：生产者手里那份必须活过
         *          map 条目——流被 dropRequest 摘掉之后，生产者醒来读到的是 isStreamClosed，而不是
         *          指向已释放记录的悬空指针。这几个布尔因此是生产者唯一的「外界状态」。
         * @note 正文是一段一段推给连接层的，本结构只记「响应头上线没有、写完没有、流还在不在」；
         *       还挂在连接层里没交出去的字节由 `Http3Connection::pendingOutputByteCount` 给出
         */
        struct StreamingResponse
        {
            bool                    isHeadSent{false};     ///< 响应头是否已提交
            bool                    isFinished{false};     ///< 处理器已写完（正文到此为止，收尾字节已交出）
            bool                    isStreamClosed{false}; ///< 承载侧的流已关闭：生产者据此收手，不再等下一次唤醒
            std::coroutine_handle<> spaceWaiter{};         ///< 生产者等缓冲排空时挂在这里
        };

        /**
         * @brief 建立一个 HTTP/3 服务端会话
         * @param opener 单向流的开流口
         * @param writer 流数据出口
         * @param crediter 接收窗口的归还口（可空：为空时不归还，正文一大就会把接收窗口用光）
         * @param metrics 统计采集端；传空指针表示本会话不采集统计
         * @param memoryBudget 进程级内存预算；有它时缓冲的请求正文按字节占全局额度，传空指针表示不做全局占用（仍受单请求上限约束）
         * @param requestIdGenerator request-id 生成器；传空指针表示本会话不为请求落定 request-id
         *        （与 h1/h2 同一取舍：id 由服务器持有、按 shared_ptr 共享，前缀标识服务器实例）
         * @param aborter 收口一条流的出口（可空：为空时本会话只丢掉自己的记账，对端收不到任何信号，
         *        只能等那条流随连接一起没掉。GOAWAY 之后拒收与越界请求回完响应后的「别再发了」都靠它落实）
         * @param peerAddressProvider 对端地址文本的出口（可空：为空时业务读到的 `HttpRequest::remoteAddress()`
         *        是空串）。本会话没有套接字可问——h3 的字节走的是承载层的 UDP 通道，来源只有那条 QUIC
         *        连接认得，因此由 QuicServer 在建会话时把它交下来。取值只在首次需要时问一次并缓存
         * @param localSettings 本端在 SETTINGS 里公布的能力（QPACK 动态表容量与阻塞流数、可收的头段上限、
         *        单帧上限、要不要支持 RFC 9220 的扩展 CONNECT）。默认值即此前唯一可能的那一份；
         *        服务端一侧此前没法交进来，本文件的构造里原样转交给连接层（客户端侧一直是这么给的）
         * @note 构造里就把 HTTP/3 连接层建起来：三条本端单向流、SETTINGS 与 QPACK 两侧都在那时接上。
         *       开流失败只记日志并让会话保持不可用（`isUsable()` 为假），不抛异常：
         *       一条连接建不起 h3 不该把服务端拖垮
         * @note 采集口径与 h1/h2 对齐：请求数与 413/协议性拒绝计入，响应按状态码类计数并落耗时直方图，
         *        被对端 RESET_STREAM 取消的流计入「单流取消」。三条派发路径都算账：普通请求、
         *        流式正文路由的请求（头部收齐即派发，与 h1/h2 同一时刻计入）、RFC 9220 的隧道
         *        （以 2xx 应答，那条响应同样落账）。耗时的起点是「本会话收下这条请求」的那一刻：
         *        普通路径在收齐并交付业务时取戳，流式路径在头部收齐、派发协程建立时取戳——
         *        与 h2 的 `requestReceivedTime` 同一相对位置，不含传输层的排队与重传
         */
        Http3Session(StreamOpener opener, StreamWriter writer, StreamCrediter crediter = {}, std::shared_ptr<HttpMetricsCollector> metrics = nullptr,
                     std::shared_ptr<HttpMemoryBudget> memoryBudget = nullptr, std::shared_ptr<HttpRequestIdGenerator> requestIdGenerator = nullptr, StreamAborter aborter = {},
                     PeerAddressProvider peerAddressProvider = {}, Http3Connection::LocalSettings localSettings = {});

        /**
         * @brief 析构会话：连接层与它持有的 QPACK 两侧动态表随本类一并释放
         * @note 声明在这里、定义在 .cpp：连接层只做了前向声明，析构要见到完整类型才能销毁那个 unique_ptr
         * @note 仍挂着的隧道对端先标记关闭再随记录释放：集线器的写协程可能还持着一份共享所有权，
         *       对端若仍可写，会经帧发送回调回写已经销毁的本会话
         */
        ~Http3Session();

        // 禁拷贝：本类持有各流的派发协程与隧道对端对象，复制一份会让两条副本抢同一条 QUIC 流的字节
        Http3Session(const Http3Session &) = delete;

        Http3Session &operator=(const Http3Session &) = delete;

        /**
         * @brief 接上路由器：收全的请求按 h1/h2 同一套路由与处理器派发
         * @param router 路由器；必须活得比本会话久（由服务端持有，本类只存指针）
         * @note 不接路由器时会话照常收发，但请求会得到 503（明确失败，不静默丢弃）
         */
        void attachRouter(Router &router) noexcept;

        /**
         * @brief 设置请求解析上限（正文总量上限等），与 h1/h2 同一套配置
         * @param limits 解析上限；不设置时用 HttpParserLimits 的默认值
         * @note 必须在收到第一个请求之前设置（服务端在装配会话时调用）
         */
        void setParserLimits(HttpParserLimits limits) noexcept;

        /**
         * @brief 设置连接级限额（单连接请求条数上限、收请求的时限），与 h1/h2 同一份配置
         * @param limits 限额快照；传空指针表示不设（本会话不因请求条数收口，也不按读时限收口）
         * @note 达到请求条数上限后的处置与 h1/h2 不同处只在承载：这里发 GOAWAY 让对端换连接，
         *       在途请求做完后由承载层收掉这条连接
         */
        void setServerLimits(std::shared_ptr<const HttpServerLimits> limits) noexcept;

        /**
         * @brief 交入承载本会话的事件循环
         * @details h3 会话没有套接字，拿不到循环也就挂不了 receiveFor() 的超时定时器。承载层在
         *          建会话时把 QuicServer 所属循环交进来，h3 的 WebSocketPeer 才能与 h1/h2 同解。
         * @param loop 承载层的事件循环；必须在建立 WebSocket 隧道之前设置
         */
        void setEventLoop(Core::EventLoop &loop) noexcept;

        /**
         * @brief 交入承载连接的对端证书身份快照
         * @param identity 握手完成后的快照；单向 TLS 或没有证书时为空
         * @details QUIC 的 TLS 在连接层，h3 会话没有 SSL 对象可问；承载层把这份值交进来，
         *          各条请求在派发前共享同一个 shared_ptr。
         */
        void setTlsPeerIdentity(Core::TlsPeerIdentityPtr identity) noexcept;

        /**
         * @brief 按时限收口「收不全」的请求：一段时段内没有新字节的流不再等下去
         * @details 由承载层的节拍循环按拍调用（h3 会话没有套接字可等，也没有自己的定时器）。
         *          h1/h2 撞到这个时限是掐掉整条连接，这里只处置那一条流（RESET_STREAM +
         *          STOP_SENDING）：多路复用是 h3 的常态，一条慢客户端不该连坐其它请求。
         *          处理器相位刻意不判：隧道本就该长期挂着，只按心跳时限收口，见
         *          expireStaleWebSocketTunnels()。
         * @param now 本拍时刻（由调用方注入，用例据此精确复现「过点」）
         */
        void expireStaleRequests(Deadline now);

        /**
         * @brief 是否「已通告排空且手上没活」：承载层据此可以收掉这条连接
         * @details 两个条件都要——只看过 GOAWAY 但还有请求在跑就收，等于把在途响应丢掉
         * @return true 已发过排空通告且 hasOutstandingWork() 归零，承载层可以收掉这条连接
         */
        [[nodiscard]] bool isDrainedAndFinished() const noexcept;

        /**
         * @brief 会话是否可用（三条本端单向流都开出来了）
         * @return true 可用
         */
        [[nodiscard]] bool isUsable() const noexcept;

        /**
         * @brief 会话是否已作废
         * @return true 已作废（HTTP/3 连接层判定协议错误），此后唯一合法的动作是销毁
         */
        [[nodiscard]] bool isBroken() const noexcept;

        /**
         * @brief 把对端在一条流上送来的字节交给 HTTP/3 层
         * @param streamId 流号
         * @param data 本段字节
         * @param isEndStream 对端在这段之后收尾
         * @note 除 DATA 载荷之外的接收额度由连接层就地归还；DATA 载荷的额度归本会话按流式与否决定
         */
        void onStreamData(std::int64_t streamId, std::span<const std::uint8_t> data, bool isEndStream);

        /**
         * @brief 把 HTTP/3 层攒下的待发字节交给传输层
         * @note 也是「传输层腾出了地方」的续交入口：承载层在待发队列被排空后回调它。
         *       对端只回窗口更新、不发数据时不会触发任何接收回调，缺这一笔就是丢唤醒——
         *       因队列到上界而留在连接层的那段字节一直等不到续交，挂在背压闸门上的生产者也随之睡过去
         */
        void flushPendingStreamData();

        /**
         * @brief 跑完排队中的请求（含路由与业务处理器）并把响应与攒下的字节发出去
         * @details 路由与业务处理器是协程（可能去等磁盘、等上游），而连接层的通知是同步的，
         *          因此「收全请求」与「派发业务」拆成两步：同步回调只入队，本协程再逐个 co_await。
         *          传输层每处理完一条报文调一次即可。
         * @return Core::Task<> 派发与发送完成
         */
        [[nodiscard]] Core::Task<> pump();

        /**
         * @brief 开始优雅收口：向对端发 GOAWAY，此后不再受理新请求流
         * @details 与 h2 侧的 `onGracefulShutdownRequested()` 同一职责：关停路径上给协议层最后一次
         *          「告诉对端」的机会，随后 `hasOutstandingWork()` 归零或期限到点再由承载层收连接。
         *          已经受理的请求照常处理完——通告值取的正是「最后一条已受理流之后的下一条流号」。
         * @return true 已把通告（或此前已发过）排进待发字节；false 连接层不可用，本会话发不出东西
         */
        bool beginGracefulShutdown();

        /**
         * @brief 这条连接上是否还有没做完的事（收集中的请求、待派发、流式正文、流式响应、隧道）
         * @details 收口时按它决定「这条连接可以关了吗」；一条都不剩才算空闲
         * @return true 还有任意一类未完成的活；false 才是可以收连接的空闲态
         */
        [[nodiscard]] bool hasOutstandingWork() const noexcept;

        /**
         * @brief 是否还有「挂着产出时限」的流：承载层据此决定要不要替这条连接保活
         * @details 谓词刻意不是 `hasOutstandingWork()`：处理器永久卡住时后者一直为真，保活就会把连接
         *          续成僵尸，而今天「卡住的 h3 处理器最终由 QUIC 空闲超时收掉」正是清理链在用的机制。
         *          产出时限这张表是自限的——时限一响条目就摘（`clearProduceDeadline` / `dropRequest`），
         *          于是保活自然停，空闲超时接着把连接收掉。详见 `QuicConnectionCore::requestKeepalive`
         * @return true 至少一条流还在产出预算里
         */
        [[nodiscard]] bool hasArmedProduceDeadlines() const noexcept;

        /**
         * @brief 承载连接已经没了：收掉本会话所有还没答完的流，并叫醒挂在上面的业务协程
         * @details 传输层按空闲上限收口时不逐条流发 RESET/STOP，本会话拿不到「这条流结束」的信号。
         *          缺这一步，挂在 `readNext()` / `receive()` 上的协程帧会随会话一起被销毁，等待之后的
         *          收尾永不执行；而已把恢复动作投回循环的在途等待（如外置到工作线程的响应压缩）会指向
         *          已释放的帧。唤醒只交一次；承载层每拍重复调用，用于收敛那些等业务跑完才能摘的记录
         */
        void abandonPendingStreams();

        // ---- 以下几项由 .cpp 里接连接层回调的转交（只收平类型，连接层的结构不外泄）----

        /**
         * @brief 记下一个请求头
         * @param streamId 流号
         * @param name 头名（HTTP/3 里一律小写）
         * @param value 头值
         * @param isTrailers 该字段来自尾段：另落一档（见 HttpRequest::addTrailerField），不并入头部
         */
        void addRequestHeader(std::int64_t streamId, std::string name, std::string value, bool isTrailers);

        /**
         * @brief 落一条尾段字段到那条流还活着的请求记录上
         * @details 两条可能的落点：非流式路径的记录还在 @c m_incomingRequests（要等 END_STREAM 才派发），
         *          流式路径的记录已搬进 @c m_streamingRequests。两处都没有就说明这条流已经派发或已被丢掉，
         *          原样忽略——不能用 operator[] 去补，那会给一条已经没有请求对象的流留下一条空记录。
         *          两条落点都记同一份头部预算（计数随记录一起搬家）；差别只在处置——未派发的置 431，
         *          已派发的请求回不出 431，只把越限字段拦下（WARN 每条流一次）。
         * @param streamId 流号
         * @param name 字段名（QPACK 解出来就是小写）
         * @param value 字段值
         */
        void addTrailerFieldToStream(std::int64_t streamId, std::string_view name, std::string_view value);

        /**
         * @brief 记下一段请求正文
         * @param streamId 流号
         * @param data 本段字节
         */
        void addRequestBody(std::int64_t streamId, std::span<const std::uint8_t> data);

        /**
         * @brief 一条流上的请求收全：整理成 HttpRequest 后排队等派发
         * @param streamId 流号
         */
        void finishRequest(std::int64_t streamId);

        /**
         * @brief 一条流还没答完就死了：按「谁判的」分别落账
         * @details 只把「还没答完」的算进来——响应早已发完、事后被重置的流不该记
         *          （与 h2 同一判据：那边只在响应发不出去、原因是流被取消时计数）。分开落账的理由：
         *          `streamCancelledCount` 的口径写死是对端取消（RESET_STREAM/STOP_SENDING），
         *          而本端按规则判死的流是「对端的报文不合规」，那一份属 `badRequestCount`
         *          （见 HttpServerStats 的请求计数口径：被协议层挡在业务之外的只进那一笔）。
         *          本端排空期拒掉的新请求两本都不进——那既不是对端的错，也不是坏报文，
         *          与 h2 侧「全局预算用尽不计入 badRequestCount」同一条口径
         * @param streamId 死掉的流
         * @param errorCode 本端判死时命中的那条规则的码；对端打断时是 H3_REQUEST_CANCELLED
         * @param isDecidedByPeer true 是对端复位/叫停，false 是本端判死
         */
        void noteStreamAbortedBeforeAnswer(std::int64_t streamId, Http3ErrorCode errorCode, bool isDecidedByPeer) noexcept;

        /**
         * @brief 把一条流的收口信号交给传输层：本端不再发、也请对端别再发
         * @details 错误码原样写进 RESET_STREAM 与 STOP_SENDING；两个方向各由流层自己判断该不该发
         *          （FIN 已经上线的那一头不必复位，本端只能收的那一头不必请对端停发）。没接这个
         *          口子时只丢本端记账——对端一个字节也收不到，只能等那条流随连接一起没掉
         * @param streamId 要收口的流
         * @param errorCode 写进帧里的错误码（RFC 9114 §8.1 那一档）
         */
        void abortRequestStream(std::int64_t streamId, Http3ErrorCode errorCode);

        /**
         * @brief 下一次「该有进展」的时刻：从此刻按 readTimeout 往后推
         * @return Deadline 没设限额、或时限为 0（表示关闭这项保护）时给时钟上限，即永不过点
         */
        [[nodiscard]] Deadline nextRequestDeadline() const noexcept;

        /**
         * @brief 下一次「该有产出进展」的时刻：从此刻按 writeTimeout 往后推
         * @details 与 nextRequestDeadline() 分开是因为两段预算管的方向相反：那一段管「请求字节还在不
         *          来」，这一段管「响应字节出不去、或处理器不回来」。h1/h2 由连接的空闲截止时间同时
         *          罩着这两头（读刷 readTimeout、写与派发前刷 writeTimeout），h3 没有套接字可等，
         *          只能按流各挂一份再由节拍循环落实
         * @return Deadline 没设限额、或时限为 0（表示关闭这项保护）时给时钟上限，即永不过点
         */
        [[nodiscard]] Deadline nextProduceDeadline() const noexcept;

        /**
         * @brief 给一条开始产出的流挂上产出预算的截止点
         * @param streamId 承载这条响应的流
         */
        void armProduceDeadline(std::int64_t streamId) noexcept;

        /**
         * @brief 产出有了进展（头上线、或正文被连接层接走）时把截止点往后推
         * @details 只在表里已经有这条流时才推：没挂表的就是没开这项保护，不必为它建条目。慢消费者
         *          那一头靠这一句活得久——只要字节真的在出门，就不该被当成停摆
         * @param streamId 承载这条响应的流
         */
        void refreshProduceDeadline(std::int64_t streamId) noexcept;

        /**
         * @brief 撤下一条流的产出预算记账（响应交完，或这条流已经没了）
         * @param streamId 承载这条响应的流
         */
        void clearProduceDeadline(std::int64_t streamId) noexcept;

        /**
         * @brief 这条流是否已被产出预算收口：取一次即清，因此每趟只判一次
         * @param streamId 承载这条响应的流
         * @return true 处理器回来时这条流已复位，响应不再写出
         */
        bool consumeProduceBudgetCut(std::int64_t streamId) noexcept;

        /**
         * @brief 丢掉一条流上尚未收全的请求（流被重置或关闭）
         * @param streamId 流号
         */
        void dropRequest(std::int64_t streamId);

        /**
         * @brief 承载层通知：对端取消了一条流（RESET_STREAM 或 STOP_SENDING）
         *
         * @details HTTP/3 连接层自己看不到 QUIC 层的重置信号，只有被明确告知才会释放该流的状态；少了这一路，
         *          「对端取消一条已发正文的 POST」会让请求缓冲、流式等待者与隧道记录永久驻留
         *          （传输层归还的 MAX_STREAMS 额度还允许对端反复重来）。
         * @param streamId 被对端取消的流
         * @param applicationErrorCode 对端那一帧里的应用层错误码，随记录一起留到回收那一刻
         * @param isResetByPeer true 是 RESET_STREAM（对端不再发），false 是 STOP_SENDING（对端不再收）
         * @note 本函数只记下这三个值：它由传输层的流回调调用，而回调期间动连接层、唤醒业务协程都属
         *       「回调期间重入」；真正的回收在下一个安全点 pump() 里做（见 drainPeerCancelledStreams）
         */
        void cancelStreamByPeer(std::int64_t streamId, std::uint64_t applicationErrorCode, bool isResetByPeer);

        /**
         * @brief 头收齐时判一下：命中流式正文路由就提前派发（正文边收边交，不等整份收齐）
         * @param streamId 流号
         * @note 由 .cpp 里「头块收齐」的通知转交：那时方法/路径已可判，正文还在路上
         */
        void beginStreamingRequestIfMatched(std::int64_t streamId);

    private:
        /// HTTP/3 请求在 HttpRequest 里记下的版本号（业务读 httpVersion() 时与 h1/h2 同口径）
        static constexpr const char *kHttp3RequestVersion = "HTTP/3";

        /**
         * @brief 一条流被本端拒收的原因：至多一种，先记下的那条赢（与 h2 的 Http2Session::Rejection 同形）
         * @details 「哪种越限回哪个状态码」此前散在两个结构体的八个布尔与读侧三条 if-else 链里，
         *          加一道闸门就得同时改对置位侧与链上的每一格。收成一个值后映射只剩一处分支，
         *          而且 ReadyRequest 与 IncomingRequest 之间交接的是一个值而不是四个字段。
         */
        enum class Rejection
        {
            None,               ///< 没有拒收结论：正常派发
            HeaderListTooLarge, ///< 条数、单名/单值长度或整块净字节越过上限：回 431
            UriTooLong,         ///< :path 长度越过请求目标上限：回 414
            BodyTooLarge,       ///< 正文总量越过 maximumBodySize：此后 DATA 一律丢弃，回 413
            BudgetExceeded,     ///< 正文超出全局在途预算：此后 DATA 一律丢弃，回 503（额度随记录析构归还）
        };

        /**
         * @brief 正在接收的一条请求
         * @details 头部、正文与两把上限计数都攒在这里，等 END_STREAM 才整理成 ReadyRequest 排队派发；
         *          流式正文路由会在头部收齐时就把记录搬去 StreamingRequest，因此本结构只覆盖「整份收齐
         *          再派发」那条路。
         * @note rejection 一旦置位就不再改写（先到的那条赢）：同一条流可能同时越过两把尺，而响应只能
         *       有一个状态码，按先命中的规则回才可复现。
         */
        struct IncomingRequest
        {
            HttpRequest request;   ///< 逐步填好的请求（头部在收头时写入）
            std::string method;    ///< :method 原文
            std::string path;      ///< :path 原文
            std::string authority; ///< :authority 原文
            /// :protocol 的归属三档（判定住在 classifyExtendedConnect，与 h2 同一出处）
            ExtendedConnectKind extendedConnect{ExtendedConnectKind::NotExtended};
            std::string         body;                 ///< 正文（非流式路径：整段收齐后才派发；流式路径不从这里走）
            bool                hasHostHeader{false}; ///< 对端是否显式给了 host 头

            /// 这一条流被本端拒收的是哪一种：至多一种，先记下的那条赢
            Rejection rejection{Rejection::None};

            /**
             * @brief 这条流是否已有一条拒收结论（哪一种都算）
             * @return true rejection 不是 None
             */
            [[nodiscard]] bool hasRejection() const noexcept
            {
                return rejection != Rejection::None;
            }

            /**
             * @brief 记下第一条拒收结论，已有结论时不覆盖
             * @param verdict 越限的那一种
             * @return true 本次置位生效；false 表示这条流早就有一条结论了
             */
            [[nodiscard]] bool rejectWith(const Rejection verdict) noexcept
            {
                if (rejection != Rejection::None)
                {
                    return false;
                }
                rejection = verdict;
                return true;
            }

            /// 本条流已缓冲正文占用的全局额度：随记录一起析构即归还
            HttpMemoryBudget::Reservation bodyBudget;

            /// 以下两项的口径与 h1 的 HttpParserLimits 一致：越限即把 rejection 记成 431/414 那一类
            std::size_t headerFieldCount{0};     ///< 已收到的头字段条数
            std::size_t headerBlockByteCount{0}; ///< 头块净字节（只算名与值的长度，不含帧头）

            /// 下一次「该有进展」的时刻：每收到一段请求就按 readTimeout 往后推，过点即收口这条流
            Deadline deadline{std::chrono::steady_clock::now()};
        };

        /**
         * @brief 给一条还在收的请求记一条字段的头部预算，越限就置位
         * @details 条数、单名/单值长度、整块净字节与 h1/h2 同口径；尾段字段同样计入
         *          （@c HttpParserLimits::maximumHeaderCount 的注释就是这么写的）。头段与尾段共用
         *          这一份判定，免得两条路各自漂移。越限只置位、让请求收完，服务阶段统一回 431——
         *          中途断开的话对端只看到「连接没了」，拿不到「头部太大」这个结论。
         * @param incoming 该流正在收的记录，计数器与置位都落在它身上
         * @param name 字段名
         * @param value 字段值
         */
        void accountHeaderFieldBudget(IncomingRequest &incoming, std::string_view name, std::string_view value);

        /**
         * @brief 头部预算的四条判定（累计条数、单名长、单值长、整块净字节），三处记账共用这一份
         * @param fieldCount 含本次的累计条数
         * @param blockByteCount 含本次的累计净字节
         * @param name 本次字段名
         * @param value 本次字段值
         * @return true 本次越过任一上限
         */
        [[nodiscard]] bool exceedsHeaderFieldBudget(std::size_t fieldCount, std::size_t blockByteCount, std::string_view name, std::string_view value) const;

        /**
         * @brief 一条流式请求的本地状态：本流的正文来源、读取器，以及它自己的派发协程
         * @details 以 unique_ptr 存进 m_streamingRequests 是为了地址稳定：记录里存着等待者的协程句柄，
         *          而它会在头部收齐那一刻从 m_incomingRequests 搬过来——按值搬动会让那些句柄指向旧地址。
         * @note 头部预算计数随记录一起搬：头段与尾段共用同一份账，尾段越限只 WARN 一次（对端可逐字段
         *       发，别做日志放大面）。
         */
        struct StreamingRequest
        {
            HttpStreamBody  body;    ///< 本流正文（HttpBodySource，兼「消费才还窗口」）
            HttpRequestBody reader;  ///< 交付给 request.bodyStream()
            HttpRequest     request; ///< 头部收齐时填好的请求
            /// 头部预算计数随头段从 IncomingRequest 搬过来：尾段与头段共用同一份账（口径见 HttpParserLimits）
            std::size_t                 headerFieldCount{0};           ///< 已收到的头字段条数（头段 + 尾段）
            std::size_t                 headerBlockByteCount{0};       ///< 头块净字节（名与值的长度，不含帧头）
            bool                        hasWarnedTrailerBudget{false}; ///< 尾段越限的 WARN 只报一次：对端可逐字段发，别做日志放大面
            std::optional<Core::Task<>> serveTask;                     ///< 本流自己的派发协程（等正文时挂起）
            std::coroutine_handle<>     bodyWaiter{};                  ///< 正在等正文的协程（本流最多一个）
            bool                        isServeStarted{false};         ///< 派发协程是否已经起过
            bool                        isServeFinished{false};        ///< 派发协程已跑完（记录可随流关闭一起摘掉）
            bool                        isStreamClosed{false};         ///< 承载侧的流已关闭（此后不会再有 DATA 到达）
            bool                        hasPendingWake{false};         ///< 有新正文/收尾/断开，等回到安全点再唤醒
            /// 正文还没收完时「下一次该有进展」的时刻，随每段到达按 readTimeout 往后推；收完之后不再判
            Deadline deadline{std::chrono::steady_clock::now()};
            /// 本流「收下这条请求」的时刻（头部收齐、派发协程建立那一刻），用于耗时直方图的起点。
            /// 取在构造而不是派发开始：构造就是会话知道请求完整的时刻，与 h2 的 requestReceivedTime
            /// 在相对位置上同一档（都不含传输层的排队与重传）
            std::chrono::steady_clock::time_point requestReceivedAt{std::chrono::steady_clock::now()};
        };

        /**
         * @brief 等某条流的下一次正文到达（或收尾、断开）
         * @details h3 的正文由承载推来，泵没有「主动去读一批」这种动作可做，只能挂起等；到达时
         *          只置标记，回到连接层回调之外的位置再由 wakeStreamingRequests() 唤醒
         */
        class BodyWaitAwaiter
        {
        public:
            /**
             * @brief 绑定要等的那条流
             * @param streamingRequest 目标流；为空时视为无进展（调用方回头自己判断）
             */
            explicit BodyWaitAwaiter(StreamingRequest *streamingRequest) noexcept : m_streamingRequest(streamingRequest)
            {
            }

            /**
             * @brief 已收尾或已断开时不必挂起：调用方回头就能得到结论
             * @return true 不挂起，调用方应立刻调用 await_resume() 并自行判断结论
             */
            [[nodiscard]] bool await_ready() const noexcept
            {
                return m_streamingRequest == nullptr || m_streamingRequest->body.isComplete() || m_streamingRequest->body.isBroken();
            }

            /// 记下等待者（本流的处理器是单条协程，因此至多一个）
            void await_suspend(const std::coroutine_handle<> waiter) const noexcept
            {
                m_streamingRequest->bodyWaiter = waiter;
            }

            /**
             * @brief 醒来后无事可做：正文状态由调用方醒来后自己从 body 上读
             * @details 等待体只负责挂起、不搬运结果——把正文拷进等待体会多一次分配，而调用方本来就要
             *          经过 HttpStreamBody 取数。
             */
            static void await_resume() noexcept
            {
            }

        private:
            StreamingRequest *m_streamingRequest{nullptr}; ///< 目标流（非拥有；活在 m_streamingRequests 里）
        };

        /**
         * @brief 起一条流式请求的派发协程
         * @param streamId 流号
         * @param streamingRequest 该流的状态
         * @return Core::Task<> 路由与响应回写完成
         */
        [[nodiscard]] Core::Task<> serveStreamingRequest(std::int64_t streamId, StreamingRequest &streamingRequest);

        /**
         * @brief 造一个「等下一批正文」的泵
         * @param streamId 流号
         * @return HttpRequestBody::Pump 泵
         */
        [[nodiscard]] HttpRequestBody::Pump makeBodyPump(std::int64_t streamId);

        /**
         * @brief 记下「这条流有新进展」，等回到安全点再唤醒
         * @param streamId 流号
         * @note 不在连接层的回调里直接唤醒：处理器会回头提交响应，而回调期间重入连接层是未定义行为
         */
        void noteBodyProgress(std::int64_t streamId) noexcept;

        /**
         * @brief 在连接层回调之外的位置唤醒各条流：起还没起过的派发协程，或叫醒等正文的那个
         */
        void wakeStreamingRequests();

        /**
         * @brief 处理承载层攒下的「对端取消」：把那些流从连接层与会话两侧一并回收
         * @note 只能在安全点（pump() 里）调用：回收会唤醒业务协程，而它们随时可能回写响应
         */
        void drainPeerCancelledStreams();

        /**
         * @brief 唤醒被 dropRequest 记下的流式生产者
         * @note 同属安全点动作：被唤醒的业务会接着写响应（那要动连接层）
         */
        void resumeDeferredWaiters();

        /**
         * @brief 收口被记下的隧道（对端 END_STREAM 或重置）
         * @note 同属安全点动作：closeTunnel() 要动连接层
         */
        void closeDeferredTunnels();

        /// 流式响应的缓冲上界：超过就让生产者挂起，等网络排空再继续（不无限堆内存）
        static constexpr std::size_t kStreamingResponseBufferByteCount = 256U * 1024U;

        /**
         * @brief 一条流的响应里还有多少字节没交给传输层
         * @param streamId 流号
         * @return std::size_t 连接层该流的待发字节数；连接层已作废时为 0
         * @note 闸门口径按「交给传输层即视为排空」算：本端不等对端的确认，重传由传输层负责。
         *       这一句成立的前提是传输层自己也有上界——它对超界的写入直接拒收，留下的那段仍在
         *       连接层计数之内，因此「已交出去」不等于「本端不再占这块内存」
         */
        [[nodiscard]] std::size_t streamingResponsePendingByteCount(std::int64_t streamId) const noexcept;

        /**
         * @brief 等流式响应的缓冲排空到上界以内
         * @details 上界是「连接层里还没交给传输层的字节数」，而不是「对端已确认的字节数」：本端不等确认，
         *          重传归传输层；成立的前提是传输层自己也对超界写入直接拒收，留下的那段仍在连接层计数内。
         * @note 状态用 shared_ptr 共享：流被 dropRequest 摘掉之后，生产者手里那份仍然有效，醒来看到的是
         *       isStreamClosed 而不是踩空。
         */
        class ResponseSpaceAwaiter
        {
        public:
            /**
             * @brief 绑定要等的流
             * @param session 所属会话（问连接层要该流还剩多少待发字节）
             * @param streamId 流号
             * @param streamingResponse 目标流的状态（共享所有权：流被 dropRequest 摘掉后
             *        生产者手里的这份仍然有效，醒来时能看到 isStreamClosed 而不是踩空）
             */
            explicit ResponseSpaceAwaiter(Http3Session &session, const std::int64_t streamId, std::shared_ptr<StreamingResponse> streamingResponse) noexcept :
                m_session(&session), m_streamId(streamId), m_streamingResponse(std::move(streamingResponse))
            {
            }

            /**
             * @brief 已经退到上界以内（或状态没了、流已关闭）就不必挂起
             * @return true 不必挂起，生产者可以继续写下一段
             */
            [[nodiscard]] bool await_ready() const noexcept
            {
                return m_streamingResponse == nullptr || m_streamingResponse->isStreamClosed ||
                       m_session->streamingResponsePendingByteCount(m_streamId) <= kStreamingResponseBufferByteCount;
            }

            /// 记下等待者（本流的响应只有一个生产者）
            void await_suspend(const std::coroutine_handle<> waiter) const noexcept
            {
                m_streamingResponse->spaceWaiter = waiter;
            }

            /**
             * @brief 醒来后无事可做：排空与否由调用方回头重新问一遍待发字节数
             */
            static void await_resume() noexcept
            {
            }

        private:
            Http3Session                      *m_session{nullptr};  ///< 所属会话（问它要该流的待发字节数）
            std::int64_t                       m_streamId{0};       ///< 目标流号
            std::shared_ptr<StreamingResponse> m_streamingResponse; ///< 目标流的状态（与 map 共享所有权）
        };

        /**
         * @brief 路由之前给响应装好流式发送口
         * @param streamId 流号
         * @param response 待路由的响应
         * @note 装好之后处理器走 startChunkedResponse()/writeChunk() 那条路时，各块经本口直接出去
         */
        void attachChunkSender(std::int64_t streamId, HttpResponse &response);

        /**
         * @brief 在某条流上发一条中间响应（1xx）：一个不收尾的头块（RFC 9114 §4.1）
         * @details 会话回 100-continue 与处理函数发 102/103 共用这一条出口，两处不会长出不一样。
         *          头部名在本层折成小写（§4.2 要求线上小写），成功排入时落一条状态码类计数、
         *          不落延迟样本。
         * @param streamId 目标流号
         * @param statusCode 中间响应状态码（调用方已保证落在 1xx）
         * @param fields 这条中间响应携带的字段，可为空
         * @return true 已排进待发字节；false 表示连接缺席或这条流已不可写（原因已记日志）
         */
        bool sendInformationalResponse(std::int64_t streamId, int statusCode, const std::vector<HttpResponse::InformationalHeaderField> &fields);

        /**
         * @brief 取（必要时创建）某条流的流式响应状态
         * @param streamId 流号
         * @return std::shared_ptr<StreamingResponse> 该流的状态（活在 m_streamingResponses 里；
         *         生产者与等待器各持一份共享所有权，摘表不等于对象立刻销毁）
         */
        std::shared_ptr<StreamingResponse> streamingResponseFor(std::int64_t streamId);

        /**
         * @brief 查一条流已有的流式响应状态（只查不建）
         * @details 对端已经重置这条流时表里没有它：此时重建一个「未关闭」的新状态会让条目与
         *          其中的字节永久驻留（没人再置位、也没人清理），大帧还会卡在等缓冲空间那里
         *          永远等下去。发送侧因此一律只查表，查不到按「流没了」处理
         * @param streamId 流号
         * @return 状态；该流没有登记时为空
         */
        [[nodiscard]] std::shared_ptr<StreamingResponse> findStreamingResponse(std::int64_t streamId) const noexcept;

        /**
         * @brief 提交流式响应的响应头（第一次写块时才提交：此刻业务设的头部才齐）
         * @param streamId 流号
         * @param state 该流的状态
         * @param response 业务填好的响应（取状态码与头部）
         * @return true 提交成功
         * @note 只交头、不结束这条流：正文随后一段一段推给连接层
         */
        bool submitStreamingResponseHead(std::int64_t streamId, StreamingResponse &state, HttpResponse &response);

        /**
         * @brief 写一段流式响应正文（ChunkSender 的实现）
         * @param streamId 流号
         * @param state 该流的状态
         * @param response 业务填好的响应
         * @param chunk 本段字节
         * @return Core::Task<bool> 本段是否已收下（缓冲满时挂起等排空）
         */
        [[nodiscard]] Core::Task<bool> sendStreamingChunk(std::int64_t streamId, std::shared_ptr<StreamingResponse> state, HttpResponse &response, std::string_view chunk);

        /**
         * @brief 把一段出向正文推给连接层并立刻往外送：缓冲超上界时挂起等排空
         * @param streamId 流号
         * @param state 该流的状态（流已关闭时直接按失败收手）
         * @param bytes 本段字节
         * @return Core::Task<bool> 本段是否已收下
         * @details 流式响应与隧道出向帧共用这一段：推一段、刷一次、超过闸门就等一跳
         */
        [[nodiscard]] Core::Task<bool> pushStreamingResponseBody(std::int64_t streamId, const std::shared_ptr<StreamingResponse> &state, std::string_view bytes);

        /**
         * @brief 流式响应写完：补交还没交的响应头，再交出收尾的 END_STREAM
         * @param streamId 流号
         * @param response 业务填好的响应（一次都没写过时要在这里补交响应头）
         * @param isBodyComplete 业务是否正常跑完：中途抛异常时为 false，此时不交尾段——那些值是业务
         *                       对它「算完的那段正文」负责的承诺，正文只发了一半就交上去必然对不上
         *                       （与 h1、h2 同一条处置）
         */
        void finishStreamingResponse(std::int64_t streamId, HttpResponse &response, bool isBodyComplete);

        /**
         * @brief 刷完待发字节后唤醒等缓冲排空的生产者
         * @note 只能在连接层回调之外调用：被唤醒的生产者接着就要推下一段正文
         */
        void resumeStreamingResponseWaiters();

        /// 丢掉已经跑完的派发协程随记录一起摘掉
        void reapFinishedStreamingRequests();

        /**
         * @brief 一条 WebSocket 隧道（RFC 9220 扩展 CONNECT）
         * @details 应答 200 之后，这条 h3 流上跑的就不再是 h3 报文，而是 WebSocket 帧本身：入向字节
         *          交给对端对象解码，出向帧作为同一条流上的 DATA 发出去。出向复用流式响应那套
         *          「推一段、挡一段」的机制，因此隧道不会把内存堆起来
         */
        struct WebSocketTunnel
        {
            WebSocketHandler               handler;                   ///< 业务处理器
            std::shared_ptr<WebSocketPeer> peer;                      ///< 对端对象（帧的收发都经它）：与集线器共享所有权
            std::optional<Core::Task<>>    businessTask;              ///< 业务处理器所在的协程
            std::string                    pendingIncomingBytes;      ///< 已收下、等安全点再交给对端对象的入向字节
            bool                           hasPendingFeed{false};     ///< 有待喂给对端对象的字节
            bool                           isBusinessFinished{false}; ///< 业务已返回
            bool                           isStreamClosed{false};     ///< 承载侧的流已关闭
        };

        /**
         * @brief 建立 WebSocket 隧道：应答 200（不结束流）并把业务处理器跑起来
         * @param streamId 流号
         * @param requestedExtensions 请求里的 Sec-WebSocket-Extensions 原文（空串表示对端没提扩展）；
         *        按值取是必须的——本协程会在处理器上挂起，届时请求记录可能已被回收
         * @param response 业务填好的响应（其中的升级登记给出处理器）
         * @return Core::Task<> 建立完成
         */
        [[nodiscard]] Core::Task<> serveWebSocketTunnel(std::int64_t streamId, std::string requestedExtensions, HttpResponse &response);

        /**
         * @brief 按登记的策略判一次隧道握手；被拒时把错误应答发在这条流上
         *
         * @details 判定本体住在 `evaluateWebSocketUpgrade`（三条通道共用一份），本函数负责「按 h3 的方式落地」：
         *          谈成的子协议直接写成本响应里的一个字段，403/400 走 `rejectWebSocketTunnelResponse`
         *          那一条共用出口。不挂起：h3 的应答是排进待发字节，不走协程。
         * @param streamId 流号
         * @param request 已映射好的请求（只在本函数内读，不带到挂起之后）
         * @param response 待复用的响应对象；拒绝路径会先 reset 再填错误应答
         * @return true 本次升级已被策略拒掉且应答已发出，调用方别再建隧道
         * @return false 可以升级；谈成的子协议（若有）已写进本响应
         */
        [[nodiscard]] bool rejectWebSocketUpgradeByPolicy(std::int64_t streamId, HttpRequest &request, HttpResponse &response);

        /**
         * @brief 把一次隧道握手的拒绝落成这条流上的错误应答（握手不合法与策略拒绝共用这一条出口）
         * @param streamId 流号
         * @param response 待复用的响应对象；本函数先 reset 再按给定状态码与正文填错误应答
         * @param status 要回的状态码（400 握手不合法或谈不成子协议、403 来源不可接受）
         * @param body 错误正文，与日志里的原因同源
         * @param isVersionHintNeeded 是否补一条 Sec-WebSocket-Version 指明本端支持的版本（RFC 6455 §4.2.2
         *          只对该那一类失败派了这条义务）
         */
        void rejectWebSocketTunnelResponse(std::int64_t streamId, HttpResponse &response, int status, const std::string &body, bool isVersionHintNeeded);

        /**
         * @brief 隧道里的业务协程：跑处理器，返回后收尾
         * @param streamId 流号
         * @return Core::Task<> 业务结束
         */
        [[nodiscard]] Core::Task<> runTunnelBusiness(std::int64_t streamId);

        /**
         * @brief 把隧道里的一段出向字节（WebSocket 帧）发出去
         * @param streamId 流号
         * @param frameBytes 帧字节
         * @return Core::Task<bool> 是否已收下（缓冲满时挂起等排空）
         */
        [[nodiscard]] Core::Task<bool> sendTunnelBytes(std::int64_t streamId, std::string_view frameBytes);

        /**
         * @brief 收尾一条隧道：结束出向、把对端对象标记为关闭
         * @param streamId 流号
         */
        void closeTunnel(std::int64_t streamId);

        /// 把已经跑完的业务协程随记录一起摘掉（业务跑完且流已关闭）
        void reapFinishedTunnels();

        /**
         * @brief 按时限收掉「本端 Ping 没等到 Pong」的隧道
         * @details 判的不是「这条流挂了多久」——隧道本就该长期挂着——而是「本端发出的心跳有没有回音」：
         *          RFC 6455 §5.5.3 要求收到 Ping 后尽快回 Pong，那是这条流上唯一的应用层存活证据。
         *          时限取 `HttpServerLimits::webSocketPongTimeout`，装配点见 serveWebSocketTunnel()。
         *          只收那一条隧道（h1/h2 那两路收的是整条 TCP 连接）：h3 上一条连接可以载多条流。
         * @param now 本拍时刻（由调用方注入，用例据此精确复现「过点」）
         */
        void expireStaleWebSocketTunnels(Deadline now);

        /**
         * @brief 收口头段超出总时限的流
         * @details QPACK 阻塞中的头段还没有请求对象，读时限那张表里找不到它；只能按连接层报来的
         *          「HEADERS 类型字节可读」时刻单独判。到点的流按 H3_REQUEST_CANCELLED 收口，
         *          并摘掉头段记账，因此每条流只记一条日志。
         * @param now 本拍时刻（由调用方注入，用例据此精确复现「过点」）
         * @return true 至少收口了一条流：调用方据此决定要不要在扫完其余相位后唤醒等正文的处理器
         */
        [[nodiscard]] bool expireBlockedHeaderSections(Deadline now);

        /**
         * @brief HEADERS 类型字节可读时记下这条流某一分段（头段或尾段）的截止时刻
         * @param streamId 承载该头段的流
         * @param isTrailers true 记尾段那一格，false 记头段那一格
         * @note 配置取 `HttpServerLimits::requestHeaderTimeout`，0 表示关闭这项保护；
         *       QPACK 引用未到达的动态表项时解码会挂起、字段回调不触发，预算也从这里起算
         */
        void noteHeaderSectionStarted(std::int64_t streamId, bool isTrailers);

        /**
         * @brief 撤下一条流某一分段的头段截止记账
         * @param streamId 流号
         * @param isTrailers true 撤尾段那一格，false 撤头段那一格
         * @note 该段解完时只撤自己那一格：同一流上仍 blocked 的另一段必须留着预算
         */
        void clearHeaderSectionDeadline(std::int64_t streamId, bool isTrailers) noexcept;

        /**
         * @brief 撤下一条流的全部头段截止记账
         * @param streamId 流号
         * @note 流被丢弃、连接收尾走这一句；漏掉它会让一条早已收齐的流在下一拍被头段预算误杀
         */
        void clearHeaderSectionDeadlines(std::int64_t streamId) noexcept;

        /**
         * @brief 在安全点把攒下的入向字节交给各条隧道的对端对象
         * @note 不能在连接层的回调里喂：喂进去会让业务协程立刻跑起来，它回头就推帧出去，
         *       而回调期间重入连接层是未定义行为
         */
        void wakeWebSocketTunnels();

        /**
         * @brief 按 h3 的规矩给响应定稿：普通请求上登记的 WebSocket 升级改成明确失败
         * @param streamId 流号
         * @param response 业务填好的响应，就地修改
         * @details h3 的升级只有扩展 CONNECT（RFC 9220）一条路，且由 serveWebSocketTunnel() 单独
         *          处理；走到本函数的都是普通请求，此刻登记升级是对端接不住的形态，只能回 500
         */
        void finalizeResponseForHttp3(std::int64_t streamId, HttpResponse &response);

        /**
         * @brief 把攒下的头与正文整理成 HttpRequest 并排队
         * @param streamId 流号
         */
        void enqueueRequest(std::int64_t streamId);

        /**
         * @brief 把一条响应交给 HTTP/3 连接层：先交响应头，有正文时再一次性把正文推过去
         * @param streamId 流号
         * @param response 业务填好的响应
         * @param isHeadRequest 是否 HEAD 请求：true 时不发正文，content-length 仍按完整正文长度给出
         *        （RFC 9110 §9.3.2），与 h1/h2 的抑制口径一致
         */
        void submitResponse(std::int64_t streamId, const HttpResponse &response, bool isHeadRequest);

        /**
         * @brief 连接层判定请求头部畸形：按 RFC 9114 §4.1.2 先答一个 400 再结束这条流
         * @param streamId 出错的流
         * @param reason 连接层给出的中文原因（同时作为响应正文）
         * @note 这条流已经派发过或已经答过就只记日志：一条流只能有一个响应，
         *       而且业务此刻可能正在往里写正文
         */
        void answerMalformedRequest(std::int64_t streamId, std::string_view reason);

        /**
         * @brief 记下一条已答完的请求：达到单连接上限就地发 GOAWAY 排空
         */
        void noteRequestServed();

        /**
         * @brief 派发前把「这条请求从哪来、是哪一条」落定到请求对象上：request-id 与来源地址
         * @param request 已收齐、正要交给路由的请求
         * @details 与 h1 的 prepareRequestDispatch、h2 的同一处排在一起：三条协议通道的业务处理器
         *          因此读到同样两个字段，不需要按协议分叉写法
         */
        void prepareRequestForDispatch(HttpRequest &request);

        /**
         * @brief 取本会话的对端地址文本，按会话缓存（只问承载层一次）
         * @return 地址视图；没有出口或出口给不出时为空视图
         * @details 与 Core::Connection::cachedRemoteAddress() 同一形状，只是 h3 的会话不是 Connection
         *          （字节从承载层的 UDP 通道走），所以这份缓存留在本类里
         */
        [[nodiscard]] std::string_view cachedRemoteAddress();

        /**
         * @brief 请求带着 Expect: 100-continue 时，先交一个 :status 100 的头块
         * @details 时机与 h2 侧一致：头收齐、正文还在路上。h3 在这一刻判不出正文会不会来，因此只认
         *          「声明了正的 content-length」这一种请求（没声明的按 RFC 9110 §10.1.1 的兜底自己发）。
         * @param streamId 承载这条请求的流
         * @param incoming 头已收齐、还没派发的请求
         */
        void answerExpectContinueIfRequested(std::int64_t streamId, const IncomingRequest &incoming);

        /**
         * @brief 提交响应（头或正文）失败的处置：错在本端时只作废这条流，连接层已判错才作废整条会话
         * @param streamId 流号
         * @param what 正在做的事（进日志）
         * @param reason 连接层给出的中文原因
         * @param errorCode 失败类别对应的线上错误码
         */
        void handleResponseSubmissionFailure(std::int64_t streamId, const char *what, std::string_view reason, Http3ErrorCode errorCode);

        /**
         * @brief 记日志并把会话作废
         * @param errorCode 要写进 QUIC 关闭帧的线上错误码
         * @param reason 中文原因（同时供传输层取用）
         */
        /**
         * @brief 记一笔「对端的报文不合规、被协议层挡在业务之外」
         * @details 本端没有采集端时什么都不做；四条通道（含这里的 431/414/413）都只在这一格落账，
         *          503 预算与 501 未实现协议都不落——那不是对端的错
         */
        void noteBadRequest() noexcept;

        void markBroken(Http3ErrorCode errorCode, std::string_view reason);

        /**
         * @brief 待服务的一条请求：收齐的请求本体 + 收的过程中记下的拒收结论
         * @details 结论必须跟着请求走到服务阶段：收的时候只置位、不能当场回 413，因为响应要按请求在队列
         *          里的顺序一条条出去（与 h2 的 PendingRequest::rejection 同形）。
         * @note bodyBudget 活到这一条服务完才归还：排队期间就还掉会让「排队的正文」脱离全局预算，
         *       多条流能把实际占用推过上限。
         */
        struct ReadyRequest
        {
            std::int64_t streamId{0}; ///< 流号
            HttpRequest  request;     ///< 已收齐的请求
            /// 本条请求正文占用的全局在途额度：随待派发记录一起活着，直到服务完这一条才归还。
            /// 早一步还掉（在排队时就还）会让「排队的正文」脱离预算，多条流能把实际占用推过上限
            HttpMemoryBudget::Reservation bodyBudget;
            Rejection                     rejection{Rejection::None};                        ///< 服务阶段按它回 431/414/413/503 而不是派发
            ExtendedConnectKind           extendedConnect{ExtendedConnectKind::NotExtended}; ///< 扩展 CONNECT 的归属：Unsupported 时服务阶段回 501
        };

        std::unique_ptr<Http3Connection>      m_connection;        ///< HTTP/3 连接层：帧的编解码与 QPACK 都在它那里；开不出本端单向流时为空
        StreamWriter                          m_writer;            ///< 流数据出口
        StreamCrediter                        m_crediter;          ///< 接收窗口归还口
        StreamAborter                         m_aborter;           ///< 单条流的收口出口（可空：空则只丢本端记账，对端收不到信号）
        Router                               *m_router{nullptr};   ///< 路由器（不持有；由服务端保证其寿命）
        std::shared_ptr<HttpMetricsCollector> m_metrics;           ///< 统计采集端（可空：空表示本会话不采集）
        Core::EventLoop                      *m_loop{nullptr};     ///< 承载层循环（非拥有）；空表示没有可挂定时器的循环
        Core::TlsPeerIdentityPtr              m_tlsPeerIdentity{}; ///< 承载连接的对端证书身份；单向 TLS 时为空
        /// request-id 生成器（可空）：与服务器共享一份，前缀标识服务器实例
        std::shared_ptr<HttpRequestIdGenerator> m_requestIdGenerator;
        HttpParserLimits                        m_parserLimits{}; ///< 请求解析上限（正文总量上限等）
        /// 连接级限额（可空）：目前用到的是「单连接最多处理多少条请求」
        std::shared_ptr<const HttpServerLimits> m_serverLimits;
        std::size_t                             m_servedRequestCount{0};             ///< 本会话已答完的请求条数，达到上限即排空
        bool                                    m_isUsable{false};                   ///< 三条本端单向流是否都开出来了
        bool                                    m_isBroken{false};                   ///< 是否已作废
        bool                                    m_hasAbandonedPendingStreams{false}; ///< 承载连接的收口信号是否已交过：唤醒只做一次，之后每拍只收敛
        /// 会话级收口信号：承载连接已没了（abandonPendingStreams）时请求它停止，正在跑的处理器经
        /// `HttpRequest::cancelToken()` 观察到（与 h1 的 Connection::cancelable()、h2 的同一处同一角色）。
        /// 优雅排空那一步不请求它——见 beginGracefulShutdown 里那条「已受理的请求照常跑完」
        Core::Cancelable m_shutdownCancelable{};
        /// 正在接收的请求：键是流号
        std::map<std::int64_t, IncomingRequest> m_incomingRequests;
        /**
         * @brief 一条流上按段记的头段截止时刻：头段与尾段各一格
         * @details 两段可以同时挂在 QPACK 解码器里，共用一格时后到的那段会覆盖先到的截止，先解完的一段
         *          又会把另一段的预算一起清掉。QPACK 阻塞的流没有请求记录，只能落在这张表里。
         */
        struct HeaderSectionDeadline
        {
            std::optional<Deadline> head{};     ///< 头段的截止时刻
            std::optional<Deadline> trailers{}; ///< 尾段的截止时刻
        };

        /// 头段截止时刻：流号 → 按段记的截止点。只覆盖「HEADERS 类型字节可读到这段头解完」；与 m_incomingRequests
        /// 里的读时限分开，前者管整段总预算，后者管相邻两段字节的间隔。QPACK 阻塞的流没有请求记录，
        /// 只能落在这张表里
        std::unordered_map<std::int64_t, HeaderSectionDeadline> m_headerSectionDeadlines;
        /**
         * @brief 承载层报来的一次「对端打断」：流号、对端给的应用层错误码、以及是复位还是叫停
         * @details 它们到达时正在传输层的回调里，而回调期间动连接层、唤醒业务协程都属重入，只能先记下来，
         *          等 pump() 这个安全点再统一回收（见 cancelStreamByPeer / drainPeerCancelledStreams）。
         * @note isResetByPeer 区分 RESET_STREAM（对端不再发）与 STOP_SENDING（对端不再收），两档的记账
         *       口径不同，因此必须留到回收那一刻。
         */
        struct PeerCancelledStream
        {
            std::int64_t  streamId{0};             ///< 被打断的流
            std::uint64_t applicationErrorCode{0}; ///< 对端给的应用层错误码
            bool          isResetByPeer{false};    ///< true 是 RESET_STREAM，false 是 STOP_SENDING
        };
        std::vector<PeerCancelledStream> m_peerCancelledStreams;

        /// 待唤醒的流式生产者（同上：dropRequest 在连接层回调里被调用，不能当场恢复它们）
        std::vector<std::coroutine_handle<>> m_deferredWaiterResumes;

        /// 待收口的隧道流号（同上）
        std::vector<std::int64_t> m_deferredTunnelClosures;

        /// 「扩展 CONNECT 与 END_STREAM 同趟到达」的待建隧道流号：建成那一刻立刻收尾，
        /// 不记下来的话业务会永远挂在 receive() 上（隧道还没建，收尾无处可施）
        std::set<std::int64_t> m_pendingTunnelStreamsEnded;

        std::shared_ptr<HttpMemoryBudget> m_memoryBudget; ///< 在途正文字节的全局预算，与服务端共享；空表示不受约束
        PeerAddressProvider               m_peerAddressProvider;
        ///< 对端地址文本的出口（可空，见构造函数的 @param peerAddressProvider）
        /// 那份地址的按会话缓存：只在第一条请求派发前问承载层一次（见 cachedRemoteAddress()）
        std::optional<std::string> m_cachedPeerAddress;
        /// 流式请求的本地状态：键是流号。用 unique_ptr 持有是为了地址稳定——里面存着等待者的
        /// 协程句柄，而记录本身会被移进移出（头收齐那一刻从 m_incomingRequests 转过来）
        std::map<std::int64_t, std::unique_ptr<StreamingRequest>> m_streamingRequests;
        /// 流式写出响应的状态：键是流号。用共享指针持有是为了让等待器与生产者各拿一份——
        /// 流被摘掉之后它们读到的是 isStreamClosed 而不是踩空
        std::map<std::int64_t, std::shared_ptr<StreamingResponse>> m_streamingResponses;
        /// 等派发的隧道流：扩展 CONNECT（:method=CONNECT + :protocol=websocket）的那些
        std::set<std::int64_t> m_pendingTunnelStreams;
        /// 隧道建立之前先到达的帧字节：隧道是在 pump() 里建的，而帧可能在同一批字节里就跟到了
        std::map<std::int64_t, std::string> m_pendingTunnelBytes;
        /// 已建立的 WebSocket 隧道：键是流号。这些流上的 DATA 是 WebSocket 帧，不是 h3 请求正文
        std::map<std::int64_t, std::unique_ptr<WebSocketTunnel>> m_webSocketTunnels;
        /// 已收全、等待派发的请求（按收全先后）
        std::deque<ReadyRequest> m_readyRequests;
        /// 正在产出响应的流：流号 → 「下一次该有产出进展」的时刻。处理器执行与等可写都发生在这段
        /// 窗口内（流式生产者那个 await 就在处理器的动态范围里），所以一段预算同时管住两头
        std::map<std::int64_t, Deadline> m_producingStreamDeadlines;
        /// 被产出预算收口的流号：处理器随后才回来时，响应不再写出（这条流已经按 RFC 9114 §8.1 复位）
        std::set<std::int64_t> m_produceBudgetCutStreamIds;
    };
} // namespace AsynGyanis::Net
