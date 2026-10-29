/**
 * @file HttpSession.h
 * @brief HTTP 会话：在单条 TCP 连接上做「解析—路由—应答」的保持活跃循环
 * @author Gyanis
 * @date 2026-09-13
 * @version 1.0.0
 * @copyright Copyright (c) . All rights reserved.
 */

#pragma once

#include "AsynGyanisExport.h"

#include "Base/Exception/LogicException.h"
#include "Base/Log/LogMacros.h"
#include "Core/Coroutine/Cancelable.h"
#include "Core/Coroutine/Task.h"
#include "Core/Socket/Connection.h"
#include "Net/Http/Message/HttpMemoryBudget.h"
#include "Net/Http/Message/HttpParser.h"
#include "Net/Http/Message/HttpParserLimits.h"
#include "Net/Http/Message/HttpRequestBody.h"
#include "Net/Http/Message/HttpRequestId.h"
#include "Net/Http/Config/HttpServerLimits.h"
#include "Net/Http/Server/HttpServerStats.h"
#include "Net/Http/Routing/Router.h"
#include "Net/Http/WebSocketUpgradeAdmission.h"
#include "Net/Http/Message/TraceContext.h"
#include "Net/WebSocket/PerMessageDeflate.h"
#include "Net/WebSocket/WebSocketHandshake.h"
#include "Net/WebSocket/WebSocketPeer.h"

