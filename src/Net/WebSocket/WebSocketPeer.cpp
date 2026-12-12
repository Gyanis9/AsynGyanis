#include "Net/WebSocket/WebSocketPeer.h"

#include "Base/Exception/LogicException.h"
#include "Core/Coroutine/Semaphore.h"
#include "Core/EventLoop/EventLoop.h"
#include "Core/EventLoop/Timer.h"
#include "Net/Http/Server/HttpServerStats.h"
#include "Net/WebSocket/PerMessageDeflate.h"
#include "Net/WebSocket/WebSocketUtf8.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <format>
#include <utility>

namespace AsynGyanis::Net
{
    namespace
    {
        /**
         * @brief 作用域结束时把「有一帧在写」标记复位，异常路径也不例外
         * @details 发送回调可以抛（写路径的框架异常正是从这里穿出的）：标记卡在 true 会让会话收尾
         *          误判「业务还有一帧在写」，于是跳过本该补发的 Close 帧，对端只看到连接被直接结束。
         */
        class WriteInFlightScope
        {
        public:
            /**
             * @brief 进入作用域即置位：构造点紧贴那次 co_await，不留无人看管的窗口
             * @param isWriteInFlightFlag 被守护的 peer 标记：构造置 true，析构（含异常展开）复位 false
             */
            explicit WriteInFlightScope(bool &isWriteInFlightFlag) noexcept : m_flag(isWriteInFlightFlag)
            {
                m_flag = true;
            }

            WriteInFlightScope(const WriteInFlightScope &) = delete;

            WriteInFlightScope &operator=(const WriteInFlightScope &) = delete;

            /// 正常返回与异常展开都汇到这里复位
            ~WriteInFlightScope()
            {
                m_flag = false;
            }

        private:
            bool &m_flag; ///< 被守护的标记本体，属于 peer 对象，活到会话收尾
        };

    } // namespace

    WebSocketPeer::WebSocketPeer(FrameSender frameSender, HttpMetricsCollector *const metrics) : m_frameSender(std::move(frameSender)), m_metrics(metrics)
    {
        // 发送路径在构造时注入：本对象没有「未装配」状态，省掉每次 send*() 里的判空分支。
        // 采集端可空：空表示只跑协议不上报统计，因此每个上报点都判一次空
    }

    WebSocketPeer::WebSocketPeer(FrameSender frameSender, HttpMetricsCollector *const metrics, Core::EventLoop &loop) : WebSocketPeer(std::move(frameSender), metrics)
    {
        m_loop = &loop;
    }

    bool WebSocketPeer::isOpen() const noexcept
    {
        return m_isOpen;
    }

    std::optional<std::uint16_t> WebSocketPeer::remoteCloseCode() const noexcept
    {
        return m_remoteCloseCode;
    }

    std::string_view WebSocketPeer::remoteCloseReason() const noexcept
    {
        return m_remoteCloseReason;
    }

    void WebSocketPeer::setTlsPeerIdentity(Core::TlsPeerIdentityPtr identity) noexcept
    {
        m_tlsPeerIdentity = std::move(identity);
    }

    const Core::TlsPeerIdentityPtr &WebSocketPeer::peerIdentity() const noexcept
    {
        return m_tlsPeerIdentity;
    }

    bool WebSocketPeer::isWriteInFlight() const noexcept
    {
        return m_isWriteInFlight;
    }

    std::uint16_t WebSocketPeer::decodeErrorCloseCode() const noexcept
    {
        // 负载层的失败在本层（会话侧），此刻解码器并没有失败，因此先判它：具体回 1007 还是 1002
        // 由记下这条原因的那一处决定（文本非法 1007、压缩解不开 1002）
        if (!m_payloadErrorMessage.empty())
        {
            return m_payloadErrorCloseCode;
        }

        // 解码器的失败里只有「超限」需要与协议违规分开：超限是体量问题，格式本身合法
        return m_decoder.isLimitExceeded() ? kWebSocketMessageTooBigCode : kWebSocketProtocolErrorCode;
    }

    void WebSocketPeer::setPerMessageDeflate(const std::optional<PerMessageDeflateWindow> window) noexcept
    {
        // 收发两侧一起开关：只开一半会让本端按压缩发、按明文收（或反之），线上必然对不上。
        // 解码器只需要「RSV1 能不能出现」这一位，窗口位数留在本对象供收发点取用
        m_deflateWindow = window;
        m_decoder.setPerMessageDeflateEnabled(window.has_value());
    }

