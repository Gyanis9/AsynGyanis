#include "Net/Http3/Http3Connection.h"

#include "Base/Log/LogMacros.h"
#include "Base/Log/LogThrottle.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <format>
#include <ranges>
#include <variant>

namespace AsynGyanis::Net
{
    namespace
    {
        /// 把字符串按字节交给只认「指针 + 长度」的接口，不留零终止的假设
        [[nodiscard]] std::span<const std::uint8_t> asBytes(const std::string &text) noexcept
        {
            return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(text.data()), text.size());
        }

        /// 客户端发起的双向流号之间的跨度（RFC 9000 §2.1：这类流号恒 ≡ 0 mod 4）
        constexpr std::int64_t kClientBidirectionalStreamIdStep = 4;

        /// 单向流的低位标记（RFC 9000 §2.1：bit1 为 1 即单向，控制流与两条 QPACK 流都是单向流）
        constexpr std::int64_t kUnidirectionalStreamBitMask = 0x02;

        /// 发起方标记（RFC 9000 §2.1：bit0 随角色翻，服务端 1、客户端 0）
        constexpr std::int64_t kInitiatorBitMask = 0x01;

        /// 一条 DATA 帧最多装多少载荷字节：与 HTTP/2 的 SETTINGS_MAX_FRAME_SIZE 缺省同档。
        /// 设这个上界的理由是「收得齐」而不是「好看」：接收方要凑齐一整帧才交货并归还额度，
        /// 一帧比对方肯给的流窗口还大就永远凑不齐（本端自己给每条流宣告的是 256 KiB，各家同量级）
        constexpr std::size_t kMaximumDataPayloadByteCount = 16U * 1024U;

        /**
         * @brief 记录当前正在派发的流号，析构时恢复原值
         * @details 上层回调可以反过来调用 abandonInboundStream。此刻帧循环手里还握着该流帧载荷视图
         *          （指向读取器缓冲）与 StreamState 引用，当场释放读取器就是悬空引用。派发期间放弃的
         *          正是这条流时，abandonInboundStream 只标记放弃，读取器与判定器交给
         *          pruneAbandonedStream 在安全点回收；放弃别的流不受此限，它的帧视图不在当前栈上
         */
        class CallbackDispatchGuard final
        {
        public:
            CallbackDispatchGuard(std::int64_t &slot, const std::int64_t value) noexcept : m_slot(slot), m_previous(slot)
            {
                m_slot = value;
            }
            /**
             * @brief 恢复派发前的流号
             * @details 帧循环退出这一层时把「正在派发」的标记还原，之后到来的
             *          abandonInboundStream 又能按常规路径当场回收。
             */
            ~CallbackDispatchGuard()
            {
                m_slot = m_previous;
            }
            CallbackDispatchGuard(const CallbackDispatchGuard &)            = delete;
            CallbackDispatchGuard &operator=(const CallbackDispatchGuard &) = delete;

        private:
            std::int64_t &m_slot;
            std::int64_t  m_previous;
        };

        /**
         * @brief 帧层的错误类别映射成线上码：布局不合是帧错误，撑破缓冲是过量负载（RFC 9114 §8.1）
         * @details 两者的区别在于责任归属：帧错误说明编码本身不合规范，过量负载说明对端发得太多。
         * @param errorKind 帧层判出的错误类别
         * @return 要写进 CONNECTION_CLOSE 的错误码
         */
        [[nodiscard]] Http3ErrorCode toHttp3ErrorCode(const Http3FrameErrorKind errorKind) noexcept
        {
            return errorKind == Http3FrameErrorKind::LimitExceeded ? Http3ErrorCode::ExcessiveLoad : Http3ErrorCode::FrameError;
        }

        /**
         * @brief 这个帧类型是不是从 HTTP/2 继承下来的保留值
         * @details RFC 9114 §7.2.8 与 §11.2.1 把这四个值留作「HTTP/2 里用过、HTTP/3 没有对应帧」的保留类型，
         *          发送侧 MUST NOT 使用，接收侧一律按 H3_FRAME_UNEXPECTED 判连接错误。它们不落在
         *          0x1f * N + 0x21 的扩展保留族里，因此不能与「未知帧必须忽略」共用一条判定。
         * @param frameTypeValue 帧类型的线上取值
         * @return true 表示 0x02（曾用 PRIORITY）、0x06（PING）、0x08（WINDOW_UPDATE）或 0x09（CONTINUATION）
         */
        [[nodiscard]] constexpr bool isHttp2ReservedFrameType(const std::uint64_t frameTypeValue) noexcept
        {
            return frameTypeValue == 0x02 || frameTypeValue == 0x06 || frameTypeValue == 0x08 || frameTypeValue == 0x09;
        }

        /// 「本端发起流上收到数据」的告警放行间隔：对端每发一帧就走到这里，一帧一条即远端可驱动的刷屏面
        constexpr std::chrono::seconds kIgnoredDataOnLocalStreamLogWindow{10};

        /**
         * @brief 这份字段行是不是 1xx 信息性响应的段
         * @details 信息性响应是一份独立的消息（RFC 9114 §4.1），它不该占用「这条流唯一的头段」
         *          那个位置——否则随后交最终响应时会被自己的判定器判成「同一消息里的第二个头段」。
         *          判据只看 :status 那一位：h3 的响应字段行由会话拼，伪头恒在最前。
         * @param fieldLines 待提交的字段行
         * @return true 表示这是 1xx 的段
         */
        [[nodiscard]] bool isInformationalFieldSection(const std::vector<QpackHeaderField> &fieldLines) noexcept
        {
            for (const QpackHeaderField &field: fieldLines)
            {
                if (field.name == ":status")
                {
                    return !field.value.empty() && field.value.front() == '1';
                }
            }
            return false;
        }

