// HTTP/2 客户端连接层的实现

#include "Net/Http2/Http2ClientConnection.h"

#include "Base/Log/LogEscaping.h"
#include "Base/Log/LogMacros.h"
#include "Core/Coroutine/CancellationWatch.h"
#include "Core/Coroutine/DeadlineGuard.h"
#include "Net/Http/Message/HttpHeaderRules.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace AsynGyanis::Net
{
    namespace
    {
        /// 一次从通路上读的字节数：半帧由解码器自己留着，与服务端侧同一档
        constexpr std::size_t kReadChunkByteCount = 8192;

        /// 头名里有没有 A-Z：HTTP/2 的字段名必须全小写（RFC 9113 §8.2）
        bool containsUppercaseAscii(const std::string_view text) noexcept
        {
            for (const char character: text)
            {
                if (character >= 'A' && character <= 'Z')
                {
                    return true;
                }
            }
            return false;
        }

        // 窗口初值与上限两条常量在 Http2Frame.h：那是角色中立的协议数值，两条方向共用一份
    } // namespace

    Http2ClientConnection::Http2ClientConnection(Core::EventLoop &loop, std::unique_ptr<HttpOutboundConnection> transport, const Config config) :
        m_loop(loop), m_transport(std::move(transport)), m_config(config), m_decoder(Http2FrameLimits{.maximumFrameSizeByteCount = config.maximumFrameByteSize}),
        m_headerDecoder(HpackDecoderLimits{.maximumHeaderListByteCount = config.maximumHeaderListByteCount}), m_flushTurn(loop)
    {
        m_connectionSendWindowByteCount = kHttp2InitialWindowSizeByteCount;
        if (config.maximumOpenedStreamCount == 0U || config.maximumOpenedStreamCount > kMaximumOpenedStreamCount)
        {
            throw Base::InvalidArgumentException("Http2ClientConnection: 本端开流额度必须落在 1 到 2^30 之间：填 0 一条流都提不出，"
                                                 "填得更大就会让流号越过 RFC 9113 §5.1.1 的 2^31-1 上界。");
        }
        if (config.maximumHeaderListByteCount > std::numeric_limits<std::uint32_t>::max())
        {
            throw Base::InvalidArgumentException("Http2ClientConnection: 头列表上限不能大过 2^32-1：填得更大就无法写进 SETTINGS_MAX_HEADER_LIST_SIZE");
        }
    }

    bool Http2ClientConnection::tryReserveStreamId(std::uint32_t &streamId) noexcept
    {
        if (openedStreamCount() >= m_config.maximumOpenedStreamCount)
        {
            return false;
        }
        streamId = m_nextStreamId;
        m_nextStreamId += 2U;
        return true;
    }

    Core::Task<void> Http2ClientConnection::retireIfStreamBudgetSpent()
    {
        if (openedStreamCount() < m_config.maximumOpenedStreamCount || !m_pendingStreams.empty() || !isHealthy())
        {
            co_return; // 额度没走完、还有流在途，或已经判过死：都不用本端主动收口
        }
        // 额度用尽且手上没有在途的流了：按 §6.8 交代一句 NO_ERROR 的 GOAWAY 再收口。刻意不带错误码——
        // 这不是谁的违规，只是这条连接的流号配额走完了。isHealthy() 此后转假，连接池下次取用时
        // 就把这条丢掉并另开一条，调用方那边仍然是一次成功的请求
        failConnection(Http2ErrorCode::NoError, "本端在这条连接上的开流额度已用完，换一条连接");
        // 尽量把那句 GOAWAY 送出去；送不出去也不改变结论（对端只会看到通路收口）
        static_cast<void>(co_await flushOutgoing());
        co_return;
    }

    bool Http2ClientConnection::isHealthy() const noexcept
    {
        // 「还能不能提请求」也包含对端有没有通告收尾：RFC 9113 §6.8 要求收到 GOAWAY 之后不得再在这条
        // 连接上开新流，而本层的 request() 正是这么拒的。健康位不认这一条，池就会一直把这条连接派出去，
        // 每次取用都先撞一次「对端已通告收尾」再换连接重来——那份代价要一直付到这条记录被闲置淘汰为止
        return m_isHealthy && !m_isPeerGoAway && m_transport->isOpen();
    }

    void Http2ClientConnection::fail(std::string reason)
    {
        m_isHealthy    = false;
        m_errorMessage = std::move(reason);
    }

    void Http2ClientConnection::appendOutgoing(std::string frameBytes)
    {
        m_outgoing.append(std::move(frameBytes));
    }

    void Http2ClientConnection::creditWindow(const std::uint32_t streamId, const std::uint32_t increment)
    {
        if (increment == 0U)
        {
            return;
        }
        // 消费即还窗口：流级与连接级各一条。少了连接级那条，对端会卡在一个早已耗尽的连接窗口上
        appendOutgoing(encodeHttp2WindowUpdateFrame(Http2WindowUpdatePayload{.windowSizeIncrement = increment}, streamId));
        appendOutgoing(encodeHttp2WindowUpdateFrame(Http2WindowUpdatePayload{.windowSizeIncrement = increment}, 0U));
    }

    void Http2ClientConnection::creditConnectionWindow(const std::uint32_t increment)
    {
        if (increment == 0U)
        {
            return;
        }
        // 只还连接级那一本账：这条流已经不在了（收齐、被判死或已被本端 RST），再替它发一条流级
        // WINDOW_UPDATE 就是 §5.1 不许的动作（对 closed 流的窗口更新按 STREAM_CLOSED 论）。
        // 但这些字节确实占过连接窗口，不还就是让整条连接的额度随每次收口一路漏下去
        appendOutgoing(encodeHttp2WindowUpdateFrame(Http2WindowUpdatePayload{.windowSizeIncrement = increment}, 0U));
    }

    std::string Http2ClientConnection::encodeLocalSettings() const
    {
        Http2SettingsPayload payload;
        payload.parameters.push_back(Http2Setting{.identifier = static_cast<std::uint16_t>(Http2SettingIdentifier::EnablePush), .value = 0U});
        payload.parameters.push_back(Http2Setting{.identifier = static_cast<std::uint16_t>(Http2SettingIdentifier::InitialWindowSize), .value = m_config.initialWindowByteCount});
        payload.parameters.push_back(Http2Setting{.identifier = static_cast<std::uint16_t>(Http2SettingIdentifier::MaxFrameSize), .value = m_config.maximumFrameByteSize});
        // 本端解码器按同一份配置构造，通告给对端的头列表上限必须就是同一个数：
        // 两个数各写一份的话，本端按住一把更紧的尺子拒收，对端却以为可以发到通告值
        payload.parameters.push_back(Http2Setting{.identifier = static_cast<std::uint16_t>(Http2SettingIdentifier::MaxHeaderListSize),
                                                  .value      = static_cast<std::uint32_t>(m_config.maximumHeaderListByteCount)});
        return encodeHttp2SettingsFrame(payload);
    }

    Core::Task<bool> Http2ClientConnection::flushOutgoing()
    {
        // 判死了也要把攒下的字节送出去：连接级违规的收场是「先交代一句 GOAWAY 再断」（§6.8），
        // 而那正是 failConnection 攒进缓冲的东西——按健康状态把这一段短路掉，对端就只看到一个断掉的通路
        while (!m_outgoing.empty())
        {
            // 先拿写权：同一条通路同一时刻只许一个协程在 send，否则两条各写一半套接字缓冲，
            // 对端解出来的就是撕开的帧；更糟的是第二个等待者会撞上传输层「一个方向只许一个等待者」
            // 的约束，当场把连接判死。排队与交给下一位由 Core::Mutex 管：按申请先后，一次只给一位
            const std::optional<Core::Mutex::Guard> writeTurn = co_await m_flushTurn.lock();
            if (!writeTurn.has_value())
            {
                // 没拿到写权：排不上队（内存吃紧）或这道门已在收尾。这一轮不写，
                // 把待发缓冲留给下一次，别在原地空转
                co_return false;
            }

            std::string pending;
            pending.swap(m_outgoing);
            bool isWritten = false;
            try
            {
                isWritten = co_await m_transport->send(pending);
            } catch (const std::exception &)
            {
                // 通路抛异常（含被本端时限看门狗当场关掉）等于这条连接死了：折成「写失败」，绝不让异常
                // 穿过协程帧逃给调用方——帧就地销毁后调用方的 co_await 永远等不到恢复，现场只表现为卡死
                isWritten = false;
            }
            if (!isWritten)
            {
                fail("写出 HTTP/2 帧失败：通路已不可用");
                co_return false; // writeTurn 随协程体结束归还：下一位在途的写协程照常接上手
            }
            // 我写的是换出来的那一段；等在写权上的人被我叫醒后会接着写它新攒的部分
            // （守卫在这一行之后随本轮迭代结束析构，写权就在这一步交出去）
        }
        co_return m_isHealthy;
    }

    Core::Task<bool> Http2ClientConnection::start(const std::chrono::milliseconds waitTimeout)
    {
        co_return co_await start(waitTimeout, {});
    }

    Core::Task<bool> Http2ClientConnection::start(const std::chrono::milliseconds waitTimeout, const std::stop_token cancelToken)
    {
        // 前奏与本端 SETTINGS 一次写出：前奏不是帧，但顺序上必须在 SETTINGS 之前，攒在一起既少一次
        // 系统调用也让 flushOutgoing 的异常收口只有一处
        appendOutgoing(std::string(kClientPrefaceBytes));
        appendOutgoing(encodeLocalSettings());
        if (!co_await flushOutgoing())
        {
            co_return false;
        }

        // 对端的 SETTINGS 是本端开始提请求的前提：它带着流初始窗口、帧上限与动态表大小，
        // 少一样都会让第一帧就按错的账发出去
        const Core::DeadlineGuard<Http2ClientConnection> deadline(m_loop, *this, waitTimeout, "Http2ClientConnection");
        // 前奏期间把驱动权拿在手上：契约是「前奏走完才把对象交给别的协程」，但真有请求挤进来，
        // 它会挂在等待体上等我叫醒，而不是自己跑去读同一条通路
        static_cast<void>(tryTakePumpLease());
        const PumpLease startLease(*this);
        while (isHealthy() && !m_isPeerSettingsReceived)
        {
            if (!co_await pumpSome(cancelToken))
            {
                break;
            }
        }
        if (!m_isPeerSettingsReceived && !cancelToken.stop_requested())
        {
            fail(m_errorMessage.empty() ? "没等到对端的 SETTINGS：连接前奏没走完" : m_errorMessage);
        }
        co_return m_isPeerSettingsReceived &&isHealthy();
    }

    Core::Task<bool> Http2ClientConnection::pumpSome()
    {
        co_return co_await pumpSome({});
    }

    Core::Task<bool> Http2ClientConnection::pumpSome(const std::stop_token stopToken)
    {
        std::array<char, kReadChunkByteCount> buffer{};
        ssize_t                               receivedByteCount = -1;
        try
        {
            receivedByteCount = co_await m_transport->receive(buffer.data(), buffer.size(), stopToken);
        } catch (const std::exception &)
        {
            if (stopToken.stop_requested())
            {
                // 令牌停止不是通路故障：别的流还在这条连接上跑，不能因为一条请求取消就判死整条通路
                co_return false;
            }
            // 与 flushOutgoing 同理：通路异常（含时限看门狗把套接字关掉）必须折成本端结论，
            // 否则异常穿过协程帧，调用方的 co_await 就再也回不来了
            fail(m_errorMessage.empty() ? "读对端字节异常：通路已不可用" : m_errorMessage);
            co_return false;
        }
        if (receivedByteCount < 0)
        {
            if (stopToken.stop_requested())
            {
                co_return false;
            }
            fail(m_errorMessage.empty() ? "读对端字节失败" : m_errorMessage);
            co_return false;
        }
        if (receivedByteCount == 0)
        {
            fail("对端已关闭这条 HTTP/2 连接");
            co_return false;
        }

        std::size_t       offset            = 0;
        const std::size_t readableByteCount = static_cast<std::size_t>(receivedByteCount);
        while (offset < readableByteCount && isHealthy())
        {
            const Http2FrameDecodeStatus status = m_decoder.parse(buffer.data() + offset, readableByteCount - offset);
            if (status == Http2FrameDecodeStatus::NeedMore)
            {
                // 本段字节已全部被解码器收进半成品帧，一帧也没凑齐：剩下的没有可解的了
                break;
            }
            if (status == Http2FrameDecodeStatus::Error)
            {
                failConnection(Http2ErrorCode::ProtocolError, "帧解码失败：" + m_decoder.errorMessage());
                break; // 不在这里 co_return：收尾那次写出要把本端攒下的 GOAWAY 送出去
            }
            // 帧就绪：consumedByteCount() 是「本帧到哪里结束」的唯一出处，本次调用没吃掉的都属下一帧
            offset += m_decoder.consumedByteCount();
            Http2Frame frame = m_decoder.takeFrame();
            if (!handleFrame(std::move(frame)))
            {
                break; // 同上：handleFrame 判死前攒下的 GOAWAY 也得有机会上线
            }
        }

        // 处理阶段只攒帧：到这里一次写出，避免每帧各一次系统调用
        if (!co_await flushOutgoing())
        {
            co_return false;
        }
        co_return isHealthy();
    }

    Core::Task<bool> Http2ClientConnection::pumpSomeCancellable(const std::stop_token stopToken)
    {
        if (!co_await m_transport->waitReadable(stopToken))
        {
            // 令牌停止时取消动作已经把流标成复位；通路关闭则交回 false 收口
            co_return stopToken.stop_requested();
        }
        // 可读只保证有字节，TLS 侧还要凑齐一条记录才交得出来；读取本身也带上令牌，
        // 才能让卡在半条记录上的这一次调用被叫醒
        co_return co_await pumpSome(stopToken);
    }

    Core::Task<void> Http2ClientConnection::cancelStream(const std::uint32_t streamId)
    {
        const auto iterator = m_pendingStreams.find(streamId);
        if (iterator == m_pendingStreams.end() || iterator->second.isReset || iterator->second.isResponseComplete)
        {
            co_return; // 已经收尾或已被别的路径复位：不补第二枚 RST_STREAM
        }
        PendingStream &stream = iterator->second;
        stream.isReset        = true;
        if (stream.response.errorMessage.empty())
        {
            stream.response.errorMessage = "请求已取消：调用方请求停止";
        }
        appendOutgoing(encodeHttp2RstStreamFrame(Http2RstStreamPayload{.errorCode = Http2ErrorCode::Cancel}, streamId));
        wakeWaitingStreams();
        static_cast<void>(co_await flushOutgoing());
        co_return;
    }

    bool Http2ClientConnection::handleFrame(const Http2Frame &frame)
    {
        return handleFrame(Http2Frame(frame));
    }

    bool Http2ClientConnection::handleFrame(Http2Frame &&frame)
    {
        // 头块拼接期间只允许同流的 CONTINUATION（§6.10）：任何插入都会让拼出的头块与 HPACK 上下文错位——
        // 对端是按「先把这一段编完」的顺序更新动态表的，本端却先解了插进来的那一段，此后每条响应都解歪
        // （错位不报错，报出来的是别的流的字段）。服务端侧 Http2Connection::handleFrame 是同一条判据，
        // 出站这侧此前只按流记「在等 CONTINUATION」，插入的帧照收
        if (m_isAssemblingHeaderBlock && (frame.header.type != Http2FrameType::Continuation || frame.header.streamId != m_pendingHeaderStreamId))
        {
            failConnection(Http2ErrorCode::ProtocolError,
                           std::format("流 {} 的头块还没收完（缺 END_HEADERS），此刻收到{}（流 {}）：RFC 9113 §6.10 要求 CONTINUATION 不得被任何其它帧打断",
                                       m_pendingHeaderStreamId, http2FrameTypeName(frame.header.type), frame.header.streamId));
            return false;
        }
        switch (frame.header.type)
        {
            case Http2FrameType::Settings:
                return handleSettingsFrame(frame);
            case Http2FrameType::Headers:
                return handleHeadersFrame(frame);
            case Http2FrameType::Continuation:
                return handleContinuationFrame(frame);
            case Http2FrameType::Data:
                return handleDataFrame(std::move(frame));
            case Http2FrameType::WindowUpdate:
                return handleWindowUpdateFrame(frame);
            case Http2FrameType::GoAway:
                return handleGoAwayFrame(frame);
            case Http2FrameType::RstStream:
                return handleRstStreamFrame(frame);
            case Http2FrameType::Ping:
                return handlePingFrame(frame);
            case Http2FrameType::Priority:
                // 本端不建优先级树：PRIORITY 收下即忽略（§5.3 允许这样处理）
                return true;
            case Http2FrameType::PushPromise:
                // 本端在 SETTINGS 里已通告 ENABLE_PUSH=0，对端还推就是协议违反（§6.6）
                failConnection(Http2ErrorCode::ProtocolError, "收到 PUSH_PROMISE，但本端已通告 ENABLE_PUSH=0");
                return false;
        }
        // 帧层对不认识的类型照收（§5.5：未知帧类型 MUST 忽略，其空间等效于连接级），
        // 判死反而是违规——扩展帧本来就该能被旧实现安全略过
        return true;
    }

    bool Http2ClientConnection::handleSettingsFrame(const Http2Frame &frame)
    {
        Http2SettingsPayload payload;
        std::string          errorText;
        if (!parseHttp2SettingsPayload(frame, payload, &errorText))
        {
            failConnection(Http2ErrorCode::ProtocolError, "SETTINGS 帧不合规：" + errorText);
            return false;
        }
        if (payload.isAcknowledgement)
        {
            // 本端只在 start() 里发过一次 SETTINGS，因此 ACK 也只能有一次（§6.5.3）：多出来的一条
            // 说明对端把账记错了，留着它等于承认后面每条 SETTINGS 都可以各回一次确认
            if (m_isOwnSettingsAcknowledged)
            {
                failConnection(Http2ErrorCode::ProtocolError, "收到多余的 SETTINGS ACK：本端只发过一次 SETTINGS（RFC 9113 §6.5.3）");
                return false;
            }
            m_isOwnSettingsAcknowledged = true;
            return true;
        }
        return applyPeerSettings(payload);
    }

    bool Http2ClientConnection::applyPeerSettings(const Http2SettingsPayload &payload)
    {
        for (const Http2Setting &setting: payload.parameters)
        {
            switch (static_cast<Http2SettingIdentifier>(setting.identifier))
            {
                case Http2SettingIdentifier::HeaderTableSize:
                    // 对端通告的是它解码侧的表上限：本端编码器的动态表不得超过它（RFC 7541 §4.2）
                    m_encoder.setMaximumDynamicTableSizeByteCount(setting.value);
                    break;
                case Http2SettingIdentifier::EnablePush:
                case Http2SettingIdentifier::EnableConnectProtocol:
                    if (setting.value > 1U)
                    {
                        // 两条布尔型参数同理：0/1 之外的取值没有第三种语义可推（§6.5.2 与 RFC 8441 §3）
                        failConnection(Http2ErrorCode::ProtocolError,
                                       std::format("对端 SETTINGS 的参数 {} 取值 {} 非法：布尔型只允许 0 或 1（RFC 9113 §6.5.2）", setting.identifier, setting.value));
                        return false;
                    }
                    break;
                case Http2SettingIdentifier::InitialWindowSize:
                {
                    if (setting.value > kHttp2MaximumWindowSizeByteCount)
                    {
                        failConnection(Http2ErrorCode::FlowControlError,
                                       std::format("对端 SETTINGS 的 INITIAL_WINDOW_SIZE 取值 {} 超过上限 2^31-1（RFC 9113 §6.5.2）", setting.value));
                        return false;
                    }
                    // §6.9.2：改了初值要按差值追溯地调整每一条在途流的窗口，否则新旧几条流按两套账
                    // 算；平移之后越过上限同样是流控错误（对端把窗口"改大到装不下"也是它挑的）
                    const std::int64_t deltaByteCount = static_cast<std::int64_t>(setting.value) - static_cast<std::int64_t>(m_peerInitialStreamWindowByteCount);
                    for (auto &entry: m_pendingStreams)
                    {
                        PendingStream &stream = entry.second;
                        stream.sendWindowByteCount += deltaByteCount;
                        if (stream.sendWindowByteCount > static_cast<std::int64_t>(kHttp2MaximumWindowSizeByteCount))
                        {
                            failConnection(
                                    Http2ErrorCode::FlowControlError,
                                    std::format("对端把 INITIAL_WINDOW_SIZE 改成 {} 之后，流 {} 的发送窗口超过上限 2^31-1（RFC 9113 §6.9.2）", setting.value, stream.streamId));
                            return false;
                        }
                    }
                    m_peerInitialStreamWindowByteCount = setting.value;
                    break;
                }
                case Http2SettingIdentifier::MaxFrameSize:
                    if (setting.value < kHttp2DefaultMaximumFrameSize || setting.value > kHttp2MaximumMaximumFrameSize)
                    {
                        // 这一条不只是合法性问题：本端按它切正文，收到 0 就是每帧 0 字节的死循环
                        failConnection(Http2ErrorCode::ProtocolError, std::format("对端 SETTINGS 的 MAX_FRAME_SIZE 取值 {} 越界：合法区间是 [{}, {}]（RFC 9113 §6.5.2）",
                                                                                  setting.value, kHttp2DefaultMaximumFrameSize, kHttp2MaximumMaximumFrameSize));
                        return false;
                    }
                    m_peerMaximumFrameByteSize = setting.value;
                    break;
                case Http2SettingIdentifier::MaxConcurrentStreams:
                case Http2SettingIdentifier::MaxHeaderListSize:
                    // 对端限制的是「本端能同时提几条流 / 能发多大的头列表」：本层不代调用方节流，也不做
                    // 发送侧的头列表预算（要节流的是调用方：它才知道排队与快速失败哪个更合适）。收下即
                    // 无事可做，也就不留没有消费方的记账
                    break;
                default:
                    // 未知标识必须忽略（§6.5.2）——扩展参数的含义不在本层
                    break;
            }
        }

        m_isPeerSettingsReceived = true;
        // 每条非 ACK 的 SETTINGS 都要回一个 ACK（§6.5.3），否则对端会一直等在确认上
        appendOutgoing(encodeHttp2SettingsFrame(Http2SettingsPayload{.isAcknowledgement = true}));
        return true;
    }

    std::uint32_t Http2ClientConnection::lastOpenedStreamId() const noexcept
    {
        // m_nextStreamId 是「下一条要用的流号」，本端开过的最后一条是它减 2；一条都没开过时给 0
        return m_nextStreamId >= 2U ? m_nextStreamId - 2U : 0U;
    }

    void Http2ClientConnection::failConnection(const Http2ErrorCode errorCode, std::string reason)
    {
        if (m_isHealthy)
        {
            // 连接级出错也要按 §6.8 交代一句：GOAWAY 带错误码，对端才知道是哪条法被本端判死了。
            // 只攒不写——写由 pumpSome 的收尾统一做，这里再早退就不会把这条 GOAWAY 送出去
            Http2GoAwayPayload payload;
            payload.lastStreamId = lastOpenedStreamId();
            payload.errorCode    = errorCode;
            appendOutgoing(encodeHttp2GoAwayFrame(payload));
        }
        fail(std::move(reason));
    }

    bool Http2ClientConnection::tryTakePumpLease() noexcept
    {
        if (m_isPumpLeaseTaken)
        {
            return false;
        }
        m_isPumpLeaseTaken = true;
        return true;
    }

    void Http2ClientConnection::releasePumpLease() noexcept
    {
        m_isPumpLeaseTaken = false;
        // 交还通路时必须把挂在 StreamAwaiter 上的人叫一遍：他们的 await_ready 里那条「此刻没人驱动
        // 连接」只有在被恢复的那一刻才会重新看过。不叫的话，最后一个驱动者收工之后通路就没人读了
        // ——晚到的响应（服务端把这条连接放着、过一会儿才答）会一直躺在那里，等到请求自己的时限
        wakeWaitingStreams();
    }

    void Http2ClientConnection::wakeWaitingStreams() noexcept
    {
        if (m_waitingStreamCount == 0U)
        {
            return;
        }
        m_waitingStreamCount = 0U;
        for (auto &entry: m_pendingStreams)
        {
            if (const std::coroutine_handle<> waiter = std::exchange(entry.second.waiter, nullptr); waiter != nullptr)
            {
                // 排到本层循环的调度器上，而不是在驱动者的栈上直接恢复：驱动者与等待者可能为同一批
                // 帧来回互叫好几趟，内联恢复会把调用栈按往返次数叠起来
                m_loop.scheduler().schedule(waiter);
            }
        }
    }

    bool Http2ClientConnection::StreamAwaiter::await_ready() const noexcept
    {
        const auto iterator = m_connection->m_pendingStreams.find(m_streamId);
        if (iterator == m_connection->m_pendingStreams.end())
        {
            return true; // 记录都不在了，没有可等的东西
        }
        const PendingStream &stream = iterator->second;
        // 「有到了货还没交出去的正文」这一条是接收口那支的：额度要等它交货才还，人挂着不还
        // 就是对端等本端、本端等对端。
        // 「此刻没人驱动连接」这一条不能省：等着的人里必须有一个去当驱动者，否则全体挂起、
        // 连上再没人读字节，连接就地僵在这里
        return stream.isResponseComplete || stream.isReset || !stream.undeliveredBodyBytes.empty() || !m_connection->isHealthy() || !m_connection->m_isPumpLeaseTaken;
    }

    bool Http2ClientConnection::StreamAwaiter::await_suspend(const std::coroutine_handle<> waiter) noexcept
    {
        auto      &connection = *m_connection;
        const auto iterator   = connection.m_pendingStreams.find(m_streamId);
        if (iterator == connection.m_pendingStreams.end())
        {
            return false; // 挂不上就不挂：让协程继续往下走，它自己的收尾逻辑会处理
        }
        iterator->second.waiter = waiter;
        ++connection.m_waitingStreamCount;
        return true;
    }

    bool Http2ClientConnection::appendHeaderBlockFragment(PendingStream &stream, const std::string_view fragment)
    {
        // 拼接上限是本端策略：CONTINUATION 可以无限续，不设闸门等于让对端用一个头块撑爆内存。
        // 越界只能终止连接而不能只结这条流（服务端侧是同一条判据）：本端不肯存下的片段交不给 HPACK
        // 解码器，两边的动态表就此错位，留着连接只会让后面每条响应都解歪
        if (stream.pendingHeaderBlock.size() + fragment.size() > m_config.maximumHeaderBlockByteCount)
        {
            failConnection(Http2ErrorCode::EnhanceYourCalm, std::format("流 {} 的头块压缩后已超过本端上限 {} 字节（HEADERS 与 CONTINUATION 片段之和）："
                                                                        "本端无法在撑爆内存的前提下继续同步 HPACK 动态表，只能终止连接，请对端减小头列表",
                                                                        stream.streamId, m_config.maximumHeaderBlockByteCount));
            return false;
        }
        stream.pendingHeaderBlock.append(fragment);
        return true;
    }

    bool Http2ClientConnection::finishHeaderBlock(PendingStream &stream, const bool recordFields)
    {
        std::vector<HpackHeaderField> headerFields;
        std::string                   errorText;
        const std::string             headerBlock = std::move(stream.pendingHeaderBlock);
        stream.pendingHeaderBlock.clear();
        if (!m_headerDecoder.decode(headerBlock, headerFields, &errorText))
        {
            if (!m_headerDecoder.isLimitExceeded())
            {
                // HPACK 动态表是连接级状态：解不开就等于两边的表已经错位，留着连接只会让后面的每个
                // 头块都解歪（RFC 9113 §4.3 要求按 COMPRESSION_ERROR 收尾连接）
                failConnection(Http2ErrorCode::CompressionError, "响应头块解码失败：" + errorText);
                return false;
            }
            // 头列表越限只是这一条响应超出本端胃口：解码器已把整块解完，动态表仍与对端同步
            // （RFC 9113 §10.5.1 要求把头块处理完以保证连接状态一致），按流错误结掉这一条流即可，
            // 连接留给别的流用。对端确实答过话，这一位到这里照样置上
            stream.response.isAnyByteReceived = true;
            // 本端没开过的流没有响应记录可交，也没有可复位的流：替它补一枚 RST_STREAM 只是噪声
            if (m_pendingStreams.contains(stream.streamId) && !stream.isReset)
            {
                stream.isReset               = true;
                stream.response.errorMessage = std::format("流 {} 的响应头超出本端上限（头列表开关 Http2ClientConnection::Config::maximumHeaderListByteCount = {} 字节，"
                                                           "随 SETTINGS_MAX_HEADER_LIST_SIZE 通告）：{}；只结这一条流，连接留给别的流",
                                                           stream.streamId, m_config.maximumHeaderListByteCount, errorText);
                appendOutgoing(encodeHttp2RstStreamFrame(Http2RstStreamPayload{.errorCode = Http2ErrorCode::EnhanceYourCalm}, stream.streamId));
            }
            return false;
        }

        // 收到这条流上的头块就证明对端已经接手了请求：连接复用时的「能不能重来一次」按这位判
        stream.response.isAnyByteReceived = true;

        // 先认这一段是什么：带 :status 的是响应头（其中 1xx 是过渡响应，§8.8.5），不带的是尾部头块
        // （§8.1，它往已有头部后面接，所以不清空）。过渡响应只解不落账——RFC 9110 §15.2.1 说客户端应当
        // 丢弃它，而它的状态码若先落进这条流的响应记录，最终响应到达之前调用方读到的就是一个 100；
        // 解这一步本身不能省，HPACK 的动态表是连接级的，跳过就与对端错位。
        // 101 也在 1xx 里一并按过渡响应丢弃：§8.6 明写 h2 不支持 101，收下来当最终响应更是错的
        const auto statusIterator              = std::find_if(headerFields.begin(), headerFields.end(), [](const HpackHeaderField &field) { return field.name == ":status"; });
        const bool carriesStatus               = statusIterator != headerFields.end();
        stream.lastHeaderBlockWasInformational = false;
        if (carriesStatus)
        {
            // 最终响应之后再来一段带 :status 的头块不是尾部头块：RFC 9113 §8.1 规定尾部头块不得含
            // 伪头，§8.1.1 要求把畸形响应按流错误 PROTOCOL_ERROR 处置。不在这里拦，这段会把
            // isFinalStatusReceived 再置一次、headers.clear() 抹掉已有响应头，调用方最后拿到的是
            // 第二段头块凭空给出的状态码。过渡响应（1xx）只有在最终响应之前才合法，因此这道判据
            // 必须排在下面那个 1xx 分支之前
            if (stream.isFinalStatusReceived)
            {
                rejectStreamAsMalformedResponse(stream, std::format("流 {} 在最终响应之后又收到一段带 :status 的头块：RFC 9113 §8.1 规定尾部头块不得含伪头，"
                                                                    "§8.1.1 要求按畸形响应处置",
                                                                    stream.streamId));
                return false;
            }
            // 判形状而不是 strtoul 折数：非三位数字的 :status 按 RFC 9113 §8.2 就是「消息没法处理」，
            // 而折成 0 或 20 会被上层当成一个真号去分支（h1 状态行与 h3 的 :status 用同一条判据）
            const std::optional<int> parsedStatusCode = parseStatusCodeText(statusIterator->value);
            if (!parsedStatusCode.has_value())
            {
                failConnection(Http2ErrorCode::ProtocolError,
                               std::format("响应伪头 :status 的取值「{}」不是三位十进制状态码（RFC 9113 §8.2 要求按协议错误收口），本端不猜它想写什么", statusIterator->value));
                return false;
            }
            if (*parsedStatusCode >= 100 && *parsedStatusCode < 200)
            {
                stream.lastHeaderBlockWasInformational = true;
                return acceptResponseHeaderFields(stream, headerFields, nullptr, false);
            }
            stream.isFinalStatusReceived = true;
            if (recordFields)
            {
                stream.response.headers.clear();
                stream.response.statusCode = *parsedStatusCode;
            }
        }
        if (!recordFields)
        {
            // 帧级判据已经判死这一段（见 applyHeaderBlockRules 的第二条）：解码照做以保住 HPACK 同步，
            // 但字段一个都不落进响应记录——§8.1.1「Clients MUST NOT accept a malformed response」
            return true;
        }

        // 两段各有各的落账处：不带 :status 的那一段是正文之后的尾部头块（RFC 9113 §8.1），
        // 过去与响应头部混进同一张表，调用方读不出「这是收完正文才知道的结果」
        std::vector<std::pair<std::string, std::string>> *const destination = carriesStatus ? &stream.response.headers : &stream.response.trailers;
        return acceptResponseHeaderFields(stream, headerFields, destination, carriesStatus);
    }

    bool Http2ClientConnection::acceptResponseHeaderFields(PendingStream &stream, const std::vector<HpackHeaderField> &headerFields,
                                                           std::vector<std::pair<std::string, std::string>> *const destination, const bool isFinalResponse)
    {
        const auto rejectField = [this, &stream](std::string reason)
        {
            rejectStreamAsMalformedResponse(stream, std::format("流 {} 的响应头不合规：{}", stream.streamId, std::move(reason)));
            return false;
        };

        for (const HpackHeaderField &field: headerFields)
        {
            if (field.name.empty())
            {
                return rejectField("出现空头名：RFC 9113 §8.2 要求头部名必须是非空的小写字段名");
            }
            if (field.name.front() == ':')
            {
                continue; // 伪头由 :status 那一支处理：这里只看普通字段与尾部字段
            }
            // 字段名必须是小写 tchar（§8.2）：大写会让同一个头部出现两种写法，
            // 而空白、冒号与控制字符会让报文无法定界
            if (containsUppercaseAscii(field.name))
            {
                return rejectField(std::format("字段名 \"{}\" 含大写字母：RFC 9113 §8.2 要求 HTTP/2 的头部名全小写", Base::escapeForLog(field.name)));
            }
            if (!isValidHeaderFieldName(field.name))
            {
                return rejectField(std::format("字段名 \"{}\" 含 token 之外的字符：RFC 9113 §8.2 要求字段名符合 RFC 9110 §5.1 的 token 语法", Base::escapeForLog(field.name)));
            }
            // RFC 9110 §6.5.1：消息定界与路由字段不得作为 trailer 发送。落点判断只对尾部头块成立，
            // 1xx 头块走 destination == nullptr，不受这条影响
            if (destination == &stream.response.trailers && (field.name == "content-length" || field.name == "host"))
            {
                return rejectField(std::format("尾部头块出现 \"{}\"：RFC 9110 §6.5.1 规定消息定界与路由字段不得作为 trailer 发送", Base::escapeForLog(field.name)));
            }
            // 连接特定头在 HTTP/2 里一律不存在（§8.2.2）：它们描述的是 h1 的连接语义，
            // 收下来会让下游按另一条通道的规矩理解这份响应
            if (isConnectionSpecificHeaderName(field.name))
            {
                return rejectField(std::format("出现连接特定头 \"{}\"：RFC 9113 §8.2.2 禁止 connection/keep-alive/proxy-connection/"
                                               "transfer-encoding/upgrade 出现在 HTTP/2 报文里",
                                               Base::escapeForLog(field.name)));
            }
            // te 是唯一的例外：只允许取值 trailers（§8.2.2）
            if (field.name == "te" && !teValueIsTrailers(field.value))
            {
                return rejectField(std::format("te 的取值是 \"{}\"：RFC 9113 §8.2.2 只允许 te: trailers", Base::escapeForLog(field.value)));
            }
            if (!containsOnlyFieldValueCharacters(field.value))
            {
                return rejectField(std::format("字段 \"{}\" 的值含 CR/LF/NUL 之类的控制字符：这类字节既不是合法头值，又是响应拆分的入口", Base::escapeForLog(field.name)));
            }
            // content-length 与请求侧同一口径：取值必须是单个十进制数字，重复出现必须完全一致。
            // 长度有歧义时中间设备与业务可能各按一种读法理解正文边界，正是响应走私的形态
            if (isFinalResponse && field.name == "content-length")
            {
                std::size_t declaredLength = 0;
                if (!parseContentLengthValue(field.value, declaredLength))
                {
                    return rejectField(std::format("content-length 的取值 \"{}\" 不是单个十进制数字：RFC 9110 §8.6 要求它只含数字", Base::escapeForLog(field.value)));
                }
                if (stream.declaredContentLength.has_value())
                {
                    if (*stream.declaredContentLength != declaredLength)
                    {
                        return rejectField(std::format("content-length 前后冲突：{} 与 {} 指向不同的正文边界（RFC 9110 §8.6 要求重复出现时取值一致）",
                                                       *stream.declaredContentLength, declaredLength));
                    }
                    continue; // 重复且相等：合并成一条，只保留第一次落账
                }
                stream.declaredContentLength = declaredLength;
            }
            if (destination != nullptr)
            {
                destination->emplace_back(field.name, field.value);
            }
        }
        return true;
    }

    bool Http2ClientConnection::acceptResponseBodyLength(PendingStream &stream)
    {
        // HEAD 的 content-length 说的是同一个资源用 GET 取时的长度（RFC 9110 §9.3.2），204 与 304
        // 按定义没有正文（§15.3.5、§15.4.5）：这三种情形不拿声明值与实际 DATA 比对
        if (!stream.declaredContentLength.has_value() || stream.isHeadRequest || stream.response.statusCode == 204 || stream.response.statusCode == 304)
        {
            return true;
        }
        if (stream.receivedBodyByteCount == *stream.declaredContentLength)
        {
            return true;
        }
        rejectStreamAsMalformedResponse(stream, std::format("流 {} 声明的 content-length 是 {} 字节，实际收到 {} 字节：RFC 9110 §8.6 要求正文长度与声明一致", stream.streamId,
                                                            *stream.declaredContentLength, stream.receivedBodyByteCount));
        return false;
    }

    bool Http2ClientConnection::handleHeadersFrame(const Http2Frame &frame)
    {
        Http2HeadersPayload payload;
        std::string         errorText;
        if (!parseHttp2HeadersPayload(frame, payload, &errorText))
        {
            failConnection(Http2ErrorCode::ProtocolError, "HEADERS 帧不合规：" + errorText);
            return false;
        }
        const auto iterator = m_pendingStreams.find(frame.header.streamId);
        if (iterator == m_pendingStreams.end())
        {
            // 本端没开过这条流：这不是给谁的响应（§8.1.1 的畸形响应）。头块仍必须解完，动态表才能与
            // 对端同步——但那只做得到「整段头块一次到位」：多段头块要有人替它攒片段，而为一条本端不认
            // 的流留一份连接级暂存，等于把交错的两段头块混成一团
            if (!payload.endHeaders)
            {
                failConnection(Http2ErrorCode::ProtocolError,
                               std::format("流 {} 的头块没结束却没人替它攒片段：本端不认识这条流，多段头块无法继续同步 HPACK 动态表", frame.header.streamId));
                return false;
            }
            PendingStream orphan;
            orphan.streamId = frame.header.streamId;
            if (!appendHeaderBlockFragment(orphan, payload.headerBlockFragment))
            {
                return false; // 压缩片段越限是连接级失败，通路已判死
            }
            static_cast<void>(finishHeaderBlock(orphan, true));
            // 越限只说明这条无人等待的响应超出本端胃口：不结流、不补复位，同批读入的后续帧照常处理。
            // 解不开压缩上下文那一路已在 finishHeaderBlock 里判死连接，只有那时才该停手
            return isHealthy();
        }
        PendingStream &stream = iterator->second;
        if (stream.isResponseComplete)
        {
            // 与 DATA 那一支同一条法：尾部头块（trailers）必须在它自己的 END_STREAM 之前到，
            // 收齐之后再来的头块就不是尾部，而是对一条已关闭的流动手脚（§5.1「closed」段）
            failConnection(Http2ErrorCode::StreamClosed, std::format("流 {} 已收到 END_STREAM 又来 HEADERS：RFC 9113 §5.1「closed」段要求按连接错误 "
                                                                     "STREAM_CLOSED 处理",
                                                                     frame.header.streamId));
            return false;
        }
        const bool hadFinalStatusBefore = stream.isFinalStatusReceived;
        stream.isAwaitingContinuation   = !payload.endHeaders;
        // 连接级那一对门闩与按流那一位同源同刻：§6.10 的闸门在 handleFrame 顶上按它判
        m_isAssemblingHeaderBlock = stream.isAwaitingContinuation;
        m_pendingHeaderStreamId   = stream.isAwaitingContinuation ? frame.header.streamId : 0U;
        if (!appendHeaderBlockFragment(stream, payload.headerBlockFragment))
        {
            return false;
        }
        if (stream.isAwaitingContinuation)
        {
            // END_STREAM 落在被续的这一帧上（§6.10、§8.8.5 的例子正是这种形状）：留到头块收完那一刻再判，
            // 否则这条流永远等不到「收齐」，只能被时限掐死
            stream.isPendingEndStream = payload.endStream;
            return true;
        }
        // §6.2 的第二条畸形判据是帧级的（最终状态码之后再来一段不带 END_STREAM 的头块），
        // 判得出就不用把它的字段落进响应记录；解码本身照做，HPACK 的动态表是连接级的
        if (!finishHeaderBlock(stream, !(hadFinalStatusBefore && !payload.endStream)))
        {
            // 两种 false：HPACK 解码失败（连接已判死）与畸形响应（只结这条流）。后者连接仍可用，
            // 不能在这里返回 false——pumpSome 会连同本次读入的其余字节一起丢掉，别的流的帧就没了
            return stream.isReset;
        }
        // 判死只是流级处置：连接仍可用，故这里照原样返回 true
        static_cast<void>(applyHeaderBlockRules(stream, hadFinalStatusBefore, payload.endStream));
        return true;
    }

    bool Http2ClientConnection::handleContinuationFrame(const Http2Frame &frame)
    {
        Http2ContinuationPayload payload;
        std::string              errorText;
        if (!parseHttp2ContinuationPayload(frame, payload, &errorText))
        {
            failConnection(Http2ErrorCode::ProtocolError, "CONTINUATION 帧不合规：" + errorText);
            return false;
        }
        const auto iterator = m_pendingStreams.find(frame.header.streamId);
        if (iterator == m_pendingStreams.end() || !iterator->second.isAwaitingContinuation)
        {
            // §6.10：CONTINUATION 必须紧跟着同一段头块的前序帧，中间夹了别的帧就是连接错误
            failConnection(Http2ErrorCode::ProtocolError, "收到不该出现的 CONTINUATION");
            return false;
        }
        PendingStream &stream         = iterator->second;
        stream.isAwaitingContinuation = !payload.endHeaders;
        m_isAssemblingHeaderBlock     = stream.isAwaitingContinuation;
        m_pendingHeaderStreamId       = stream.isAwaitingContinuation ? frame.header.streamId : 0U;
        if (!appendHeaderBlockFragment(stream, payload.headerBlockFragment))
        {
            return false;
        }
        if (stream.isAwaitingContinuation)
        {
            return true;
        }
        const bool hadFinalStatusBefore = stream.isFinalStatusReceived;
        if (!finishHeaderBlock(stream, !(hadFinalStatusBefore && !stream.isPendingEndStream)))
        {
            // 同 handleHeadersFrame：流级拒绝不应截掉本次读入里别的流的帧
            return stream.isReset;
        }
        // 这段头块的 END_STREAM 记在最初那帧 HEADERS 上（§6.10）：CONTINUATION 自己不带这一位
        static_cast<void>(applyHeaderBlockRules(stream, hadFinalStatusBefore, stream.isPendingEndStream));
        return true;
    }

    bool Http2ClientConnection::handleDataFrame(const Http2Frame &frame)
    {
        return handleDataFrame(Http2Frame(frame));
    }

    bool Http2ClientConnection::handleDataFrame(Http2Frame &&frame)
    {
        const std::uint32_t streamId = frame.header.streamId;
        // 流控按 DATA 帧整段负载记账（RFC 9113 §6.9.1：「The entire DATA frame payload is included in
        // flow control, including the Pad Length and Padding fields if present」）。帧层交出的净负载
        // 已经剥掉 padding，只能量到业务正文；要还的额度必须按帧头声明的长度算，这个数要在净负载
        // 被移走之前取
        const std::uint32_t flowControlByteCount = frame.header.payloadLength;
        Http2DataPayload    payload;
        std::string         errorText;
        if (!parseHttp2DataPayload(std::move(frame), payload, &errorText))
        {
            failConnection(Http2ErrorCode::ProtocolError, "DATA 帧不合规：" + errorText);
            return false;
        }
        const auto iterator = m_pendingStreams.find(streamId);
        if (iterator == m_pendingStreams.end())
        {
            // 已收完或已被 RST 的流上还在来数据：字节仍占着连接窗口，账要还，内容丢掉。
            // 只还连接级——这条流本端已经不认了，替它发流级窗口更新是 §5.1 禁止的动作
            creditConnectionWindow(flowControlByteCount);
            return true;
        }
        PendingStream &stream = iterator->second;
        if (stream.isResponseComplete)
        {
            // 双向 END_STREAM 之后这条流就是「closed」态：再来的 DATA 按连接错误 STREAM_CLOSED 收，
            // 与入站侧同一条法（§5.1「closed」段）。放任它 append 就是让对端往已收齐的正文尾巴上
            // 塞字节——调用方拿到的长度比流上宣告的多出一截，且没有任何一处会报错
            failConnection(Http2ErrorCode::StreamClosed, std::format("流 {} 已收到 END_STREAM 又来 DATA：RFC 9113 §5.1「closed」段要求按连接错误 "
                                                                     "STREAM_CLOSED 处理",
                                                                     streamId));
            return false;
        }
        if (stream.isReset)
        {
            // 这条流已经判死（本端正面上限、对端 RST、流控越界）：字节仍占着连接窗口，账要还，
            // 内容丢掉。放任它 append 就是让一份永远不会交回调用方的正文继续长。只还连接级：
            // 本端已经 RST 过的流再收窗口更新，按 §5.1 是对 closed 流的非法动作
            creditConnectionWindow(flowControlByteCount);
            return true;
        }
        if (rejectDataOnResponseWithoutContent(stream, flowControlByteCount))
        {
            return true;
        }
        // 上限按累计收到的字节判：挂了接收口时正文交一批就腾空一批，只量缓冲的话一道闸门
        // 就只剩「一次能堆多大」，对端可以一直发下去。正文只算业务字节（padding 已由帧层剥掉），
        // 与窗口那条账刻意分开：padding 占过窗口，却不该占调用方的正文胃口
        stream.receivedBodyByteCount += payload.data.size();
        if (m_config.maximumResponseBodyBytes != 0U && stream.receivedBodyByteCount > m_config.maximumResponseBodyBytes)
        {
            // 上限是本端的胃口，不是对端犯了协议错：只结这一条流（RST CANCEL），连接留给别的流用
            rejectStreamForBodyLimit(stream);
            // 越界那一批的连接级额度照样要还（收下不还让整条连接的窗口一路漏），但这条流已被
            // 本端 RST，不再替它发流级窗口更新。padding 也占过连接窗口，按整段负载还
            creditConnectionWindow(flowControlByteCount);
        } else if (stream.responseReceiver)
        {
            // 挂了接收口：这一段攒着待交，额度等这一批交完再还。还得早了就没有背压——
            // 对端会照着窗口继续往下灌，本端缓冲的上界就成了正文总长而不是一档窗口。
            // padding 是例外：帧层已经把它剥掉、不会交给接收口，它占的额度当场归还；否则每一帧
            // 带 padding 的 DATA 都会漏掉那一截，与「整段负载计入流控」（RFC 9113 §6.9.1）不符
            stream.undeliveredBodyBytes.append(payload.data);
            const std::uint32_t paddingByteCount = flowControlByteCount - static_cast<std::uint32_t>(payload.data.size());
            creditWindow(streamId, paddingByteCount);
        } else
        {
            stream.response.body.append(payload.data);
            creditWindow(streamId, flowControlByteCount);
        }
        if (payload.endStream && !stream.isReset)
        {
            // §8.1：「A response stream starts with zero or more interim responses in HEADERS frames,
            // followed by a HEADERS frame containing a final status code.」只发过过渡响应（或压根没发
            // 状态码）就收尾，等于这份响应没有最终状态码——按 §8.1.1 是畸形响应，不能把 100 交上去当答案
            if (!stream.isFinalStatusReceived)
            {
                rejectStreamAsMalformedResponse(stream, std::format("流 {} 在没有最终状态码的情况下就 END_STREAM：RFC 9113 §8.1 要求响应以带最终状态码的头块收尾，"
                                                                    "本端不接受这份响应",
                                                                    streamId));
                return true;
            }
            // 正文到此为止：声明过 content-length 的，实际累计必须与它相等，否则这份响应的边界
            // 在两处说法不同——复用连接时下一份响应会从错误的位置开始读
            if (!acceptResponseBodyLength(stream))
            {
                return true;
            }
            stream.isResponseComplete = true;
        }
        return true;
    }

    bool Http2ClientConnection::rejectDataOnResponseWithoutContent(PendingStream &stream, const std::uint32_t flowControlByteCount)
    {
        // 非 HEAD 的响应收下第一段 DATA 就记下「有字节进来」：content-length 与实际累计的比对按它判
        stream.response.isAnyByteReceived = true;
        const bool isBodylessResponse     = stream.isHeadRequest || stream.response.statusCode == 204 || stream.response.statusCode == 304;
        if (stream.isFinalStatusReceived && !isBodylessResponse)
        {
            return false;
        }
        // RFC 9110 §6.4.1：HEAD、1xx、204、304 不带内容；RFC 9113 §8.1.1 把额外帧列为畸形响应。
        // 收下就是让调用方拿到一份规范明确说不可能存在的正文。只结这条流，连接留给别的流
        rejectStreamAsMalformedResponse(stream, std::format("流 {} 收到了不该有的 DATA：{}。RFC 9113 §8.1.1 要求按畸形响应处置，"
                                                            "RFC 9110 §6.4.1 规定 HEAD、1xx、204、304 不带内容",
                                                            stream.streamId, !stream.isFinalStatusReceived ? "最终状态码还没到" : "响应按方法或状态码定义为无正文"));
        // 这一批仍占着连接窗口：收下不还就是让整条连接的窗口一路漏
        creditConnectionWindow(flowControlByteCount);
        return true;
    }

    void Http2ClientConnection::rejectStreamForBodyLimit(PendingStream &stream)
    {
        stream.isReset               = true;
        stream.response.errorMessage = std::format("响应正文超过本端上限 {} 字节：不打算收这么大的响应就把 "
                                                   "Config::maximumResponseBodyBytes 调高（填 0 表示不限）",
                                                   m_config.maximumResponseBodyBytes);
        appendOutgoing(encodeHttp2RstStreamFrame(Http2RstStreamPayload{.errorCode = Http2ErrorCode::Cancel}, stream.streamId));
    }

    void Http2ClientConnection::rejectStreamAsMalformedResponse(PendingStream &stream, std::string reason)
    {
        stream.isReset               = true;
        stream.response.errorMessage = std::move(reason);
        // §8.1.1：畸形响应按流错误 PROTOCOL_ERROR 处置，连接留着给别的流用
        appendOutgoing(encodeHttp2RstStreamFrame(Http2RstStreamPayload{.errorCode = Http2ErrorCode::ProtocolError}, stream.streamId));
    }

    bool Http2ClientConnection::applyHeaderBlockRules(PendingStream &stream, const bool hadFinalStatusBefore, const bool isEndStream)
    {
        if (stream.lastHeaderBlockWasInformational)
        {
            // §6.2 原句：「A HEADERS frame with the END_STREAM flag set that carries an informational
            // status code is malformed」。不带 END_STREAM 的过渡响应则是正常的一声招呼：解完就丢，
            // 既不推进「收齐」，也不动这条流的响应记录，等最终响应来落账
            if (isEndStream)
            {
                rejectStreamAsMalformedResponse(stream, std::format("流 {} 的过渡响应（1xx）带了 END_STREAM：RFC 9113 §6.2 判它畸形，本端不接受这份响应", stream.streamId));
                return false;
            }
            return true;
        }
        if (hadFinalStatusBefore && !isEndStream)
        {
            // §6.2 原句：收到最终（非信息性）状态码之后再来的 HEADERS 若不带 END_STREAM，MUST 按畸形处置。
            // 这一条同时盖住两种现场：过渡响应排在最终响应之后，以及尾部头块忘了带 END_STREAM
            // （§8.8.5 的图里尾段那一帧是「+ END_STREAM」）
            rejectStreamAsMalformedResponse(
                    stream, std::format("流 {} 在最终状态码之后又收到一段不带 END_STREAM 的头块：RFC 9113 §6.2 判它畸形（尾部头块必须自带 END_STREAM）", stream.streamId));
            return false;
        }
        if (isEndStream)
        {
            // 头部或尾部头块自己收尾时同样要核对声明的正文长度：没有 DATA 的响应在这里与
            // 「DATA 带 END_STREAM」那一支走同一条判据
            if (!acceptResponseBodyLength(stream))
            {
                return false;
            }
            stream.isResponseComplete = true;
        }
        return true;
    }

    bool Http2ClientConnection::handleWindowUpdateFrame(const Http2Frame &frame)
    {
        Http2WindowUpdatePayload payload;
        std::string              errorText;
        if (!parseHttp2WindowUpdatePayload(frame, payload, &errorText))
        {
            failConnection(Http2ErrorCode::ProtocolError, "WINDOW_UPDATE 帧不合规：" + errorText);
            return false;
        }
        if (frame.header.streamId == 0U)
        {
            m_connectionSendWindowByteCount += static_cast<std::int64_t>(payload.windowSizeIncrement);
            if (m_connectionSendWindowByteCount > static_cast<std::int64_t>(kHttp2MaximumWindowSizeByteCount))
            {
                // 连接级窗口越界是连接的账坏了：§6.9.1 要求按连接错误 FLOW_CONTROL_ERROR 收口
                failConnection(Http2ErrorCode::FlowControlError, "连接级流控窗口越过 31 位上界（RFC 9113 §6.9.1）");
                return false;
            }
            return true;
        }
        const auto iterator = m_pendingStreams.find(frame.header.streamId);
        if (iterator == m_pendingStreams.end())
        {
            // 这条流本端已经不认了（收完或被结掉）：它的窗口没人记账，这条增量既无处累加也不影响别人
            return true;
        }
        PendingStream &stream = iterator->second;
        stream.sendWindowByteCount += static_cast<std::int64_t>(payload.windowSizeIncrement);
        if (stream.sendWindowByteCount > static_cast<std::int64_t>(kHttp2MaximumWindowSizeByteCount))
        {
            // 单流溢出只结这条流（与自家服务端同一条判据），牵连不到别的流
            stream.isReset               = true;
            stream.response.errorMessage = "对端的流控增量越过 31 位上界（RFC 9113 §6.9.1）";
            appendOutgoing(encodeHttp2RstStreamFrame(Http2RstStreamPayload{.errorCode = Http2ErrorCode::FlowControlError}, frame.header.streamId));
        }
        return true;
    }

    bool Http2ClientConnection::handleGoAwayFrame(const Http2Frame &frame)
    {
        Http2GoAwayPayload payload;
        std::string        errorText;
        if (!parseHttp2GoAwayPayload(frame, payload, &errorText))
        {
            failConnection(Http2ErrorCode::ProtocolError, "GOAWAY 帧不合规：" + errorText);
            return false;
        }
        m_isPeerGoAway = true;
        for (auto &entry: m_pendingStreams)
        {
            if (entry.first > payload.lastStreamId)
            {
                entry.second.isReset               = true;
                entry.second.response.errorMessage = "对端收尾时没把这条流算进已受理范围（GOAWAY）";
                // §8.7 的另一个保证：「The GOAWAY frame indicates the highest stream number that might have
                // been processed. Requests on streams with higher numbers are therefore guaranteed to be safe
                // to retry.」已经收到过响应字节的那条不认——对端答过话又说没处理，是它违反 §8.7 的 MUST NOT
                entry.second.response.isGuaranteedUnprocessed = !entry.second.response.isAnyByteReceived;
            }
        }
        return true;
    }

    bool Http2ClientConnection::handleRstStreamFrame(const Http2Frame &frame)
    {
        Http2RstStreamPayload payload;
        std::string           errorText;
        if (!parseHttp2RstStreamPayload(frame, payload, &errorText))
        {
            failConnection(Http2ErrorCode::ProtocolError, "RST_STREAM 帧不合规：" + errorText);
            return false;
        }
        const auto iterator = m_pendingStreams.find(frame.header.streamId);
        if (iterator == m_pendingStreams.end())
        {
            return true;
        }
        PendingStream &stream = iterator->second;
        // §8.7 给客户端的两个「保证没被处理过」机制之一：REFUSED_STREAM 的原句是「the stream is being
        // closed prior to any processing having occurred. Any request that was sent on the reset stream
        // can be safely retried」。这一支不能把 isAnyByteReceived 置真——那一位的意思正是「对端答过话」，
        // 置上去复用侧就再也不会重来，一次优雅停机里被拒的 POST 会白失败一次
        const bool isRefusedBeforeProcessing = payload.errorCode == Http2ErrorCode::RefusedStream && !stream.response.isAnyByteReceived;
        if (!isRefusedBeforeProcessing)
        {
            // 对端亲手中止这条流，说明请求已被接手：这一位为真，复用侧就不该再重来一次
            stream.response.isAnyByteReceived = true;
        }
        stream.response.isGuaranteedUnprocessed = isRefusedBeforeProcessing;
        stream.isReset                          = true;
        stream.response.errorMessage            = std::string("对端按「") + std::string(http2ErrorCodeName(payload.errorCode)) + "」中止了这条流";
        return true;
    }

    bool Http2ClientConnection::handlePingFrame(const Http2Frame &frame)
    {
        Http2PingPayload payload;
        std::string      errorText;
        if (!parseHttp2PingPayload(frame, payload, &errorText))
        {
            failConnection(Http2ErrorCode::ProtocolError, "PING 帧不合规：" + errorText);
            return false;
        }
        if (payload.isAcknowledgement)
        {
            return true;
        }
        // 未 ACK 的 PING 必须原样回去（§6.7）：对端拿它探活与量往返，不回就是链路被本端弄坏
        appendOutgoing(encodeHttp2Frame(Http2FrameType::Ping, kHttp2FlagAcknowledge, 0U, frame.payload));
        return true;
    }

    Core::Task<bool> Http2ClientConnection::sendBody(PendingStream &stream, const std::string_view body, const bool isEndOfBody)
    {
        std::size_t offset = 0;
        while (offset < body.size())
        {
            const std::int64_t availableByteCount = std::min(m_connectionSendWindowByteCount, stream.sendWindowByteCount);
            if (availableByteCount <= 0)
            {
                // 窗口用尽：等对端的 WINDOW_UPDATE。等待期间照常处理它送来的其它帧，否则就成了
                // 「本端不发、对端也不发」的双向死锁；驱动权在别人手上时先让开，等叫醒再看窗口
                if (!tryTakePumpLease())
                {
                    co_await StreamAwaiter(*this, stream.streamId);
                    continue;
                }
                const PumpLease lease(*this);
                if (!co_await pumpSome())
                {
                    co_return false;
                }
                continue;
            }
            if (stream.isReset || stream.isResponseComplete)
            {
                // 流已被对端中止、或响应已经收齐（413/401 这类「上传没完就先答」）：再切正文就是
                // 送出不可能被读到的字节。已经拿到的那份响应由调用方收走，不当成失败丢掉
                co_return false;
            }
            const std::size_t chunkByteCount =
                    std::min(static_cast<std::size_t>(availableByteCount), std::min(body.size() - offset, static_cast<std::size_t>(m_peerMaximumFrameByteSize)));
            const bool isLastChunk = isEndOfBody && offset + chunkByteCount >= body.size();
            // 窗口先扣再写：写是一次 await，这期间别人看的必须是扣过的账。两条流各自按同一份连接
            // 窗口算一遍，总量就会越过对端通告的上界（§6.9.1 的 FLOW_CONTROL_ERROR）
            m_connectionSendWindowByteCount -= static_cast<std::int64_t>(chunkByteCount);
            stream.sendWindowByteCount -= static_cast<std::int64_t>(chunkByteCount);
            stream.response.isAnyByteSent = true;
            appendOutgoing(encodeHttp2Frame(Http2FrameType::Data, isLastChunk ? kHttp2FlagEndStream : 0U, stream.streamId, body.substr(offset, chunkByteCount)));
            if (!co_await flushOutgoing())
            {
                co_return false;
            }
            offset += chunkByteCount;
        }
        co_return true;
    }

    Core::Task<bool> Http2ClientConnection::sendStreamedBody(PendingStream &stream, const HttpBodyChunkSource &bodySource)
    {
        co_return co_await sendStreamedBody(stream, bodySource, {});
    }

    Core::Task<bool> Http2ClientConnection::sendStreamedBody(PendingStream &stream, const HttpBodyChunkSource &bodySource, const std::stop_token cancelToken)
    {
        while (true)
        {
            // 来源自己的等待不可抢占，但每段之间是明确的检查点：取消后不再向来源要下一段，
            // 并当场复位这条流（看门狗要到下一拍才轮询到，这里先做可以让原因立刻落进流记录）
            if (cancelToken.stop_requested())
            {
                co_await cancelStream(stream.streamId);
                co_return false;
            }
            const std::optional<std::string> chunk = co_await bodySource();
            if (cancelToken.stop_requested())
            {
                co_await cancelStream(stream.streamId);
                co_return false;
            }
            if (!chunk.has_value())
            {
                break;
            }
            if (chunk->empty())
            {
                // 空的这一段既不占窗口也不该提前把流收尾：结束只认 nullopt
                continue;
            }
            if (!co_await sendBody(stream, std::string_view{*chunk}, false))
            {
                co_return false;
            }
        }
        if (!isHealthy() || stream.isReset || stream.isResponseComplete)
        {
            // 流已经不需要收尾了：对端中止、响应提前收齐（413/401 那一类），或通路已断
            co_return false;
        }
        // 收尾用一条空的 DATA 带 END_STREAM：最后一段正文早在交出去时就定下不带收尾位了，
        // 而 §6.1 明确允许空帧带 END_STREAM——它不是错误，只是「正文到此为止」的另一种写法
        stream.response.isAnyByteSent = true;
        appendOutgoing(encodeHttp2Frame(Http2FrameType::Data, kHttp2FlagEndStream, stream.streamId, std::string_view{}));
        co_return co_await flushOutgoing();
    }

    namespace
    {
        /// 组装一条 h2 请求的字段段：四个伪头在前，调用方给的 Host 一律丢掉
        std::vector<HpackHeaderField> buildRequestFields(const std::string_view scheme, const std::string_view authority, const std::string_view method,
                                                         const std::string_view path, const std::vector<std::pair<std::string, std::string>> &extraHeaders)
        {
            std::vector<HpackHeaderField> fields;
            fields.reserve(extraHeaders.size() + 4U);
            // 四个伪头必须排在普通头之前（§8.3），顺序按 :method :path :scheme :authority
            fields.push_back(HpackHeaderField{":method", std::string(method)});
            fields.push_back(HpackHeaderField{":path", std::string(path)});
            fields.push_back(HpackHeaderField{":scheme", std::string(scheme)});
            fields.push_back(HpackHeaderField{":authority", std::string(authority)});
            for (const auto &header: extraHeaders)
            {
                // 调用方另塞了一份 Host 时丢掉它：本端每条请求都带 :authority，而 RFC 9113 §8.3.1 要客户端
                // 不得生成两者取值不同的请求。经 `HttpClient` 来的这一支在上层就按「保留头部」拒了，
                // 这道闸门护的是直接用本类的调用方——本类的入参没有任何地方保证 host 与 authority 同源
                if (equalsIgnoringCase(header.first, "host"))
                {
                    continue;
                }
                fields.push_back(HpackHeaderField{header.first, header.second});
            }
            return fields;
        }
    } // namespace

    Core::Task<Http2ClientResponse> Http2ClientConnection::request(const std::string_view scheme, const std::string_view authority, const std::string_view method,
                                                                   const std::string_view path, std::vector<std::pair<std::string, std::string>> extraHeaders,
                                                                   const std::string_view body, const std::chrono::milliseconds waitTimeout,
                                                                   Http2ResponseBodyReceiver responseReceiver, const std::stop_token cancelToken)
    {
        co_return co_await requestWithBody(scheme, authority, method, path, extraHeaders, body, nullptr, waitTimeout, responseReceiver ? &responseReceiver : nullptr, cancelToken);
    }

    Core::Task<Http2ClientResponse> Http2ClientConnection::requestStreamed(const std::string_view scheme, const std::string_view authority, const std::string_view method,
                                                                           const std::string_view path, std::vector<std::pair<std::string, std::string>> extraHeaders,
                                                                           HttpBodyChunkSource bodySource, const std::chrono::milliseconds waitTimeout,
                                                                           Http2ResponseBodyReceiver responseReceiver, const std::stop_token cancelToken)
    {
        co_return co_await requestWithBody(scheme, authority, method, path, extraHeaders, std::string_view{}, &bodySource, waitTimeout,
                                           responseReceiver ? &responseReceiver : nullptr, cancelToken);
    }

    Core::Task<Http2ClientResponse> Http2ClientConnection::requestWithBody(const std::string_view scheme, const std::string_view authority, const std::string_view method,
                                                                           const std::string_view path, const std::vector<std::pair<std::string, std::string>> &extraHeaders,
                                                                           const std::string_view body, const HttpBodyChunkSource *const bodySourceOrNull,
                                                                           const std::chrono::milliseconds        waitTimeout,
                                                                           const Http2ResponseBodyReceiver *const responseReceiverOrNull, const std::stop_token cancelToken)
    {
        Http2ClientResponse response;
        if (cancelToken.stop_requested())
        {
            response.errorMessage = "请求已取消：调用方在提交流之前已请求停止";
            co_return response;
        }
        if (!isHealthy())
        {
            // 三种「提不了新流」各说各的原因：对端通告收尾那一句要点名 GOAWAY，否则调用方只看到
            // 「连接已不可用」，分不清是本端判死还是对端正在优雅停机（后者换条连接就好，前者要查证书/网络）
            response.errorMessage = !m_errorMessage.empty() ? m_errorMessage : (m_isPeerGoAway ? "对端已通告收尾（GOAWAY），本端不再提新流" : "连接已不可用");
            co_return response;
        }

        std::uint32_t streamId = 0U;
        if (!tryReserveStreamId(streamId))
        {
            // 一个字节都没发出去，因此调用方按「可以重来一次」那一支处理：换一条连接，对它仍是成功
            response.errorMessage = "本端在这条连接上的开流额度已用完，换一条连接";
            co_await retireIfStreamBudgetSpent();
            co_return response;
        }

        const std::vector<HpackHeaderField> fields = buildRequestFields(scheme, authority, method, path, extraHeaders);
        PendingStream                       pending;
        pending.streamId      = streamId;
        pending.isHeadRequest = method == "HEAD"; // HEAD 的响应按 RFC 9110 §9.3.2 可以带 content-length 而不带正文
        // 新流的发送窗口从对端通告的初值起算（§6.9.2）；本端 SETTINGS 里那条改的是自己收侧的账
        pending.sendWindowByteCount = static_cast<std::int64_t>(m_peerInitialStreamWindowByteCount);
        // 接收口按值存进这条流的记录：调用方那份 std::function 只保证活到 co_await 返回，
        // 而这份记录要在好几次唤醒里都认得「该把正文交给谁」
        if (responseReceiverOrNull != nullptr)
        {
            pending.responseReceiver = *responseReceiverOrNull;
        }
        PendingStream          &stream = m_pendingStreams.emplace(streamId, std::move(pending)).first->second;
        std::stop_source        pumpWake;
        Core::CancellationWatch cancellationWatch(m_loop, cancelToken,
                                                  [this, streamId, &pumpWake](std::stop_token) -> Core::Task<>
                                                  {
                                                      pumpWake.request_stop();
                                                      co_await cancelStream(streamId);
                                                  });

        const std::string headerBlock = m_encoder.encode(fields);
        // 只有「既没有整份正文、也没有流式来源」才轮到 HEADERS 收尾：END_STREAM 落在头块上就等于
        // 宣告正文为空，流式那一支的正文还在后面，提前收尾会让对端把请求当成没正文的
        const bool isEndStreamOnHeaders = body.empty() && bodySourceOrNull == nullptr;
        // 头块按对端能收的最大帧负载切片：一条 HEADERS 越过 SETTINGS_MAX_FRAME_SIZE 是对端会拒的帧尺寸错误
        // （§4.2 与 §6.5.2），拆成 HEADERS + CONTINUATION 才是规范给的办法（§6.10：续帧必须紧跟同一条流的头块）。
        // END_STREAM 只能落在 HEADERS 上（§6.1 的 flags 位），不跟着最后一片走。
        const std::size_t maximumFragmentByteCount = static_cast<std::size_t>(m_peerMaximumFrameByteSize);
        for (std::size_t offset = 0U;;)
        {
            const std::size_t      fragmentByteCount = std::min(maximumFragmentByteCount, headerBlock.size() - offset);
            const bool             isLastFragment    = offset + fragmentByteCount >= headerBlock.size();
            const std::string_view fragment(headerBlock.data() + offset, fragmentByteCount);
            if (offset == 0U)
            {
                appendOutgoing(encodeHttp2Frame(Http2FrameType::Headers,
                                                static_cast<std::uint8_t>((isLastFragment ? kHttp2FlagEndHeaders : 0U) | (isEndStreamOnHeaders ? kHttp2FlagEndStream : 0U)),
                                                streamId, fragment));
            } else
            {
                appendOutgoing(encodeHttp2Frame(Http2FrameType::Continuation, isLastFragment ? kHttp2FlagEndHeaders : 0U, streamId, fragment));
            }
            offset += fragmentByteCount;
            if (isLastFragment)
            {
                break;
            }
        }

        const Core::DeadlineGuard<Http2ClientConnection> deadline(m_loop, *this, waitTimeout, "Http2ClientConnection");
        const bool                                       isHeadWritten = co_await flushOutgoing();
        if (isHeadWritten)
        {
            // 写成功才算「发出去了」：通路本来就死着的话这次写会失败，那仍属于「对端在我们手里把连接
            // 收了」那一支，调用方重来一次不算把非幂等请求做两遍
            stream.response.isAnyByteSent = true;
        }
        // 头都没写成就谈不上正文：下面那道判据按 isHeadWritten 收场，这里先记「不必再发」
        bool isBodyWritten = !isHeadWritten;
        if (isHeadWritten)
        {
            if (bodySourceOrNull != nullptr)
            {
                isBodyWritten = co_await sendStreamedBody(stream, *bodySourceOrNull, cancelToken);
            } else
            {
                isBodyWritten = body.empty() || co_await sendBody(stream, body);
            }
        }
        if (!isHeadWritten || !isBodyWritten)
        {
            const auto failedIterator = m_pendingStreams.find(streamId);
            if (failedIterator != m_pendingStreams.end())
            {
                // 流自己带回来的原因（被对端 RST 等）比连接级那句「请求没能完整送出」更准，优先用它的
                response = std::move(failedIterator->second.response);
                m_pendingStreams.erase(failedIterator);
            }
            if (response.statusCode == 0 && response.errorMessage.empty())
            {
                response.errorMessage = m_errorMessage.empty() ? "请求没能完整送出" : m_errorMessage;
            }
            co_await retireIfStreamBudgetSpent();
            co_return response;
        }

        while (isHealthy())
        {
            // 先交货再判收齐：带着 END_STREAM 的那一批也在货里，判据排在前面就把收尾漏给了调用方。
            // 交货只由提起这条流的人做——驱动通路的那位负责读字节，不替别人的接收口干活
            if (stream.responseReceiver && !co_await deliverReceivedBody(stream))
            {
                break; // 接收口收口：这条流已被本端 RST，连接留着给别的流用
            }
            if (stream.isResponseComplete || stream.isReset)
            {
                break;
            }
            if (!tryTakePumpLease())
            {
                // 别人在驱动这条通路：他会顺手把我们的流往前推，推完这一轮把挂着的人叫醒
                co_await StreamAwaiter(*this, streamId);
                continue;
            }
            const PumpLease lease(*this);
            if (cancelToken.stop_possible())
            {
                if (!co_await pumpSomeCancellable(pumpWake.get_token()))
                {
                    break;
                }
            } else if (!co_await pumpSome())
            {
                break;
            }
        }

        bool       isConcluded       = false;
        const auto remainingIterator = m_pendingStreams.find(streamId);
        if (remainingIterator != m_pendingStreams.end())
        {
            isConcluded = remainingIterator->second.isResponseComplete || remainingIterator->second.isReset;
            response    = std::move(remainingIterator->second.response);
            m_pendingStreams.erase(remainingIterator);
        }
        if (!isConcluded && response.errorMessage.empty())
        {
            // 没有结论的收场一律算失败。状态码解出来了但流没走完（对端半路收口、被本端时限掐掉）时，
            // 把 200 连同半截正文一起交出去是最坏的结果：调用方看不出自己拿到的是残缺正文，
            // 而 isOk() 又会因为它带着头一个状态码而判成成功
            response.errorMessage = m_errorMessage.empty() ? "响应没收齐就收场了：通路已断开，正文不完整" : m_errorMessage;
        }
        if (response.statusCode == 0 && response.errorMessage.empty())
        {
            response.errorMessage = m_errorMessage.empty() ? "响应里没有 :status" : m_errorMessage;
        }
        co_await retireIfStreamBudgetSpent();
        co_return response;
    }

    Core::Task<bool> Http2ClientConnection::deliverReceivedBody(PendingStream &stream)
    {
        const bool isLastBatch = stream.isResponseComplete;
        if (stream.undeliveredBodyBytes.empty() && (!isLastBatch || stream.isFinalBatchDelivered))
        {
            co_return true; // 还没到货；或收尾那一批（含零长收尾）已经交过了
        }

        // 取走这一批再交：本端缓冲就此腾空，而额度要到交完才还，对端能压在本端窗口里的
        // 字节因此不超过 Config::initialWindowByteCount
        std::string batch;
        batch.swap(stream.undeliveredBodyBytes);
        const std::size_t takenByteCount = batch.size();
        stream.isFinalBatchDelivered     = stream.isFinalBatchDelivered || isLastBatch;

        if (!co_await stream.responseReceiver(stream.response, std::string_view{batch}, isLastBatch))
        {
            // 调用方主动收的口：头部仍是完整可信的响应，正文到此为止。结掉这一条流就够了（§6.4），
            // 不必像 h1 那样关整条连接——帧是分流的，剩下的字节认领得回来
            stream.isReset = true;
            appendOutgoing(encodeHttp2RstStreamFrame(Http2RstStreamPayload{.errorCode = Http2ErrorCode::Cancel}, stream.streamId));
            // 这批字节确实占过连接窗口：不还的话每收一次口就漏掉一批额度，整条连接迟早停摆
            creditConnectionWindow(static_cast<std::uint32_t>(takenByteCount));
            static_cast<void>(co_await flushOutgoing());
            co_return false;
        }
        if (takenByteCount != 0)
        {
            // 交完才还这一批的额度：这就是背压的落点。攒着不还也得有人把它写出去，
            // 否则对端等窗口、本端等对端发下一批，两边互等成一次超时
            creditWindow(stream.streamId, static_cast<std::uint32_t>(takenByteCount));
            if (!co_await flushOutgoing())
            {
                co_return false; // 通路已不可用，外层按「不健康」收场
            }
        }
        co_return true;
    }

    Core::Task<void> Http2ClientConnection::shutdown()
    {
        if (isHealthy())
        {
            Http2GoAwayPayload payload;
            payload.lastStreamId = lastOpenedStreamId();
            payload.errorCode    = Http2ErrorCode::NoError;
            appendOutgoing(encodeHttp2GoAwayFrame(payload));
            static_cast<void>(co_await flushOutgoing());
        }
        close();
        co_return;
    }

    void Http2ClientConnection::close() noexcept
    {
        m_isHealthy = false;
        // 这里不清在途流的记录：每条流的记录由提起它的那个请求协程自己收走（它可能正拿着这条记录的
        // 引用跨 co_await，就地清掉等于把引用悬空）。本端判死之后所有等待方都会因 isHealthy() 转假而收尾
        m_transport->close();
        // 挂在这条连接上的请求协程不需要在这里叫：它们都是挂在「驱动者」身上等的，而通路一关，正在
        // 读通路的驱动者必然醒来（读到异常），它在放开租约时统一叫醒大家
    }
} // namespace AsynGyanis::Net