    void WebSocketPeer::setMaximumInboundMessageBytes(const std::size_t maximumInboundMessageBytes) noexcept
    {
        // 上限只存解码器那一处，解压输出的那一把尺向它取：本对象留第二份数，就会出现「两个数不一样」的那一天
        m_decoder.setMaximumMessagePayloadLength(maximumInboundMessageBytes);
    }

    std::string WebSocketPeer::decodeErrorText() const
    {
        // 负载非法的原因不在解码器里，两者取其一即为「最近一次失败」的完整描述
        return m_payloadErrorMessage.empty() ? m_decoder.errorMessage() : m_payloadErrorMessage;
    }

    void WebSocketPeer::setPongTimeout(const std::chrono::milliseconds timeout, IdleDeadlineRefresh idleDeadlineRefresh)
    {
        // 装配点只此一处：时限与重刷动作成套给出。拆成两个 setter 就会留下「有时限、没动作」这一格——
        // 看门狗记下了截止却没人把连接的空闲钟折短，那种通道只能靠逐条查判死（h3 正是刻意这么走的）
        m_pongTimeout         = timeout;
        m_idleDeadlineRefresh = std::move(idleDeadlineRefresh);
    }

    std::chrono::milliseconds WebSocketPeer::idleBudgetWithin(const std::chrono::milliseconds phaseTimeout, const std::chrono::steady_clock::time_point now) const noexcept
    {
        // 没有在途心跳：这把钟只剩相位时限那一个来源，本条连接与心跳时限无关
        if (!m_outstandingPongDeadline.has_value())
        {
            return phaseTimeout;
        }

        // 剩余时长向上取整：向下取整会让清扫协程看到的截止比真正的截止早最多 1 毫秒，落在那一毫秒里的
        // 清扫把连接按「空闲超时」关掉，而收口处判 isPongDeadlinePassedAt 还是「没到期」，死因被记错档。
        // 向上取整保证清扫只会在到期之后动手
        const std::chrono::milliseconds remainingTime = std::chrono::ceil<std::chrono::milliseconds>(*m_outstandingPongDeadline - now);
        // 已经过点也得给出正数：0 在连接的空闲截止语义里是「清除截止时间」，等于把这条连接交还给不设时限
        constexpr std::chrono::milliseconds kMinimumIdleBudget{1};
        const std::chrono::milliseconds     pongBudget = std::max(remainingTime, kMinimumIdleBudget);
        // 相位时限为 0 表示那一侧不设时限（连接可以永远安静），此时只剩心跳这一把钟管着
        if (phaseTimeout <= std::chrono::milliseconds::zero())
        {
            return pongBudget;
        }
        return std::min(phaseTimeout, pongBudget);
    }

    bool WebSocketPeer::isPongDeadlinePassedAt(const std::chrono::steady_clock::time_point now) const noexcept
    {
        return m_outstandingPongDeadline.has_value() && *m_outstandingPongDeadline <= now;
    }

    void WebSocketPeer::armPongDeadline()
    {
        // 未装配时限（或时限为 0）：这条通道不设这项保护，一发 Pong 也不等
        if (m_pongTimeout <= std::chrono::milliseconds::zero())
        {
            return;
        }
        // 已有在途 Ping：那张表记的是最早那条的截止，后发的心跳不能把它往后推——否则一条每 5 秒发一次
        // 心跳的处理器，在时限大于 5 秒时会把这把钟永远续下去，一个不回 Pong 的对端就再也判不死
        if (m_outstandingPongDeadline.has_value())
        {
            return;
        }

        m_outstandingPongDeadline = std::chrono::steady_clock::now() + m_pongTimeout;
        // 重刷排在记下截止之后：会话在那一步立刻用 idleBudgetWithin() 重算，看不到新值就会刷成相位时限
        refreshSessionIdleDeadline();
    }

    void WebSocketPeer::clearPongDeadline()
    {
        // 没有在途心跳时不重刷：一条没发过 Ping 的连接每收一帧 Pong 都白刷一遍空闲截止，
        // 而那次刷新会把相位时限的截止点往后推——正是「对端乱发 Pong 就能让本端永不超时」的缝
        if (!m_outstandingPongDeadline.has_value())
        {
            return;
        }

        m_outstandingPongDeadline.reset();
        refreshSessionIdleDeadline();
    }

    void WebSocketPeer::refreshSessionIdleDeadline() const
    {
        if (m_idleDeadlineRefresh)
        {
            m_idleDeadlineRefresh();
        }
    }

    WebSocketPeer::DeliveryAwaiter::DeliveryAwaiter(WebSocketPeer &peer) noexcept : m_peer(&peer)
    {
    }