#include <algorithm>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace AsynGyanis::Net
{
    /**
     * @brief HTTP 会话类：一条客户端 TCP 连接对应一个 HttpSession。
     *
     * @details start() 协程在连接上循环「读字节 → 定界 → 增量解析 → 路由分发 → 写响应」，
     *          直到对端关闭、报文出错、或按 Keep-Alive 判定应当收口。协议细节全部下沉到
     *          Detail::httpKeepAliveLoop()，明文与 TLS 两类会话共用同一份实现，只差传输层类型。
     *
     * @note 接收缓冲跨次读取存续：一个 TCP 包里粘着两条请求时，第一条应答完剩下的字节留在
     *       缓冲区里，下一轮先喂进解析器；不留存就会每次从缓冲区开头重读，把第二条请求静默丢掉。
     * @see Detail::httpKeepAliveLoop(), shouldKeepAlive()
     */
    class ASYN_NET_API HttpSession : public Core::Connection
    {
    public:
        /**
         * @brief 构造 HTTP 会话。
         * @param socket 已建立的异步 socket，所有权转移给基类 Core::Connection
         * @param router 全局路由器，用于分发请求；其生命周期必须不短于本会话
         * @param limits 连接级限额的共享只读配置；传空指针表示按 HttpServerLimits 的默认值执行
         * @param metrics 统计采集端；传空指针表示本会话不采集统计（请求计数、状态码分类、延迟直方图
         *        与 WebSocket 各项计数都不更新）
         * @param requestIdGenerator request-id 生成器；传空指针表示本会话不为请求落定 request-id
         * @param parserLimits 解析器资源上限；默认取 HttpParserLimits 的缺省字段。它按值交给本会话的
         *        解析器并在构造时固定，因此只影响此后新建的会话（见 HttpParserLimits 的 @note）
         * @param memoryBudget 在途正文字节的全局预算，与服务器及同服务器上的其它连接共享；
         *        传空指针表示本会话不受该预算约束
         *
         * @note 事件循环由 AsyncSocket 内部持有，会话不需要第二份引用，因此只收一个 socket
         *       （见 Core::Connection 的构造）。
         * @note 配置按 shared_ptr 只读共享而不是按值拷一份：一份配置被本服务器所有会话共用，
         *       换配置时整体换代（HttpServer::setLimits()），在途会话永远读到自己那份完整配置
         * @note 统计对象与生成器同样按 shared_ptr 共享：它们由服务器持有，会话只是借用来上报，
         *       因此会话比服务器活得久时也不会写到已释放对象上；计数器内部全是原子量，
         *       多线程上的会话并发上报同一个服务器是安全的
         * @note 解析器上限与连接级限额分属两套：后者管时间与请求条数，前者管单条报文的内存占用
         */
        HttpSession(Core::AsyncSocket socket, Router &router, std::shared_ptr<const HttpServerLimits> limits = nullptr, std::shared_ptr<HttpMetricsCollector> metrics = nullptr,
                    std::shared_ptr<HttpRequestIdGenerator> requestIdGenerator = nullptr, HttpParserLimits parserLimits = {},
                    std::shared_ptr<HttpMemoryBudget> memoryBudget = nullptr);

        /**
         * @brief 启动会话主协程：跑完整条保持活跃循环后关闭连接。
         *
         * @details 重写基类空实现，换成完整的 HTTP 事务循环：转入 Detail::httpKeepAliveLoop() 处理读、解析、
         *          路由与应答，循环退出后无条件 close() 归还描述符——不会因退出路径不同而漏关 socket。
         *          异常不在此吞掉，原样抛给 TcpServer::handleConnection()。
         * @return Core::Task<> 协程任务，连接结束（自然关闭或出错收口）时完成
         * @see Core::Connection::start(), Detail::httpKeepAliveLoop()
         */
        Core::Task<> start() override;

        /**
         * @brief 协议名：本类承载 HTTP/1.1
         * @return std::string_view 恒为 "http/1.1"
         */
        [[nodiscard]] std::string_view protocolName() const noexcept override
        {
            return "http/1.1";
        }

        /**
         * @brief 按 RFC 9112 §9 判定这条事务之后是否保持连接（Keep-Alive）。
         *
         * @details 判定顺序固定，且请求侧的显式 close 不可被响应头反转：任一侧带 `Connection: close` → 断开；
         *          请求带 `Connection: keep-alive` → 保活（1.0 才有实际意义，1.1 默认本就保活）；都没有时 1.1
         *          及以上默认保活，1.0 与 0.9 默认断开。同名头的多个值按逗号拆分后逐 token 比对。
         * @param request  已完成解析的请求
         * @param response 即将发送的响应
         * @return true 应保持连接，继续处理下一个请求
         * @return false 应答完成后关闭连接
         */
        [[nodiscard]] static bool shouldKeepAlive(const HttpRequest &request, const HttpResponse &response);

        /**
         * @brief 本连接被空闲清扫协程按超时关闭时上报到所属服务器的统计
         *
         * @details 重写 Core::Connection::onIdleTimeoutClosed()：把这次收口累加进 timeoutClosedCount。
         *          基类默认实现是空操作（不关心超时的连接无需上报），这里的差异只多一次原子自增，
         *          不再写日志——清扫协程已经记下了「哪条连接、超时误差多大」。
         * @note 未持有统计对象时（例如只关心协议的调用方直接构造会话）什么都不做
         */
        void onIdleTimeoutClosed() noexcept override;

    private:
        Router    &m_router; ///< 路由器引用，用于分发请求
        HttpParser m_parser; ///< HTTP 增量解析器（资源上限构造时固定），两条报文之间由会话显式 reset()

        // 接收窗口每连接一份、随连接存续，只在首次读取时分配一次，之后整条连接复用；因此不接共享缓冲池：
        // 池化能省下的只是「每条连接一次」的分配，而建连本身（accept/close）在 Release 基线里是 1.7k 连接/s
        // 这个量级，省下的被它淹没。要改先量「短连接 churn 下分配器占多少 CPU」，别凭「高频分配该池化」的直觉。
        std::vector<char> m_receiveBuffer; ///< 接收窗口：首次读取时分配，之后整条连接复用

        std::shared_ptr<const HttpServerLimits> m_limits;             ///< 连接级限额，与服务器共享、只读（构造时保证非空）
        std::shared_ptr<HttpMetricsCollector>   m_metrics;            ///< 统计采集端，与服务器共享；空指针表示本会话不采集
        std::shared_ptr<HttpRequestIdGenerator> m_requestIdGenerator; ///< request-id 生成器，与服务器共享；空指针表示不落定 request-id
        std::shared_ptr<HttpMemoryBudget>       m_memoryBudget;       ///< 在途正文字节的全局预算，与服务器及同服务器上的其它连接共享；空指针表示不受该预算约束
    };

    // ============================================================================
    // 会话共享实现：报文定界 + Keep-Alive 事务循环（明文与 TLS 两类会话共用）
    // ============================================================================

    namespace Detail
    {
        /// 接收窗口的上限档，单位字节：只用来接住「刚到的字节」，正文与跨读的半行都由解析器自己存，
        /// 因此这一块固定大小就够——窗口永远是「开头一段未解析字节」，不需要按报文体量增长
        inline constexpr std::size_t kReceiveWindowLength = 8ull * 1024;

        /**
         * @brief 接收窗口的起步档，单位字节
         * @details 每连接内存里这一档占大头（直方图实测 8 KiB 占一条空闲连接的 57%），而挂着不动的连接
         *          一次也读不满 2 KiB，于是永远停在起步档。只有「把窗口读满」才翻倍，翻倍到上限档为止：
         *          忙连接在第一两拍就回到既有的 8 KiB，稳态的读次数与改动前一致。
         *          TLS 一侧同理——握手期多两趟翻倍读，稳态仍按 8 KiB 档走（一条记录本来就装不满一次）
         */
        inline constexpr std::size_t kInitialReceiveWindowLength = 2ull * 1024;

        /// 分块传输的终止块：零长度块加尾部空行，即「本条消息到此结束」（RFC 9112 §7.1）。
        /// 它同时就是 keep-alive 的消息边界，因此流式响应写完不必断开连接
        inline constexpr std::string_view kChunkedTerminator = "0\r\n\r\n";

        /// 走零拷贝发送（sendfile）的最小正文长度，单位字节
        /// @details 零拷贝比聚合写多一次系统调用（头部要单独发一次，正文不能跟它拼成一次提交），
        ///          因此正文很小时是净亏；超过这个量级之后，省下的整份正文拷贝与映射首触缺页
        ///          才盖过那次调用开销。阈值取「明显划算」的一档，避免在分界附近来回摇摆
        /// @note 只在 Platform::Socket::supportsZeroCopySend() 为 true 的平台上参与判定
        inline constexpr std::size_t kZeroCopySendMinimumBytes = 64ull * 1024;

        /**
         * @brief 把一整块字节按游标写到出门为止
         * @details `asyncSend` 允许部分返回：发送缓冲的余量吃完就返回已发字节数（TLS 侧一次
         *          `SSL_write` 的容量尤其有限），所以「返回值是正的」只等于「这一段发出去了一些」，
         *          不等于「整块发完了」。按一次返回收工会把截断的字节流当成已交付——响应这边最危险：
         *          状态仍是 200、`content-length` 与实收不符，而本层不记任何失败，两端都看不见。
         *          WebSocket 帧路径同一条理由，见 `sendFrameBytes`。
         * @tparam Socket 传输类型（明文 `AsyncSocket` 与 TLS 的 `TlsSocket` 都有 `asyncSend`）
         * @param transport 要写入的传输
         * @param payload 待发送的整块字节
         * @return true 整块已交给传输；false 传输以非正返回值报「不可再用」，调用方应停止继续发送
         * @note 传输层异常不在这里收：由调用点的 catch 统一折成「一次失败只记一条日志」的发送契约
         */
        template<typename Socket>
        Core::Task<bool> sendBlockCompletely(Socket &transport, const std::string_view payload)
        {
            for (std::size_t sentByteCount = 0; sentByteCount < payload.size();)
            {
                const ssize_t writtenByteCount = co_await transport.asyncSend(payload.data() + sentByteCount, payload.size() - sentByteCount);
                if (writtenByteCount <= 0)
                {
                    // 明文侧以非正返回值报「对端已关闭」（TLS 侧同样的情形走异常），两条都折成失败交给调用点
                    co_return false;
                }
                sentByteCount += static_cast<std::size_t>(writtenByteCount);
            }
            co_return true;
        }

        /**
         * @brief 把解析失败类别翻译成要发的 4xx 响应（状态码与正文全 ASCII）
         * @details 边界判定（报文到哪里结束、哪里越界、哪里读不懂）全部由 HttpParser 负责并给出类别，
         *          会话只按类别选状态码，不重复判一次边界。
         * @param response 待填充的响应对象，进入本函数时应当是新构造的
         * @param errorKind 解析器给出的失败类别
         */
        ASYN_NET_API void writeParseErrorResponse(HttpResponse &response, HttpParseErrorKind errorKind);

        /**
         * @brief 停止回调实体：把连接的停止请求转发成本次请求的协作式取消
         *
         * @details stop_callback 按回调类型模板化并内联存储，这里用具名 struct 而不是
         *          lambda 或 std::function：既没有类型擦除，也不产生每请求一次的堆分配，
         *          同时让 ConnectionCancelForwarder 的成员类型可以在头文件里写出来。
         * @note 标准里的 stop_callback 只接受 (stop_token, callback) 两个构造参数，
         *       早期技术规范那套「函数指针 + void* 上下文」的三参形式并不存在。
         */
        struct ASYN_NET_API RequestCancelForwarder
        {
            HttpRequest *request = nullptr; ///< 本次请求，其存活期由注册方的作用域保证

            /**
             * @brief 对当前请求发出协作式取消
             */
            void operator()() const
            {
                // 回调只可能在请求对象存活期间被触发：注册与注销都被
                // ConnectionCancelForwarder 的构造/析构夹住，这里仍判一次空以防误用
                if (request != nullptr)
                {
                    request->requestCancel();
                }
            }
        };

        /**
         * @brief 把「连接的停止请求」转发成「当前请求的协作式取消」
         *
         * @details 取消机制有两处：Core::Connection 的 Cancelable 与 HttpRequest 自带的 stop_source。
         *          真值来源取前者（连接级、由服务器与运维路径驱动），后者只作为业务侧的读取出口：
         *          超时中间件调 request.requestCancel()，而连接被关停时由本对象把信号补进同一个出口，
         *          业务只需认 request.cancelToken() 一处。
         * @note 按连接注册一次即可：回调指向解析器内部那个按连接复用的请求对象，
         *       于是不必跟着每条报文反复注册与注销。若按请求注册，注册动作本身（停止回调节点）
         *       就成了每请求一次的开销。
         * @note h1 的处理器执行期间不并发读这条连接：读、解析、派发串在同一条协程里
         *       （`Detail::httpKeepAliveLoop` 里交给路由的那两处 `co_await` 跑完才回到读那一步），
         *       所以对端中途 FIN/RST 要等处理函数返回才看得见——本对象转交的只有「本端关停」这一类信号。
         *       要更早收口不必在此造一个选择子：走 h2/h3（那两路把对端取消当场交进同一个令牌，见
         *       `Http2Session::noteCancelledStreams` 与 `Http3Session::drainPeerCancelledStreams`），
         *       或配 `server.handler_timeout_ms` 让时限中间件去叫停业务
         */
        class ASYN_NET_API ConnectionCancelForwarder
        {
        public:
            /**
             * @brief 注册停止回调
             * @param cancelable 所属连接的取消源
             * @param request 本次请求，收到停止请求时对它发出协作式取消
             */
            ConnectionCancelForwarder(Core::Cancelable &cancelable, HttpRequest &request);

        private:
            /// 停止回调：内联存储的具名可调用对象，析构即注销；C++20 的 stop_callback 只带回调类型一个模板参数
            std::stop_callback<RequestCancelForwarder> m_stopCallback;
        };

        /**
         * @brief 在途工作标记的 RAII 守卫：构造置位、析构清除
         *
         * @details 协议层用 Core::Connection 的 busy 标记告诉 TcpServer::drain()「本连接正在处理请求」。
         *          标记的存续期就是「处理中」这段作用域，因此用守卫而不是在每条出口上手工清除：
         *          提前 co_return 与异常展开都会走到析构，不会留下永远忙碌的连接。
         */
        class ASYN_NET_API BusyScope
        {
        public:
            /**
             * @brief 置位所属连接的在途工作标记
             * @param connection 所属连接，其生命周期必须覆盖本守卫（两者同活在会话协程帧里）
             */
            explicit BusyScope(Core::Connection &connection) noexcept : m_connection(&connection)
            {
                m_connection->setBusy(true);
            }

            /**
             * @brief 析构时清除在途工作标记
             */
            ~BusyScope()
            {
                m_connection->setBusy(false);
            }

            BusyScope(const BusyScope &) = delete;

            BusyScope &operator=(const BusyScope &) = delete;

        private:
            Core::Connection *m_connection{nullptr}; ///< 被标记的连接（非拥有，随帧存活）
        };

        /**
         * @brief WebSocket 阶段：101 之后在这条连接上跑业务处理器，直到任一侧收口
         *
         * @details 本阶段是升级分支的全部实现：读字节 → 喂解码器（分片重组、掩码与 RSV 校验都在
         *          解码层）→ 由 WebSocketPeer 交给业务 → 按 RFC 6455 §5.5.1 收尾。业务协程不 co_await
         *          而是显式推进，因此这条连接上任何时刻都只有一个协程在跑：会话在业务挂回 receive()
         *          时拿回控制权，业务返回（正常或抛异常）时置位标记，下一轮循环据此进入收尾。
         *
         * @note 一条连接要么 HTTP 要么 WebSocket：本阶段返回后调用方直接结束会话，不再回到
         *       keep-alive 事务循环。
         * @note 收尾时机：业务在会话等读期间返回时，会话要等这条连接下一次可读、对端关闭或
         *       空闲清扫（idleTimeout）到期才会收口——会话协程此刻挂在 socket 的读等待上，
         *       而跨协程恢复一个挂在 IO 上的协程会破坏它内部的挂起链，因此不做这种唤醒。
         *
         * @tparam Socket 传输层类型，需支持 asyncReceive/asyncSend
         * @param socket 传输层 socket 引用，其生命周期覆盖整个阶段
         * @param connection 所属连接，用于刷新空闲截止时间与查询存活；其生命周期覆盖整个阶段
         * @param limits 连接级限额，取自 HttpServerLimits
         * @param maximumInboundMessageBytes 一条入站 WebSocket 消息的字节上限，取自本会话解析器的
         *        `HttpParserLimits::maximumWebsocketMessageSize`（0 表示不设上限）：这一阶段是自由函数，
         *        拿不到会话的解析器，因此由调用方把那一个数交进来
         * @param metrics 统计采集端，可为空；为空时本条连接不更新 WebSocket 各项计数
         * @param handler 业务处理器；按值接收（惰性协程的入参必须由协程帧自己持有）
         * @param receiveBuffer 会话的接收窗口，本阶段按窗口长度整块读取
         * @param pendingLength 升级请求之后窗口里剩余的字节数：客户端可能在 101 之前就把第一帧
         *        发了过来，这些字节必须先喂给解码器
         * @param deflateWindow 本次升级的 permessage-deflate 协商结论（RFC 7692）：有值即本阶段收发按压缩走，
         *        并按其中两侧的窗口位数压/解。取值必须与 101 里回给对端的那一行一致，否则对端按明文解压缩帧
         */
        template<typename Socket>
        Core::Task<> webSocketSessionStage(Socket &socket, Core::Connection &connection, const HttpServerLimits &limits, std::size_t maximumInboundMessageBytes,
                                           HttpMetricsCollector *metrics, WebSocketHandler handler, std::vector<char> &receiveBuffer, std::size_t pendingLength,
                                           std::optional<PerMessageDeflateWindow> deflateWindow, Core::TlsPeerIdentityPtr tlsPeerIdentity)
        {
            // 帧发送路径：把一整帧按写超时约束写出去。写之前刷新截止时间的依据与 HTTP 阶段发送响应
            // 一致（HttpServerLimits::writeTimeout 约束的是「等待可写的最长空闲」，慢消费者防线）；
            // 回调按引用捕获 socket 与连接，两者都活到整条连接结束。
            // 发送契约与 HTTP 侧一致：false = 本帧未发出、连接不可再用、调用方应停止发送。两种来源——
            // 本侧已收口（WebSocketPeer 判死之后的短路，不记日志，见下）与传输失败（本次记一条）；
            // 一次失败只记一条日志（异常与非正返回值汇到同一处），不抛异常
            const auto sendFrameBytes = [&socket, &connection, &limits](const std::string_view frameBytes) -> Core::Task<bool>
            {
                connection.refreshIdleDeadline(limits.writeTimeout);

                // 本次发送的失败原因：空串表示还没失败。异常与非正返回值两条路径都不在这里直接记，
                // 而是汇到下面同一处写出，保证「一次失败只记一条日志」
                std::string failureReason;
                bool        isSucceeded = true;
                try
                {
                    // 一直写到整帧出门：asyncSend 允许部分写，而帧少一个字节对端就再也找不回边界
                    std::size_t writtenLength = 0;
                    while (writtenLength < frameBytes.size())
                    {
                        const ssize_t writeLength = co_await socket.asyncSend(frameBytes.data() + writtenLength, frameBytes.size() - writtenLength);
                        if (writeLength <= 0)
                        {
                            // 对端已在底层关闭（非正值而不是异常，见 AsyncSocket::asyncSend），
                            // 同样属于传输失败：没有异常可带，原因在收尾处补一句通用的
                            isSucceeded = false;
                            break;
                        }
                        writtenLength += static_cast<std::size_t>(writeLength);
                    }
                } catch (const Base::Exception &exception)
                {
                    // 传输层写失败（对端 RST、描述符被清扫协程关掉、等可写期间被关闭）一律视为连接
                    // 不可用：字节流已断，这里没有可发给对端的东西。原因只暂存，等收尾处记一次
                    isSucceeded   = false;
                    failureReason = exception.what();
                }

                if (!isSucceeded)
                {
                    // 异常那条自带错误码与上下文，信息量更大，因此优先采用它
                    if (failureReason.empty())
                    {
                        failureReason = "对端已关闭连接或连接不可用";
                    }
                    LOG_ERROR_FMT("WebSocket 会话：帧写出失败，连接已不可用，此后不再尝试发送，请停止继续发送。原因：{}", failureReason);
                    co_return false;
                }
                connection.noteBytesSent(frameBytes.size());
                co_return true;
            };

            // 对端对象由会话与集线器共享所有权：业务把它订阅进 WebSocketHub 之后，集线器的写协程
            // 会在挂起期间持一份，避免会话先收口并销毁本对象后，那条协程恢复时踩到已释放内存。
            // 栈上对象做不到这一点，因此这里用 shared_ptr 并在构造后立刻登记
            const std::shared_ptr<WebSocketPeer> peer = std::make_shared<WebSocketPeer>(sendFrameBytes, metrics, connection.socket().eventLoop());
            peer->setLifetimeOwner(peer);
            peer->setTlsPeerIdentity(std::move(tlsPeerIdentity));
            peer->setPerMessageDeflate(deflateWindow);
            // 入站消息的闸门跟着本会话的解析上限走：不交这一句就等于这条通道只认出厂那 8 MiB
            peer->setMaximumInboundMessageBytes(maximumInboundMessageBytes);

            // 空闲钟按「相位时限与在途心跳的剩余预算里更早的那一个」武装：本端发过 Ping 而 Pong 没回来时
            // 截止点落在心跳时限上，到点由 TcpServer 的清扫协程按既有的那一拍收掉这条连接——不新起线程，
            // 也不在这里另挂一个定时器协程（那要把唤醒打在别人正挂着的读等待上）。
            // 回调抓对端的地址而不是栈上那份 shared_ptr 的地址：集线器会替对端续命，它可能比本协程帧
            // 活得久，而回调只在对端存活期间从它自己的方法里被调用，这个地址因此始终有效
            const WebSocketPeer *const peerAddress     = peer.get();
            const auto                 armIdleDeadline = [&connection, &limits, peerAddress]
            { connection.refreshIdleDeadline(peerAddress->idleBudgetWithin(limits.idleTimeout, std::chrono::steady_clock::now())); };
            peer->setPongTimeout(limits.webSocketPongTimeout, armIdleDeadline);

            bool isBusinessFinished = false;

            // 业务协程的包装：返回（正常或抛异常）之后置位标记。闭包按引用捕获上面那个局部，
            // 而业务协程帧的存活期短于本阶段，因此引用始终有效
            const auto runBusiness = [&isBusinessFinished](WebSocketHandler businessHandler, WebSocketPeer &businessPeer) -> Core::Task<>
            {
                try
                {
                    co_await businessHandler(businessPeer);
                } catch (const std::exception &exception)
                {
                    // 101 已经上线，此刻没有任何可以回给对端的东西：原因只能进日志
                    LOG_ERROR_EXCEPTION(exception, "WebSocket 会话：业务处理器抛出异常，已按连接不可用收口，原因：{}", exception.what());
                } catch (...)
                {
                    LOG_ERROR_FMT("WebSocket 会话：业务处理器抛出非标准异常（无 what() 描述），已按连接不可用收口");
                }
                isBusinessFinished = true;
            };

            // 启动业务：跑到首次 receive() 或首个 send*() 挂起为止（返回则标记已结束）
            Core::Task<> businessTask = runBusiness(std::move(handler), *peer);
            businessTask.handle().resume();

            // 客户端可能在 101 之后立刻发帧：窗口里剩下的字节先喂给解码器，别把它丢了
            WebSocketFeedStatus feedStatus = WebSocketFeedStatus::Accepted;
            if (pendingLength > 0)
            {
                feedStatus = peer->feedBytes(receiveBuffer.data(), pendingLength);
            }

            // 读循环：读 → 喂解码器 → 交给业务。等下一段字节前按空闲容忍度计时，依据是
            // HttpServerLimits::idleTimeout 的语义「两次能收到字节之间的容忍时长」——WebSocket
            // 阶段没有「半条报文」这一相位，帧与帧之间的间隔就是这条连接的空闲；本端发过 Ping 而 Pong
            // 还没回来时，那一拍由 armIdleDeadline 折进心跳时限，取两者里更早的一个
            while (feedStatus == WebSocketFeedStatus::Accepted && !isBusinessFinished && peer->isOpen() && connection.isAlive())
            {
                armIdleDeadline();

                ssize_t receivedLength = 0;
                try
                {
                    receivedLength = co_await socket.asyncReceive(receiveBuffer.data(), receiveBuffer.size());
                } catch (const std::exception &)
                {
                    // 传输层读失败（对端 RST、描述符被清扫协程关掉）：字节流已断，按收口处理
                    break;
                }
                if (receivedLength <= 0)
                {
                    // 0 是对端正常关闭，负值是连接不可用，两者都只剩收尾
                    break;
                }
                connection.noteBytesReceived(static_cast<std::size_t>(receivedLength));

                // 一段字节一次喂完：解码器内部按帧推进，产出即排队交给业务
                feedStatus = peer->feedBytes(receiveBuffer.data(), static_cast<std::size_t>(receivedLength));
            }

            // 收尾（RFC 6455 §5.5.1）：任一侧收口都要结束会话，本侧尚未发起关闭且没有在途写时补一条
            // Close。业务仍有帧在写时不插这一条——两条写路径的字节会在连接上互相穿插，此刻直接结束
            // 会话（§7.1.7 允许服务端不等关闭握手就断开 TCP）
            if (feedStatus == WebSocketFeedStatus::DecodeError)
            {
                // 帧格式违规回 1002、文本负载非法回 1007、体量越界回 1009：三类失败对端的处置不同，
                // 不能合成一个码。具体是哪一类由 WebSocketPeer 按失败来源给出，会话只负责发出与收口
                const std::uint16_t errorCode = peer->decodeErrorCloseCode();
                LOG_ERROR_FMT("WebSocket 会话：对端违反 RFC 6455，按状态码 {} 关闭连接，原因：{}", errorCode, peer->decodeErrorText());

                // 协议错误收口单独计数：三个关闭码合并为一类（都是对端违反 RFC 6455 造成的收口），
                // 具体是哪一个已在上面那条日志里，细分三档对监控没有增量信息
                if (metrics != nullptr)
                {
                    metrics->countWebSocketProtocolErrorClose();
                }

                if (peer->isOpen() && !peer->isWriteInFlight())
                {
                    [[maybe_unused]] const bool isErrorCloseSent = co_await peer->close(errorCode);
                }
            } else if (peer->isPongDeadlinePassedAt(std::chrono::steady_clock::now()))
            {
                // 死因是「Ping 发出去了而 Pong 没回来」，与「这条连接一直很闲」不是一回事，日志按前者写；
                // 也不给一个不回心跳的对端补 Close。判据刻意不看 isOpen()/isBusinessFinished：清扫协程关掉
                // 描述符之后，业务那一侧的写出失败与会话的读失败谁先落地由调度决定，看了这两者就会在
                // 一侧漏记（Linux 实测漏的那次正是业务先写完失败、把 isBusinessFinished 置了起来）
                LOG_ERROR_FMT("WebSocket 会话：本端发出 Ping 后 {} 毫秒没有收到 Pong，判定对端已死，本侧收口", limits.webSocketPongTimeout.count());
                peer->markClosed();
            } else if (peer->isOpen() && !peer->isWriteInFlight())
            {
                // 业务返回、对端关闭或读超时：本侧主动发起正常关闭
                [[maybe_unused]] const bool isNormalCloseSent = co_await peer->close(kWebSocketNormalClosureCode);
            }

            // 收口（先唤醒再销毁）：业务可能挂在 receive() 上，也可能挂在写等待上（对端不再读、
            // 发送缓冲占满）。两种都要唤醒——关掉套接字会让挂起的 I/O 等待以失败结束，业务随即
            // 拿到那句 false。随后等它跑完自己的收尾，本帧才结束。
            // 顺序不能颠倒：直接 co_return 会让业务帧随本帧一起销毁，false 与它的收尾代码全部丢失
            peer->markClosed();
            peer->wakeDeliveryWaiter();
            // 集线器会替登记过共享所有权的对端续命：它可能比本阶段帧活得久，而空闲刷新回调捕获着
            // connection 与 limits 的引用。收尾时把回调清掉，此后本对象再触发刷新也不会碰到已销毁的会话
            peer->setPongTimeout(std::chrono::milliseconds{0}, {});
            socket.close();
            co_await businessTask;
        }

        /**
         * @brief 模板化的 HTTP 保持活跃事务循环。
         *
         * @details 承载全部 HTTP/1.1 协议逻辑：跨读取的缓冲管理、报文定界、增量解析、
         *          路由分发、Keep-Alive 判定与分片发送。传输层用模板参数区分，
         *          普通 TCP（Core::AsyncSocket）与 TLS（Core::TlsSocket）走同一份代码，
         *          避免两条实现路径各自漂移。
         *
         * @note 出错就收口，不原地复位后接着用：解析器一旦 Error 就进入粘滞错误态，
         *       而此刻字节流的边界已不可信，继续复用的风险高于断开重连。
         *       需要回 4xx 告诉客户端原因的，发完再断。
         * @note 超时判定不在本协程里做（清扫协程关掉连接后本帧可能立刻销毁，挂起的定时等待会
         *       指向已释放的帧）：这里只按相位把时限刷进 connection 的空闲截止时间，
         *       到点关连接由 TcpServer 的清扫协程负责。
         * @note 发送契约（sendResponse 及流式/握手两条写出路径共用）：false = 本段未发出、连接不可
         *       再用、调用方应停止继续写并收口。两种来源：本侧已收口（本循环一旦判定连接写不出去，
         *       后续写出直接短路且不记日志——首个失败已记过原因）与传输失败（对端关闭或复位、描述符
         *       被关闭、等可写期间被关闭，本次记一条）。一次失败只留一条日志，不抛异常；序列化与用法
         *       错误（未进流式模式、未装配发送回调、控制帧超长等）仍走框架的 logic_error 分支
         *
         * @tparam Socket 传输层类型，需支持 asyncReceive/asyncSend
         * @param socket        传输层 socket 引用
         * @param cancelable    所属连接的取消源，用于把连接级停止转成本请求的协作式取消
         * @param router        路由器
         * @param parser        HTTP 增量解析器，由会话持有
         * @param receiveBuffer 跨次读取存续的接收缓冲，由会话持有
         * @param isAlive       连接存活谓词，每轮事务与每次挂起前检查
         * @param connection    所属连接，用于按相位刷新空闲截止时间并维护在途工作标记；其生命周期必须覆盖整个循环
         * @param limits        连接级限额，取自 HttpServerLimits；0 字段表示关闭对应项保护
         * @param metrics       统计采集端，可为空；为空时请求计数、状态码分类、延迟直方图与
         *                      WebSocket 各项计数都不更新
         * @param requestIdGenerator request-id 生成器，可为空；为空时不为请求落定 request-id，
         *                          响应也不带 x-request-id
         * @param memoryBudget    在途正文字节的全局预算，可为空；为空时正文不受该预算约束
         */
        template<typename Socket>
        Core::Task<> httpKeepAliveLoop(Socket &socket, Core::Cancelable &cancelable, Router &router, HttpParser &parser, std::vector<char> &receiveBuffer,
                                       const std::function<bool()> &isAlive, Core::Connection &connection, const HttpServerLimits &limits, HttpMetricsCollector *metrics = nullptr,
                                       const HttpRequestIdGenerator *requestIdGenerator = nullptr, HttpMemoryBudget *memoryBudget = nullptr)
        {
            // 接收窗口里尚未交给解析器的字节数。窗口只用来「接住刚到的字节」：正文由解析器
            // 边收边存，跨读的半行也由解析器自己拼，因此这里永远是「窗口开头的一段」，
            // 解析器消费多少就把后面剩的挪到开头，不需要按报文体量扩容
            std::size_t windowLength = 0;

            bool keepAlive = true;

            // 本连接已服务的请求条数：达到 maximumRequestsPerConnection 后回完当前响应即收口，
            // 避免同一客户端长期占着一条连接不放
            std::size_t servedRequestCount = 0;

            // 解析器里是否已攒着半条请求：读超时只在「本请求已经开始」之后才顶替空闲容忍度，
            // 否则每轮等待都会把截止时间刷回更宽松的空闲值，读超时形同虚设
            bool isRequestInProgress = false;

            // 请求头总预算：从本条请求的首字节起算，到头部块收齐为止。状态放在本协程帧里，
            // 因为同一个循环同时服务明文与 TLS 两条通道，而预算只属于当前这条连接
            std::chrono::steady_clock::time_point requestHeaderDeadline{};
            bool                                  hasRequestHeaderDeadline{false};
            // 尾段预算：进入 trailer 段时另起一份，报文收齐或本条报文收口时清除
            std::chrono::steady_clock::time_point requestTrailerDeadline{};
            bool                                  hasRequestTrailerDeadline{false};

            // 首字节到达时武装头预算；时限为 0 表示关闭这项保护
            const auto armRequestHeaderDeadline = [&]()
            {
                hasRequestHeaderDeadline = limits.requestHeaderTimeout > std::chrono::milliseconds::zero();
                if (hasRequestHeaderDeadline)
                {
                    requestHeaderDeadline = std::chrono::steady_clock::now() + limits.requestHeaderTimeout;
                }
            };

            // 本条报文收尾时清预算：头部块收齐、无正文 Done、应答后的流水线复位与解析错误收口都走这里；连接因读失败等结束靠协程帧销毁，不经过它
            const auto clearRequestHeaderDeadline = [&]() { hasRequestHeaderDeadline = false; };

            // 尾段是头块之后的第二段字段：单独一份总预算，避免分块正文收完后退回只按读间隔计时
            const auto clearRequestTrailerDeadline = [&]() { hasRequestTrailerDeadline = false; };

            // 解析推进到尾段时武装尾段预算：从进入它的那一刻起算，已在计时则不重起。
            // 主读循环、流式派发的正文泵与排空循环都要经过这里，否则那两条路径只按读间隔计时；
            // 时限为 0 表示关闭这项保护
            const auto armRequestTrailerDeadline = [&]()
            {
                if (!hasRequestTrailerDeadline && parser.isReceivingTrailer() && limits.requestHeaderTimeout > std::chrono::milliseconds::zero())
                {
                    requestTrailerDeadline    = std::chrono::steady_clock::now() + limits.requestHeaderTimeout;
                    hasRequestTrailerDeadline = true;
                }
            };

            // 读相位的截止时间：等新请求按空闲容忍度；请求已经开始则用 readTimeout，
            // 头预算或尾段预算在计时时再叠加各自的剩余量，取更早到期的那个
            const auto refreshReadPhaseDeadline = [&]()
            {
                if (!isRequestInProgress)
                {
                    connection.refreshIdleDeadline(limits.idleTimeout);
                    return;
                }

                std::chrono::milliseconds phaseTimeout = limits.readTimeout;
                if (hasRequestHeaderDeadline)
                {
                    // 已过期时用 1ms 而不是 0：refreshIdleDeadline(0) 的语义是关闭保护
                    std::chrono::milliseconds headerRemaining = std::chrono::duration_cast<std::chrono::milliseconds>(requestHeaderDeadline - std::chrono::steady_clock::now());
                    if (headerRemaining <= std::chrono::milliseconds::zero())
                    {
                        headerRemaining = std::chrono::milliseconds{1};
                    }
                    // readTimeout 为 0 表示读超时关闭，此时只由头预算约束
                    phaseTimeout = phaseTimeout > std::chrono::milliseconds::zero() ? std::min(phaseTimeout, headerRemaining) : headerRemaining;
                }
                if (hasRequestTrailerDeadline)
                {
                    std::chrono::milliseconds trailerRemaining = std::chrono::duration_cast<std::chrono::milliseconds>(requestTrailerDeadline - std::chrono::steady_clock::now());
                    if (trailerRemaining <= std::chrono::milliseconds::zero())
                    {
                        trailerRemaining = std::chrono::milliseconds{1};
                    }
                    phaseTimeout = phaseTimeout > std::chrono::milliseconds::zero() ? std::min(phaseTimeout, trailerRemaining) : trailerRemaining;
                }
                connection.refreshIdleDeadline(phaseTimeout);
            };

            // 响应对象按连接复用（每轮开头 reset）：容器容量跨请求保留，
            // 让「每条报文都重新长一遍头部容器」这笔开销消失
            HttpResponse response;

            // 本连接占用的全局正文额度：收正文时逐次补，应答完归还，异常退出由它自己的析构兜底
            HttpMemoryBudget::Reservation bodyBudget(memoryBudget);

            // 连接被关停时把它转成本次请求的协作式取消：业务只认 request.cancelToken() 一处。
            // 只注册一次、覆盖整条连接：回调指向解析器内部那个按连接复用的请求对象，
            // 因此不必跟着每条报文走——那会让每个请求都付一次停止回调的注册开销。
            // 对象在循环外构造，作用域覆盖整个 keep-alive 循环，析构即注销
            ConnectionCancelForwarder cancelForwarder(cancelable, parser.request());

            // 请求正文流：按连接装配一次（请求对象跨请求复用同一个），普通与流式两种派发共用。
            // 泵在每次流式派发前绑定（见 streaming 分支），普通派发下流只需交付已缓冲的正文
            HttpRequestBody bodyStream;
            parser.request().setBodyStream(&bodyStream);

            // 本条连接是否已被判定写不出去（一次传输失败之后即置位）。置位后所有写出都短路：
            // 连接已不可再用，重试注定失败，短路既省一次系统调用，也让同一次连接故障只留下一条日志
            bool isConnectionUnusable = false;

            // 一次失败只留一条日志：普通分段写与零拷贝发送两条路径共用这段收口逻辑。
            // 失败原因优先采用异常自带的那条（错误码与上下文更全），没有异常可带时补一句通用的：
            // 对端关闭在底层是「非正返回值」而不是异常（见 AsyncSocket::asyncSend）
            const auto recordSendFailure = [&isConnectionUnusable, &metrics](std::string failureReason)
            {
                if (failureReason.empty())
                {
                    failureReason = "对端已关闭连接或连接不可用";
                }
                LOG_ERROR_FMT("HttpSession: 响应写出失败，连接已不可用，本条响应未完整发出，请停止继续写并收口连接。原因：{}", failureReason);

                // 连接从此不再尝试写出：本侧收口。计数挂在翻转上，一条连接至多记一次——
                // 「异常 + 非正返回值」两条来源汇到这里，短路后的重试不再进这个函数
                if (!isConnectionUnusable)
                {
                    if (metrics != nullptr)
                    {
                        metrics->countWriteAbortedConnection();
                    }
                    isConnectionUnusable = true;
                }
            };

            // 发出响应：把「头部块 + 正文」作为两段提交，正文因此不必先拷进头部块。
            // 传输层支持聚合写（AsyncSocket）时是一次系统调用提交两段；TLS 记录层只接受
            // 单块明文，退回两次顺序发送——两者都在数据语义上等价，差别只在是否多一次拷贝。
            // 视图指向的数据活到本次 co_await 结束（响应对象活得更久，序列化结果活在这个
            // 完整表达式里），因此引用捕获是安全的。
            //
            // 发送契约（本会话的全部写出路径共用：普通响应、流式正文段、101 握手应答、4xx 错误响应）：
            // false = 本段未发出、连接不可再用、调用方应停止继续写并收口。两种来源——本侧已收口
            // （见上面的短路，此前必已记录过收口原因，不再记日志）与传输失败（对端正常关闭或复位、
            // 描述符被清扫协程关掉、等可写期间连接被关闭，本次记一条）。一次失败只记一条日志，不抛异常；
            // 只有非传输层的异常（如内存不足）才继续外抛
            const auto sendResponse = [&socket, &connection, &limits, &isConnectionUnusable, &recordSendFailure](const std::string_view head,
                                                                                                                 const std::string_view body) -> Core::Task<bool>
            {
                // 本侧已收口：不记日志——首个失败已经交代过原因，业务重试与流式收尾再各记一条
                // 只会把同一件事刷成好几行
                if (isConnectionUnusable)
                {
                    co_return false;
                }

                // 发送前把截止时间刷成写超时：对端只连不读（慢消费者）时写侧会一直挂起，
                // 超过容忍度就由清扫协程收口，而不是把连接永远挂在发送上。
                // 时限为 0 时这里等于清除截止时间，连接退回「不受写超时约束」
                connection.refreshIdleDeadline(limits.writeTimeout);

                // 本次发送的失败原因：空串表示还没失败。异常与非正返回值两条路径都不在这里直接记，
                // 而是汇到下面同一处写出，保证「一次失败只记一条日志」
                std::string failureReason;
                bool        isSucceeded = false;
                try
                {
                    if constexpr (requires { socket.asyncSendVectored(nullptr, 0); })
                    {
                        // 两种情形都走聚合写：它内部按游标推进到全部发出为止，而单缓冲的 asyncSend
                        // 只发一次就返回（底层 send 按缓冲区余量截断）。头部少一个字节，对端解析
                        // 从此错位——发送缓冲接近满时（上一条大响应还在向慢客户端排空）这是必然，
                        // 不是理论风险。TLS 分支不适用该结论：SSL_write 默认整块成功才返回
                        const Platform::Socket::WriteBuffer buffers[2] = {
                                {head.data(), head.size()},
                                {body.data(), body.size()},
                        };
                        // 无正文时只提交头部一段：长度为 0 的段没有任何意义，少传一段就少一处待验证的组合
                        const std::size_t segmentCount = body.empty() ? 1 : 2;
                        isSucceeded                    = (co_await socket.asyncSendVectored(buffers, segmentCount)) > 0;
                    } else
                    {
                        // TLS 只接受单块明文：头部与正文分两次顺序发送，头部没出门就不必再发正文。
                        // 两段各自都要按游标推到发完：一次 SSL_write 只能吃掉发送缓冲的余量，
                        // 只判返回值正负等于把截断的响应当成已交付（状态 200、content-length 与实收不符）
                        if (co_await sendBlockCompletely(socket, head))
                        {
                            isSucceeded = body.empty() || co_await sendBlockCompletely(socket, body);
                        }
                    }
                } catch (const Base::Exception &exception)
                {
                    // 字节流已断（对端 RST、描述符被清扫协程关掉、等可写期间被关闭）：这条响应
                    // 的剩余段与终止块都不会再发出去。原因只暂存在这里，等收尾处连同结论一起记一次
                    failureReason = exception.what();
                }

                if (!isSucceeded)
                {
                    recordSendFailure(std::move(failureReason));
                    co_return false;
                }
                connection.noteBytesSent(head.size() + body.size());
                co_return true;
            };

            // 零拷贝发送（sendfile）：头部仍走普通写出（含写超时刷新与失败收口），正文交给内核
            // 从文件页缓存直接推给协议栈，不经过用户态视图——省掉整份正文的拷贝与映射首触缺页。
            // 失败契约与 sendResponse 完全一致：false = 本段未发出、连接不可再用、调用方应停止
            // 继续写并收口；本侧已收口则短路且不记日志（首个失败已交代过原因）
            const auto sendResponseWithZeroCopyBody = [&socket, &connection, &limits, &isConnectionUnusable,
                                                       &recordSendFailure](const std::string_view head, const HttpResponse::ZeroCopyBody zeroCopyBody) -> Core::Task<bool>
            {
                if (isConnectionUnusable)
                {
                    co_return false;
                }

                // 发送前把截止时间刷成写超时：与 sendResponse 同源，慢消费者同样在这里被收口
                connection.refreshIdleDeadline(limits.writeTimeout);

                std::string failureReason;
                bool        isSucceeded = false;

                // TLS 记录层没有零拷贝发送（不在这条连接的能力集里）：能力探测在编译期落空，
                // 调用方只在探测通过时才会走到这里，本分支因此不会被选到
                if constexpr (requires { socket.asyncSendFile(0, std::uint64_t{}, std::size_t{}); })
                {
                    try
                    {
                        // 头部必须整块出门：asyncSend 允许部分写（内核按缓冲区余量截断返回值），
                        // 少一个字节，后面的正文就会和缺口错位，因此按已写长度续发到齐
                        // ——与 WebSocket 帧的写法一致
                        std::size_t writtenHeadLength = 0;
                        while (writtenHeadLength < head.size())
                        {
                            const ssize_t headWriteLength = co_await socket.asyncSend(head.data() + writtenHeadLength, head.size() - writtenHeadLength);
                            if (headWriteLength <= 0)
                            {
                                break;
                            }
                            writtenHeadLength += static_cast<std::size_t>(headWriteLength);
                        }

                        if (writtenHeadLength == head.size())
                        {
                            isSucceeded = (co_await socket.asyncSendFile(zeroCopyBody.fileDescriptor, zeroCopyBody.offset, zeroCopyBody.length)) > 0;
                        }
                    } catch (const Base::Exception &exception)
                    {
                        // 传输层失败（对端关闭或复位、描述符被关闭、文件被截断）：原因暂存，
                        // 与普通路径汇到同一处记录
                        failureReason = exception.what();
                    }
                }

                if (!isSucceeded)
                {
                    recordSendFailure(std::move(failureReason));
                    co_return false;
                }
                // 零拷贝的正文由内核直接从文件读出，这里记的是「交给传输层的量」而不是用户态拷贝量
                connection.noteBytesSent(head.size() + static_cast<std::size_t>(zeroCopyBody.length));
                co_return true;
            };

            // 流式响应的发送回调：把一段字节直接写到这条连接。复用上面那条分段/聚合写路径，
            // 因此 writeChunk 的每一段都是当场流出去的，不存在「先攒在内存里再整块发」的中间态；
            // 写之前的空闲截止时间刷新也在 sendResponse 里，流式期间的长写同样受写超时约束。
            // 回调引用本协程帧里的 socket 与连接，它们活到整条连接结束，故按连接装配一次即可。
            // 传输层失败由 sendResponse 折成 false，本回调因此不抛异常——这正是
            // HttpResponse::writeChunk 文档里「false 即本段未发出、连接不可再用」得以成立的地方；
            // 连接被判死之后的短路（含本侧已收口）也由 sendResponse 一处承担，故这里不再重复记日志
            const auto sendChunkSegment = [&sendResponse](const std::string_view segment) -> Core::Task<bool> { co_return co_await sendResponse(segment, std::string_view{}); };

            // 装配给按连接复用的响应对象：它绑定的是这条连接而不是某一条报文，因此装一次就够，
            // reset() 也不会把它清掉（只清流式模式标记）。装配必然早于任何一次路由
            response.setChunkSender(sendChunkSegment);

            // 中间响应（1xx）的写出通道：一条独立报文——状态行 + 给定字段 + 空行，不带正文，
            // 也不读不写本响应的状态与头部。写路径与流式分段共用 sendResponse，因此同样受写超时约束，
            // 传输失败折成 false（口径与 ChunkSender 逐字相同）。
            // 会话自己回 100（Expect: 100-continue）也走这一条：两处各写一份字面量的话，
            // 「处理器发的 1xx」与「会话发的 100」迟早长出不一样
            response.setInformationalWriter(
                    [&sendResponse, &metrics](const int statusCode, const std::vector<HttpResponse::InformationalHeaderField> &fields) -> Core::Task<bool>
                    {
                        // 文本形状由 HttpResponse 负责（一条独立报文：状态行 + 字段 + 空行，
                        // 不补 Date/Server/content-length），这里只管写
                        if (!co_await sendResponse(HttpResponse::informationalMessage(statusCode, fields), std::string_view{}))
                        {
                            co_return false;
                        }
                        // 中间响应只落状态码类，不落延迟样本：它不是「这条请求的答复」，
                        // 拿它的时间当样本会把直方图写脏
                        if (metrics != nullptr)
                        {
                            // 中间响应拿不到「这条请求最终走了哪条路由」的可靠上下文：按哨兵记账，
                            // 不在这里临时猜一条路由
                            metrics->countResponseStatus(statusCode, kHttpRouteUnmatchedLabel);
                        }
                        co_return true;
                    });

            // 把异常的指针取成可读文本：流式响应中途失败时头部已经上线，改状态码已不可能，
            // 日志是唯一能交代原因的地方
            const auto describeException = [](const std::exception_ptr &exceptionPointer) -> std::string
            {
                if (!exceptionPointer)
                {
                    return {};
                }

                std::string description;
                try
                {
                    std::rethrow_exception(exceptionPointer);
                } catch (const std::exception &exception)
                {
                    description = exception.what();
                } catch (...)
                {
                    // 非标准异常没有 what()：给一句中文占位，好过把它当成「没有异常」
                    description = "非标准异常（无 what() 描述）";
                }
                return description;
            };

            // 上一趟是否把整个窗口读满了：这是「内核里还有字节没取走」的唯一可见证据，
            // 用它决定下一趟要不要把窗口翻倍（见 kInitialReceiveWindowLength 的说明）
            bool lastReadFilledWindow{false};

            // 读一次网络字节到窗口剩余空间。返回 0 表示对端正常关闭，负值表示连接不可用
            const auto readIntoWindow = [&isAlive, &connection, &receiveBuffer, &socket, &windowLength, &lastReadFilledWindow]() -> Core::Task<ssize_t>
            {
                // 挂起前先复查存活：对端断开或被服务器强制关闭时不该再多读一次
                if (!isAlive())
                {
                    co_return -1;
                }

                // 窗口挡满时才需要读：调用点保证「窗口里没有未解析的字节」到这里来，
                // 因此下面这几句是把窗口整体腾空，而不是在已有数据后面追加
                if (receiveBuffer.size() == 0)
                {
                    receiveBuffer.resize(kInitialReceiveWindowLength);
                } else if (lastReadFilledWindow && receiveBuffer.size() < kReceiveWindowLength)
                {
                    // 读满过 = 对端还在发：翻倍，最多到既有那一档 8 KiB
                    receiveBuffer.resize(std::min(receiveBuffer.size() * 2, kReceiveWindowLength));
                }
                windowLength = 0;

                try
                {
                    const ssize_t receivedLength = co_await socket.asyncReceive(receiveBuffer.data(), receiveBuffer.size());
                    lastReadFilledWindow         = receivedLength == static_cast<ssize_t>(receiveBuffer.size());
                    if (receivedLength > 0)
                    {
                        connection.noteBytesReceived(static_cast<std::size_t>(receivedLength));
                    }
                    co_return receivedLength;
                } catch (const std::exception &)
                {
                    // 传输层读失败（对端 RST、描述符被 close() 关掉、TLS 记录错误）一律视为连接不可用：
                    // 字节流已经断了，这里没有任何可发给对端的东西，也无处可发
                    co_return -1;
                }
            };

            // 派发前的公共准备（普通与流式两条派发路径共用）。request-id 在进入业务之前落定：
            // 中间件、业务与日志读到的都是同一个值；生成器缺席时保持空 id，业务侧读 requestId()
            // 得到空串即为「未采集」。响应对象按连接复用，复用必须配一次复位，
            // 否则上一条报文的头部会跟着下一条发出去
            const auto prepareRequestDispatch = [&](HttpRequest &request, HttpResponse &response)
            {
                if (requestIdGenerator != nullptr)
                {
                    requestIdGenerator->resolveInto(request);
                }
                // 来源地址与 request-id 排在同一处落定：业务处理器的签名里只有请求与响应两个对象，
                // 而「这条请求从哪来」只有会话知道。取的是按连接缓存的那一份（每连接一次取址、一次格式化），
                // 派发路径上因此一次堆分配也不付。开了 PROXY 协议时这里就是代理交来的真实来源
                request.setRemoteAddress(connection.cachedRemoteAddress());
                // 传输层这一格也排在派发之前：h1 的保活循环被模板复用到 TLS 与明文两种套接字上
                // （HttpsServer 认不出 h2 的 ALPN 就走这条路），会话自己报得出加密与否，业务不必猜
                request.setOverTls(connection.isSecureTransport());
                request.setTlsPeerIdentity(connection.tlsPeerIdentity());
                response.reset();
                response.setHttpVersion(request.httpVersion()); // 状态行版本跟随请求，不硬编码 1.1
                // HEAD 的响应只有头部、没有正文（RFC 9112 §6.1）：流式路径下分块帧与终止块都算正文，
                // 发送侧按这个标记一并不发；头部照发（它描述的是 GET 会返回什么）
                if (request.method() == HttpMethod::HEAD)
                {
                    response.suppressStreamingBody();
                }
            };

            // 流式正文的泵（流式派发路径专用）：推进一步就交还——窗口里有未解析字节就先解析一段，
            // 否则从连接再读一批。一次只推进一段，保证处理器按网络到达批次拿到正文（而不是被
            // 攒到收齐后整块交付）；返回 false 表示连接不可用（读失败或对端断开）
            const auto pumpStreamingBody = [&]() -> Core::Task<bool>
            {
                if (windowLength != 0)
                {
                    const ParseStatus pumpStatus   = parser.parse(receiveBuffer.data(), windowLength);
                    const std::size_t pumpConsumed = parser.consumedByteCount();

                    // 契约：NeedMore 意味着本段输入已被全部消费（与主循环同一守卫）
                    if (pumpStatus == ParseStatus::NeedMore && pumpConsumed == 0)
                    {
                        throw Base::LogicException("HttpSession: 解析器未消费任何字节却要求更多输入，窗口无法推进");
                    }
                    if (pumpConsumed != 0)
                    {
                        const std::size_t pumpRemaining = windowLength - pumpConsumed;
                        if (pumpRemaining != 0)
                        {
                            std::memmove(receiveBuffer.data(), receiveBuffer.data() + pumpConsumed, pumpRemaining);
                        }
                        windowLength = pumpRemaining;
                    }
                    armRequestTrailerDeadline();
                    co_return true;
                }

                // 正文在途：时限按读相位（readTimeout 的相邻读间隔，尾段另有总预算折进来）
                refreshReadPhaseDeadline();
                const ssize_t receivedLength = co_await readIntoWindow();
                if (receivedLength <= 0)
                {
                    co_return false;
                }
                windowLength = static_cast<std::size_t>(receivedLength);
                refreshReadPhaseDeadline();
                co_return true;
            };

            // 保活连接上逐条响应共用的头部序列化缓冲：把「每响应一次 malloc/free」压成「整条连接
            // 第一条响应一次」。只在 respondAndFinish 里按顺序清-填-发，协程在本连接上串行推进，
            // 不存在与下一条报文并发改写它的窗口
            std::string reusedHeadBuffer;

            // 响应收尾（普通与流式两条派发路径共用）：计数与上限判定 → 流式响应补终止块 /
            // 普通响应整块发出 → 统计与日志 → 复位解析器等连接状态。返回 true 表示连接可继续
            // 服务下一条报文，false 表示会话应当立即结束（发送失败或强制收口）。
            // isForceClose 供流式派发路径传入两个收口来源：正文排空时对端断开、正文中途解析失败
            const auto respondAndFinish = [&](HttpRequest &request, HttpResponse &response, const std::exception_ptr &handlerException,
                                              const std::chrono::steady_clock::time_point requestReceivedTime, const bool isForceClose) -> Core::Task<bool>
            {
                // 计数与上限：达到上限就让 keepAlive 变 false，从而走既有的
                // 「补 Connection: close 并收口」逻辑，而不是另开一条收尾路径
                ++servedRequestCount;
                const bool isRequestLimitReached = limits.reachesPerConnectionRequestCap(servedRequestCount);

                // 流式响应且头部已随首段正文上线（见 HttpResponse::writeChunk）：对端手里已经有
                // 状态行与头部，此刻既改不了状态码、也补不了 Connection: close，收尾只剩补终止块
                const bool             isChunkedHeadSent = response.isChunkedResponse() && response.hasSentChunkedHead();
                const std::string_view requestIdView     = request.requestId();

                bool keepAlive = true;

                if (isChunkedHeadSent)
                {
                    // chunked 的 0\r\n\r\n 本身就是消息边界，连接因此按 RFC 9112 §7.1 照常可以复用：
                    // 是否保活仍按 shouldKeepAlive() 判定（请求或业务显式写了 close 就收口），
                    // 不因为是流式响应就强行声明 close —— 那会把「消息边界」与「连接存续」混为一谈。
                    // 业务抛异常是唯一例外：正文只发了一半，复用这条连接会让下一条报文接在半成品之后
                    keepAlive = !isForceClose && !handlerException && HttpSession::shouldKeepAlive(request, response) && !isRequestLimitReached;

                    if (handlerException)
                    {
                        // 头部已上线，任何「改 500」都是不可能的：对端已经按原状态码读到了状态行与
                        // 前半段正文，这里只能补终止块让它的消息收完整，并把原因记进日志
                        LOG_ERROR_FMT("HttpSession: 流式响应的业务处理中途抛出异常，头部已上线无法改写状态码，"
                                      "已补终止块并收口连接。request-id {}，路径 {}，原因：{}",
                                      requestIdView, request.uri(), describeException(handlerException));
                    }

                    // 头部已在 writeChunk 里上线，这里只补终止块，不再重复发头部。
                    // HEAD：终止块同样是正文的一部分，一并不发
                    if (!response.isStreamingBodySuppressed())
                    {
                        // 业务中途抛异常那一路只补裸终止块：尾部字段是业务对它自己算完的那段正文
                        // 的承诺（校验和、尾随状态），正文只发了一半就把承诺补上去，对端拿到的是一个
                        // 必然对不上的值。异常这一路连接本来也不保活，不补比补更安全
                        std::string terminatorText = handlerException ? std::string{kChunkedTerminator} : response.chunkedTerminatorText();
                        if (!co_await sendChunkSegment(terminatorText))
                        {
                            // 终止块没发出去：本条消息对端收不全，不计状态码类与延迟
                            co_return false;
                        }
                    }
                } else
                {
                    // 版本号取一次：500 改写与 Connection 头判定都要按请求版本回填，不硬编码 1.1
                    const std::string &requestVersion = request.httpVersion();

                    if (handlerException)
                    {
                        // 状态码的形状只有一份实现（applyHandlerFailureAnswer）：过载（执行器排队已满）
                        // 归 503 + Retry-After，其余异常归 500。四条通道各写一遍迟早漏一档，
                        // 而漏的那一档客户端会把「该退避」读成「别重试」
                        const bool isExecutorSaturated = applyHandlerFailureAnswer(response, handlerException, metrics);
                        if (!requestVersion.empty())
                        {
                            response.setHttpVersion(requestVersion);
                        }

                        // 成因必须落这一条：响应里只回状态码是对的（不把内部原因泄漏给对端），
                        // 但服务端这边此前一句都不记——同一函数里流式那一路（见上面 isChunkedHeadSent
                        // 分支）与 WebSocket 那一路都有日志，缺的正是这条最常走的路。
                        // 用 LOG_ERROR_EXCEPTION 而不是只拼 what()：框架异常携带的抛出点调用栈
                        // 要随这条记录交给 Sink，那是本框架异常可观测性的主要用途。
                        // request-id 与 trace id 一起带上：只看 /metrics 上多出来的一个 500，
                        // 没有这两个标识就翻不回是那一条请求。取法只有一份（traceIdTextForLog），
                        // 三条通道共用——各写一遍迟早漏掉一路。
                        // 两句文案分开：查容量的人不该被淹没在「业务处理函数抛出异常」那一句里，
                        // 而状态码取实际改写后的值，日志与线上发出去的始终是同一件事
                        const std::string traceIdText = traceIdTextForLog(request);

                        try
                        {
                            std::rethrow_exception(handlerException);
                        } catch (const std::exception &failure)
                        {
                            LOG_ERROR_EXCEPTION(failure, "HttpSession: 业务处理函数{}，已整体重置响应并按 {} 收口。request-id {}，trace {}，路径 {}，原因：{}",
                                                isExecutorSaturated ? "因执行器排队已满而被拒（过载）" : "抛出异常", response.status(), requestIdView, traceIdText, request.uri(),
                                                failure.what());
                        } catch (...)
                        {
                            LOG_ERROR_FMT("HttpSession: 业务处理函数抛出非标准异常（无 what() 描述），已整体重置响应并按 500 收口。request-id {}，trace {}，路径 {}", requestIdView,
                                          traceIdText, request.uri());
                        }
                    }

                    keepAlive = !isForceClose && HttpSession::shouldKeepAlive(request, response) && !isRequestLimitReached;

                    const bool isHttp10OrOlder = requestVersion.starts_with("HTTP/1.0") || requestVersion.starts_with("HTTP/0.9");

                    // Connection 头按判定结果补齐：断连要显式告知，1.0 保活也要显式告知，
                    // 否则对端会按自己的默认值理解这条连接，出现「一端留着、一端关掉」的错位
                    if (!keepAlive)
                    {
                        response.setHeader("connection", "close");
                    } else if (isHttp10OrOlder && !response.hasHeader("connection"))
                    {
                        response.setHeader("connection", "keep-alive");
                    }

                    // 响应自动带本次请求的 request-id，与 date 同属「自动补齐」语义：调用方显式设过
                    // 就不覆盖（业务可能想把上游网关的 id 透传下去）。放在 500 改写之后，
                    // 保证异常路径上的响应同样能被日志检索对上
                    if (!requestIdView.empty() && !response.hasHeader(kRequestIdHeaderName))
                    {
                        response.setHeader(kRequestIdHeaderName, requestIdView);
                    }

                    // HEAD 只发头部，一个正文字节都不发：正文视图在发送前换成空，而头部仍按
                    // 完整正文序列化，因此响应头部与同一路径 GET 的头部逐字节一致（含
                    // content-length，RFC 9110 §9.1）。抑制放在这里而不是响应层：响应层只有
                    // 「按状态码判定无正文」这一套语义，与 HEAD 的方法语义不是一回事
                    // （正文视图在下面两条发送分支里各自按此抑制取值）

                    // 头部序列化进连接复用的缓冲，跟随段一起提交（普通响应跟正文，流式响应跟终止块）：
                    // reusedHeadBuffer 活到本次 co_await 之后，跟随段视图指向的 response 亦然
                    response.serializeHeadInto(reusedHeadBuffer);
                    const std::string_view serializedHead = reusedHeadBuffer;

                    // 本条响应是否已经发出（零拷贝分支发出后不再走普通分段写）
                    bool isResponseSent = false;

                    // 静态文件等「整块正文来自文件映射」的响应走零拷贝发送：正文交给内核搬运，
                    // 不经用户态视图。四个条件缺一不可——传输层支持（TLS 没有该能力，探测在
                    // 编译期落空）、平台提供该原语（Windows 没有，运行期判定）、正文确实可零拷贝
                    // （堆正文与压缩后的正文都没有文件描述符）、正文足够大（见 kZeroCopySendMinimumBytes）。
                    // HEAD 的正文一个字节都不发，直接按普通路径走，避免白白多一次 sendfile 的系统调用
                    if constexpr (requires { socket.asyncSendFile(0, std::uint64_t{}, std::size_t{}); })
                    {
                        const std::optional<HttpResponse::ZeroCopyBody> zeroCopyBody =
                                Platform::Socket::supportsZeroCopySend() && request.method() != HttpMethod::HEAD ? response.zeroCopyBody() : std::nullopt;
                        if (zeroCopyBody.has_value() && zeroCopyBody->length >= kZeroCopySendMinimumBytes)
                        {
                            if (!co_await sendResponseWithZeroCopyBody(serializedHead, *zeroCopyBody))
                            {
                                // 与普通路径同约定：发送失败即收口，失败原因已由收口逻辑记过一条
                                co_return false;
                            }
                            if (metrics != nullptr)
                            {
                                metrics->countZeroCopySend();
                            }
                            isResponseSent = true;
                        }
                    }

                    if (!isResponseSent)
                    {
                        // 只有头部的响应（HEAD）与不允许带正文的状态码（1xx/204/304）都必须一个
                        // 正文字节都不发：多出去的字节会被对端当成下一条报文的开头（keep-alive 错位）
                        const bool             isBodySuppressed = request.method() == HttpMethod::HEAD || response.carriesNoContent();
                        const std::string_view responseBody     = isBodySuppressed ? std::string_view{} : response.body();
                        // HEAD 的正文段恒为空（上面已按方法取空），分块响应也不补终止块：那 5 个字节
                        // 会被对端当成下一条报文的开头。带尾部字段的分块响应补的是「终止块 + 字段段 + 空行」，
                        // 拼法只有一处（HttpResponse::chunkedTerminatorText），两条收尾出口不会分叉
                        std::string chunkedTerminator;
                        const bool  isChunkedWithBody = response.isChunkedResponse() && !response.isStreamingBodySuppressed();
                        if (isChunkedWithBody)
                        {
                            chunkedTerminator = response.chunkedTerminatorText();
                        }
                        const std::string_view trailingSegment = isChunkedWithBody ? std::string_view{chunkedTerminator} : responseBody;
                        if (!co_await sendResponse(serializedHead, trailingSegment))
                        {
                            // 发送失败：响应没有真正发出，因此不计状态码类与延迟——那会让统计把
                            // 「对端没收到」的请求算成已应答
                            co_return false;
                        }
                    }

                    // 正文（含文件映射与它持有的文件句柄）在发出之后就不需要了：空闲的
                    // keep-alive 连接会一直持有响应对象到下一次派发才复位，提前归还文件资源，
                    // 让它们的占用只覆盖真正的发送期间
                    response.releaseMappedBody();
                }

                // 响应已发出：状态码类与本次耗时（「收到完整请求」到「响应发完」）一起落账。
                // 流式响应中途出异常时正文只发了一半，落账等于把半成品记成已应答（状态码也不是真实结果），
                // 因此跳过——那条路径已经由上面的错误日志交代
                const bool isTruncatedChunkedResponse = isChunkedHeadSent && static_cast<bool>(handlerException);
                if (!isTruncatedChunkedResponse)
                {
                    const std::chrono::steady_clock::duration requestElapsed = std::chrono::steady_clock::now() - requestReceivedTime;
                    if (metrics != nullptr)
                    {
                        metrics->recordResponse(response.status(), requestElapsed, request.matchedRoute());
                    }

                    // 一条请求一条日志：request-id 同时出现在响应头与这里，客户端报的响应与服务端的
                    // 处理记录因此能按同一个键对齐。定为 Debug 是因为它落在每请求的热路径上：默认
                    // 级别下落这一行会让日志量随吞吐线性增长，需要按 id 对齐时再调低级别
                    if (!requestIdView.empty())
                    {
                        LOG_DEBUG_FMT("HttpSession: 请求已完成。request-id {}，路径 {}，状态码 {}，耗时 {}us", requestIdView, request.uri(), response.status(),
                                      std::chrono::duration_cast<std::chrono::microseconds>(requestElapsed).count());
                    }
                }

                // 应答已发出，回到「等一条新请求」的相位：不刷新的话，下一次读之前
                // 连接的截止时间还停在写超时上，对端的读空闲会比配置的空闲容忍度更早被收口
                connection.refreshIdleDeadline(limits.idleTimeout);

                // 为下一条报文复位：复位解析器（连带把请求对象重置成干净壳子）。窗口里若还有
                // 字节，那是流水线包进来的下一条报文，下一轮循环直接接着解析
                parser.reset();

                // 本条报文已服务完毕：下一条从零开始。窗口里没有余下字节时，等它的第一个字节
                // 按空闲容忍度计时；若有流水线余字节，下一轮开头会按「请求进行中」复位并武装新的头预算
                isRequestInProgress = false;
                clearRequestHeaderDeadline();
                clearRequestTrailerDeadline();
                co_return keepAlive;
            };

            while (keepAlive && isAlive())
            {
                // 窗口里还留着上一条报文收尾时没解析的字节，说明下一条请求已经开始到达：
                // 上一轮收尾刚把标志清零，这里必须按「请求进行中」复位并重新武装头预算，否则这一轮
                // 不再读新字节、直接解析余下的半条报文，后续读等待会落在空闲容忍度上，慢速攻击防线被放宽
                if (windowLength != 0 && !isRequestInProgress)
                {
                    isRequestInProgress = true;
                    armRequestHeaderDeadline();
                }

                // ---------------- 第一步：把窗口里的字节交给解析器 ----------------
                // 窗口空才去读：解析器在 NeedMore 时会把喂进去的字节全部消费掉，因此「窗口里还有
                // 未解析字节」只可能出现在 Done 之后（剩下的属于下一条报文），此时应当先解析它
                if (windowLength == 0)
                {
                    // 相位决定用哪个时限：本请求已经开始（解析器里攒着半条报文）就按读超时约束，
                    // 只有「等一条新请求的第一个字节」才用 keep-alive 空闲容忍度；头部未收齐时
                    // refreshReadPhaseDeadline 还会把请求头总预算的剩余量折进来
                    const bool isNewRequest = !isRequestInProgress;
                    refreshReadPhaseDeadline();

                    const ssize_t receivedLength = co_await readIntoWindow();
                    if (receivedLength <= 0)
                    {
                        // 对端正常关闭（0）或连接不可用（负值）：半截报文不值得回包，直接结束会话
                        co_return;
                    }
                    windowLength        = static_cast<std::size_t>(receivedLength);
                    isRequestInProgress = true;
                    if (isNewRequest)
                    {
                        // 首字节已到：请求头总预算从这一刻起算
                        armRequestHeaderDeadline();
                    }

                    // 读到字节即重新计时：慢速攻击是把一条请求拆成很多次缓慢的写入，
                    // 因此 readTimeout 约束的是「相邻两次成功读取」的间隔，而不是整条请求的读总时长；
                    // 请求头阶段另有 requestHeaderTimeout 从首字节起算，两者取更早到期的那个
                    refreshReadPhaseDeadline();
                }

                const ParseStatus status         = parser.parse(receiveBuffer.data(), windowLength);
                const std::size_t consumedLength = parser.consumedByteCount();

                // 头部块收齐即解除头预算：此后的正文读取回到 readTimeout 的间隔语义，
                // 总预算只管「首字节到头部收齐」这一段；无正文请求在 Done 时同样清除
                if (parser.isHeaderBlockComplete())
                {
                    clearRequestHeaderDeadline();
                    connection.refreshIdleDeadline(limits.readTimeout);
                } else if (status == ParseStatus::Done)
                {
                    clearRequestHeaderDeadline();
                }
                // 进入尾段另起一份总预算：分块正文收完之后不能再退回只按读间隔计时
                armRequestTrailerDeadline();
                if (status == ParseStatus::Done)
                {
                    clearRequestTrailerDeadline();
                }

                // 契约：NeedMore 意味着本段输入已被全部消费。若一个字节都没消费却还要更多，
                // 窗口就无法推进，这一轮会变成死循环——宁可当场报错，也不要静默转圈
                // 全局在途正文预算：正文是一点点攒起来的，等收齐（Done）再判就晚了——那时内存
                // 已经占住。这里每收一轮就按增量补预留，超预算立刻回 503 收口，
                // 把剩余额度留给已经收下正文的那些连接。
                // 取「解析器缓冲」与「已交给请求对象的正文」里的较大者：Done 那一轮解析器已把正文
                // 移交给请求，只看解析器缓冲会让额度在应答之前就归零，跨连接的总量上限等于没设
                const std::size_t residentBodyBytes = std::max(parser.bufferedBodyByteCount(), parser.request().body().size());
                if (!bodyBudget.growTo(residentBodyBytes))
                {
                    LOG_ERROR_FMT("HttpSession: 在途正文字节超出全局预算（已占 {} 字节），已回 503 并收口连接", memoryBudget->reservedByteCount());

                    response.reset();
                    response.setStatus(503);
                    response.setHeader("content-type", kPlainTextContentType);
                    response.setHeader("retry-after", "1");
                    response.setBody("服务繁忙，请稍后重试");
                    co_await sendResponse(response.serializeHead(), response.body());
                    co_return;
                }

                if (status == ParseStatus::NeedMore && consumedLength == 0)
                {
                    throw Base::LogicException("HttpSession: 解析器未消费任何字节却要求更多输入，窗口无法推进");
                }

                // 已消费的前缀挪掉：Done 之后剩下的字节正是流水线里的下一条报文
                if (consumedLength != 0)
                {
                    const std::size_t unconsumedLength = windowLength - consumedLength;
                    if (unconsumedLength != 0)
                    {
                        std::memmove(receiveBuffer.data(), receiveBuffer.data() + consumedLength, unconsumedLength);
                    }
                    windowLength = unconsumedLength;
                }

                if (status == ParseStatus::NeedMore)
                {
                    // RFC 9110 §10.1.1：对端声明了 Expect: 100-continue 时可能在头部之后停下等本端表态。
                    // 解析器把「头部已收齐、正文待收」合成一次性信号交出来，这里立刻回 100（每条报文一次），
                    // 否则对端要白等到自己的超时（curl 是 1 秒）才肯发正文
                    if (parser.takeContinueRequest())
                    {
                        // 走与处理器发 1xx 同一条通道：字节形状与原先那条字面量逐字相同
                        // （"HTTP/1.1 100 Continue\r\n\r\n"），但从此 100 也落进 status1xx 计数
                        if (!co_await response.sendInformational(100))
                        {
                            co_return;
                        }
                    }

                    // 流式路由：头部收齐即派发，正文由处理函数经 request.bodyStream() 边收边读。
                    // 判定用解析器的方法/URI/Host 读数（此时请求对象还是空壳；提前提交只发生在命中之后，
                    // 普通请求的「空壳到 Done」契约因此不变）
                    if (parser.isHeaderBlockComplete() && router.hasStreamingRoute(parser.method(), parser.uri(), parser.host()))
                    {
                        if (!parser.commitHeadersForStreaming())
                        {
                            throw Base::LogicException("HttpSession: 头部已收齐却无法提前提交，流式派发无法继续");
                        }

                        HttpRequest    &streamRequest = parser.request();
                        const BusyScope busyScope(connection);

                        // 本连接占用的正文额度在流式派发后同样要归还（异常路径由守卫兜底）：
                        // 流式期间缓冲上界是一批网络字节，额度语义与普通路径一致
                        struct StreamBudgetReleaseOnExit
                        {
                            HttpMemoryBudget::Reservation *reservation = nullptr; ///< 本连接占用的额度

                            ~StreamBudgetReleaseOnExit()
                            {
                                reservation->releaseAll();
                            }
                        } releaseStreamBudgetOnExit{&bodyBudget};

                        if (metrics != nullptr)
                        {
                            metrics->countParsedRequest();
                        }
                        const std::chrono::steady_clock::time_point streamRequestTime = std::chrono::steady_clock::now();

                        bodyStream.attach(parser, pumpStreamingBody);
                        prepareRequestDispatch(streamRequest, response);

                        std::exception_ptr streamHandlerException = nullptr;
                        try
                        {
                            co_await router.route(streamRequest, response);
                        } catch (...)
                        {
                            streamHandlerException = std::current_exception();
                        }

                        // WebSocket 升级与流式正文不兼容：正文可能还没读完就切换协议，之后到达的
                        // 帧会被当成正文继续解析。明确拒绝，不留一条含糊的连接
                        if (streamHandlerException == nullptr && response.isWebSocketUpgradeRequested())
                        {
                            LOG_ERROR_FMT("HttpSession: 流式正文路由登记了 WebSocket 升级，已按 500 拒绝。request-id {}，路径 {}", streamRequest.requestId(), streamRequest.uri());
                            streamHandlerException = std::make_exception_ptr(Base::LogicException("流式正文路由不支持 WebSocket 升级"));
                        }

                        // 业务可能没把正文读完：把剩余字节排空，连接才能按 keep-alive 复用；
                        // 排空时对端断开或正文解析出错都收口连接（响应仍按业务结果发出）
                        bool isForceClose = false;
                        while (!parser.isComplete() && !parser.hasError())
                        {
                            parser.discardBufferedBody();
                            if (windowLength == 0)
                            {
                                // 排空阶段同样按读相位计时：尾段的剩余预算要折进来，
                                // 不能让一次成功读取把截止时间刷回完整的 readTimeout
                                refreshReadPhaseDeadline();
                                const ssize_t drainLength = co_await readIntoWindow();
                                if (drainLength <= 0)
                                {
                                    isForceClose = true;
                                    break;
                                }
                                windowLength = static_cast<std::size_t>(drainLength);
                                refreshReadPhaseDeadline();
                            }

                            const ParseStatus drainStatus   = parser.parse(receiveBuffer.data(), windowLength);
                            const std::size_t drainConsumed = parser.consumedByteCount();
                            // 业务没读完正文时尾段在这里推进：到点即武装尾段预算，与主读循环同一份计时
                            armRequestTrailerDeadline();
                            if (drainStatus == ParseStatus::NeedMore && drainConsumed == 0)
                            {
                                throw Base::LogicException("HttpSession: 解析器未消费任何字节却要求更多输入，窗口无法推进");
                            }
                            if (drainConsumed != 0)
                            {
                                const std::size_t drainRemaining = windowLength - drainConsumed;
                                if (drainRemaining != 0)
                                {
                                    std::memmove(receiveBuffer.data(), receiveBuffer.data() + drainConsumed, drainRemaining);
                                }
                                windowLength = drainRemaining;
                            }
                        }
                        if (parser.hasError())
                        {
                            // 排空阶段才判出来的越限（例如 trailer 段把整条报文的头部条数顶过上限）：
                            // 业务已经答完，这条响应不能改成 431，只能收口连接。不留这行日志，运维看到的
                            // 就是「连接莫名被关」而没有任何原因——与 h2 那一支同一处置口径
                            LOG_WARN_FMT("HttpSession: 流式派发后排空正文时解析器报错（{}），响应仍按业务结果发出，本端随后收口连接", parser.errorMessage());
                            isForceClose = true;
                        }

                        if (!co_await respondAndFinish(streamRequest, response, streamHandlerException, streamRequestTime, isForceClose))
                        {
                            co_return;
                        }
                        continue;
                    }
                    continue;
                }

                if (status == ParseStatus::Error)
                {
                    // 出错即结束会话（不 reset 后接着复用同一条连接）。状态码按解析器给出的
                    // 失败类别映射：形态合法只是体量越界回 431/413，其余回 400。
                    // 这条路径有意不置 busy：报文没解析成功，没有在途业务要等，回完 4xx 即收口
                    HttpResponse errorResponse;
                    writeParseErrorResponse(errorResponse, parser.errorKind());

                    // 解析失败/协议错误收口单独计数，不并入已处理的请求条数：
                    // 两类流量在监控上要能分开看（前者是客户端或攻击，后者是正常业务）
                    if (metrics != nullptr)
                    {
                        metrics->countBadRequest();
                    }

                    co_await sendResponse(errorResponse.serializeHead(), errorResponse.body());

                    // 断开之前显式复位：把粘滞错误态与半成品请求一起清掉，
                    // 万一上层复用同一个解析器对象（例如把会话挪作他用），也不会读到脏请求
                    clearRequestHeaderDeadline();
                    clearRequestTrailerDeadline();
                    parser.reset();
                    co_return;
                }

                // 已收到完整请求：从这里到响应发完算「在途工作」，优雅关闭据此只等真正的在途请求，
                // 而不是把空闲 keep-alive 连接也一并等满期限。任何提前 co_return 与异常展开
                // 都会走到守卫析构，标记不会停留在「忙碌」上
                const BusyScope busyScope(connection);

                // 应答期间正文仍在内存里，回完这一轮才归还额度；异常与提前退出由函数级守卫兜底
                struct BodyBudgetReleaseOnExit
                {
                    HttpMemoryBudget::Reservation *reservation = nullptr; ///< 本连接占用的额度

                    ~BodyBudgetReleaseOnExit()
                    {
                        reservation->releaseAll();
                    }
                } releaseBodyBudgetOnExit{&bodyBudget};

                // 统计口径以「收到完整请求」为界：耗时从这里算到响应发完，条数在这里累加；
                // 时钟取一次、本轮复用，避免起止两点各取一次时钟引入偏差
                const std::chrono::steady_clock::time_point requestReceivedTime = std::chrono::steady_clock::now();
                if (metrics != nullptr)
                {
                    metrics->countParsedRequest();
                }

                // ---------------- 第三步：路由与应答 ----------------
                HttpRequest &request = parser.request();

                // 按本次派发复位正文流（上一条的交付残留不跨报文）：普通路由正文已收齐，
                // 泵不会被调用，流经「收齐后移交」路径一次交付全量正文再 EOF
                bodyStream.attach(parser, pumpStreamingBody);
                prepareRequestDispatch(request, response);

                std::exception_ptr handlerException = nullptr;
                try
                {
                    // 处理器相位按「响应产出预算」计时（writeTimeout）：本相位既不读套接字也不写，
                    // 上一次读刷出的 readTimeout 会在这里悄悄到期，把慢处理器当成空闲连接掐掉。
                    connection.refreshIdleDeadline(limits.writeTimeout);
                    co_await router.route(request, response);
                } catch (...)
                {
                    // 先存起来，等取消转发器注销之后再改写响应：
                    // 顺序反过来会让析构阶段的动作压在已重置的响应上
                    handlerException = std::current_exception();
                }

                // 取消转发器不在这里注销：它按连接注册一次（见循环前），
                // 回调指向解析器内部那个按连接复用的请求对象，跨请求依然指向正确目标

                // ---------------- 升级分支：把这条连接交给 WebSocket 处理器 ----------------
                // 业务抛异常时这次升级没有完成（可能只登记了一半），按普通 500 收口：reset() 会把
                // 升级意图一并清掉，因此下面只在业务正常返回时才认这个标记
                if (handlerException == nullptr && response.isWebSocketUpgradeRequested())
                {
                    std::string                 upgradeFailureReason;
                    WebSocketHandshakeRejection upgradeRejection{WebSocketHandshakeRejection::Other};
                    if (!isWebSocketUpgradeRequest(request, &upgradeFailureReason, &upgradeRejection))
                    {
                        // 登记了升级但请求并不构成合法握手：回错误应答让对端知道原因，随后按 close 收口。
                        // 中文原因同时进正文与日志——正文对端未必有人看，日志才是排查入口。
                        // 版本类失败另走一档：RFC 6455 §4.2.2 要求这种应答带一条 Sec-WebSocket-Version
                        // 指明本端支持的版本（客户端靠这一行决定要不要换版本重试），并给的示例状态码就是
                        // 426 Upgrade Required。缺了那条头部，一个版本不合的客户端只会看到一个无声的 400
                        const bool isVersionRejection = upgradeRejection == WebSocketHandshakeRejection::UnsupportedVersion;
                        const int  rejectionStatus    = isVersionRejection ? 426 : 400;

                        LOG_ERROR_FMT("HttpSession: WebSocket 升级请求不合法，已回 {} 并收口连接。request-id {}，路径 {}，原因：{}", rejectionStatus, request.requestId(),
                                      request.uri(), upgradeFailureReason);
                        if (metrics != nullptr)
                        {
                            metrics->countBadRequest();
                        }

                        response.reset();
                        response.setStatus(rejectionStatus);
                        response.setBody(upgradeFailureReason);
                        response.setHeader("content-type", kPlainTextContentType);
                        response.setHeader("connection", "close");
                        if (isVersionRejection)
                        {
                            response.setHeader(kWebSocketVersionHeaderName, std::string(kSupportedWebSocketVersion));
                        }
                        [[maybe_unused]] const bool isRejectionSent = co_await sendResponse(response.serializeHead(), response.body());
                        co_return;
                    }

                    // 校验已保证这条头部存在；真取不到只可能是请求对象在校验之后被改动，
                    // 此时宁可收口，也不发一条 Accept 值算错的 101
                    const std::optional<std::string> clientKey = request.getHeader("sec-websocket-key");
                    if (!clientKey.has_value())
                    {
                        co_return;
                    }

                    // Origin 准入与子协议协商（三条通道共用一份判定）；h1 取到的 host 已由解析器
                    // 判过形状（见 findAuthorityFieldDefect），同源串的拼法与另两条通道同解
                    const WebSocketUpgradeDecision upgradeDecision = evaluateWebSocketUpgradeForRequest(request, response.webSocketUpgradePolicy());
                    if (!upgradeDecision.isAccepted)
                    {
                        // 403（来源不可接受）与 400（谈不成子协议且策略要求拒）都由判定函数给码。两档都不进
                        // countBadRequest——那一格数的是报文畸形，而这两条请求本身是成形报文
                        LOG_WARN_FMT("HttpSession: {}。request-id {}，路径 {}", upgradeDecision.rejectionReason, request.requestId(), request.uri());
                        response.reset();
                        response.setStatus(upgradeDecision.rejectionStatus);
                        response.setBody(upgradeDecision.rejectionReason);
                        response.setHeader("content-type", kPlainTextContentType);
                        response.setHeader("connection", "close");
                        [[maybe_unused]] const bool isPolicyRejectionSent = co_await sendResponse(response.serializeHead(), response.body());
                        co_return;
                    }

                    // 扩展协商（RFC 7692 §7.1）：对端提供了 permessage-deflate 就接受，并在 101 里回一条
                    // 只含本端选定参数的 Sec-WebSocket-Extensions。协商结论同时决定后续数据帧能否用 RSV1
                    const std::optional<std::string>   extensionsHeader   = request.getHeader(kWebSocketExtensionsHeaderName);
                    const PerMessageDeflateNegotiation deflateNegotiation = negotiatePerMessageDeflate(extensionsHeader.has_value() ? *extensionsHeader : std::string_view{});

                    // 101 报文由握手模块逐字节生成，这里原样写出：不走 HttpResponse 的序列化，
                    // 否则会被补上 date / content-length，而切换协议的应答里没有这两条的位置
                    const std::string handshakeResponse =
                            buildHandshakeResponse(*clientKey, deflateNegotiation.responseValue, upgradeDecision.selectedSubprotocol.value_or(std::string{}));
                    if (!co_await sendResponse(handshakeResponse, std::string_view{}))
                    {
                        // 101 没发出去：对端拿不到 Sec-WebSocket-Accept，这条连接不能再当 WebSocket 用
                        co_return;
                    }

                    LOG_INFO_FMT("HttpSession: 连接已升级到 WebSocket。request-id {}，路径 {}", request.requestId(), request.uri());

                    // 升级计数以 101 写出成功为准：写不出去的那条路径在上面已经收口，不算升级成功
                    if (metrics != nullptr)
                    {
                        metrics->countWebSocketUpgrade();
                    }

                    // 此后不再回到 HTTP keep-alive：一条连接要么 HTTP 要么 WebSocket。
                    // windowLength 是 101 之前就到达的剩余字节（升级请求之后的那一部分），
                    // 客户端可能已经在里面发了第一帧，必须一并交给解码器。
                    // 整段 WebSocket 通话都算在途工作（上面的 BusyScope 覆盖到这里）：优雅关闭会等它结束
                    co_return co_await Detail::webSocketSessionStage(socket, connection, limits, parser.limits().maximumWebsocketMessageSize, metrics, response.webSocketHandler(),
                                                                     receiveBuffer, windowLength, deflateNegotiation.window, request.tlsPeerIdentity());
                }

                if (!co_await respondAndFinish(request, response, handlerException, requestReceivedTime, false))
                {
                    // 发送失败或强制收口：连接不再可用，会话到此为止
                    co_return;
                }
            }
        }

        /**
         * @brief 升级阶段的原入口：不携带 TLS 身份
         * @details 保留旧签名作为声明面入口；需要把 mTLS 身份交给业务时用带 identity 的重载。
         */
        template<typename Socket>
        Core::Task<> webSocketSessionStage(Socket &socket, Core::Connection &connection, const HttpServerLimits &limits, std::size_t maximumInboundMessageBytes,
                                           HttpMetricsCollector *metrics, WebSocketHandler handler, std::vector<char> &receiveBuffer, std::size_t pendingLength,
                                           std::optional<PerMessageDeflateWindow> deflateWindow)
        {
            return webSocketSessionStage(socket, connection, limits, maximumInboundMessageBytes, metrics, handler, receiveBuffer, pendingLength, deflateWindow,
                                         Core::TlsPeerIdentityPtr{});
        }
    } // namespace Detail
} // namespace AsynGyanis::Net