        /**
         * @brief 这段字段行里是否带伪头
         * @details 续解点交付挂起段时用它判身份：伪头只可能出现在头段里，而合法的头段必带伪头
         *          （请求有 `:method`，响应有 `:status`，RFC 9114 §4.1、§4.3）。一条流上可以压着不止一段
         *          挂起的头块，若在流上记一个「挂起的是哪一类」的槽，后到的尾段会把它改写，补齐时交出的
         *          头段就被判成尾段——`:status` 撞上「伪头不得出现在尾段」，一条合法响应自己作废了自己
         * @param fieldLines 待交付的字段行
         * @return true 表示这段带伪头，应按头段交付
         */
        [[nodiscard]] bool fieldSectionCarriesPseudoHeader(const std::vector<QpackHeaderField> &fieldLines) noexcept
        {
            return std::any_of(fieldLines.begin(), fieldLines.end(), [](const QpackHeaderField &field) { return !field.name.empty() && field.name.front() == ':'; });
        }
    } // namespace

    Http3Connection::Http3Connection(StreamOpener opener, StreamWriter writer, StreamCrediter crediter, Callbacks callbacks, const LocalSettings settings,
                                     const QuicConnectionRole role) :
        m_streamOpener(std::move(opener)), m_streamWriter(std::move(writer)), m_streamCrediter(std::move(crediter)), m_callbacks(std::move(callbacks)), m_localSettings(settings),
        m_isLocalServer(role == QuicConnectionRole::Server)
    {
        if (!m_streamOpener || !m_streamWriter)
        {
            LOG_ERROR("Http3Connection: 缺少单向流的开流口或流数据出口，HTTP/3 协议层不可用");
            return;
        }

        // 三条本端发起的单向流：控制流、QPACK 编码器流、QPACK 解码器流（RFC 9114 §6.2.1、RFC 9204 §4.2/§4.3）
        m_localControlStreamId = m_streamOpener();
        m_localEncoderStreamId = m_streamOpener();
        m_localDecoderStreamId = m_streamOpener();
        if (m_localControlStreamId < 0 || m_localEncoderStreamId < 0 || m_localDecoderStreamId < 0)
        {
            LOG_WARN("Http3Connection: 开本端单向流失败，HTTP/3 协议层不可用");
            return;
        }

        // 解码器按本端公布的能力建：它决定本端能接受多大的动态表与多少条同时阻塞的头块
        m_qpackDecoder.emplace(QpackDecoderSettings{
                .maximumTableCapacityByteCount    = m_localSettings.qpackMaximumTableCapacityByteCount,
                .maximumBlockedStreamCount        = m_localSettings.qpackMaximumBlockedStreamCount,
                .maximumFieldSectionSizeByteCount = m_localSettings.maximumFieldSectionSizeByteCount,
        });

        // 编码器此刻还不知道能让对端建多大的表：先按全 0 建，即只用静态表编码。对端 SETTINGS 到了
        // 再抬起来（applyPeerSettings 里），那条容量指令会占住编码器流的第一个位置（RFC 9204 §4.2.6）
        m_qpackEncoder.emplace(std::size_t{0}, std::size_t{0}, std::size_t{0});

        // 每条单向流的第一个变长整数说明它是哪种流（RFC 9114 §6.2）
        appendHttp3StreamTypeHeader(m_outbound[m_localControlStreamId].bytes, Http3StreamType::Control);
        appendHttp3StreamTypeHeader(m_outbound[m_localEncoderStreamId].bytes, Http3StreamType::QpackEncoder);
        appendHttp3StreamTypeHeader(m_outbound[m_localDecoderStreamId].bytes, Http3StreamType::QpackDecoder);
        for (const std::int64_t streamId: {m_localControlStreamId, m_localEncoderStreamId, m_localDecoderStreamId})
        {
            m_outboundOrder.push_back(streamId);
        }

        // SETTINGS 必须排在控制流所有帧之前（RFC 9114 §7.2.4.2）
        // 这里刻意不发 RFC 9297 的 SETTINGS_H3_DATAGRAM（0x33）：本层没有 DATAGRAM 帧的实现，而那一
        // 项说的正是「我愿意收 HTTP Datagrams」（§2.1.1），宣告它等于给对端开一条本端自己不用的路。
        // 对端发来的 0x33 按 RFC 9114 §7.2.4「忽略不认识的参数」处理，取值是几都不判错——§2.1.1 那条
        // 「取值非 0 即 1 就报 H3_SETTINGS_ERROR」的 MUST 认这一项的一端才承担，本端不认它
        Http3SettingsFrame settingsFrame;
        settingsFrame.settings.emplace_back(Http3SettingId::QpackMaxTableCapacity, m_localSettings.qpackMaximumTableCapacityByteCount);
        settingsFrame.settings.emplace_back(Http3SettingId::QpackBlockedStreams, m_localSettings.qpackMaximumBlockedStreamCount);
        settingsFrame.settings.emplace_back(Http3SettingId::MaxFieldSectionSize, m_localSettings.maximumFieldSectionSizeByteCount);
        if (m_localSettings.isExtendedConnectEnabled)
        {
            // 不声明这一项，对端就不该在这条连接上发带 :protocol 的 CONNECT（RFC 9220 §3.2.1）
            settingsFrame.settings.emplace_back(Http3SettingId::EnableConnectProtocol, 1);
        }
        appendHttp3Frame(m_outbound[m_localControlStreamId].bytes, settingsFrame);

        m_isUsable = true;
        flush();
        LOG_DEBUG_FMT("Http3Connection: HTTP/3 协议层已建立（控制流 {}、编码器流 {}、解码器流 {}）", m_localControlStreamId, m_localEncoderStreamId, m_localDecoderStreamId);
    }

    bool Http3Connection::isLocallyInitiatedStream(const std::int64_t streamId) const noexcept
    {
        // 服务端发起的流低位是 1，客户端发起的是 0（RFC 9000 §2.1）
        const std::int64_t localInitiatorBit = m_isLocalServer ? kInitiatorBitMask : 0;
        return (streamId & kInitiatorBitMask) == localInitiatorBit;
    }

    bool Http3Connection::isUnidirectionalStream(const std::int64_t streamId) noexcept
    {
        return (streamId & kUnidirectionalStreamBitMask) != 0;
    }

    Http3MessageKind Http3Connection::inboundMessageKind() const noexcept
    {
        return m_isLocalServer ? Http3MessageKind::Request : Http3MessageKind::Response;
    }

    Http3MessageKind Http3Connection::outboundMessageKind() const noexcept
    {
        return m_isLocalServer ? Http3MessageKind::Response : Http3MessageKind::Request;
    }

    bool Http3Connection::isInboundInformationalSection(const std::vector<QpackHeaderField> &fields, const bool isTrailers) const noexcept
    {
        // 只有作客户端时收得到响应，而过渡响应必是头段一类（带 :status，不带它就是尾段）
        return !isTrailers && !m_isLocalServer && isInformationalFieldSection(fields);
    }

    QpackStatus Http3Connection::submitRequestHead(const std::int64_t streamId, const std::vector<QpackHeaderField> &fieldLines, const bool isEndOfStream)
    {
        if (!m_isLocalServer && m_isPeerGoAwayReceived)
        {
            // RFC 9114 §5.2：「Endpoints MUST NOT initiate new requests or promise new pushes on the
            // connection after receipt of a GOAWAY frame from the peer.」这道闸落在协议层而不是只落在调用方
            // 的「连接还健不健康」上：健康位只是替池省一次注定失败的往返，硬要求得由本层自己守住。
            // 服务端角色不挡——对端客户端发来的 GOAWAY 里那个标识是推送流号，而本端从不推送
            return std::unexpected(
                    QpackError{.kind    = QpackErrorKind::InvalidLocalState,
                               .message = "对端已发 GOAWAY：RFC 9114 §5.2 要求收到之后不得再在这条连接上发起新请求，流 " + std::to_string(streamId) + " 未提交，请换一条连接"});
        }
        // 请求流是本端开出来的，协议层此前没见过它：先登记一份状态再提交。
        // 这句只放在客户端的入口里——服务端那侧「不给没见过的流写响应」那道闸要留着，
        // 它挡的是「对端已重置的流上继续写响应」，放宽就等于把那份保护挪走
        static_cast<void>(streamStateFor(streamId));
        return submitResponseFieldSection(streamId, fieldLines, /*isTrailers=*/false, isEndOfStream);
    }

    QpackExpected<std::size_t> Http3Connection::appendRequestBody(const std::int64_t streamId, const std::span<const std::uint8_t> bytes, const bool isEndStream)
    {
        static_cast<void>(streamStateFor(streamId));
        return appendResponseBody(streamId, bytes, isEndStream);
    }

    bool Http3Connection::isUsable() const noexcept
    {
        return m_isUsable && !m_isBroken;
    }

    bool Http3Connection::isBroken() const noexcept
    {
        return m_isBroken;
    }

    Http3ErrorCode Http3Connection::connectionErrorCode() const noexcept
    {
        return m_connectionErrorCode;
    }

    std::size_t Http3Connection::retainedAbandonedStreamCount() const noexcept
    {
        return static_cast<std::size_t>(std::ranges::count_if(m_streams,
                                                              [](const auto &item)
                                                              {
                                                                  const StreamState &state = item.second;
                                                                  return state.isAbandoned &&
                                                                         (state.reader.has_value() || state.validator != nullptr || state.responseValidator != nullptr);
                                                              }));
    }

    const std::string &Http3Connection::connectionErrorReason() const noexcept
    {
        return m_connectionErrorReason;
    }

    std::size_t Http3Connection::peerTableCapacityByteCount() const noexcept
    {
        return m_qpackEncoder ? m_qpackEncoder->tableCapacityByteCount() : std::size_t{0};
    }

    void Http3Connection::consumeStreamData(const std::int64_t streamId, const std::span<const std::uint8_t> data, const bool isEndStream)
    {
        if (!isUsable())
        {
            return;
        }

        if (isUnidirectionalStream(streamId) && !isLocallyInitiatedStream(streamId))
        {
            if (const auto kindEntry = m_peerStreamKinds.find(streamId); kindEntry == m_peerStreamKinds.end())
            {
                // 类型前缀可能跨多次交付：先攒够一个变长整数再归类，归完类的余字节交给对应角色
                if (!m_isBroken)
                {
                    consumePeerUnidirectionalTypePrefix(streamId, data, isEndStream);
                }
                return;
            }
            if (m_isBroken)
            {
                return;
            }
            switch (m_peerStreamKinds[streamId])
            {
                case PeerStreamKind::Control:
                    consumeControlStreamBytes(streamId, data, isEndStream);
                    break;
                case PeerStreamKind::QpackEncoder:
                    consumeQpackEncoderStreamBytes(data);
                    break;
                case PeerStreamKind::QpackDecoder:
                {
                    // 对端解码器流上的指令只影响本端编码器能不能继续用动态表，额度到达即还
                    const auto fed = m_qpackEncoder->feedDecoderStream(data);
                    if (!fed)
                    {
                        breakConnection(toHttp3ErrorCode(fed.error().kind), fed.error().message);
                        return;
                    }
                    if (m_streamCrediter && !data.empty())
                    {
                        m_streamCrediter(streamId, data.size());
                    }
                    break;
                }
                case PeerStreamKind::Ignored:
                case PeerStreamKind::Unknown:
                    // 未知类型的流：整条丢弃，但额度照还——不还就会把对端卡死在自己耗尽的窗口上
                    if (m_streamCrediter && !data.empty())
                    {
                        m_streamCrediter(streamId, data.size());
                    }
                    break;
            }
            return;
        }

        if (!isUnidirectionalStream(streamId) && !isLocallyInitiatedStream(streamId))
        {
            // 服务端一侧：对端发起的双向流就是一问一答的请求流。作客户端时这类流是对端发起的推送
            // （本端从不发 MAX_PUSH_ID，RFC 9114 §4.6 允许直接拒绝），按忽略处置但归还额度
            if (m_isLocalServer)
            {
                consumeRequestStream(streamId, data, isEndStream);
                return;
            }
            LOG_DEBUG_FMT("Http3Connection: 收到对端发起的推送流 {}，本端不接受推送，已忽略", streamId);
            if (m_streamCrediter && !data.empty())
            {
                m_streamCrediter(streamId, data.size());
            }
            return;
        }

        if (!isUnidirectionalStream(streamId))
        {
            // 客户端一侧：本端发起的双向流上回来的是响应（服务端一侧走不到这里——它自己发起的
            // 只有单向的控制流与 QPACK 流）
            consumeRequestStream(streamId, data, isEndStream);
            return;
        }

        // 本端发起的流不会带回字节；真带回来说明承载层接线错了，照实记一条并还额度而不是静默吞掉。
        // 压重条不压信号：对端每发一帧就会走到这里，一条数据帧一条 WARN 是远端可驱动的刷屏面
        if (auto &throttle = ASYN_LOG_THROTTLED(kIgnoredDataOnLocalStreamLogWindow); throttle.acquire())
        {
            LOG_WARN_FMT("Http3Connection: 收到本端发起的流 {} 上的数据，已按忽略处理（过去 {} 秒内另有 {} 条同类被压掉）", streamId, kIgnoredDataOnLocalStreamLogWindow.count(),
                         throttle.droppedCount());
        }
        if (m_streamCrediter && !data.empty())
        {
            m_streamCrediter(streamId, data.size());
        }
    }

    void Http3Connection::consumePeerUnidirectionalTypePrefix(const std::int64_t streamId, const std::span<const std::uint8_t> data, const bool isEndStream)
    {
        std::string &buffer = m_peerStreamTypeBuffers[streamId];
        buffer.append(reinterpret_cast<const char *>(data.data()), data.size());

        const auto decoded = decodeQuicVariableLengthInteger(asBytes(buffer));
        if (!decoded.has_value())
        {
            if (decoded.error().kind == QuicDecodeErrorKind::Truncated)
            {
                // 还不够一个完整的前缀：整段留在本类缓冲里等下趟，不还额度（还没被任何一方消费）
                return;
            }
            m_peerStreamTypeBuffers.erase(streamId);
            breakConnection(Http3ErrorCode::FrameError, "对端单向流的类型前缀解不开：" + decoded.error().message);
            return;
        }

        const std::size_t prefixByteCount = decoded->byteCount;
        const std::string remaining       = buffer.substr(prefixByteCount);
        m_peerStreamTypeBuffers.erase(streamId);

        PeerStreamKind kind = PeerStreamKind::Ignored;
        switch (static_cast<Http3StreamType>(decoded->value))
        {
            case Http3StreamType::Control:
                kind = PeerStreamKind::Control;
                break;
            case Http3StreamType::QpackEncoder:
                kind = PeerStreamKind::QpackEncoder;
                break;
            case Http3StreamType::QpackDecoder:
                kind = PeerStreamKind::QpackDecoder;
                break;
            case Http3StreamType::Push:
                // 推送流只能由服务端发起：客户端发来即流类型用错（RFC 9114 §6.2.2）
                breakConnection(Http3ErrorCode::StreamCreationError, "收到客户端发起的推送流，本服务端不支持推送");
                return;
        }

        // 每种角色只允许一条，第二条就是重复开通关键流（RFC 9114 §6.2.1）
        const bool isDuplicated = (kind == PeerStreamKind::Control && m_peerControlStreamId >= 0) || (kind == PeerStreamKind::QpackEncoder && m_peerEncoderStreamId >= 0) ||
                                  (kind == PeerStreamKind::QpackDecoder && m_peerDecoderStreamId >= 0);
        if (isDuplicated)
        {
            breakConnection(Http3ErrorCode::StreamCreationError, "对端重复开通了关键单向流");
            return;
        }
        if (kind == PeerStreamKind::Control)
        {
            m_peerControlStreamId = streamId;
        } else if (kind == PeerStreamKind::QpackEncoder)
        {
            m_peerEncoderStreamId = streamId;
        } else if (kind == PeerStreamKind::QpackDecoder)
        {
            m_peerDecoderStreamId = streamId;
        }
        m_peerStreamKinds[streamId] = kind;

        // 前缀本身已被消费，可以还额度；同一趟里跟在后面的字节交给对应角色继续处理
        if (m_streamCrediter && prefixByteCount != 0)
        {
            m_streamCrediter(streamId, prefixByteCount);
        }
        if (!remaining.empty() && !m_isBroken)
        {
            const auto remainingBytes = asBytes(remaining);
            switch (kind)
            {
                case PeerStreamKind::Control:
                    consumeControlStreamBytes(streamId, remainingBytes, isEndStream);
                    break;
                case PeerStreamKind::QpackEncoder:
                    consumeQpackEncoderStreamBytes(remainingBytes);
                    break;
                case PeerStreamKind::QpackDecoder:
                {
                    const auto fed = m_qpackEncoder->feedDecoderStream(remainingBytes);
                    if (!fed)
                    {
                        breakConnection(toHttp3ErrorCode(fed.error().kind), fed.error().message);
                    }
                    break;
                }
                case PeerStreamKind::Ignored:
                case PeerStreamKind::Unknown:
                    if (m_streamCrediter && !remainingBytes.empty())
                    {
                        m_streamCrediter(streamId, remainingBytes.size());
                    }
                    break;
            }
        }
    }

    void Http3Connection::consumeControlStreamBytes(const std::int64_t streamId, const std::span<const std::uint8_t> data, const bool isEndStream)
    {
        StreamState &state = streamStateFor(streamId);
        if (!state.reader)
        {
            // 只在第一次建：读取器里可能还留着上一趟没凑齐的半截帧
            state.reader.emplace(m_localSettings.maximumFrameByteCount);
        }
        state.fedByteCount += data.size();

        if (const auto fed = state.reader->feed(data); !fed)
        {
            // 控制流上的布局错误没法按流回收：帧边界已经不可信（RFC 9114 §7.2.1）
            breakConnection(toHttp3ErrorCode(fed.error().kind), fed.error().message);
            return;
        }

        while (!m_isBroken)
        {
            const auto nextFrame = state.reader->nextFrame();
            if (!nextFrame)
            {
                breakConnection(toHttp3ErrorCode(nextFrame.error().kind), nextFrame.error().message);
                return;
            }
            if (!nextFrame->has_value())
            {
                break; // 字节还没凑出一个完整帧，等下一趟
            }
            static_cast<void>(handleControlFrame(**nextFrame));
        }

        creditConsumedBytes(streamId, state, 0);
        if (isEndStream)
        {
            // 关键流在对端侧提前关闭即连接级故障（RFC 9114 §6.2.1）
            breakConnection(Http3ErrorCode::ClosedCriticalStream, "对端控制流已关闭");
        }
    }

    void Http3Connection::consumeQpackEncoderStreamBytes(const std::span<const std::uint8_t> data)
    {
        std::vector<std::uint64_t> unblockedStreamIds;
        std::string                decoderStreamBytes;
        const auto                 fed = m_qpackDecoder->feedEncoderStream(data, unblockedStreamIds, decoderStreamBytes);
        if (!fed)
        {
            breakConnection(toHttp3ErrorCode(fed.error().kind), fed.error().message);
            return;
        }
        queueQpackInstructions({}, decoderStreamBytes);
        for (const std::uint64_t unblockedStreamId: unblockedStreamIds)
        {
            deliverResumedFieldSection(static_cast<std::int64_t>(unblockedStreamId));
        }
        // 指令字节已被解码器收下（或被它按上限拒收），到达即还额度
        if (m_streamCrediter && !data.empty())
        {
            m_streamCrediter(m_peerEncoderStreamId, data.size());
        }
    }

    void Http3Connection::consumeRequestStream(const std::int64_t streamId, const std::span<const std::uint8_t> data, const bool isEndStream)
    {
        // 本函数整段都在派发回调：期间上层可能放弃这条流，读取器与判定器要留到安全点再释放
        const CallbackDispatchGuard dispatchGuard(m_dispatchStreamId, streamId);
        // 这条流是不是刚见到：决定要不要按排空通告拒绝，也决定 GOAWAY 该报哪个标识
        const bool isNewRequestStream = !m_streams.contains(streamId);
        if (isNewRequestStream && rejectNewStreamAfterDrain(streamId, data))
        {
            return;
        }

        StreamState &state = streamStateFor(streamId);
        if (isNewRequestStream && streamId > m_lastProcessedRequestStreamId)
        {
            m_lastProcessedRequestStreamId = streamId;
        }
        if (state.isAbandoned)
        {
            // 已经作废的流：剩下的字节全部直接还额度，不再产生任何事件
            if (m_streamCrediter && !data.empty())
            {
                m_streamCrediter(streamId, data.size());
            }
            return;
        }
        if (!state.reader)
        {
            state.reader.emplace(m_localSettings.maximumFrameByteCount);
        }
        state.fedByteCount += data.size();

        if (const auto fed = state.reader->feed(data); !fed)
        {
            // 帧边界已经不可信，而 H3_FRAME_ERROR 与 H3_EXCESSIVE_LOAD 在 RFC 9114 §8.1 都是连接错误：
            // 连接要关，这一趟的额度归还与流表回收都不必再做
            breakConnection(toHttp3ErrorCode(fed.error().kind), fed.error().message);
            return;
        }

        std::size_t dataPayloadByteCount = 0;
        // 帧循环判死连接时额度与流表都不必再管；回调放弃时它已就地还过额度并回收状态，这里同样直接收手
        if (drainRequestFrames(streamId, state, dataPayloadByteCount) != RequestFrameDrainResult::Continue)
        {
            return;
        }

        // 先按读取器进度归还已解出的前缀：DATA 载荷的窗口归上层，连接层这一笔只还非载荷字节。
        // 顺序反过来时，下面丢弃读取器会把这一趟已解出却尚未记账的正文载荷一起算进「未记账」，
        // 而它到达时已交给上层还过一次，两笔叠成两次
        creditConsumedBytes(streamId, state, dataPayloadByteCount);

        if (state.isHeadRejected && state.reader.has_value() && state.reader->pendingByteCount() != 0)
        {
            // 头段被判畸形之后本端不再解释这条流的帧，读取器里压着的后续帧字节随 reset 一起丢掉。
            // 只还已解出的前缀的话，这些字节会一直停在缓冲里：连接级接收窗口只出不进，
            // 几条「畸形头 + 完整正文 + 干净收尾」就能把它耗光，同连接上别的流再也收不到数据
            creditDroppedReaderBytes(streamId, state);
            state.reader->reset();
        }

        if (isEndStream && !state.isPeerFinished && !state.isAbandoned && !m_isBroken)
        {
            state.isPeerFinished = true;
            // 干净收尾时读取器里不许再有没解出的字节：RFC 9114 §7.1 规定流上最后一个帧被截断
            // 要按 H3_FRAME_ERROR 处理。头段被判畸形时本端已停止解释这条流，缓冲里剩下的是有意
            // 不解的后续帧，不能据此判截断；其余情况到收尾还没解出的只可能是半截帧。
            // 连接随即作废，这一趟的额度归还与流表回收都不必再做
            if (!state.isHeadRejected && state.reader.has_value() && state.reader->pendingByteCount() != 0)
            {
                breakConnection(Http3ErrorCode::FrameError, std::format("流 {} 收尾时仍有未解完的帧字节：RFC 9114 §7.1 要求按 H3_FRAME_ERROR 处理", streamId));
                return;
            }
            // 头段还压在解码器等那条编码器流的指令时不收这个尾：交付点在 deliverResumedFieldSection，
            // 那里补一次收尾。就地收尾等于把这条消息判成空——拿「已完」当「已收齐」的上层会交回一份
            // 一个字段都没有的响应，而对端其实只是把指令排在了头段后面
            if (!state.isFieldSectionBlocked)
            {
                finishRequestStreamIfEnded(streamId, state);
            }
        }
        // 此刻不再使用该流的引用：把处理中途被判定放弃的流在这里回收
        pruneAbandonedStream(streamId);
    }

    Http3Connection::RequestFrameDrainResult Http3Connection::drainRequestFrames(const std::int64_t streamId, StreamState &state, std::size_t &dataPayloadByteCount)
    {
        while (!m_isBroken && !state.isAbandoned && !state.isHeadRejected)
        {
            // 帧类型先到、载荷后到时也要起算头段预算：等整帧收齐才报，字节滴送就绕过了这道时限
            announcePendingHeaderFrame(streamId, state);
            if (m_isBroken)
            {
                // 通告的回调收口了整条连接：帧不再读，额度与流表也不必再管
                return RequestFrameDrainResult::ConnectionBroken;
            }
            const auto nextFrame = state.reader->nextFrame();
            if (!nextFrame)
            {
                // 同 feed 失败一路：帧层错误按 §8.1 是连接错误，连接要关，额度与流表回收不再需要
                breakConnection(toHttp3ErrorCode(nextFrame.error().kind), nextFrame.error().message);
                return RequestFrameDrainResult::ConnectionBroken;
            }
            if (!nextFrame->has_value())
            {
                break;
            }
            const Http3Frame &frame = **nextFrame;
            if (const auto *bodyFrame = std::get_if<Http3DataFrame>(&frame); bodyFrame != nullptr)
            {
                dataPayloadByteCount += bodyFrame->payload.size();
            }
            const bool wasHeadersFrame = std::holds_alternative<Http3HeadersFrame>(frame);
            if (const auto handled = handleRequestFrame(streamId, state, frame); !handled)
            {
                if (m_isBroken)
                {
                    return RequestFrameDrainResult::ConnectionBroken;
                }
                if (!state.isAbandoned)
                {
                    breakConnection(toHttp3ErrorCode(handled.error().kind), handled.error().message);
                    return RequestFrameDrainResult::ConnectionBroken;
                }
                // 回调在这帧处理到一半时放弃了这条流：读取器此刻还在（见 abandonInboundStream 的延迟释放），
                // 先把本趟已消费的非载荷字节还掉，再在没有引用挂着的地方回收状态
                creditConsumedBytes(streamId, state, dataPayloadByteCount);
                pruneAbandonedStream(streamId);
                return RequestFrameDrainResult::StreamAbandoned;
            }
            if (wasHeadersFrame)
            {
                // 这一帧的通告位留给下一帧（尾段）：帧读取器已经推进到下一帧的起点
                state.isHeaderFrameAnnounced = false;
            }
        }
        if (m_isBroken)
        {
            // 回调在处理某一帧时判死了整条连接，而它自己返回了成功：帧循环按条件退出，这里要把
            // 收口方式补成 ConnectionBroken，否则调用方会把这一趟的额度还掉再往下走收尾判定
            return RequestFrameDrainResult::ConnectionBroken;
        }
        return RequestFrameDrainResult::Continue;
    }

    void Http3Connection::announcePendingHeaderFrame(const std::int64_t streamId, StreamState &state)
    {
        if (!state.reader.has_value() || state.isHeaderFrameAnnounced)
        {
            return;
        }
        const std::optional<std::uint64_t> pendingType = state.reader->pendingFrameType();
        if (!pendingType.has_value() || *pendingType != static_cast<std::uint64_t>(Http3FrameType::Headers))
        {
            return;
        }
        state.isHeaderFrameAnnounced = true;
        if (m_callbacks.onHeaderSectionStarted)
        {
            m_callbacks.onHeaderSectionStarted(streamId, state.isHeaderSectionSeen);
        }
    }

    QpackStatus Http3Connection::handleRequestFrame(const std::int64_t streamId, StreamState &state, const Http3Frame &frame)
    {
        if (const std::uint64_t frameTypeValue = http3FrameTypeValue(frame); isHttp2ReservedFrameType(frameTypeValue))
        {
            // RFC 9114 §7.2.8 与 §11.2.1：这四个类型不得发送，收到即 H3_FRAME_UNEXPECTED（连接错误），
            // 不能落进下面「未知帧忽略」那条分支
            breakConnection(Http3ErrorCode::FrameUnexpected,
                            std::format("收到 HTTP/2 保留帧类型 0x{:x}：RFC 9114 §7.2.8 与 §11.2.1 禁止发送这些类型，收到按 H3_FRAME_UNEXPECTED 处置", frameTypeValue));
            return {};
        }

        if (const auto *headersFrame = std::get_if<Http3HeadersFrame>(&frame); headersFrame != nullptr)
        {
            return handleInboundHeadersFrame(streamId, state, *headersFrame);
        }

        if (const auto *bodyFrame = std::get_if<Http3DataFrame>(&frame); bodyFrame != nullptr)
        {
            if (!state.isHeaderSectionSeen)
            {
                // H3_FRAME_UNEXPECTED 在 RFC 9114 §8.1 是连接错误：帧位置本身已经失序，只结一条流
                // 会让同连接上其它流继续踩在同一份错乱的帧序上
                breakConnection(Http3ErrorCode::FrameUnexpected, "请求正文出现在头段之前（RFC 9114 §7.2.1）");
                return {};
            }
            if (state.isTrailersSeen)
            {
                failStream(streamId, Http3ErrorCode::MessageError, "尾段之后又出现正文：消息顺序不合法（RFC 9114 §4.1.2）");
                return {};
            }
            state.isBodyStarted = true;
            state.receivedBodyByteCount += bodyFrame->payload.size();
            if (m_callbacks.onBodyBytes && !bodyFrame->payload.empty())
            {
                m_callbacks.onBodyBytes(streamId, bodyFrame->payload);
            }
            return {};
        }

        if (std::holds_alternative<Http3UnknownFrame>(frame))
        {
            // 未知帧类型按 §7.2.1 忽略：那是将来扩展用的，不该因为不认识就打死一条连接
            return {};
        }
        if (isHttp3ReservedExtensionIdentifier(http3FrameTypeValue(frame)))
        {
            return {};
        }

        // 剩下的都是「出现在错误位置的已知帧」：本类按服务端角色运行，SETTINGS/GOAWAY/MAX_PUSH_ID/CANCEL_PUSH
        // 只许出现在控制流上（RFC 9114 §7.2.4/§7.2.6/§7.2.7/§7.2.3）；PUSH_PROMISE 反过来是服务端在请求流上
        // 发给客户端的（§7.2.5），客户端发来在本端非法（§4.6：client cannot push）；
        // H3_FRAME_UNEXPECTED 按 §8.1 是连接错误，不能只结这条流
        breakConnection(Http3ErrorCode::FrameUnexpected, std::string("帧类型 ") + std::string(http3FrameTypeName(http3FrameTypeValue(frame))) + " 不得出现在请求流上");
        return {};
    }

    QpackStatus Http3Connection::handleInboundHeadersFrame(const std::int64_t streamId, StreamState &state, const Http3HeadersFrame &headersFrame)
    {
        if (state.isAbandoned)
        {
            // 头段开始的通告已经把这条流放弃了：编码后的头段是读取器缓冲上的视图，流都不要了，不必再解
            return {};
        }
        // 头段之后再来一个头段就是尾段（RFC 9114 §4.1）；正文开始之前只允许一个头段
        const bool isTrailers = state.isHeaderSectionSeen;
        if (isTrailers && state.isTrailersSeen)
        {
            failStream(streamId, Http3ErrorCode::MessageError, "请求里出现了第三个头段：只允许头段加一个尾段");
            return {};
        }
        if (isTrailers)
        {
            state.isTrailersSeen = true;
        }

        std::vector<QpackHeaderField> &fields             = m_inboundFieldLines;
        std::string                   &decoderStreamBytes = m_decoderStreamScratch;
        const auto decoded = m_qpackDecoder->decodeFieldSection(static_cast<std::uint64_t>(streamId), headersFrame.encodedFieldSection, fields, decoderStreamBytes);
        queueQpackInstructions({}, decoderStreamBytes);
        if (!decoded)
        {
            // QPACK_DECOMPRESSION_FAILED 是连接错误（RFC 9114 §8.1）：动态表已经错位，这条连接上
            // 后续头块再没有可依据的压缩上下文，降格成流级处置只会让错位状态继续服务
            breakConnection(toHttp3ErrorCode(decoded.error().kind), decoded.error().message);
            return {};
        }
        if (!state.isHeaderSectionSeen)
        {
            // 「这条流已经有头段了」那一位只由最终响应的头段占：过渡响应是一份独立的消息
            // （RFC 9114 §4.1、§5.1），占不掉它，否则随后那条真响应会被当成尾段判成非法序列。
            // 还压在解码器里等指令的那一段判不出内容，照旧先占位——那种情况下随后的最终段会在续解点
            // 按自己的内容认出「我是头段」，不会被真的降成尾段
            state.isHeaderSectionSeen = *decoded == QpackFieldSectionDecodeStatus::Blocked || !isInboundInformationalSection(fields, isTrailers);
        }
        state.isFieldSectionBlocked = *decoded == QpackFieldSectionDecodeStatus::Blocked;
        if (*decoded == QpackFieldSectionDecodeStatus::Blocked)
        {
            // 声明的动态表内容还没到：整段由解码器代管，等编码器流补齐后再交（RFC 9204 §2.2.1）
            return {};
        }
        static_cast<void>(deliverFieldSection(streamId, state, fields, isTrailers));
        return {};
    }

    QpackStatus Http3Connection::handleControlFrame(const Http3Frame &frame)
    {
        if (const std::uint64_t frameTypeValue = http3FrameTypeValue(frame); isHttp2ReservedFrameType(frameTypeValue))
        {
            // 与请求流同一判据：这四个值 MUST NOT 发送，收到按 H3_FRAME_UNEXPECTED 处置（RFC 9114 §7.2.8、§11.2.1），
            // 排在「未知帧忽略」之前
            breakConnection(Http3ErrorCode::FrameUnexpected,
                            std::format("收到 HTTP/2 保留帧类型 0x{:x}：RFC 9114 §7.2.8 与 §11.2.1 禁止发送这些类型，收到按 H3_FRAME_UNEXPECTED 处置", frameTypeValue));
            return {};
        }

        if (const auto *settingsFrame = std::get_if<Http3SettingsFrame>(&frame); settingsFrame != nullptr)
        {
            if (m_isPeerSettingsReceived)
            {
                // 一条连接上只能有一个 SETTINGS，且必须是控制流的第一个帧（RFC 9114 §7.2.4.1）
                breakConnection(Http3ErrorCode::FrameUnexpected, "对端在控制流上发了第二个 SETTINGS");
            } else
            {
                m_isPeerSettingsReceived = true;
                applyPeerSettings(*settingsFrame);
            }
            return {};
        }

        if (!m_isPeerSettingsReceived)
        {
            breakConnection(Http3ErrorCode::MissingSettings, "对端控制流的第一个帧不是 SETTINGS（RFC 9114 §7.2.4.2）");
            return {};
        }

        if (const auto *goAwayFrame = std::get_if<Http3GoAwayFrame>(&frame); goAwayFrame != nullptr)
        {
            LOG_DEBUG_FMT("Http3Connection: 收到对端 GOAWAY，标识 {} 及以上的流对端不再受理", goAwayFrame->streamIdOrPushId);
            m_isPeerGoAwayReceived = true;
            // §5.2：「Requests or pushes with the indicated identifier or greater are rejected by the sender
            // of the GOAWAY」，§7 接着说这些请求「will not be processed. Clients can safely retry unprocessed
            // requests on a different HTTP connection」。把它们按 H3_REQUEST_REJECTED 交上去，上层才认得出
            // 「这条可以当没发过、换条连接重来」——§5.2 原句是「The client can treat requests rejected by the
            // server as though they had never been sent at all」。
            // 只挑「本端发起的双向流」，这一条同时把角色分开：服务端角色下对端（客户端）发来的 GOAWAY 里那个
            // 标识是推送流号（§5.2：the client sends a push ID），而服务端发起的只有单向流，一条请求流
            // 都不会落进这个筛子——本端从不推送，也就不必再另判一次角色
            std::vector<std::int64_t> rejectedStreamIds;
            for (const auto &entry: m_streams)
            {
                if (!entry.second.isAbandoned && !isUnidirectionalStream(entry.first) && isLocallyInitiatedStream(entry.first) &&
                    entry.first >= static_cast<std::int64_t>(goAwayFrame->streamIdOrPushId))
                {
                    rejectedStreamIds.push_back(entry.first);
                }
            }
            for (const std::int64_t streamId: rejectedStreamIds)
            {
                failStream(streamId, Http3ErrorCode::RequestRejected, "对端已发 GOAWAY，这条流的标识不低于通告值，对端不再受理（RFC 9114 §5.2）");
            }
            return {};
        }
        if (const auto *maxPushIdFrame = std::get_if<Http3MaxPushIdFrame>(&frame); maxPushIdFrame != nullptr)
        {
            m_maximumPushId = maxPushIdFrame->pushId;
            return {};
        }
        if (std::holds_alternative<Http3CancelPushFrame>(frame) || std::holds_alternative<Http3UnknownFrame>(frame))
        {
            // 本服务端从不承诺推送，撤销一个不存在的推送按 §7.2.3 直接忽略；未知帧同理
            return {};
        }
        if (isHttp3ReservedExtensionIdentifier(http3FrameTypeValue(frame)))
        {
            return {};
        }

        breakConnection(Http3ErrorCode::FrameUnexpected, std::string("帧类型 ") + std::string(http3FrameTypeName(http3FrameTypeValue(frame))) + " 不得出现在控制流上");
        return {};
    }

    bool Http3Connection::deliverFieldSection(const std::int64_t streamId, StreamState &state, const std::vector<QpackHeaderField> &fields, const bool isTrailers)
    {
        // 过渡响应（1xx：100 Continue、103 Early Hints）是一份独立的消息（RFC 9114 §4.1、§5.1；
        // h1 那侧的同一读法见 RFC 9110 §15.2「1xx 是最终响应之前的招呼」与 RFC 9112 §6.3「1xx 不带正文」）：
        // 它占不掉「这条流唯一的头段」那一位，字段也不该交给业务。
        // 本端服务端三条通道都会发它（带 Expect: 100-continue 的请求由会话自动补一个 100，处理器还能自己
        // 发 102/103），收侧漏了这一支就等于自家的 100 把自家的 200 打成「第二个头段」
        const bool isInformationalInbound = isInboundInformationalSection(fields, isTrailers);

        // 判定器按流持有：尾段的合法性（不得有伪头、必须在头段之后）依赖头段已经收过这个事实，
        // 每个头段新建一份就会把合法尾段判成非法序列。1xx 那份走一次性判定器，不在流上留跨段状态
        if (!state.validator)
        {
            state.validator = std::make_unique<Http3HeaderValidator>(inboundMessageKind(), m_localSettings.isExtendedConnectEnabled);
        }
        std::unique_ptr<Http3HeaderValidator> oneShotValidator;
        if (isInformationalInbound)
        {
            oneShotValidator = std::make_unique<Http3HeaderValidator>(Http3MessageKind::Response, m_localSettings.isExtendedConnectEnabled);
        }
        Http3HeaderValidator &validator = oneShotValidator != nullptr ? *oneShotValidator : *state.validator;
        if (const auto began = validator.beginHeaderBlock(isTrailers); !began)
        {
            rejectRequestHead(streamId, state, began.error().message);
            return false;
        }
        for (const auto &field: fields)
        {
            if (const auto accepted = validator.onHeaderField(field.name, field.value); !accepted)
            {
                rejectRequestHead(streamId, state, accepted.error().message);
                return false;
            }
        }
        if (const auto ended = validator.endHeaderBlock(); !ended)
        {
            rejectRequestHead(streamId, state, ended.error().message);
            return false;
        }

        if (isInformationalInbound)
        {
            // 招呼收下就好：字段逐个交出去与「头段收齐」那一下都不做，但确认照发——§4.4.1 说的是
            // 「处理完这段就 Ack」，丢弃也是处理完；不发就等于让对端替这段一直留着动态表引用
            state.isInformationalSectionSeen = true;
            std::string decoderStreamBytes;
            static_cast<void>(m_qpackDecoder->noteFieldSectionDelivered(static_cast<std::uint64_t>(streamId), decoderStreamBytes));
            queueQpackInstructions({}, decoderStreamBytes);
            return true;
        }

        if (!isTrailers)
        {
            // 正文对账要用的声明长度在这里落表：DATA 到达时只累加，收尾时比对
            state.hasContentLengthDeclaration    = validator.contentLengthByteCount().has_value();
            state.declaredContentLengthByteCount = validator.contentLengthByteCount().value_or(0);
        }

        // 判定过了才交给上层：伪头的归位与业务映射是会话的事，本类不重复那份逻辑
        if (m_callbacks.onHeaderField)
        {
            for (const auto &field: fields)
            {
                m_callbacks.onHeaderField(streamId, field.name, field.value, isTrailers);
                if (state.isAbandoned)
                {
                    // 回调放弃了这条流：后面的字段与「头段收齐」都不再交，Section Ack 也不必发
                    // （abandonInboundStream 已在解码器侧取消了这条流的账）
                    return true;
                }
            }
        }

        std::string decoderStreamBytes;
        // 「已交付」之后才允许发 Section Ack（RFC 9204 §4.4.1）：此刻字段已逐个交给上层
        static_cast<void>(m_qpackDecoder->noteFieldSectionDelivered(static_cast<std::uint64_t>(streamId), decoderStreamBytes));
        queueQpackInstructions({}, decoderStreamBytes);

        if (m_callbacks.onHeaderBlockReceived)
        {
            m_callbacks.onHeaderBlockReceived(streamId, isTrailers);
        }
        return true;
    }

    void Http3Connection::deliverResumedFieldSection(const std::int64_t streamId)
    {
        // 本函数整段都在派发回调：期间上层可能放弃这条流，读取器与判定器要留到安全点再释放
        const CallbackDispatchGuard dispatchGuard(m_dispatchStreamId, streamId);
        if (m_isBroken)
        {
            // 同一批被唤醒的流里，前一条已经把连接判死（动态表错位）：余下的不再续解，也不补收尾
            return;
        }
        const auto entry = m_streams.find(streamId);
        if (entry == m_streams.end() || entry->second.isAbandoned)
        {
            // 阻塞期间该流已被取消：对端 RESET 时由 noteStreamCancelledByPeer 收尾，本端收口时由
            // abandonInboundStream 收尾；两种情况下解码器里都不再有它的账，这里无事可做
            return;
        }
        StreamState &state = entry->second;

        std::vector<QpackHeaderField> &fields             = m_inboundFieldLines;
        std::string                   &decoderStreamBytes = m_decoderStreamScratch;
        // 一条流上可以压着不止一段（头段加随后的尾段），而 feedEncoderStream() 每条流只报一个标识：
        // 解出一段就返回的话，后面那段再没有唤醒点，尾字段就此静默消失。故续解到「队首还差指令」或队列空为止
        while (m_qpackDecoder->hasBlockedFieldSection(static_cast<std::uint64_t>(streamId)) && !m_isBroken && !state.isAbandoned && !state.isHeadRejected)
        {
            const auto resumed = m_qpackDecoder->resumeBlockedFieldSection(static_cast<std::uint64_t>(streamId), fields, decoderStreamBytes);
            queueQpackInstructions({}, decoderStreamBytes);
            if (!resumed)
            {
                // QPACK_DECOMPRESSION_FAILED 是连接错误（RFC 9114 §8.1）：动态表已错位，
                // 这条连接不能再按同一个压缩上下文服务，不能降格成只结这条流
                breakConnection(toHttp3ErrorCode(resumed.error().kind), resumed.error().message);
                return;
            }
            if (*resumed == QpackFieldSectionDecodeStatus::Blocked)
            {
                break; // 队首还差指令，后面那段按发送序也不许先走
            }
            // 身份按这一段自己的内容判，不按「此刻是否已收过正文」判：挂起期间正文帧照常到达会把后者翻上去，
            // 而合法头段必带伪头、合法尾段必不带（RFC 9114 §4.1、§4.3），带不带伪头是唯一不会被别段改写的记号
            static_cast<void>(deliverFieldSection(streamId, state, fields, !fieldSectionCarriesPseudoHeader(fields)));
        }

        if (state.isAbandoned)
        {
            // 回调在续解期间放弃了这条流：读取器与判定器留到了这里（见 abandonInboundStream），
            // 不再碰 state，就地回收
            pruneAbandonedStream(streamId);
            return;
        }

        // 判定失败那一路由 rejectRequestHead 负责取消这条流在解码侧的账（连挂起的段一起摘），
        // 循环条件随即退出，这里只负责把「还压着段」这个事实记回流状态
        state.isFieldSectionBlocked = m_qpackDecoder->hasBlockedFieldSection(static_cast<std::uint64_t>(streamId));
        // 对端在指令到达之前就已 END_STREAM：那一刀的收尾当时被推迟，补在这里。收尾判定会把两侧都
        // 收完的流从表里摘掉，之后再碰 state 就是踩已释放的对象。收尾派发的回调里仍可能放弃这条流，
        // 所以随后按流号补一次墓碑回收；pruneAbandonedStream 只查表，不再碰 state
        if (state.isPeerFinished && !state.isFieldSectionBlocked)
        {
            finishRequestStreamIfEnded(streamId, state);
        }
        pruneAbandonedStream(streamId);
    }

    void Http3Connection::finishRequestStreamIfEnded(const std::int64_t streamId, StreamState &state)
    {
        if (!state.isHeaderSectionSeen)
        {
            // 按非法消息序列处置，不派发业务。名字与成因都按现场取：本端是客户端时这条流上装的是响应；
            // 而「只收到过渡响应」与「一个段都没收到」是两种形状，混用一句话会让人去查没发生过的那一种
            const std::string_view streamName = m_isLocalServer ? "请求流" : "响应流";
            if (state.isInformationalSectionSeen)
            {
                failStream(streamId, Http3ErrorCode::MessageError,
                           std::string(streamName) + "只收到过渡响应（1xx）就收尾了：RFC 9114 §4.1 要求最终响应的头段带一个不是 1xx 的 :status，本端不拿一声招呼当答案");
                return;
            }
            failStream(streamId, Http3ErrorCode::MessageError, std::string(streamName) + "上没有头段就结束了（RFC 9114 §4.1.2）");
            return;
        }
        if (state.hasContentLengthDeclaration && state.declaredContentLengthByteCount != state.receivedBodyByteCount)
        {
            // §4.1.2 明写：声明长度与 DATA 总长不等即畸形
            failStream(streamId, Http3ErrorCode::MessageError,
                       "content-length 声明 " + std::to_string(state.declaredContentLengthByteCount) + " 字节，实收 " + std::to_string(state.receivedBodyByteCount) +
                               " 字节（RFC 9114 §4.1.2）");
            return;
        }

        if (m_callbacks.onRequestEnded)
        {
            m_callbacks.onRequestEnded(streamId);
        }
        closeStreamIfDone(streamId);
    }

    void Http3Connection::creditConsumedBytes(const std::int64_t streamId, StreamState &state, const std::size_t dataPayloadByteCount)
    {
        if (!state.reader || !m_streamCrediter)
        {
            return;
        }
        // 读取器已消化的字节 = 喂进去的 - 还留在缓冲里的；DATA 载荷归上层还，别还两次
        const std::size_t consumedTotal =
                state.fedByteCount > state.reader->pendingByteCount() ? static_cast<std::size_t>(state.fedByteCount - state.reader->pendingByteCount()) : 0;
        const std::size_t increment = consumedTotal > state.creditedByteCount ? static_cast<std::size_t>(consumedTotal - state.creditedByteCount) : 0;
        state.creditedByteCount += increment;
        if (increment <= dataPayloadByteCount)
        {
            return;
        }
        m_streamCrediter(streamId, increment - dataPayloadByteCount);
    }

    void Http3Connection::creditDroppedReaderBytes(const std::int64_t streamId, StreamState &state)
    {
        if (!state.reader || !m_streamCrediter)
        {
            return;
        }
        // 读取器缓冲里还没解出的字节随它一起丢掉：这些字节已经从传输层收下，不还额度就等于让对端的流窗口一路漏。
        // creditedByteCount 记的是读取器已解出的字节（其中 DATA 载荷的额度由上层归还，连接层不再重复还），
        // 缓冲里剩下的这一截整段归这里补还
        const std::uint64_t uncreditedByteCount = state.fedByteCount > state.creditedByteCount ? state.fedByteCount - state.creditedByteCount : 0;
        if (uncreditedByteCount == 0)
        {
            return;
        }
        state.creditedByteCount = state.fedByteCount;
        m_streamCrediter(streamId, static_cast<std::size_t>(uncreditedByteCount));
    }

    QpackStatus Http3Connection::submitResponseHead(const std::int64_t streamId, const std::vector<QpackHeaderField> &fieldLines, const bool isEndOfStream)
    {
        return submitResponseFieldSection(streamId, fieldLines, /*isTrailers=*/false, isEndOfStream);
    }

    QpackStatus Http3Connection::submitResponseTrailers(const std::int64_t streamId, const std::vector<QpackHeaderField> &fieldLines)
    {
        // 尾段之后什么都不剩，FIN 只能跟着它：END_STREAM 因此写死为真，不给调用方一个能把协议写坏的开关
        // （RFC 9114 §4.3 与 §7.2.3——尾段是这条流的最后一个帧）
        return submitResponseFieldSection(streamId, fieldLines, /*isTrailers=*/true, /*isEndOfStream=*/true);
    }

    QpackStatus Http3Connection::submitResponseFieldSection(const std::int64_t streamId, const std::vector<QpackHeaderField> &fieldLines, const bool isTrailers,
                                                            const bool isEndOfStream)
    {
        if (m_isBroken)
        {
            return std::unexpected(QpackError{.kind = QpackErrorKind::InvalidLocalState, .message = "HTTP/3 协议层已作废，无法提交响应"});
        }
        const auto entry = m_streams.find(streamId);
        if (entry == m_streams.end() || entry->second.isAbandoned || entry->second.isLocalFinished)
        {
            // 流不在了或已收尾：只作废这一条响应，不牵连连接（对端多半已重置该流）
            return std::unexpected(QpackError{.kind = QpackErrorKind::InvalidLocalState, .message = "流 " + std::to_string(streamId) + " 已不存在或本端已收尾，响应作废"});
        }

        // 上限那道闸先跑：它一拒就是「半个段都不上线」，排在判定器之后就会把「这个段已经过完」留在流上，
        // 于是同一条流下一次合规的提交会被自己的状态判成「同一消息里的第二个头段」——那是本端造的假违规。
        // 头段大小按 RFC 9114 §4.2.2 的算式累计（每个字段行名长 + 值长 + 32），用的就是解码侧那个函数：
        // 两侧同一口径，不会出现「本端觉得合规、对端解成超限」。对端没通告这项时不判定（0 即「不约束」）
        if (m_peerMaximumFieldSectionSizeByteCount != 0)
        {
            std::size_t fieldSectionSizeByteCount = 0;
            for (const QpackHeaderField &field: fieldLines)
            {
                fieldSectionSizeByteCount += QpackDynamicTable::entrySizeByteCountOf(field);
            }
            if (fieldSectionSizeByteCount > m_peerMaximumFieldSectionSizeByteCount)
            {
                // 名字按角色取：服务端写的是响应，客户端写的是请求，判据同一条
                const std::string_view messageName = m_isLocalServer ? "响应" : "请求";
                const std::string_view sectionName = isTrailers ? messageName == "响应" ? "响应尾段" : "请求尾段" : messageName == "响应" ? "响应头段" : "请求头段";
                return std::unexpected(QpackError{.kind    = QpackErrorKind::InvalidLocalState,
                                                  .message = "流 " + std::to_string(streamId) + " 的" + std::string(sectionName) + " " + std::to_string(fieldSectionSizeByteCount) +
                                                             " 字节越过对端通告的 SETTINGS_MAX_FIELD_SECTION_SIZE " + std::to_string(m_peerMaximumFieldSectionSizeByteCount) +
                                                             " 字节，本端不作答这条流（RFC 9114 §4.2.2）"});
            }
        }

        // 判定器的选择：最终头段与尾段共用按流持有的那一份，否则尾段进来时看不到「头段已经过完」，
        // 会按 RFC 9114 §4.1 把「尾段出现在头段之前」判成非法序列——而那条尾段恰恰紧跟自己的头段。
        // 1xx 信息性响应是一份独立的消息，对它用一次性判定器，不在流上留下跨段状态。
        // 两个方向各一份（请求侧那份是 Request 种类）：种类与判据都不同，共用会互相污染
        std::unique_ptr<Http3HeaderValidator> oneShotValidator;
        if (isInformationalFieldSection(fieldLines))
        {
            oneShotValidator = std::make_unique<Http3HeaderValidator>(Http3MessageKind::Response, m_localSettings.isExtendedConnectEnabled);
        } else if (entry->second.responseValidator == nullptr)
        {
            // 种类随角色翻：服务端在这条流上写响应，客户端写请求。1xx 那份一次性判定器不受影响——
            // 信息性响应只可能出现在响应侧，请求字段行里没有 :status，上面那个判据恒不成立
            entry->second.responseValidator = std::make_unique<Http3HeaderValidator>(outboundMessageKind(), m_localSettings.isExtendedConnectEnabled);
        }
        Http3HeaderValidator &validator = oneShotValidator != nullptr ? *oneShotValidator : *entry->second.responseValidator;
        if (const auto began = validator.beginHeaderBlock(isTrailers); !began)
        {
            return std::unexpected(QpackError{.kind = QpackErrorKind::InvalidLocalState, .message = began.error().message});
        }
        for (const auto &field: fieldLines)
        {
            if (const auto accepted = validator.onHeaderField(field.name, field.value); !accepted)
            {
                return std::unexpected(QpackError{.kind = QpackErrorKind::InvalidLocalState, .message = accepted.error().message});
            }
        }
        if (const auto ended = validator.endHeaderBlock(); !ended)
        {
            return std::unexpected(QpackError{.kind = QpackErrorKind::InvalidLocalState, .message = ended.error().message});
        }

        std::string headerBlock;
        std::string encoderStreamBytes;
        if (const auto encoded = m_qpackEncoder->encodeFieldSection(static_cast<std::uint64_t>(streamId), std::span<const QpackHeaderField>(fieldLines.data(), fieldLines.size()),
                                                                    headerBlock, encoderStreamBytes);
            !encoded)
        {
            return std::unexpected(encoded.error());
        }
        // 指令排编码器流、头块排响应流：两条流之间 QUIC 不保证到达顺序，对端靠头块前缀里的
        // Required Insert Count 自己判断要不要挂起，因此这里不必（也做不到）跨流定序
        queueQpackInstructions(encoderStreamBytes, {});

        queueOutboundFrame(streamId, Http3FrameType::Headers, asBytes(headerBlock), isEndOfStream);

        if (isEndOfStream)
        {
            // 只记收尾标记，不在这里摘状态：尾字节还在待发队列里，等 flush 把它交给传输层之后
            // 才走 noteLocallyFinishedStream 发关闭通知
            entry->second.isLocalFinished = true;
        }
        return {};
    }

    QpackExpected<std::size_t> Http3Connection::appendResponseBody(const std::int64_t streamId, const std::span<const std::uint8_t> bytes, const bool isEndStream)
    {
        const auto entry = m_streams.find(streamId);
        if (entry == m_streams.end() || entry->second.isAbandoned || entry->second.isLocalFinished)
        {
            return std::unexpected(QpackError{.kind = QpackErrorKind::InvalidLocalState, .message = "流 " + std::to_string(streamId) + " 已不存在或本端已收尾，正文作废"});
        }

        if (!bytes.empty())
        {
            // 一段正文按上界拆成多条 DATA 帧。整份塞进一条帧时，接收方要凑齐一整帧才交货，
            // 而它自己宣告的流窗口比正文小，于是凑不齐 → 不消费 → 不还额度 → 本端也发不出去，
            // 双方互等到时限（实测 600 KiB 的正文一字节也到不了对端）。拆小之后每一帧都能在一档
            // 窗口里发完，额度按消耗持续推进，多大的正文都走得通
            for (std::size_t offset = 0; offset < bytes.size(); offset += kMaximumDataPayloadByteCount)
            {
                const std::size_t chunkByteCount = std::min(kMaximumDataPayloadByteCount, bytes.size() - offset);
                const bool        isLastChunk    = offset + chunkByteCount >= bytes.size();
                // 收尾只跟最后一片：END_STREAM 落在中间的片上等于把正文判完，后面的段落没人认领
                queueOutboundFrame(streamId, Http3FrameType::Data, bytes.subspan(offset, chunkByteCount), isEndStream && isLastChunk);
            }
        } else if (isEndStream)
        {
            // 没有正文也要把收尾传下去：空字节段加 endStream 是本端结束这条流的唯一写法
            queueOutboundBytes(streamId, {}, true);
        }

        if (isEndStream)
        {
            entry->second.isLocalFinished = true;
            closeStreamIfDone(streamId);
        }
        return bytes.size();
    }

    std::size_t Http3Connection::pendingOutputByteCount(const std::int64_t streamId) const noexcept
    {
        const auto entry = m_outbound.find(streamId);
        return entry == m_outbound.end() ? 0 : entry->second.bytes.size() - entry->second.sentByteCount;
    }

    bool Http3Connection::isLocalStreamFinished(const std::int64_t streamId) const noexcept
    {
        const auto entry = m_streams.find(streamId);
        return entry == m_streams.end() || entry->second.isLocalFinished || entry->second.isAbandoned;
    }

    void Http3Connection::noteStreamCancelledByPeer(const std::int64_t streamId, const std::uint64_t applicationErrorCode, const bool isResetByPeer)
    {
        if (!m_isUsable)
        {
            return;
        }
        // 承载层报来的取消：本端的待发字节直接丢掉，阻塞中的头段与动态表引用一并收尾
        m_outbound.erase(streamId);
        std::string decoderStreamBytes;
        if (m_qpackDecoder)
        {
            m_qpackDecoder->noteStreamAbandoned(static_cast<std::uint64_t>(streamId), decoderStreamBytes);
        }
        if (m_qpackEncoder)
        {
            m_qpackEncoder->noteStreamAbandoned(static_cast<std::uint64_t>(streamId), decoderStreamBytes);
        }
        queueQpackInstructions({}, decoderStreamBytes);

        const auto entry = m_streams.find(streamId);
        if (entry == m_streams.end())
        {
            return;
        }
        // 对端不再发这条流：读取器缓冲里还没解出的字节随之丢掉，它们已经由传输层收下，不补还额度，
        // QUIC 层按「已消费加已丢弃」对上高水位时就永远差一截，这条入站流退不了役
        creditDroppedReaderBytes(streamId, entry->second);
        entry->second.isPeerFinished = true;
        entry->second.isAbandoned    = true;
        if (m_callbacks.onStreamReset)
        {
            // 交上去的码恒为 H3_REQUEST_CANCELLED（它是「本端据此收口」的值，见头文件里那条说明），
            // 对端真正给的那个码写进原因里：h3 那侧「服务端没做任何应用层处理就拒了这条请求」只能靠它认
            // （RFC 9114 §7 的 H3_REQUEST_REJECTED），而 STOP_SENDING 说的是「对端不再收」，不带这个保证
            const auto peerErrorCode = static_cast<Http3ErrorCode>(applicationErrorCode);
            const auto reason        = isResetByPeer ? std::format("对端在这条流上发了 RESET_STREAM（{}，码 0x{:x}），它不再发这条流的剩余字节", http3ErrorCodeName(peerErrorCode),
                                                                   applicationErrorCode)
                                                     : std::format("对端在这条流上发了 STOP_SENDING（要求本端用码 0x{:x} 复位），它不再收本端这条流上的字节", applicationErrorCode);
            m_callbacks.onStreamReset(streamId, Http3ErrorCode::RequestCancelled, reason, /*isDecidedByPeer=*/true);
        }
        m_streams.erase(entry);
    }

    void Http3Connection::abandonInboundStream(const std::int64_t streamId)
    {
        // 本端收口：这条流上攒的待发字节与编码器替它记的未确认引用都不再有用——对端不会为一条
        // 已复位的流回 Section Ack。发指令的方向只属于解码侧，这里用 noteStreamClosed 而不是
        // noteStreamAbandoned，免得把本地停止写成「对端取消」
        m_outbound.erase(streamId);
        if (m_qpackEncoder)
        {
            m_qpackEncoder->noteStreamClosed(static_cast<std::uint64_t>(streamId));
        }
        // 解码侧：取消这条流的挂起段与待确认记录，并让对端释放相应动态表引用（RFC 9204 §4.4.2）
        abandonInboundFieldSections(streamId);
        // 状态保留并只置放弃标记：本地 STOP_SENDING 之后对端仍可能把已排队的字节送到这里，
        // 摘掉状态会让随后的 HEADERS 按新流重建。墓碑很轻；读取器与两份判定器在安全点释放，
        // 否则每一条被放弃的流都会把 maximumFrameByteCount 量级的缓冲留到连接结束
        const auto entry = m_streams.find(streamId);
        if (entry != m_streams.end())
        {
            entry->second.isFieldSectionBlocked = false;
            entry->second.isAbandoned           = true;
            if (m_dispatchStreamId != streamId)
            {
                // 当前派发的不是这条流：此刻没人握着它读取器缓冲上的视图，可以当场释放
                creditDroppedReaderBytes(streamId, entry->second);
                entry->second.reader.reset();
                entry->second.validator.reset();
                entry->second.responseValidator.reset();
            }
            // 正被派发的那条流不在这里释放：上层可能正握着该读取器缓冲上的帧载荷视图与 StreamState
            // 引用，等 pruneAbandonedStream 在当前安全点回收
            const std::size_t abandonedCount = static_cast<std::size_t>(std::ranges::count_if(m_streams, [](const auto &item) { return item.second.isAbandoned; }));
            if (abandonedCount > m_localSettings.maximumRetainedAbandonedStreamCount)
            {
                breakConnection(Http3ErrorCode::ExcessiveLoad,
                                std::format("本地已放弃的入站流超过 {} 条：本端不再为它们保留墓碑", m_localSettings.maximumRetainedAbandonedStreamCount));
            }
        }
    }

    void Http3Connection::flush()
    {
        if (!m_isUsable || !m_streamWriter)
        {
            return;
        }

        // 先补上欠对端的插入数告知：它和这一趟要发的头块/指令属于同一批 QPACK 状态推进
        emitDecoderStreamIncrements();

        for (std::size_t round = 0; round < kMaximumFlushRounds && !m_outboundOrder.empty(); ++round)
        {
            const std::int64_t streamId = m_outboundOrder.front();
            m_outboundOrder.pop_front();

            const auto entry = m_outbound.find(streamId);
            if (entry == m_outbound.end())
            {
                continue; // 排队之后这条流被重置或已摘掉：跳过即可
            }
            OutboundStream outbound = std::move(entry->second);
            m_outbound.erase(entry);

            if (outbound.bytes.empty())
            {
                if (outbound.isEndStream)
                {
                    m_streamWriter(streamId, std::span<const std::uint8_t>{}, true);
                    noteLocallyFinishedStream(streamId);
                }
                continue;
            }
            // 一次把这流还没交出去的字节全交出去，传输层按它自己的上界收下能收的那一段（它会留重传副本
            // 并按流控发包，本类不必主动分批）。收不下的余数连同收尾标记留在本类缓冲里下一轮续交
            const std::size_t acceptedByteCount = m_streamWriter(streamId, asBytes(outbound.bytes).subspan(outbound.sentByteCount), outbound.isEndStream);
            outbound.sentByteCount += acceptedByteCount;
            if (outbound.sentByteCount < outbound.bytes.size())
            {
                retainUnsentOutboundBytes(streamId, std::move(outbound));
                continue;
            }
            if (outbound.isEndStream)
            {
                noteLocallyFinishedStream(streamId);
            }
        }
    }

    void Http3Connection::retainUnsentOutboundBytes(const std::int64_t streamId, OutboundStream outbound)
    {
        // 收尾标记跟着最后那几个字节走：只交出一半就把 END_STREAM 记成「已本地收尾」，
        // 上层便以为这条流结束了，而线上那段正文永远没出去——标记随整个 OutboundStream 一起留在这里
        m_outbound[streamId] = std::move(outbound);
        // 重新排队放在队尾：这条流凭什么占着地方不该让别的流跟着等
        if (std::ranges::find(m_outboundOrder, streamId) == m_outboundOrder.end())
        {
            m_outboundOrder.push_back(streamId);
        }
    }

    QpackStatus Http3Connection::beginGracefulDrain()
    {
        if (!m_isUsable)
        {
            return std::unexpected(QpackError{.kind = QpackErrorKind::InvalidLocalState, .message = "HTTP/3 协议层没建起来，控制流还不存在，GOAWAY 无处可发"});
        }
        if (m_isBroken)
        {
            return std::unexpected(QpackError{.kind = QpackErrorKind::InvalidLocalState, .message = "HTTP/3 协议层已作废，不再往任何流写字节"});
        }
        // 通告只发一次：后发的 GOAWAY 标识不得比先发的大（§7.2.6），重复发也不带来新信息
        if (m_isDraining)
        {
            return {};
        }

        m_isDraining = true;
        // 语义是「等于或高于该标识都被拒绝」，因此要留住的最后一条流本身不能进通告值，
        // 报它之后的下一条客户端双向流号；一条请求都没收过时按 §5.2 报 0
        m_rejectedFromStreamId = m_lastProcessedRequestStreamId < 0 ? 0 : m_lastProcessedRequestStreamId + kClientBidirectionalStreamIdStep;

        Http3GoAwayFrame goAwayFrame;
        goAwayFrame.streamIdOrPushId = static_cast<std::uint64_t>(m_rejectedFromStreamId);
        std::string frameBytes;
        appendHttp3Frame(frameBytes, goAwayFrame);
        // GOAWAY 走控制流且不收尾：这条流上随后可能还要发别的（本端不主动结束控制流）
        queueOutboundBytes(m_localControlStreamId, frameBytes, false);
        LOG_INFO_FMT("Http3Connection: 已发出 GOAWAY，流 {} 及以上的请求不再受理（已受理的照常处理完）", m_rejectedFromStreamId);
        return {};
    }

    bool Http3Connection::isDraining() const noexcept
    {
        return m_isDraining;
    }

    bool Http3Connection::isPeerGoAwayReceived() const noexcept
    {
        return m_isPeerGoAwayReceived;
    }

    bool Http3Connection::rejectNewStreamAfterDrain(const std::int64_t streamId, const std::span<const std::uint8_t> data)
    {
        // 排空通告之后才到的新流一律不处理（RFC 9114 §5.2：等于或高于通告标识的请求被拒绝），
        // 对端会把这条请求换一条连接重发；这里不回应，但要照还额度并放弃这条流
        if (!m_isDraining || streamId < m_rejectedFromStreamId)
        {
            return false;
        }
        // 拒绝时流的记录会被回收，同一条流的后续字节仍会走到「流表里没有它」那一支：
        // 已拒绝过的流号只还额度，不再重建状态，也不再补一次取消
        if (streamId <= m_lastRejectedDrainedStreamId)
        {
            if (m_streamCrediter && !data.empty())
            {
                m_streamCrediter(streamId, data.size());
            }
            return true;
        }
        m_lastRejectedDrainedStreamId = streamId;
        rejectStreamAfterDrain(streamId, data);
        return true;
    }

    void Http3Connection::rejectStreamAfterDrain(const std::int64_t streamId, const std::span<const std::uint8_t> data)
    {
        // 先建状态再立刻放弃：failStream 要靠这条记录把流标成放弃，随后在同一处回收；
        // 「已受理」与「已拒绝」的边界必须稳定
        StreamState &state = streamStateFor(streamId);
        state.isAbandoned  = true;
        if (m_streamCrediter && !data.empty())
        {
            m_streamCrediter(streamId, data.size());
        }
        // §5.2 的 SHOULD：通告之后到达的新流要显式取消，让对端立刻知道这条流不会被处理，而不是
        // 等到连接关闭。走 failStream 是为了让会话在同一处收到「该流已放弃」并回收它的记账
        failStream(streamId, Http3ErrorCode::RequestRejected, "GOAWAY 已通告，新请求不再受理");
        // failStream 只标记不擦：紧接着按安全点回收这条流的记录；此后同一流号的字节由
        // m_lastRejectedDrainedStreamId 挡住，不再重建状态，也不会再补一次取消
        pruneAbandonedStream(streamId);
    }

    void Http3Connection::noteLocallyFinishedStream(const std::int64_t streamId)
    {
        const auto entry = m_streams.find(streamId);
        if (entry == m_streams.end())
        {
            return; // 本端单向流：没有流状态记录
        }
        entry->second.isLocalFinished = true;
        closeStreamIfDone(streamId);
    }

    void Http3Connection::emitDecoderStreamIncrements()
    {
        if (!m_qpackDecoder || m_localDecoderStreamId < 0)
        {
            return;
        }
        // 只在真有欠账时才排字节：没有增量时本方法不写任何东西，也就不会凭空多一趟 flush
        std::string decoderStreamBytes;
        if (m_qpackDecoder->emitInsertCountIncrement(decoderStreamBytes) == 0)
        {
            return;
        }
        queueOutboundBytes(m_localDecoderStreamId, decoderStreamBytes, false);
    }

    void Http3Connection::queueQpackInstructions(const std::string_view encoderBytes, const std::string_view decoderBytes)
    {
        if (!encoderBytes.empty() && m_localEncoderStreamId >= 0)
        {
            queueOutboundBytes(m_localEncoderStreamId, encoderBytes, false);
        }
        if (!decoderBytes.empty() && m_localDecoderStreamId >= 0)
        {
            queueOutboundBytes(m_localDecoderStreamId, decoderBytes, false);
        }
    }

    Http3Connection::OutboundStream &Http3Connection::outboundFor(const std::int64_t streamId)
    {
        const auto entry = m_outbound.find(streamId);
        if (entry != m_outbound.end())
        {
            return entry->second;
        }
        // 新建才排进轮转队列：一次 flush 会把这条流的字节全交出去，重复排队等于让同一条流走两遍
        OutboundStream &outbound = m_outbound[streamId];
        m_outboundOrder.push_back(streamId);
        return outbound;
    }

    void Http3Connection::queueOutboundBytes(const std::int64_t streamId, const std::string_view bytes, const bool isEndStream)
    {
        if (m_isBroken)
        {
            return; // 作废之后不再排任何字节，等销毁
        }
        OutboundStream &outbound = outboundFor(streamId);
        outbound.bytes.append(bytes);
        outbound.isEndStream = outbound.isEndStream || isEndStream;
    }

    void Http3Connection::queueOutboundFrame(const std::int64_t streamId, const Http3FrameType frameType, const std::span<const std::uint8_t> payload, const bool isEndStream)
    {
        if (m_isBroken)
        {
            return;
        }
        // 帧头与载荷直接排进本流缓冲：先拼一份临时 string 会把载荷整段多搬一遍，
        // 而 DATA 段可以很大——静态文件正文因此每响应白付一次 memcpy
        OutboundStream &outbound = outboundFor(streamId);
        appendHttp3FrameWithPayload(outbound.bytes, frameType, payload);
        outbound.isEndStream = outbound.isEndStream || isEndStream;
    }

    void Http3Connection::applyPeerSettings(const Http3SettingsFrame &settingsFrame)
    {
        std::size_t peerTableCapacityByteCount           = 0;
        std::size_t peerMaximumBlockedStreamCount        = 0;
        std::size_t peerMaximumFieldSectionSizeByteCount = 0;
        for (const auto &[settingId, value]: settingsFrame.settings)
        {
            switch (settingId)
            {
                case Http3SettingId::QpackMaxTableCapacity:
                    peerTableCapacityByteCount = static_cast<std::size_t>(value);
                    break;
                case Http3SettingId::QpackBlockedStreams:
                    peerMaximumBlockedStreamCount = static_cast<std::size_t>(value);
                    break;
                case Http3SettingId::MaxFieldSectionSize:
                    // 这一项约束的正是本端发出去的头段（响应头由业务给出：几条 Set-Cookie 就能超）。
                    // 交出去之前按它判一次，越限只作废那一条流——本端不判的话处置权就在对端手里，
                    // 而它常见做法是收掉整条连接，同连接上别人在途的请求一起陪葬
                    peerMaximumFieldSectionSizeByteCount = static_cast<std::size_t>(value);
                    break;
                case Http3SettingId::EnableConnectProtocol:
                    // 对服务端而言这只是「对端是否接受本端把它当隧道」的声明，不参与判定
                    break;
            }
        }
        for (const auto &unknown: settingsFrame.unknownSettings)
        {
            LOG_DEBUG_FMT("Http3Connection: 忽略对端 settings 里本端不认识的一项（标识 {}、取值 {}）", unknown.identifier, unknown.value);
        }

        m_peerMaximumBlockedStreamCount = peerMaximumBlockedStreamCount;
        // 必须在下面那条「对端不接动态表」的提前返回之前落地：头段上限与动态表是两件独立的事
        m_peerMaximumFieldSectionSizeByteCount       = peerMaximumFieldSectionSizeByteCount;
        const std::size_t effectiveCapacityByteCount = std::min(peerTableCapacityByteCount, m_localSettings.qpackMaximumTableCapacityByteCount);
        if (effectiveCapacityByteCount == 0)
        {
            return; // 对端不接动态表：编码器保持只用静态表
        }
        // 构造时对端能力还不知道，编码器是按「对端上限 0」建的，直接调容量必然被拒。
        // 此刻还没编过任何引用动态表的头块（上限 0 时插不进去），重建实例不会让对端索引错位（§2.1.3）
        m_qpackEncoder.emplace(peerTableCapacityByteCount, peerMaximumBlockedStreamCount, std::size_t{0});
        std::string encoderStreamBytes;
        if (const auto applied = m_qpackEncoder->setMaximumTableCapacityByteCount(effectiveCapacityByteCount, encoderStreamBytes); !applied)
        {
            LOG_WARN_FMT("Http3Connection: 按对端容量启用动态表失败（{}），本端响应继续只用静态表", applied.error().message);
            return;
        }
        queueQpackInstructions(encoderStreamBytes, {});
    }

    Http3Connection::StreamState &Http3Connection::streamStateFor(const std::int64_t streamId)
    {
        const auto entry = m_streams.find(streamId);
        if (entry != m_streams.end())
        {
            return entry->second;
        }
        return m_streams[streamId];
    }

    void Http3Connection::closeStreamIfDone(const std::int64_t streamId)
    {
        const auto entry = m_streams.find(streamId);
        if (entry == m_streams.end())
        {
            return;
        }
        const StreamState &state = entry->second;
        if (!state.isPeerFinished || !state.isLocalFinished || state.isAbandoned)
        {
            return;
        }
        // 两侧都收尾了才摘状态并发通知：早一步摘掉就会让还在路上的正文找不到归属
        // 摘状态即这条流到此为止：本端编码器替它记的未确认引用与阻塞名额要在这里放下——对端不会再为
        // 一条收口的流回 Section Ack，不还就等于让它用「读完不确认」把 §2.1.2 的名额永久占住
        if (m_qpackEncoder)
        {
            m_qpackEncoder->noteStreamClosed(static_cast<std::uint64_t>(streamId));
        }
        if (m_callbacks.onStreamClosed)
        {
            m_callbacks.onStreamClosed(streamId);
        }
        m_streams.erase(entry);
    }

    void Http3Connection::breakConnection(const Http3ErrorCode errorCode, const std::string_view reason)
    {
        if (m_isBroken)
        {
            return; // 只记第一个原因：后面的都是同一个故障的连带表现
        }
        m_isBroken            = true;
        m_connectionErrorCode = errorCode;
        m_connectionErrorReason.assign(reason);
        LOG_WARN_FMT("Http3Connection: {}（{}），HTTP/3 协议层作废", reason, http3ErrorCodeName(errorCode));
        if (m_callbacks.onConnectionClosed)
        {
            m_callbacks.onConnectionClosed(errorCode, reason);
        }
    }

    void Http3Connection::abandonInboundFieldSections(const std::int64_t streamId)
    {
        if (!m_qpackDecoder || !m_qpackDecoder->hasFieldSectionBookkeeping(static_cast<std::uint64_t>(streamId)))
        {
            // 没账可取消：这条流一个头段都没解过（或已交干净等过 Ack），平白发指令会把对端搞糊涂
            return;
        }
        std::string decoderStreamBytes;
        m_qpackDecoder->noteStreamAbandoned(static_cast<std::uint64_t>(streamId), decoderStreamBytes);
        queueQpackInstructions({}, decoderStreamBytes);
    }

    void Http3Connection::rejectRequestHead(const std::int64_t streamId, StreamState &state, const std::string_view reason)
    {
        // 不在这里重置：RFC 9114 §4.1.2 允许服务端先回一个错误响应再收流，而回哪个状态码属业务层
        // （400/431/414 的区分只有会话与 Router 知道）。会话据此作答，作答完照常结束这条流
        LOG_WARN_FMT("Http3Connection: 流 {} 的请求头部畸形（{}），已交回会话按错误响应处置", streamId, reason);
        state.isHeadRejected = true;
        // 这条消息的字段本端不再解：先按 §4.4.2 取消它在解码侧的账，否则这段的待确认记录与挂起字节
        // 要留到连接结束——而会话随后就把这条流收掉了，再没有别的地方会清
        abandonInboundFieldSections(streamId);
        if (m_callbacks.onMalformedRequest)
        {
            m_callbacks.onMalformedRequest(streamId, reason);
            return;
        }
        // 没有作答口可接时只能自己收场：按 §4.1.2 以 H3_MESSAGE_ERROR 放弃该流
        failStream(streamId, Http3ErrorCode::MessageError, reason);
    }

    void Http3Connection::failStream(const std::int64_t streamId, const Http3ErrorCode errorCode, const std::string_view reason)
    {
        LOG_WARN_FMT("Http3Connection: 流 {} 被判定为 {}（{}），该流作废；连接与其它流不受影响", streamId, reason, http3ErrorCodeName(errorCode));
        m_outbound.erase(streamId);
        // 与 noteStreamCancelledByPeer 对称：对端取消时本端清两边的账，本端自己作废时解码侧那份账
        // 也必须清，否则这条流挂起的头块字节与待确认记录一直留到连接结束（§4.4.2）
        abandonInboundFieldSections(streamId);
        // 编码器侧那份账同理：本端重置之后这条流不会再有对端的确认进来
        if (m_qpackEncoder)
        {
            m_qpackEncoder->noteStreamClosed(static_cast<std::uint64_t>(streamId));
        }

        const auto entry = m_streams.find(streamId);
        if (entry != m_streams.end())
        {
            entry->second.isAbandoned = true;
        }
        if (m_callbacks.onStreamReset)
        {
            m_callbacks.onStreamReset(streamId, errorCode, reason, /*isDecidedByPeer=*/false);
        }
        // 这里不摘状态：调用链上到处握着 StreamState 的引用（帧循环、额度归还、收尾判定都在用），
        // 当场 erase 就是让那些引用悬空。标记已放弃后交给 pruneAbandonedStream 在安全点回收
    }

    void Http3Connection::pruneAbandonedStream(const std::int64_t streamId)
    {
        const auto entry = m_streams.find(streamId);
        if (entry != m_streams.end() && entry->second.isAbandoned)
        {
            // 读取器里可能还压着半帧：随它一起丢掉的字节同样要还额度
            creditDroppedReaderBytes(streamId, entry->second);
            m_streams.erase(entry);
        }
    }
} // namespace AsynGyanis::Net