    bool WebSocketPeer::DeliveryAwaiter::await_ready() const noexcept
    {
        // 队列里已有消息、或连接已收口：两种情形都有确定结果，不必挂起
        return !m_peer->m_incomingFrames.empty() || !m_peer->m_isOpen;
    }

    void WebSocketPeer::DeliveryAwaiter::await_suspend(const std::coroutine_handle<> waiter) noexcept
    {
        // 登记等待者：会话交来消息或标记收口时恢复它。业务是顺序执行的，同一时刻只可能有一个等待者
        m_peer->m_deliveryWaiter = waiter;
    }

    std::optional<WebSocketFrame> WebSocketPeer::DeliveryAwaiter::await_resume()
    {
        // 无论走哪条路径都要清空登记：恢复方在恢复之前已经把它取走，这里是幂等的兜底
        m_peer->m_deliveryWaiter = nullptr;

        if (m_peer->m_incomingFrames.empty())
        {
            return std::nullopt;
        }

        WebSocketFrame frame = std::move(m_peer->m_incomingFrames.front());
        m_peer->m_incomingFrames.pop_front();
        // 出队即从积压计数里扣除（与 enqueueFrame 的累加配对），上界据此放行后续帧
        m_peer->m_queuedPayloadByteCount -= frame.payload.size() + kWebSocketFrameOverheadByteCount;
        return frame;
    }

    WebSocketPeer::TimedDeliveryAwaiter::TimedDeliveryAwaiter(WebSocketPeer &peer, const std::chrono::milliseconds timeout) : m_peer(&peer), m_timeout(timeout)
    {
    }

    WebSocketPeer::TimedDeliveryAwaiter::~TimedDeliveryAwaiter()
    {
        // 先撤销票据，再销毁定时任务：投回循环里的那次恢复会看到空句柄而跳过
        if (m_peer->m_deliveryTicket == m_ticket)
        {
            m_peer->m_deliveryTicket.reset();
        }
        if (m_ticket != nullptr)
        {
            m_ticket->revoke();
        }
        m_timeoutTask.reset();
    }

    bool WebSocketPeer::TimedDeliveryAwaiter::await_ready() noexcept
    {
        // 与 receive() 同一条快速路径；时限非正时只做这一次检查，不登记定时器
        return !m_peer->m_incomingFrames.empty() || !m_peer->m_isOpen || m_timeout <= std::chrono::milliseconds::zero();
    }

    void WebSocketPeer::TimedDeliveryAwaiter::await_suspend(const std::coroutine_handle<> waiter)
    {
        if (m_peer->m_loop == nullptr)
        {
            throw Base::LogicException("WebSocketPeer::receiveFor：构造本对象时没有提供 EventLoop，无法挂接收超时定时器");
        }

        m_ticket = std::make_shared<Core::CoroutineResumeTicket>();
        m_ticket->attach(waiter);
        m_peer->m_deliveryTicket = m_ticket;

        // 定时任务归本等待体所有：帧先到时析构会摘掉 TimerQueue 里的登记，定时先到时任务已到 final suspend。
        // 这里就地首拍（惰性协程手动启动），不交给调度器排队：队列里存的是裸句柄，等待体若在那次派发
        // 之前被帧交付恢复，await_resume() 会先销毁帧，队列随后再对这块内存调 done()
        m_timeoutTask.emplace(watchTimeout(m_timeout));
        m_timeoutTask->handle().resume();
    }

    std::optional<WebSocketFrame> WebSocketPeer::TimedDeliveryAwaiter::await_resume()
    {
        // 票据与定时任务都先收干净：恢复方可能是定时器，也可能是帧交付；两条路都只在这里做一次收尾
        if (m_peer->m_deliveryTicket == m_ticket)
        {
            m_peer->m_deliveryTicket.reset();
        }
        if (m_ticket != nullptr)
        {
            m_ticket->revoke();
            m_ticket.reset();
        }
        m_timeoutTask.reset();

        if (m_peer->m_incomingFrames.empty())
        {
            return std::nullopt;
        }

        WebSocketFrame frame = std::move(m_peer->m_incomingFrames.front());
        m_peer->m_incomingFrames.pop_front();
        m_peer->m_queuedPayloadByteCount -= frame.payload.size() + kWebSocketFrameOverheadByteCount;
        return frame;
    }

    Core::Task<> WebSocketPeer::TimedDeliveryAwaiter::watchTimeout(const std::chrono::milliseconds timeout)
    {
        Core::Timer timer(*m_peer->m_loop);
        co_await timer.waitFor(timeout);
        // 投回循环而不是就地 resume：接收方恢复后会析构本任务帧，就地 resume 等于在正在执行的
        // 协程里 destroy 自己。投递只捕获票据，对端先析构也只是看到空句柄
        m_peer->m_loop->scheduler().postLocal([ticket = m_ticket] { ticket->resumeOnce(); });
        co_return;
    }

    Core::Task<std::pair<WebSocketPeer::FrameDisposition, std::optional<WebSocketMessage>>> WebSocketPeer::consumeFrame(WebSocketFrame frame)
    {
        switch (frame.opCode)
        {
            case WebSocketOpCode::Ping:
            {
                // 心跳应答（RFC 6455 §5.5.2）：负载必须原样回显，业务无需感知这次往返
                [[maybe_unused]] const bool isPongSent = co_await sendFrame(WebSocketOpCode::Pong, frame.payload);
                co_return std::make_pair(FrameDisposition::Continue, std::optional<WebSocketMessage>{});
            }
            case WebSocketOpCode::Pong:
            {
                // 心跳的回音：撤掉看门狗那把钟，会话据此把连接的空闲截止还回相位时限。不看载荷是否
                // 与本端发出的 Ping 逐字相同——对端按 §5.5.3 把负载原样带回来是常态而非义务，
                // 而这帧本身到场就是「对端应用还活着」的证据
                clearPongDeadline();
                co_return std::make_pair(FrameDisposition::Continue, std::optional<WebSocketMessage>{});
            }
            case WebSocketOpCode::Close:
            {
                // 对端发起关闭握手（RFC 6455 §5.5.1）：计入对端一侧，回一条同状态码的 Close 后终止交付
                // （那条回帧不再计入本侧发起，否则一次对端关闭会被算成两笔）
                if (m_metrics != nullptr)
                {
                    m_metrics->countWebSocketPeerClose();
                }
                co_await echoCloseFrame(frame.payload);
                co_return std::make_pair(FrameDisposition::Closed, std::optional<WebSocketMessage>{});
            }
            default:
                // 解码器只交付 Text 与 Binary：分片消息在解码层已重组，控制帧在上面三条分支里处理完
                co_return std::make_pair(FrameDisposition::Message, std::optional<WebSocketMessage>{WebSocketMessage{.opCode = frame.opCode, .payload = std::move(frame.payload)}});
        }
    }

    Core::Task<std::optional<WebSocketMessage>> WebSocketPeer::receive()
    {
        while (true)
        {
            std::optional<WebSocketFrame> frame = co_await DeliveryAwaiter(*this);
            if (!frame.has_value())
            {
                // 连接收口：对端关闭、本侧已发起关闭或连接不可用
                co_return std::nullopt;
            }

            // GCC 15 在 -O3 下读不出结构化绑定那个匿名对象的初始值，报 -Wmaybe-uninitialized；
            // 换成具名 pair 再取 first/second，语义不变：同一次 co_await、同一个处置判定
            auto consumed = co_await consumeFrame(std::move(*frame));
            if (consumed.first == FrameDisposition::Continue)
            {
                continue;
            }
            co_return std::move(consumed.second);
        }
    }

    Core::Task<std::optional<WebSocketMessage>> WebSocketPeer::receiveFor(const std::chrono::milliseconds timeout)
    {
        if (m_loop == nullptr)
        {
            throw Base::LogicException("WebSocketPeer::receiveFor：构造本对象时没有提供 EventLoop，无法挂接收超时定时器");
        }

        // 时限从调用时刻算起：中途到达的 Ping/Pong 不重置它，否则对端可以用心跳把认证窗口无限续命
        const auto deadline = std::chrono::steady_clock::now() + std::max(timeout, std::chrono::milliseconds::zero());
        while (true)
        {
            const auto                    remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
            std::optional<WebSocketFrame> frame     = co_await TimedDeliveryAwaiter(*this, remaining);
            if (!frame.has_value())
            {
                // 超时、对端关闭或连接不可用：三者都按空结果交回，调用方用 isOpen() 区分
                co_return std::nullopt;
            }

            // 同上：GCC 15 对结构化绑定的匿名临时对象误报 maybe-uninitialized，取具名 pair 的成员
            auto consumed = co_await consumeFrame(std::move(*frame));
            if (consumed.first == FrameDisposition::Continue)
            {
                continue;
            }
            co_return std::move(consumed.second);
        }
    }

    Core::Task<bool> WebSocketPeer::sendText(const std::string_view text)
    {
        // 本侧已收口就不再发数据帧：RFC 6455 要求发起关闭之后不得再发任何数据。
        // 短路返回不记日志——收口那一刻已记过原因（协议错误、业务异常、传输失败），
        // 这里再记一条只会把同一件事刷成两行，调用方按 false 收手即可
        if (!m_isOpen)
        {
            co_return false;
        }
        // 文本帧的负载必须是一段合法 UTF-8（RFC 6455 §5.6）。这一条不能只对着对端判：本端的接收路径
        // 遇到非法序列是按 1007 打死连接的（见 feedBytes 的负载校验），自己不收的帧不该发出去——
        // 那样一次正常的业务发送会在对端变成协议错误，而整条连接上别人的消息也一起陪葬
        if (const std::size_t invalidByteOffset = findInvalidWebSocketUtf8ByteOffset(text); invalidByteOffset != std::string_view::npos)
        {
            throw Base::InvalidArgumentException(std::format("WebSocketPeer::sendText：文本负载从第 {} 个字节起不是合法 UTF-8（RFC 6455 §5.6 要求文本帧的负载是 UTF-8 "
                                                             "文本）：本端收到同样一帧会按 1007 收口，所以这样的帧不发出去。要发任意字节请改用 sendBinary()，"
                                                             "它没有字符集约束",
                                                             invalidByteOffset));
        }
        co_return co_await sendFrame(WebSocketOpCode::Text, text);
    }

    Core::Task<bool> WebSocketPeer::sendBinary(const std::string_view payload)
    {
        // 短路返回不记日志：理由同 sendText()
        if (!m_isOpen)
        {
            co_return false;
        }
        co_return co_await sendFrame(WebSocketOpCode::Binary, payload);
    }

    Core::Task<bool> WebSocketPeer::sendPing(const std::string_view payload)
    {
        // 短路返回不记日志：理由同 sendText()
        if (!m_isOpen)
        {
            co_return false;
        }
        // 负载超长的用法错误由编码层当场拒绝，不在这里重复判一次
        const bool isPingSent = co_await sendFrame(WebSocketOpCode::Ping, payload);
        // 这一帧真的交出去了才开始等回音：编码层拒绝（载荷超长）与写出失败都不武装——前者是本端的
        // 用法错误，后者连接已按不可用收口，两种都不该再留下一把判死的钟
        if (isPingSent)
        {
            armPongDeadline();
        }
        co_return isPingSent;
    }

    Core::Task<bool> WebSocketPeer::close(const std::uint16_t code, const std::string_view reason)
    {
        constexpr std::size_t kMaximumReasonLength = kWebSocketMaximumControlPayloadLength - kWebSocketCloseCodeByteLength;
        if (reason.size() > kMaximumReasonLength)
        {
            // 超长有意抛异常而不是截断：截断会悄悄改掉业务给出的原因，而这条帧正是对端判断
            // 「为什么被关」的唯一依据
            throw Base::InvalidArgumentException(std::format("WebSocketPeer::close：关闭原因 {} 字节超过上限 {} 字节（控制帧整体不得超过 {} 字节，"
                                                             "其中状态码占 {} 字节，RFC 6455 §5.5）：请缩短原因，或把长说明改用 sendText() 作为消息发出",
                                                             reason.size(), kMaximumReasonLength, kWebSocketMaximumControlPayloadLength, kWebSocketCloseCodeByteLength));
        }

        // 状态码同样按用法错误当场拒绝：1005/1006/1015 是「不得上线」的哨兵值，1016-2999 段
        // 未经注册不可发。发出去对端只能按协议错误收口，改掉正是调用方该做的事
        if (!isAllowedWebSocketCloseCode(code))
        {
            throw Base::InvalidArgumentException(std::format("WebSocketPeer::close：状态码 {} 不允许出现在线上（RFC 6455 §7.4.1/§7.4.2：1005/1006/1015 为保留哨兵值，"
                                                             "1016-2999 段未经注册）：请改用 1000-1003、1007-1014 或 3000-4999 段的值",
                                                             code));
        }

        // 原因必须是一段合法 UTF-8（RFC 6455 §7.4：状态码之后的正文按 UTF-8 编码）。本端的接收路径
        // 就按 1007 打死带非法原因的 Close 帧——自己不收的帧不该发出去，那样一次正常收口会在对端变成
        // 协议错误，而业务看到的关闭原因也丢了
        if (const std::size_t invalidByteOffset = findInvalidWebSocketUtf8ByteOffset(reason); invalidByteOffset != std::string_view::npos)
        {
            throw Base::InvalidArgumentException(std::format("WebSocketPeer::close：关闭原因从第 {} 个字节起不是合法 UTF-8（RFC 6455 §7.4 要求状态码之后的正文按 UTF-8 "
                                                             "编码）：这样的帧发出去对端只能按 1007 收口，请把原因改成合法文本或留空",
                                                             invalidByteOffset));
        }

        // 本侧已经发过 Close、或连接已不可用：不再补第二条（§5.5.1 只要求一次关闭握手），
        // 也绝不把业务给的关闭原因当成一次新的关闭请求发出去。
        // 短路返回不记日志：本侧主动关闭属预期路径，传输失败则早已在收口那一刻记过原因
        if (!m_isOpen)
        {
            co_return false;
        }

        // 状态先落定再发帧：写出期间协程会挂起，此时业务若再调 receive()/send*() 必须已经看到「已关闭」，
        // 否则它会去等一条永远不会再来的消息
        m_isOpen = false;

        // 本侧先发起关闭才计数：应答对端 Close 的那条回帧归在对端一侧（见 receive() 的 Close 分支）
        if (m_metrics != nullptr && !m_isEchoingPeerClose)
        {
            m_metrics->countWebSocketServerClose();
        }

        // 本侧主动关闭也要唤醒挂起的接收：业务可能阻塞在 receive()/receiveFor() 上等一条
        // 永远不会再来的消息。连接已置为不可用，被唤醒后它看到的空结果就是「已收口」
        wakeDeliveryWaiter();

        // 负载 = 2 字节大端状态码 + 原因（RFC 6455 §5.5.1）：线上顺序只有 `buildWebSocketClosePayload`
        // 那一份实现，出站客户端与本机共用，写反字节序这种事不会再只发生在一侧
        const std::string payload = buildWebSocketClosePayload(code, reason);

        co_return co_await sendFrame(WebSocketOpCode::Close, payload);
    }

    Core::Task<bool> WebSocketPeer::sendFrame(const WebSocketOpCode opCode, const std::string_view payload)
    {
        // 压缩只对数据消息生效（控制帧从不压缩，RFC 7692 §6.1）；压不动就原样发——
        // 压缩是带宽优化，而发一条对端解不开的帧比不压严重得多
        // 收成「普通 string + 标志位」而不是让 optional<string> 一直走到 string_view 转换：
        // GCC 15 在 -O3 下读不出 optional 的 engaged 守卫，会沿那条内联路径报 -Wmaybe-uninitialized
        // （与 WebSocketClient::prepareFrame 同一口径，本档 -Werror 会让整个打包构建停在这里）
        const bool  isDataMessage = opCode == WebSocketOpCode::Text || opCode == WebSocketOpCode::Binary;
        std::string compressedPayload;
        bool        isCompressed = false;
        if (m_deflateWindow.has_value() && isDataMessage)
        {
            const std::optional<std::string> compressed = deflateWebSocketMessage(payload, m_deflateWindow->compressBits);
            // 每条消息都从空字典开始（本端协商了两条 no_context_takeover），因此这条判据零成本可得：
            // 压完不比原文短就按未压缩帧发。RFC 7692 §7.3 正是这样要求禁用上下文接管的一端的——
            // 短消息（"hello" 压成 7 字节）在空字典下几乎必然膨胀，而 RSV1 一置位就把 inflate 摊给了对端
            if (compressed.has_value())
            {
                compressedPayload = *compressed;
                isCompressed      = compressedPayload.size() < payload.size();
            }
        }
        const std::string_view payloadToSend = isCompressed ? std::string_view{compressedPayload} : payload;
        // 编码结果按值持有：它是本次 co_await 期间发送回调所读字节的唯一来源
        const std::string frameBytes = encodeWebSocketFrame(opCode, payloadToSend, true, isCompressed);

        // 置位「有一帧在写」：会话收尾据此避免把自己的 Close 插进这次写里（两条写路径的字节会互相穿插）
        const WriteInFlightScope writeGuard(m_isWriteInFlight);
        const bool               isSucceeded = co_await m_frameSender(frameBytes);

        // 发送回调按「等可写」的相位时限刷了这条连接的空闲截止（会话侧干的）：本端要是有在途心跳，
        // 那一刻就把判死的钟刷走了，因此交回控制权之后立刻按「帧间空闲 + 心跳剩余」折回来一次。
        // 没有在途心跳时不折——那一段该由会话自己的相位时限说话
        if (m_outstandingPongDeadline.has_value())
        {
            refreshSessionIdleDeadline();
        }

        if (!isSucceeded)
        {
            // 写不出去即连接不可用：本侧随即收口，后续 send*()/close() 一律短路返回 false 且不再记日志
            // （本次失败的原因已由发送回调记下），receive() 返回空
            m_isOpen = false;
        }
        co_return isSucceeded;
    }

    Core::Task<> WebSocketPeer::echoCloseFrame(const std::string_view payload)
    {
        // 对端 Close 的负载按 RFC 6455 §5.5.1 / §7.4.1 裁定：收侧判定与出站客户端共用
        // classifyWebSocketClosePayload（两张表迟早会在某个保留段上分叉，所以只留一处）。
        // 「记下对端说了什么」与「决定本侧回什么」在返回结构里分开：非法码回 1002、原因非 UTF-8 回
        // 1007，而业务要看见的是对端原本那个号码（见 remoteCloseCode() 的口径）；原因只在合法
        // UTF-8 时留下（非法串可能带控制码，交出去等于把日志注入的原料递给业务）
        const WebSocketCloseVerdict verdict = classifyWebSocketClosePayload(payload);
        m_remoteCloseCode                   = verdict.peerCode;
        m_remoteCloseReason                 = verdict.peerReason;

        // 回帧即收口。结果不看：对端往往已经断开，这条回帧写不出去也不影响收尾
        // 先立标记再回帧：本次关闭来自对端，计数归它那一侧，close() 据此不再记一次本侧发起
        m_isEchoingPeerClose                    = true;
        [[maybe_unused]] const bool isCloseSent = co_await close(verdict.replyCode);
        co_return;
    }

    void WebSocketPeer::enqueueFrame(WebSocketFrame frame)
    {
        // 已收口：对端在关闭握手中仍可能补发数据帧，此时没有接收方，直接丢弃而不是交给业务
        if (!m_isOpen)
        {
            return;
        }

        m_incomingFrames.push_back(std::move(frame));
        // 积压计数在入队处唯一累加：出队在 await_resume() 里扣减，两处配对。
        // 每帧再算一份固定开销，零负载帧因此同样计入上界（见 kWebSocketFrameOverheadByteCount）
        m_queuedPayloadByteCount += m_incomingFrames.back().payload.size() + kWebSocketFrameOverheadByteCount;

        // 业务正挂着接收：就地恢复它，把控制权交给它。receiveFor() 的等待体走票据，
        // receive() 的等待体走裸句柄，两者互斥；票据取走即与定时器那条路只允许一方恢复
        if (const std::shared_ptr<Core::CoroutineResumeTicket> ticket = std::exchange(m_deliveryTicket, nullptr); ticket != nullptr)
        {
            ticket->resumeOnce();
            return;
        }
        if (m_deliveryWaiter != nullptr)
        {
            const std::coroutine_handle<> waiter = std::exchange(m_deliveryWaiter, nullptr);
            waiter.resume();
        }
    }

    WebSocketFeedStatus WebSocketPeer::feedBytes(const char *const data, const std::size_t length)
    {
        // 已收口就不再解码：Close 之后对端仍可能补帧，解出来也没有接收方，只是白占内存
        if (!m_isOpen)
        {
            return WebSocketFeedStatus::Accepted;
        }

        // 进入本次调用先清空上一次的负载错误：decodeErrorText() 与 decodeErrorCloseCode()
        // 读到的是「最近一次失败」，留着旧原因会把本次结论误导成上一次的
        m_payloadErrorMessage.clear();
        m_payloadErrorCloseCode = kWebSocketInvalidPayloadDataCode;

        std::size_t offset = 0;
        while (offset < length)
        {
            const WebSocketDecodeStatus status = m_decoder.parse(data + offset, length - offset);
            offset += m_decoder.consumedByteCount();

            if (status == WebSocketDecodeStatus::Error)
            {
                // 原因与「是否超限」都留在解码器里，供会话按 decodeErrorCloseCode() 选状态码
                return WebSocketFeedStatus::DecodeError;
            }
            if (status == WebSocketDecodeStatus::Frame)
            {
                // 取走即清标记，解码器才能继续消费后面的字节（剩下的字节属于下一帧）
                WebSocketFrame frame = m_decoder.takeFrame();

                // 压缩消息先解压再交付（RFC 7692 §7.2.2）：解不开的连接按协议错误收口——
                // 字节流本端解不了，留在连接上只会越走越偏
                if (frame.isCompressed)
                {
                    // 窗口位数按协商走（对端声明它按多大压缩）：没协商就不可能解出压缩帧，
                    // 这里按满窗口兜底只是不让一个不可能的组合变成崩溃点
                    const int                  decompressBits  = m_deflateWindow.has_value() ? m_deflateWindow->decompressBits : kWebSocketDefaultWindowBits;
                    const std::size_t          maximumPayload  = m_decoder.maximumMessagePayloadLength();
                    std::optional<std::string> inflatedPayload = inflateWebSocketMessage(frame.payload, maximumPayload, decompressBits);
                    if (!inflatedPayload.has_value())
                    {
                        m_payloadErrorMessage   = std::format("压缩消息解压失败，或解压结果超过上限 {}（RFC 7692 §7.2.2）："
                                                              "请检查对端的压缩实现，或改用未压缩帧发送",
                                                              maximumPayload == 0 ? std::string("不设上限") : std::format("{} 字节", maximumPayload));
                        m_payloadErrorCloseCode = kWebSocketProtocolErrorCode;
                        return WebSocketFeedStatus::DecodeError;
                    }
                    frame.payload = std::move(*inflatedPayload);
                }

                // 文本负载必须是合法 UTF-8（RFC 6455 §5.6，编码规则见 RFC 3629），校验点是
                // 「交给业务之前」的最后一步。解码层交付的是已重组的完整消息，因此按整条消息
                // 一次校验即可，不需要跨分片或跨帧的增量校验状态
                if (frame.opCode == WebSocketOpCode::Text)
                {
                    const std::size_t invalidByteOffset = findInvalidWebSocketUtf8ByteOffset(frame.payload);
                    if (invalidByteOffset != std::string_view::npos)
                    {
                        m_payloadErrorMessage   = std::format("文本帧负载不是合法 UTF-8（RFC 6455 §5.6 要求文本负载为 UTF-8，编码规则见 RFC 3629）："
                                                              "第 {} 个字节起违规，常见原因有过长编码、代理区码点（U+D800~U+DFFF）与截断的多字节序列；"
                                                              "请按 UTF-8 重新编码这段文本后重发",
                                                              invalidByteOffset);
                        m_payloadErrorCloseCode = kWebSocketInvalidPayloadDataCode;
                        // 非法负载不交付业务：返回 DecodeError 让会话发 1007 并收口
                        return WebSocketFeedStatus::DecodeError;
                    }
                }

                // 一条完整的数据消息算一次：解码层已完成分片重组，故这里既是「重组后的那条」。
                // 控制帧（Ping/Pong/Close）同样走到这一步排队，因此按操作码过滤，不计入消息数
                if (m_metrics != nullptr && (frame.opCode == WebSocketOpCode::Text || frame.opCode == WebSocketOpCode::Binary))
                {
                    m_metrics->countWebSocketMessage();
                }

                // 收帧积压上界：业务消费慢于对端发送时内存不能无界增长。超限按策略违规收口，
                // 不静默丢帧——丢了会让业务看到一条缺帧的流，比直接断开更难排查
                if (m_queuedPayloadByteCount + frame.payload.size() + kWebSocketFrameOverheadByteCount > kWebSocketMaximumQueuedPayloadByteCount)
                {
                    m_payloadErrorMessage   = std::format("待交付的 WebSocket 帧积压超过上限 {} 字节（业务消费速度跟不上对端发送）："
                                                          "请提高消费速度，或在对端侧放慢发送速率",
                                                          kWebSocketMaximumQueuedPayloadByteCount);
                    m_payloadErrorCloseCode = kWebSocketPolicyViolationCode;
                    return WebSocketFeedStatus::DecodeError;
                }
                enqueueFrame(std::move(frame));
                continue;
            }

            // NeedMore：本段字节已被解码器全部消费，等下一段网络字节
            break;
        }
        return WebSocketFeedStatus::Accepted;
    }

    void WebSocketPeer::markClosed() noexcept
    {
        // 有意不唤醒挂起中的接收：会话收尾时业务协程的帧会随之销毁，让它在别人的栈上接着跑没有意义。
        // 但要把 receiveFor() 的票据撤掉：定时器可能比帧的销毁更早到，撤销后那次投递只是空操作。
        // 需要「先唤醒再收尾」的路径调 wakeDeliveryWaiter()
        if (const std::shared_ptr<Core::CoroutineResumeTicket> ticket = std::exchange(m_deliveryTicket, nullptr); ticket != nullptr)
        {
            ticket->revoke();
        }
        m_isOpen = false;
    }

    void WebSocketPeer::wakeDeliveryWaiter() noexcept
    {
        // 取走票据/句柄再恢复：业务恢复后可能立刻走到收尾并销毁本对象，此后不能再访问成员
        if (const std::shared_ptr<Core::CoroutineResumeTicket> ticket = std::exchange(m_deliveryTicket, nullptr); ticket != nullptr)
        {
            ticket->resumeOnce();
            return;
        }
        if (const std::coroutine_handle<> waiter = std::exchange(m_deliveryWaiter, nullptr); waiter != nullptr)
        {
            waiter.resume();
        }
    }
} // namespace AsynGyanis::Net
