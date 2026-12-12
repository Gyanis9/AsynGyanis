// TestQuicStreamLayer.cpp —— QUIC 流层（RFC 9000 §2–§4.6、§19.4–§19.11）用例
//
// 流层是纯计算件，所以不起网络也不依赖外部服务：入站帧手工造，出站帧编完直接解码回来比对。
// 本端一律按服务端视角（流号低位 0x01/0x03 是本端发起的）。覆盖：
//   1) 三类流的窗口按「谁发起」取档，两端各自的视角不能写反（§18.2）；
//   2) 流级与连接级额度越界各判 FLOW_CONTROL_ERROR，重复偏移不重复记账（§4.1、§4.5）；
//   3) 收尾长度不一致、越过收尾长度各判 FINAL_SIZE_ERROR（§4.5）；
//   4) 乱序缓存、重叠裁剪、纯 FIN 也要通知（§2.2）；
//   5) 流数超限判 STREAM_LIMIT_ERROR，用掉一半自动续上限（§4.6）；
//   6) 单向方向性错误的三处 STREAM_STATE_ERROR 与 PROTOCOL_VIOLATION（§2.1、§4.5、§4.6）；
//   7) 发送排队：按额度与包预算分片、判丢按原偏移重排、确认销账、STOP_SENDING 作废待发、预算不够时按流轮转（§4.5）；
//   8) 窗口续期按「消费掉一半」批量抬，且任何预算下都不超编（§2.2）；
//   9) 本端收口一条流：RESET_STREAM / STOP_SENDING 各编得出、在途不重发、判丢补发同一份、确认即落定（§3.5、§13.3）。

#include "ExpectedAssertions.h"
#include "Net/Quic/Streams/QuicStreamLayer.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace AsynGyanis::Net
{
    namespace
    {
        /**
         * @brief 造一份传输参数，只填流层关心的那六项
         * @param maximumData 连接级额度
         * @param bidiLocal 本端发起的双向流的流级额度
         * @param bidiRemote 对端发起的双向流的流级额度
         * @param uni 对端发起的单向流的流级额度
         * @param maximumBidirectionalStreams 允许对端发起的双向流数
         * @param maximumUnidirectionalStreams 允许对端发起的单向流数
         * @return QuicTransportParameters 填好的参数
         */
        QuicTransportParameters makeParameters(const std::uint64_t maximumData, const std::uint64_t bidiLocal, const std::uint64_t bidiRemote, const std::uint64_t uni,
                                               const std::uint64_t maximumBidirectionalStreams, const std::uint64_t maximumUnidirectionalStreams)
        {
            QuicTransportParameters parameters;
            parameters.initialMaximumData                          = maximumData;
            parameters.initialMaximumStreamDataBidirectionalLocal  = bidiLocal;
            parameters.initialMaximumStreamDataBidirectionalRemote = bidiRemote;
            parameters.initialMaximumStreamDataUnidirectional      = uni;
            parameters.initialMaximumBidirectionalStreams          = maximumBidirectionalStreams;
            parameters.initialMaximumUnidirectionalStreams         = maximumUnidirectionalStreams;
            return parameters;
        }

        /**
         * @brief 本端（服务端）参数：连接级 4096，各类流级 1024，双向 4 条、单向 2 条
         * @return 填好上述数值的 transport parameters，直接喂给 QuicStreamLayer 的构造函数
         */
        QuicTransportParameters makeLocalParameters()
        {
            return makeParameters(4096, 1024, 1024, 1024, 4, 2);
        }

        /**
         * @brief 对端（客户端）参数：连接级 8192，流级 2048，双向 4 条、单向 2 条
         * @return 填好上述数值的 transport parameters，交给 adoptPeerParameters
         */
        QuicTransportParameters makePeerParameters()
        {
            return makeParameters(8192, 2048, 2048, 2048, 4, 2);
        }

        /**
         * @brief 建好并把对端参数用上：多数发送侧用例省掉一遍 adopt
         * @return 已 adopt 对端参数的流层；本端与对端的两套额度都已就位
         */
        QuicStreamLayer makeEstablishedLayer()
        {
            QuicStreamLayer layer(makeLocalParameters());
            layer.adoptPeerParameters(makePeerParameters());
            return layer;
        }

        /// @return 文本对应的字节 vector，造帧与比数据用
        std::vector<std::uint8_t> bytesOf(const std::string_view text)
        {
            return std::vector<std::uint8_t>(text.begin(), text.end());
        }

        /**
         * @brief 造一条入站 STREAM 帧
         * @param streamId 流号
         * @param offset 偏移
         * @param data 数据本体，调用期间必须活着（帧里是视图）
         * @param isFinal 是否带 FIN
         * @return QuicStreamFrame 交进流层
         */
        QuicStreamFrame makeStreamFrame(const std::uint64_t streamId, const std::uint64_t offset, const std::vector<std::uint8_t> &data, const bool isFinal = false)
        {
            QuicStreamFrame frame;
            frame.streamId = streamId;
            frame.offset   = offset;
            frame.data     = std::span<const std::uint8_t>(data);
            frame.isFinal  = isFinal;
            return frame;
        }

        /// 把编出来的帧字节解回帧序列；解不开即失败，返回空序列
        std::vector<QuicFrame> decodeFrames(const std::string &encoded)
        {
            const std::span<const std::uint8_t>              payload(reinterpret_cast<const std::uint8_t *>(encoded.data()), encoded.size());
            const QuicDecodeExpected<std::vector<QuicFrame>> decoded = decodeQuicFrames(payload);
            EXPECT_HAS_VALUE(decoded) << "编出来的帧解不回去";
            return decoded.has_value() ? *decoded : std::vector<QuicFrame>{};
        }

        /**
         * @brief 从编好的帧里挑出指定类型的若干条
         * @tparam FrameType 目标帧类型
         * @param encoded collectFrames 的产物
         * @return std::vector<FrameType> 按出现顺序
         */
        template<typename FrameType>
        std::vector<FrameType> framesOfType(const std::string &encoded)
        {
            std::vector<FrameType> picked;
            for (const QuicFrame &frame: decodeFrames(encoded))
            {
                if (std::get_if<FrameType>(&frame) != nullptr)
                {
                    picked.push_back(std::get<FrameType>(frame));
                }
            }
            return picked;
        }

        /// @return 一条 STREAM 帧的载荷文本
        std::string payloadTextOf(const QuicStreamFrame &frame)
        {
            return std::string(frame.data.begin(), frame.data.end());
        }

        /**
         * @brief 取空交付队列，只把这条流的字节拼起来返回
         * @param layer 流层
         * @param streamId 要收的流号
         * @return std::string 拼接结果
         */
        std::string drainDeliveries(QuicStreamLayer &layer, const std::uint64_t streamId)
        {
            std::string text;
            while (std::optional<QuicStreamDelivery> delivery = layer.takeDelivery())
            {
                if (delivery->streamId == streamId)
                {
                    text.append(delivery->bytes.begin(), delivery->bytes.end());
                }
            }
            return text;
        }

        /**
         * @brief 一次窗口更新的收集结果，省掉每个用例两行样板
         * @details 四个字段是同一次 collectFrames 的并列产出，必须一起读：帧字节、排进帧的字节区间、
         *          本包的收口宣告，以及「这一轮到底有没有收出帧」；调用方按 hasFrames 分支，避免
         *          把空帧当成一次真实发送。本类型只是搬运，不做校验也不持有流层。
         */
        struct Collected
        {
            std::string                         frames{};         ///< 编出来的帧字节
            std::vector<QuicStreamRange>        ranges{};         ///< 排进数据帧的字节区间
            std::vector<QuicStreamAnnouncement> announcements{};  ///< 排进本包的收口宣告
            bool                                hasFrames{false}; ///< collectFrames 的返回值
        };

        /// 按给定预算收一轮帧
        Collected collect(QuicStreamLayer &layer, const std::size_t byteBudget)
        {
            Collected collected;
            collected.hasFrames = layer.collectFrames(collected.frames, byteBudget, collected.ranges, collected.announcements);
            return collected;
        }

        /**
         * @brief 违规用例专用：取传输错误码
         * @details 先确认这一帧真被判成违规再取值——直接 `.error()` 在退化成了「接受」时会踩空，
         *          表现为崩溃而不是断言失败
         * @param result 入站帧的处理结果
         * @return std::uint64_t §11.1 的错误码；本该失败却成功时返回 0
         */
        std::uint64_t violationCodeOf(const QuicStreamViolationStatus &result)
        {
            EXPECT_FALSE(result.has_value()) << "本应判违规的一帧被当成了合法";
            return result.has_value() ? 0U : result.error().errorCode;
        }

        /// @return 编好的字节里第一条指定类型帧；一条都没有即失败
        template<typename FrameType>
        FrameType firstFrameOf(const std::string &encoded)
        {
            const std::vector<FrameType> picked = framesOfType<FrameType>(encoded);
            EXPECT_FALSE(picked.empty());
            return picked.empty() ? FrameType{} : picked.front();
        }
    } // namespace

    /**
     * @brief 三类流的接收窗口各按对端参数的档位取（§18.2）
     * @details 100/200/300 三个不同的值就是为了能被区分开：写反任何一档，断言立刻偏
     */
    TEST(QuicStreamLayer, AppliesAdvertisedWindowByStreamClass)
    {
        QuicStreamLayer layer(makeParameters(100000, 100, 200, 300, 4, 4));
        // 对端参数只用来让本端能先开出 0x01 那条流；接收侧的三档额度全在本地参数里
        layer.adoptPeerParameters(makeParameters(100000, 1000, 1000, 1000, 4, 4));
        const auto tail = bytesOf("x");

        // 0x00 与 0x04 都是对端发起的双向流：本端的 0x06 = 200
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, 199, tail)).has_value());
        EXPECT_EQ(violationCodeOf(layer.onStreamFrame(makeStreamFrame(0x00, 200, tail))), 0x03U);
        // 0x02 是对端发起的单向流：本端的 0x07 = 300
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x02, 299, tail)).has_value());
        EXPECT_EQ(violationCodeOf(layer.onStreamFrame(makeStreamFrame(0x02, 300, tail))), 0x03U);
        // 0x01 是本端发起的双向流，对端回数据：本端的 0x05 = 100
        EXPECT_EQ(layer.writeStreamData(0x01, bytesOf("r"), false), 1U);
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x01, 99, tail)).has_value());
        EXPECT_EQ(violationCodeOf(layer.onStreamFrame(makeStreamFrame(0x01, 100, tail))), 0x03U);
    }

    /**
     * @brief 本端发起的单向流（0x03）上对端没有发言权：PROTOCOL_VIOLATION
     */
    TEST(QuicStreamLayer, RejectsDataOnLocallyInitiatedUnidirectionalStream)
    {
        QuicStreamLayer                 layer(makeLocalParameters());
        const QuicStreamViolationStatus accepted = layer.onStreamFrame(makeStreamFrame(0x03, 0, bytesOf("hi")));
        ASSERT_FALSE(accepted.has_value());
        EXPECT_EQ(accepted.error().errorCode, 0x0aU);
    }

    /**
     * @brief 本端没发起过的双向流不能凭空回数据：PROTOCOL_VIOLATION
     */
    TEST(QuicStreamLayer, RejectsDataOnUnknownLocallyInitiatedBidirectionalStream)
    {
        QuicStreamLayer                 layer(makeLocalParameters());
        const QuicStreamViolationStatus accepted = layer.onStreamFrame(makeStreamFrame(0x01, 0, bytesOf("hi")));
        ASSERT_FALSE(accepted.has_value());
        EXPECT_EQ(accepted.error().errorCode, 0x0aU);
    }

    /**
     * @brief 本端不打算收任何流时，第一条就是 STREAM_LIMIT_ERROR（§4.6）
     */
    TEST(QuicStreamLayer, RejectsStreamsBeyondAdvertisedCount)
    {
        QuicStreamLayer layer(makeParameters(4096, 1024, 1024, 1024, 0, 0));
        EXPECT_EQ(violationCodeOf(layer.onStreamFrame(makeStreamFrame(0x00, 0, bytesOf("hi")))), 0x04U);
        EXPECT_EQ(violationCodeOf(layer.onStreamFrame(makeStreamFrame(0x02, 0, bytesOf("hi")))), 0x04U);
    }

    /**
     * @brief 按序交付，FIN 落在最后一段上，且不走「被打断」那条通道
     */
    TEST(QuicStreamLayer, DeliversInOrderBytesAndMarksFinal)
    {
        QuicStreamLayer layer(makeLocalParameters());
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, 0, bytesOf("abc"))).has_value());
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, 3, bytesOf("de"), true)).has_value());

        ASSERT_TRUE(layer.hasDeliveries());
        const std::optional<QuicStreamDelivery> first = layer.takeDelivery();
        ASSERT_HAS_VALUE(first);
        EXPECT_EQ(std::string(first->bytes.begin(), first->bytes.end()), "abc");
        EXPECT_FALSE(first->isFinal);

        const std::optional<QuicStreamDelivery> second = layer.takeDelivery();
        ASSERT_HAS_VALUE(second);
        EXPECT_EQ(std::string(second->bytes.begin(), second->bytes.end()), "de");
        EXPECT_TRUE(second->isFinal);
        EXPECT_FALSE(layer.hasDeliveries());
        EXPECT_FALSE(layer.hasAbortedStreams());
    }

    /**
     * @brief 零长收尾也要通知一次，且同一个 FIN 重发不重复通知
     */
    TEST(QuicStreamLayer, DeliversEmptyFinalSegmentForZeroLengthStream)
    {
        QuicStreamLayer                 layer(makeLocalParameters());
        const std::vector<std::uint8_t> nothing;
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, 0, nothing, true)).has_value());
        ASSERT_TRUE(layer.hasDeliveries());
        const std::optional<QuicStreamDelivery> delivery = layer.takeDelivery();
        ASSERT_HAS_VALUE(delivery);
        EXPECT_TRUE(delivery->bytes.empty());
        EXPECT_TRUE(delivery->isFinal);

        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, 0, nothing, true)).has_value());
        EXPECT_FALSE(layer.hasDeliveries());
    }

    /**
     * @brief 早到的乱序段先缓存，缺口补上之后连着一起交付
     */
    TEST(QuicStreamLayer, ReassemblesOutOfOrderFragments)
    {
        QuicStreamLayer layer(makeLocalParameters());
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, 5, bytesOf("56789"), true)).has_value());
        EXPECT_FALSE(layer.hasDeliveries());
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, 2, bytesOf("34"))).has_value());
        EXPECT_FALSE(layer.hasDeliveries());

        // 0..2 接上了，但 [4,5) 还空着，只能先交出一段
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, 0, bytesOf("ab"))).has_value());
        const std::optional<QuicStreamDelivery> partial = layer.takeDelivery();
        ASSERT_HAS_VALUE(partial);
        EXPECT_EQ(std::string(partial->bytes.begin(), partial->bytes.end()), "ab34");
        EXPECT_FALSE(partial->isFinal);

        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, 4, bytesOf("4"))).has_value());
        const std::optional<QuicStreamDelivery> rest = layer.takeDelivery();
        ASSERT_HAS_VALUE(rest);
        EXPECT_EQ(std::string(rest->bytes.begin(), rest->bytes.end()), "456789");
        EXPECT_TRUE(rest->isFinal);
    }

    /**
     * @brief 重发换了分片大小时，起点落在已缓存段中间的那一段也得并进来（§2.2）
     * @details 只按起始偏移建索引的话，排干 [0,20) 之后再去找键 20 就找不到第二段（它的键是 15），
     *          尾巴那五个字节会永远留在缓存里
     */
    TEST(QuicStreamLayer, DeliversBytesWhenRetransmissionStraddlesCachedRange)
    {
        QuicStreamLayer layer(makeLocalParameters());
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, 10, bytesOf("abcdefghij"))).has_value());
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, 15, bytesOf("KLMNOPQRST"))).has_value());
        EXPECT_FALSE(layer.hasDeliveries());

        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, 0, bytesOf("0123456789"))).has_value());
        EXPECT_EQ(drainDeliveries(layer, 0x00), "0123456789abcdeKLMNOPQRST");

        const std::vector<std::uint8_t> nothing;
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, 25, nothing, true)).has_value());
        const std::optional<QuicStreamDelivery> finalDelivery = layer.takeDelivery();
        ASSERT_HAS_VALUE(finalDelivery);
        EXPECT_TRUE(finalDelivery->isFinal);
    }

    /**
     * @brief 与已交付部分重叠的重传：整段旧的丢弃，只补没见过的尾巴（§2.2）
     */
    TEST(QuicStreamLayer, TrimsOverlapWithDeliveredBytes)
    {
        QuicStreamLayer layer(makeLocalParameters());
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, 0, bytesOf("01234"))).has_value());
        EXPECT_EQ(drainDeliveries(layer, 0x00), "01234");

        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, 1, bytesOf("123"))).has_value());
        EXPECT_FALSE(layer.hasDeliveries());

        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, 3, bytesOf("34567"))).has_value());
        EXPECT_EQ(drainDeliveries(layer, 0x00), "567");
    }

    /**
     * @brief 越过流级上限是 FLOW_CONTROL_ERROR（§4.5）
     */
    TEST(QuicStreamLayer, RejectsStreamOffsetBeyondStreamLimit)
    {
        QuicStreamLayer                 layer(makeLocalParameters());
        const QuicStreamViolationStatus accepted = layer.onStreamFrame(makeStreamFrame(0x00, 1020, bytesOf("0123456789")));
        ASSERT_FALSE(accepted.has_value());
        EXPECT_EQ(accepted.error().errorCode, 0x03U);
    }

    /**
     * @brief 各流偏移之和越过连接级上限同样是 FLOW_CONTROL_ERROR（§4.1）
     */
    TEST(QuicStreamLayer, RejectsConnectionLevelLimitOverflow)
    {
        QuicStreamLayer layer(makeParameters(100, 1000, 1000, 1000, 4, 4));
        // 单条流的额度够，连接级只有 100：第二条流一进来就越界
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, 0, std::vector<std::uint8_t>(80, 'a'))).has_value());
        const QuicStreamViolationStatus accepted = layer.onStreamFrame(makeStreamFrame(0x04, 0, std::vector<std::uint8_t>(30, 'b')));
        ASSERT_FALSE(accepted.has_value());
        EXPECT_EQ(accepted.error().errorCode, 0x03U);
    }

    /**
     * @brief 重叠的重传只按新增的那一段占用连接级额度：每条流只算最大结束偏移（§4.1）
     * @details 连接级只剩 150：正确的记账是 60 + 30 + 40 = 130，按帧长重复计一次则是 160，
     *          第三条流就会被误判成越界
     */
    TEST(QuicStreamLayer, CountsEachStreamOnceAtItsHighWaterOffset)
    {
        QuicStreamLayer layer(makeParameters(150, 1000, 1000, 1000, 4, 4));
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, 0, std::vector<std::uint8_t>(60, 'a'))).has_value());
        // 与上一段重叠 30 字节的补发：越过 60 的那 30 字节才算新账
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, 30, std::vector<std::uint8_t>(60, 'a'))).has_value());
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x04, 0, std::vector<std::uint8_t>(40, 'b'))).has_value());
    }

    /**
     * @brief 收尾之后再越过收尾长度的数据是 FINAL_SIZE_ERROR（§4.5）
     */
    TEST(QuicStreamLayer, RejectsDataBeyondFinalSize)
    {
        QuicStreamLayer layer(makeLocalParameters());
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, 0, bytesOf("abc"), true)).has_value());
        EXPECT_EQ(violationCodeOf(layer.onStreamFrame(makeStreamFrame(0x00, 1, bytesOf("xxxx")))), 0x06U);
    }

    /**
     * @brief 两次 FIN 报的长度不一致是 FINAL_SIZE_ERROR
     */
    TEST(QuicStreamLayer, RejectsInconsistentFinalSize)
    {
        QuicStreamLayer layer(makeLocalParameters());
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, 0, bytesOf("abc"), true)).has_value());
        EXPECT_EQ(violationCodeOf(layer.onStreamFrame(makeStreamFrame(0x00, 0, bytesOf("abcdefg"), true))), 0x06U);
    }

    /**
     * @brief MAX_DATA 与 MAX_STREAM_DATA 只抬不回落，更小的值没有效果也不算违规（§4.1）
     */
    TEST(QuicStreamLayer, IgnoresSmallerFlowControlUpdates)
    {
        QuicStreamLayer layer(makeEstablishedLayer());
        EXPECT_EQ(layer.writeStreamData(0x03, bytesOf("0123456789"), false), 10U);

        QuicMaxDataFrame shrinkData;
        shrinkData.maximumData = 4;
        EXPECT_TRUE(layer.onMaxDataFrame(shrinkData).has_value());
        QuicMaxStreamDataFrame shrinkStream;
        shrinkStream.streamId          = 0x03;
        shrinkStream.maximumStreamData = 4;
        EXPECT_TRUE(layer.onMaxStreamDataFrame(shrinkStream).has_value());

        const Collected collected = collect(layer, 1200);
        EXPECT_TRUE(collected.hasFrames);
        EXPECT_EQ(payloadTextOf(firstFrameOf<QuicStreamFrame>(collected.frames)), "0123456789");
    }

    /**
     * @brief 发送额度按「谁发起这条流」取对端参数的档位（§18.2 的 local/remote 是对端视角）
     * @details 这是最容易写反的一处：本端发起的 0x01 在对端那边算 remote，因此取对端的 0x06；
     *          对端发起的 0x00 取对端的 0x05。三档给三个不同的值，反了就会当场对不上。
     */
    TEST(QuicStreamLayer, TakesSendWindowFromPeerViewOfInitiator)
    {
        QuicStreamLayer layer(makeLocalParameters());
        layer.adoptPeerParameters(makeParameters(8192, 4, 22, 33, 4, 2));
        const auto payload = bytesOf("0123456789");
        EXPECT_EQ(layer.writeStreamData(0x00, payload, false), 10U);
        EXPECT_EQ(layer.writeStreamData(0x01, payload, false), 10U);
        EXPECT_EQ(layer.writeStreamData(0x03, payload, false), 10U);

        const Collected                    collected = collect(layer, 1200);
        const std::vector<QuicStreamFrame> sent      = framesOfType<QuicStreamFrame>(collected.frames);
        ASSERT_EQ(sent.size(), 3U);
        EXPECT_EQ(sent[0].streamId, 0x00U);
        EXPECT_EQ(payloadTextOf(sent[0]).size(), 4U) << "对端发起的流取对端的 0x05";
        EXPECT_EQ(sent[1].streamId, 0x01U);
        EXPECT_EQ(payloadTextOf(sent[1]).size(), 10U) << "本端发起的双向流取对端的 0x06";
        EXPECT_EQ(sent[2].streamId, 0x03U);
        EXPECT_EQ(payloadTextOf(sent[2]).size(), 10U) << "本端发起的单向流取对端的 0x07";
    }

    /**
     * @brief 对端参数没到手之前一字节也发不出去（§4.1）
     */
    TEST(QuicStreamLayer, HoldsBackSendUntilPeerParametersArrive)
    {
        QuicStreamLayer layer(makeLocalParameters());
        EXPECT_EQ(layer.writeStreamData(0x00, bytesOf("abc"), false), 3U);
        EXPECT_TRUE(layer.hasOutgoingFrames());

        const Collected blocked = collect(layer, 1200);
        EXPECT_FALSE(blocked.hasFrames);
        EXPECT_TRUE(blocked.frames.empty());
        EXPECT_TRUE(blocked.ranges.empty());

        layer.adoptPeerParameters(makePeerParameters());
        const Collected sent = collect(layer, 1200);
        EXPECT_TRUE(sent.hasFrames);
        EXPECT_EQ(payloadTextOf(firstFrameOf<QuicStreamFrame>(sent.frames)), "abc");
    }

    /**
     * @brief 超出对端给的流数上限的流开不出来，单向流号也不越界发放
     */
    TEST(QuicStreamLayer, RefusesToOpenStreamsBeyondPeerLimit)
    {
        QuicStreamLayer layer(makeLocalParameters());
        layer.adoptPeerParameters(makeParameters(8192, 2048, 2048, 2048, 0, 1));
        EXPECT_EQ(layer.writeStreamData(0x01, bytesOf("abc"), false), 0U) << "对端没给本端开双向流的额度";

        const std::optional<std::uint64_t> first = layer.openUnidirectionalStream();
        ASSERT_HAS_VALUE(first);
        EXPECT_EQ(*first, 3U);
        EXPECT_FALSE(layer.openUnidirectionalStream().has_value()) << "唯一一条单向流已经用掉，第二次开流不该给出流号";
        EXPECT_EQ(layer.writeStreamData(*first, bytesOf("abc"), false), 3U);
    }

    /**
     * @brief 一个包里装不下的数据分片续发，偏移首尾相接
     */
    TEST(QuicStreamLayer, SplitsPendingDataAcrossByteBudget)
    {
        QuicStreamLayer layer(makeEstablishedLayer());
        EXPECT_EQ(layer.writeStreamData(0x03, bytesOf("0123456789"), true), 10U);

        std::string                  text;
        std::vector<QuicStreamRange> allRanges;
        for (std::size_t round = 0; round < 6; ++round)
        {
            const Collected collected = collect(layer, 12);
            if (!collected.hasFrames)
            {
                break;
            }
            for (const QuicStreamFrame &frame: framesOfType<QuicStreamFrame>(collected.frames))
            {
                EXPECT_EQ(frame.offset, allRanges.empty() ? 0U : allRanges.back().endOffset) << "分片必须首尾相接";
                text += payloadTextOf(frame);
            }
            allRanges.insert(allRanges.end(), collected.ranges.begin(), collected.ranges.end());
        }
        EXPECT_EQ(text, "0123456789");
        ASSERT_FALSE(allRanges.empty());
        EXPECT_TRUE(allRanges.back().isFinal) << "最后一片要带着 FIN";
        EXPECT_FALSE(layer.hasOutgoingFrames());
    }

    /**
     * @brief 流级额度用完就停发，等 MAX_STREAM_DATA 抬起来再继续
     */
    TEST(QuicStreamLayer, StopsAtStreamLimitUntilCreditArrives)
    {
        QuicStreamLayer layer(makeLocalParameters());
        layer.adoptPeerParameters(makeParameters(8192, 6, 6, 6, 4, 2));
        EXPECT_EQ(layer.writeStreamData(0x03, bytesOf("0123456789"), false), 10U);

        const Collected first = collect(layer, 1200);
        ASSERT_EQ(payloadTextOf(firstFrameOf<QuicStreamFrame>(first.frames)), "012345") << "只有 6 字节额度";
        EXPECT_FALSE(collect(layer, 1200).hasFrames) << "额度用完了，不该再编数据帧";

        QuicMaxStreamDataFrame maxStreamData;
        maxStreamData.streamId          = 0x03;
        maxStreamData.maximumStreamData = 10;
        EXPECT_TRUE(layer.onMaxStreamDataFrame(maxStreamData).has_value());
        const Collected second = collect(layer, 1200);
        EXPECT_EQ(payloadTextOf(firstFrameOf<QuicStreamFrame>(second.frames)), "6789");
        EXPECT_EQ(second.ranges.front().beginOffset, 6U);
    }

    /**
     * @brief 连接级额度是各流最大偏移之和，第二条流不能越过总账（§4.1）
     */
    TEST(QuicStreamLayer, SharesConnectionSendLimitAcrossStreams)
    {
        QuicStreamLayer layer(makeLocalParameters());
        layer.adoptPeerParameters(makeParameters(12, 1000, 1000, 1000, 4, 4));
        EXPECT_EQ(layer.writeStreamData(0x03, bytesOf("0123456789"), false), 10U);
        EXPECT_EQ(layer.writeStreamData(0x07, bytesOf("0123456789"), false), 10U);

        const Collected                    collected = collect(layer, 1200);
        const std::vector<QuicStreamFrame> sent      = framesOfType<QuicStreamFrame>(collected.frames);
        ASSERT_EQ(sent.size(), 2U);
        std::size_t sentByteCount = 0;
        for (const QuicStreamFrame &frame: sent)
        {
            sentByteCount += frame.data.size();
        }
        EXPECT_EQ(sentByteCount, 12U) << "两条流加起来正好花光连接级额度";
        EXPECT_FALSE(collect(layer, 1200).hasFrames);
    }

    /**
     * @brief 对端长期不给窗口时，本端的待发队列停在上界，而不是替对端无限占内存
     * @details 排空只发生在编帧那一刻，而编帧要等对端给窗口，因此「只收不授窗口」正是上界要拦住的那类对端
     */
    TEST(QuicStreamLayer, CapsPendingSendQueueWhenPeerGrantsNoWindow)
    {
        QuicStreamLayer layer(makeLocalParameters());
        layer.adoptPeerParameters(makeParameters(0, 0, 0, 0, 4, 4));

        const std::vector<std::uint8_t> segment(64U * 1024U, std::uint8_t{'x'});
        std::size_t                     acceptedTotalByteCount = 0;
        for (int attempt = 0; attempt < 32; ++attempt)
        {
            acceptedTotalByteCount += layer.writeStreamData(0x03, segment, false);
        }
        EXPECT_EQ(acceptedTotalByteCount, QuicStreamLayer::kMaximumPendingSendByteCount) << "收下的总量必须恰好停在上界：多一个字节就是让对端替本端决定占多少内存";
        EXPECT_EQ(layer.pendingSendByteCount(0x03), acceptedTotalByteCount);
        EXPECT_EQ(layer.writeStreamData(0x03, segment, false), 0U) << "到界之后一字节也不收";
        EXPECT_FALSE(collect(layer, 1200).hasFrames) << "没有窗口就不该编出数据帧";
    }

    /**
     * @brief 队列到界之后收尾写照收，编帧排空后回报腾出的地方并恢复接收
     */
    TEST(QuicStreamLayer, KeepsAcceptingFinalMarkerAndResumesAfterTheQueueDrains)
    {
        QuicStreamLayer layer(makeLocalParameters());
        layer.adoptPeerParameters(makeParameters(8U * 1024U * 1024U, 8U * 1024U * 1024U, 8U * 1024U * 1024U, 8U * 1024U * 1024U, 4, 4));
        const std::size_t               capByteCount = QuicStreamLayer::kMaximumPendingSendByteCount;
        const std::vector<std::uint8_t> fullSegment(capByteCount, std::uint8_t{'y'});
        ASSERT_EQ(layer.writeStreamData(0x03, fullSegment, false), capByteCount) << "恰好等于上界的那一段应当全收下";
        EXPECT_EQ(layer.writeStreamData(0x03, fullSegment, false), 0U) << "队列已满，第二段一个字节也不该收";

        // 零长的收尾写不吃队列空间：到界也要收下它，否则这条流永远收不了口、正文停在半路
        layer.writeStreamData(0x03, std::span<const std::uint8_t>{}, true);

        const Collected                    collected       = collect(layer, 16U * 1024U * 1024U);
        const std::vector<QuicStreamFrame> sent            = framesOfType<QuicStreamFrame>(collected.frames);
        std::size_t                        framedByteCount = 0;
        for (const QuicStreamFrame &frame: sent)
        {
            framedByteCount += frame.data.size();
        }
        ASSERT_FALSE(sent.empty());
        EXPECT_EQ(framedByteCount, capByteCount) << "交出去一个字节就该在线上看见一个字节，不多不少";
        EXPECT_TRUE(sent.back().isFinal) << "队列到界时交来的收尾必须排在最后一段上";
        EXPECT_EQ(layer.takeDrainedSendByteCount(), capByteCount);
        EXPECT_EQ(layer.pendingSendByteCount(0x03), 0U);

        // 排空之后重新接收：上界拦的是「压着多少字节没走」，不是「这条流一共发过多少」
        ASSERT_EQ(layer.writeStreamData(0x07, fullSegment, false), capByteCount);
        EXPECT_EQ(layer.writeStreamData(0x07, fullSegment, false), 0U);
        EXPECT_EQ(layer.takeDrainedSendByteCount(), 0U) << "没编帧就不该报排空";
        EXPECT_TRUE(collect(layer, 16U * 1024U * 1024U).hasFrames);
        EXPECT_EQ(layer.takeDrainedSendByteCount(), capByteCount);
        EXPECT_EQ(layer.writeStreamData(0x07, bytesOf("after drain"), false), 11U);
    }

    /**
     * @brief 逐流各卡一点也要被连接级总量拦住
     * @details 单流 1 MiB 乘以流数是一条与流数同增的账：几十条停滞的请求流就能各压 1 MiB。
     *          本用例把窗口给足（宽到不可能因为流控而拒收），于是唯一的拒收理由就是总量
     */
    TEST(QuicStreamLayer, CapsConnectionPendingQueueAcrossStreams)
    {
        QuicStreamLayer layer(makeLocalParameters());
        layer.adoptPeerParameters(makeParameters(1024U * 1024U * 1024U, 1024U * 1024U * 1024U, 1024U * 1024U * 1024U, 1024U * 1024U * 1024U, 4, 16));

        const std::size_t               streamCount = QuicStreamLayer::kMaximumConnectionPendingSendByteCount / QuicStreamLayer::kMaximumPendingSendByteCount;
        const std::vector<std::uint8_t> segment(QuicStreamLayer::kMaximumPendingSendByteCount, std::uint8_t{'z'});
        for (std::size_t streamIndex = 0; streamIndex < streamCount; ++streamIndex)
        {
            ASSERT_EQ(layer.writeStreamData(3 + streamIndex * 4, segment, false), segment.size()) << "第 " << streamIndex << " 条流要先各自填满单流额度";
        }
        EXPECT_EQ(layer.totalPendingSendByteCount(), QuicStreamLayer::kMaximumConnectionPendingSendByteCount);

        const std::uint64_t freshStreamId = 3 + streamCount * 4;
        EXPECT_EQ(layer.writeStreamData(freshStreamId, segment, false), 0U) << "触顶的是连接级总量，不是这条流自己的额度";
        EXPECT_EQ(layer.pendingSendByteCount(freshStreamId), 0U);

        // 排空多少就能再收多少：拦路的是总量这本账，任何一条流走掉一段都算数
        ASSERT_TRUE(collect(layer, 200U * 1024U).hasFrames);
        const std::size_t drainedByteCount = layer.takeDrainedSendByteCount();
        ASSERT_GT(drainedByteCount, 0U);
        const std::vector<std::uint8_t> drainedSegment(drainedByteCount, std::uint8_t{'w'});
        EXPECT_EQ(layer.writeStreamData(freshStreamId, drainedSegment, false), drainedByteCount) << "只按刚腾出的量收，多一个字节都是把总量闸放开";
    }

    /**
     * @brief 钉住：包预算不够分给所有待发流时，下一包要从上一包被喂过的那条之后起手
     * @details 流表按号升序，且一包预算只够喂满一条（帧头一装不下就整趟收手）。不轮转的话
     *          每一包都是最低号那条先吃，高号流（新来的短响应）要等前者完全排空才见得到预算
     */
    TEST(QuicStreamLayer, RotatesSendBudgetAcrossPendingStreams)
    {
        QuicStreamLayer layer(makeLocalParameters());
        layer.adoptPeerParameters(makeParameters(1024U * 1024U, 1024U * 1024U, 1024U * 1024U, 1024U * 1024U, 4, 16));

        // 三条单向流各排 400 字节，一包只给 120 字节：一轮恰好只喂得到一条
        const std::vector<std::uint8_t> payload(400U, std::uint8_t{'x'});
        for (const std::uint64_t streamId: {3ULL, 7ULL, 11ULL})
        {
            ASSERT_EQ(layer.writeStreamData(streamId, payload, false), payload.size()) << "待发队列要先各自填满，才有得轮";
        }

        std::size_t firstStreamByteCount  = 0;
        std::size_t secondStreamByteCount = 0;
        std::size_t thirdStreamByteCount  = 0;
        for (std::size_t round = 0; round < 3; ++round)
        {
            for (const QuicStreamFrame &frame: framesOfType<QuicStreamFrame>(collect(layer, 120U).frames))
            {
                if (frame.streamId == 3ULL)
                {
                    firstStreamByteCount += frame.data.size();
                } else if (frame.streamId == 7ULL)
                {
                    secondStreamByteCount += frame.data.size();
                } else if (frame.streamId == 11ULL)
                {
                    thirdStreamByteCount += frame.data.size();
                }
            }
        }

        EXPECT_GT(firstStreamByteCount, 0U);
        EXPECT_GT(secondStreamByteCount, 0U) << "第二包该轮到 7 号流：预算每包都被低号流吃掉就是饿死";
        EXPECT_GT(thirdStreamByteCount, 0U) << "第三包该轮到 11 号流：同上";
        // 三包合计不超过预算之和，也不该有人被喂了两回而另一回零
        EXPECT_LE(firstStreamByteCount + secondStreamByteCount + thirdStreamByteCount, 3U * 120U);
    }

    /**
     * @brief 判丢的段按原偏移重新排队，重发不重复占用额度
     */
    TEST(QuicStreamLayer, RequeuesLostRangesAtSameOffset)
    {
        QuicStreamLayer layer(makeEstablishedLayer());
        EXPECT_EQ(layer.writeStreamData(0x03, bytesOf("abcdef"), false), 6U);
        const Collected first = collect(layer, 1200);
        ASSERT_EQ(first.ranges.size(), 1U);
        EXPECT_EQ(first.ranges.front().beginOffset, 0U);
        EXPECT_EQ(first.ranges.front().endOffset, 6U);

        layer.onSendRangesLost(first.ranges);
        const Collected resent = collect(layer, 1200);
        ASSERT_EQ(resent.ranges.size(), 1U);
        EXPECT_EQ(resent.ranges.front(), first.ranges.front()) << "重发的偏移必须和原来那条一模一样";
        EXPECT_EQ(payloadTextOf(firstFrameOf<QuicStreamFrame>(resent.frames)), "abcdef");
    }

    /**
     * @brief 新额度用尽之后，判丢的旧字节仍要能重传
     * @details 重传的是已经计入发送高水位的字节，RFC 9000 §4.1 只要求新字节不越过额度，
     *          并不要求重传再付一次额度。旧实现把「额度 − 高水位」当成所有待发字节的通行证，
     *          流额度恰好用尽时判丢的段会永远排不出去——大响应在 256 KiB 窗口边界上停住、
     *          对端只收到前半段，正是这条缺口。
     */
    TEST(QuicStreamLayer, RetransmitsLostRangesAfterNewCreditIsExhausted)
    {
        QuicStreamLayer layer(makeLocalParameters());
        layer.adoptPeerParameters(makeParameters(8192, 6, 6, 6, 4, 2));
        EXPECT_EQ(layer.writeStreamData(0x03, bytesOf("abcdefghij"), false), 10U);
        const Collected first = collect(layer, 1200);
        ASSERT_EQ(payloadTextOf(firstFrameOf<QuicStreamFrame>(first.frames)), "abcdef") << "先把 6 字节新额度用完";
        EXPECT_FALSE(collect(layer, 1200).hasFrames) << "额度用尽后新字节不该继续发";

        layer.onSendRangesLost(first.ranges);
        const Collected resent = collect(layer, 1200);
        ASSERT_TRUE(resent.hasFrames) << "判丢的旧字节被新额度闸门挡住：额度用尽时重传永远发不出去";
        EXPECT_EQ(payloadTextOf(firstFrameOf<QuicStreamFrame>(resent.frames)), "abcdef");
        EXPECT_EQ(resent.ranges.front(), first.ranges.front()) << "重传偏移必须与原发一致";

        // 反向对照：重传放行不能顺手把高水位之后的新字节也放出去
        EXPECT_FALSE(collect(layer, 1200).hasFrames) << "剩余 4 字节是新数据，没有新额度就不该上线";
    }

    /**
     * @brief 确认只销在途账：之后的数据照常往前发
     */
    TEST(QuicStreamLayer, ReleasesInFlightRangesOnAcknowledgement)
    {
        QuicStreamLayer layer(makeEstablishedLayer());
        EXPECT_EQ(layer.writeStreamData(0x03, bytesOf("abcdef"), false), 6U);
        layer.onSendRangesAcknowledged(collect(layer, 1200).ranges);

        EXPECT_EQ(layer.writeStreamData(0x03, bytesOf("gh"), true), 2U);
        const Collected                    next = collect(layer, 1200);
        const std::vector<QuicStreamFrame> sent = framesOfType<QuicStreamFrame>(next.frames);
        ASSERT_EQ(sent.size(), 1U);
        EXPECT_EQ(payloadTextOf(sent.front()), "gh");
        EXPECT_EQ(sent.front().offset, 6U);
        EXPECT_TRUE(sent.front().isFinal);
    }

    /**
     * @brief 部分确认+部分判丢混在一轮里时，只有丢的那段回来
     */
    TEST(QuicStreamLayer, AcknowledgesOneRangeAndRetransmitsAnother)
    {
        QuicStreamLayer layer(makeEstablishedLayer());
        EXPECT_EQ(layer.writeStreamData(0x03, bytesOf("abcdefghij"), true), 10U);
        const Collected first  = collect(layer, 8);
        const Collected second = collect(layer, 40);
        ASSERT_EQ(first.ranges.size(), 1U);
        ASSERT_EQ(second.ranges.size(), 1U);
        const std::string firstText  = payloadTextOf(firstFrameOf<QuicStreamFrame>(first.frames));
        const std::string secondText = payloadTextOf(firstFrameOf<QuicStreamFrame>(second.frames));
        EXPECT_EQ(firstText + secondText, "abcdefghij");
        EXPECT_EQ(second.ranges.front().beginOffset, first.ranges.front().endOffset);

        layer.onSendRangesAcknowledged(first.ranges);
        layer.onSendRangesLost(second.ranges);
        const Collected resent = collect(layer, 40);
        ASSERT_EQ(resent.ranges.size(), 1U);
        EXPECT_EQ(resent.ranges.front(), second.ranges.front()) << "只有判丢的那段回来，且偏移不变";
        EXPECT_EQ(payloadTextOf(firstFrameOf<QuicStreamFrame>(resent.frames)), secondText);
        EXPECT_TRUE(resent.ranges.front().isFinal);
    }

    /**
     * @brief 已经确认过的区间再报一次判丢：不该把送出去的字节重新排队
     */
    TEST(QuicStreamLayer, IgnoresLossReportsForAlreadyAcknowledgedRanges)
    {
        QuicStreamLayer layer(makeEstablishedLayer());
        EXPECT_EQ(layer.writeStreamData(0x03, bytesOf("abcdef"), true), 6U);
        const Collected first = collect(layer, 1200);
        ASSERT_EQ(first.ranges.size(), 1U);

        layer.onSendRangesAcknowledged(first.ranges);
        layer.onSendRangesLost(first.ranges);
        EXPECT_FALSE(collect(layer, 1200).hasFrames) << "确认过的段被判丢复活，对端会看到重复字节";
    }

    /**
     * @brief 消费掉一半窗口才抬一次额度，避免每次读都补一帧（§2.2）
     */
    TEST(QuicStreamLayer, RaisesReceiveWindowAtHalfConsumed)
    {
        // 流级 64、连接级 4096，好让流级的 MAX_STREAM_DATA 先于连接级发生
        QuicStreamLayer layer(makeParameters(4096, 64, 64, 64, 4, 4));
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, 0, std::vector<std::uint8_t>(32, 'a'))).has_value());
        EXPECT_EQ(drainDeliveries(layer, 0x00), std::string(32, 'a'));

        layer.releaseReceiveWindow(0x00, 16);
        EXPECT_FALSE(collect(layer, 1200).hasFrames) << "还剩一半，不该抬";

        layer.releaseReceiveWindow(0x00, 16);
        const Collected                           collected = collect(layer, 1200);
        const std::vector<QuicMaxStreamDataFrame> updates   = framesOfType<QuicMaxStreamDataFrame>(collected.frames);
        ASSERT_EQ(updates.size(), 1U);
        EXPECT_EQ(updates.front().streamId, 0x00U);
        EXPECT_EQ(updates.front().maximumStreamData, 96U) << "抬到消费点 + 初始窗口";
    }

    /**
     * @brief 连接级与流级各自记账，一次消费可以两条都欠着
     */
    TEST(QuicStreamLayer, RaisesBothWindowLevelsTogether)
    {
        QuicStreamLayer layer(makeParameters(64, 64, 64, 64, 4, 4));
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, 0, std::vector<std::uint8_t>(64, 'a'))).has_value());
        drainDeliveries(layer, 0x00);
        layer.releaseReceiveWindow(0x00, 32);

        const Collected collected = collect(layer, 1200);
        EXPECT_EQ(framesOfType<QuicMaxDataFrame>(collected.frames).size(), 1U);
        EXPECT_EQ(framesOfType<QuicMaxStreamDataFrame>(collected.frames).size(), 1U);
        EXPECT_FALSE(layer.hasOutgoingFrames());
    }

    /**
     * @brief 对端用掉一半流数就补一条 MAX_STREAMS，否则它会卡在 0x04 上（§4.6）
     */
    TEST(QuicStreamLayer, RefreshesAdvertisedStreamCount)
    {
        QuicStreamLayer layer(makeParameters(4096, 1024, 1024, 1024, 2, 0));
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, 0, bytesOf("a"))).has_value());
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x04, 0, bytesOf("b"))).has_value());

        const Collected                        collected = collect(layer, 1200);
        const std::vector<QuicMaxStreamsFrame> updates   = framesOfType<QuicMaxStreamsFrame>(collected.frames);
        ASSERT_EQ(updates.size(), 1U);
        EXPECT_FALSE(updates.front().isUnidirectional) << "单向流一条没给，也就没有单向的上限可续";
        EXPECT_EQ(updates.front().maximumStreams, 4U) << "2 条用满，按初始值再给一轮";
    }

    /**
     * @brief 本端双向流只收响应，不占对端的流数配额：给对端的 MAX_STREAMS 不该因此抬高（§4.6）
     * @details 流数上限数的是「对端已发起多少条流」。本端请求流的入站记录只为收响应而建，算进去
     *          就等于把本端的请求数记成对端已用流数，本端开两条请求就会向对端宣告一个虚高的上限。
     *          后半段用对端自己新建的流做正向对照：那条路径仍要照常续额。
     */
    TEST(QuicStreamLayer, DoesNotRaiseAdvertisedStreamCountForLocallyInitiatedStreams)
    {
        QuicStreamLayer layer(makeLocalParameters());
        layer.adoptPeerParameters(makePeerParameters());

        const std::vector<std::uint8_t> response = bytesOf("ok");
        for (int index = 0; index < 2; ++index)
        {
            const auto opened = layer.openBidirectionalStream();
            ASSERT_HAS_VALUE(opened);
            ASSERT_TRUE(layer.onStreamFrame(makeStreamFrame(*opened, 0, response)).has_value()) << "对端在已开出的请求流上回数据被当成了违规";
        }
        while (layer.hasDeliveries())
        {
            static_cast<void>(layer.takeDelivery());
        }
        EXPECT_TRUE(framesOfType<QuicMaxStreamsFrame>(collect(layer, 1200).frames).empty()) << "本端请求流被记成了对端已用流数，上限被白白抬高";
        EXPECT_FALSE(layer.hasOutgoingFrames());

        // 正向对照：对端新建两条双向流，用满本端宣告的 4 条的一半，仍要续出 6 条的上限
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, 0, response)).has_value());
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x04, 0, response)).has_value());
        const std::vector<QuicMaxStreamsFrame> updates = framesOfType<QuicMaxStreamsFrame>(collect(layer, 1200).frames);
        ASSERT_EQ(updates.size(), 1U);
        EXPECT_FALSE(updates.front().isUnidirectional);
        EXPECT_EQ(updates.front().maximumStreams, 6U) << "只按对端发起的两条流续额，本端那两条不该算进去";
    }

    /**
     * @brief 复位打断入站流：缓存作废、迟到数据丢弃，连接级额度不退
     */
    TEST(QuicStreamLayer, AbortsIncomingStreamOnReset)
    {
        QuicStreamLayer layer(makeLocalParameters());
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, 0, bytesOf("abc"))).has_value());
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, 8, bytesOf("ijkl"))).has_value());
        EXPECT_EQ(drainDeliveries(layer, 0x00), "abc");

        QuicResetStreamFrame reset;
        reset.streamId             = 0x00;
        reset.applicationErrorCode = 0x100;
        reset.finalSize            = 12;
        EXPECT_TRUE(layer.onResetStreamFrame(reset).has_value());
        ASSERT_TRUE(layer.hasAbortedStreams());
        const std::optional<QuicAbortedStream> aborted = layer.takeAbortedStream();
        ASSERT_HAS_VALUE(aborted);
        EXPECT_EQ(aborted->streamId, 0x00U);
        // 对端给的那个码必须原样交上去：h3 那边「服务端没做任何处理就拒了这条请求」只认它（RFC 9114 §7）
        EXPECT_EQ(aborted->applicationErrorCode, 0x100U) << "复位帧里的应用层错误码被丢掉了";
        EXPECT_TRUE(aborted->isResetByPeer) << "RESET_STREAM 与 STOP_SENDING 是两种形状，混成一句上层就分不出是谁不再发";

        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, 4, bytesOf("defg"))).has_value());
        EXPECT_FALSE(layer.hasDeliveries());
    }

    /**
     * @brief 复位长度与已知收尾、或与已交付部分不符，都是 FINAL_SIZE_ERROR（§4.5）
     */
    TEST(QuicStreamLayer, RejectsInconsistentResetFinalSize)
    {
        QuicStreamLayer layer(makeLocalParameters());
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, 0, bytesOf("abc"), true)).has_value());
        QuicResetStreamFrame reset;
        reset.streamId  = 0x00;
        reset.finalSize = 2;
        EXPECT_EQ(violationCodeOf(layer.onResetStreamFrame(reset)), 0x06U);
    }

    /**
     * @brief 单向流的方向搞错就是 STREAM_STATE_ERROR（§4.5、§4.6）
     */
    TEST(QuicStreamLayer, RejectsStateErrorsOnOneWayStreams)
    {
        QuicStreamLayer      layer(makeEstablishedLayer());
        QuicResetStreamFrame reset;
        reset.streamId = 0x03;
        EXPECT_EQ(violationCodeOf(layer.onResetStreamFrame(reset)), 0x05U) << "本端发起的单向流没有可对端复位的东西";

        QuicMaxStreamDataFrame maxStreamData;
        maxStreamData.streamId          = 0x02;
        maxStreamData.maximumStreamData = 100;
        EXPECT_EQ(violationCodeOf(layer.onMaxStreamDataFrame(maxStreamData)), 0x05U) << "对端发起的单向流本端不能发";

        QuicStopSendingFrame stopSending;
        stopSending.streamId = 0x02;
        EXPECT_EQ(violationCodeOf(layer.onStopSendingFrame(stopSending)), 0x05U) << "本端在这条流上本来就不发数据";
    }

    /**
     * @brief 本端从未创建的流上收到额度是 STREAM_STATE_ERROR（§19.10）
     * @details 放行并凭空建条目等于把记账表交给对端撑大：每帧十几个字节换一条常驻记录，
     *          而且这类条目既发不了 FIN 也叫不了停，永远等不到结清
     */
    TEST(QuicStreamLayer, RejectsMaxStreamDataForLocallyInitiatedStreamItNeverOpened)
    {
        QuicStreamLayer        layer(makeEstablishedLayer());
        QuicMaxStreamDataFrame maxStreamData;
        maxStreamData.maximumStreamData = 4096;

        maxStreamData.streamId = 0x01; // 本端发起的双向流，本端从没开过
        EXPECT_EQ(violationCodeOf(layer.onMaxStreamDataFrame(maxStreamData)), 0x05U) << "未创建的本端双向流上收额度该判状态冲突";
        maxStreamData.streamId = 0x03; // 本端发起的单向流，同样从没开过
        EXPECT_EQ(violationCodeOf(layer.onMaxStreamDataFrame(maxStreamData)), 0x05U) << "未创建的本端单向流上收额度该判状态冲突";
        EXPECT_EQ(layer.trackedStreamCount(), 0U) << "从未创建的流不该被凭空建出条目";
    }

    /**
     * @brief 对端发起的双向流超出本端宣告的流数上限时，额度帧判 STREAM_LIMIT_ERROR（§4.6）
     */
    TEST(QuicStreamLayer, RejectsMaxStreamDataForPeerStreamBeyondAdvertisedLimit)
    {
        QuicStreamLayer        layer(makeEstablishedLayer());
        QuicMaxStreamDataFrame maxStreamData;
        maxStreamData.streamId          = 0x10; // 对端发起的双向流里第 4 号（0 起），本端只宣告了 4 条
        maxStreamData.maximumStreamData = 4096;
        EXPECT_EQ(violationCodeOf(layer.onMaxStreamDataFrame(maxStreamData)), 0x04U) << "越过流数上限的额度帧该判 STREAM_LIMIT_ERROR";
        EXPECT_EQ(layer.trackedStreamCount(), 0U) << "越界的流号不该被建出条目";
    }

    /**
     * @brief 正对照：上限之内、对端发起的双向流收到额度即算开流，抬过的窗口随后用得上（§3.1）
     */
    TEST(QuicStreamLayer, AcceptsMaxStreamDataThatOpensPeerBidirectionalStreamWithinLimit)
    {
        QuicStreamLayer        layer(makeEstablishedLayer());
        QuicMaxStreamDataFrame maxStreamData;
        maxStreamData.streamId          = 0x00;
        maxStreamData.maximumStreamData = 3000;
        EXPECT_TRUE(layer.onMaxStreamDataFrame(maxStreamData).has_value());

        // 初始窗口只有 2048：写得进 2500 就说明那笔额度真的落在了这条流上
        const std::vector<std::uint8_t> payload(2500, 'x');
        EXPECT_EQ(layer.writeStreamData(0x00, payload, false), payload.size());
    }

    /**
     * @brief 本端从未创建的流上收到停发是 STREAM_STATE_ERROR（§19.5）
     * @details 放行不只是凭空建条目：叫停的处置是回一条收尾长度为 0 的 RESET_STREAM，
     *          等于替一条从没存在过的流编造终局信号发给对端
     */
    TEST(QuicStreamLayer, RejectsStopSendingForLocallyInitiatedStreamItNeverOpened)
    {
        QuicStreamLayer      layer(makeEstablishedLayer());
        QuicStopSendingFrame stopSending;
        stopSending.applicationErrorCode = 0x010b;

        stopSending.streamId = 0x01; // 本端发起的双向流，本端从没开过
        EXPECT_EQ(violationCodeOf(layer.onStopSendingFrame(stopSending)), 0x05U) << "未创建的本端双向流上收停发该判状态冲突";
        stopSending.streamId = 0x03; // 本端发起的单向流，同样从没开过
        EXPECT_EQ(violationCodeOf(layer.onStopSendingFrame(stopSending)), 0x05U) << "未创建的本端单向流上收停发该判状态冲突";
        EXPECT_EQ(layer.trackedStreamCount(), 0U) << "从未创建的流不该被凭空建出条目";
        EXPECT_FALSE(layer.hasOutgoingFrames()) << "幽灵流不该编出收尾长度为 0 的 RESET_STREAM";
    }

    /**
     * @brief 停发越过本端宣告的流数上限时判 STREAM_LIMIT_ERROR（§4.6）
     */
    TEST(QuicStreamLayer, RejectsStopSendingForPeerStreamBeyondAdvertisedLimit)
    {
        QuicStreamLayer      layer(makeEstablishedLayer());
        QuicStopSendingFrame stopSending;
        stopSending.streamId             = 0x10; // 对端发起的双向流里第 4 号（0 起），本端只宣告了 4 条
        stopSending.applicationErrorCode = 0x010b;
        EXPECT_EQ(violationCodeOf(layer.onStopSendingFrame(stopSending)), 0x04U) << "越过流数上限的停发该判 STREAM_LIMIT_ERROR";
        EXPECT_EQ(layer.trackedStreamCount(), 0U) << "越界的流号不该被建出条目";
    }

    /**
     * @brief 复位越过本端宣告的流数上限时判 STREAM_LIMIT_ERROR（§4.6），上限之内的未知流仍按忽略处理
     */
    TEST(QuicStreamLayer, RejectsResetStreamForPeerStreamBeyondAdvertisedLimit)
    {
        QuicStreamLayer      layer(makeEstablishedLayer());
        QuicResetStreamFrame reset;
        reset.finalSize = 8;

        reset.streamId = 0x10; // 对端发起的双向流，超出宣告的 4 条
        EXPECT_EQ(violationCodeOf(layer.onResetStreamFrame(reset)), 0x04U) << "越过双向流数上限的复位该判 STREAM_LIMIT_ERROR";
        reset.streamId = 0x0a; // 对端发起的单向流里第 2 号（0 起），超出宣告的 2 条
        EXPECT_EQ(violationCodeOf(layer.onResetStreamFrame(reset)), 0x04U) << "越过单向流数上限的复位该判 STREAM_LIMIT_ERROR";

        reset.streamId = 0x08; // 上限之内的未知流：没有账要作废，忽略即可（既有口径）
        EXPECT_TRUE(layer.onResetStreamFrame(reset).has_value()) << "上限之内的未知流复位不该被判错";
        EXPECT_EQ(layer.trackedStreamCount(), 0U);
    }

    /**
     * @brief 还没建流的入站流被复位：没有账要作废，忽略即可
     */
    TEST(QuicStreamLayer, IgnoresResetForUnknownStream)
    {
        QuicStreamLayer      layer(makeLocalParameters());
        QuicResetStreamFrame reset;
        reset.streamId  = 0x08;
        reset.finalSize = 100;
        EXPECT_TRUE(layer.onResetStreamFrame(reset).has_value());
        EXPECT_FALSE(layer.hasAbortedStreams());
    }

    /**
     * @brief STOP_SENDING 叫停本端的发送：待发队列作废，之后的写入也不收
     * @details 旧断言「叫停之后本端没有任何东西要发」按 §3.5 是错的：被叫停的一方必须回一条
     *          RESET_STREAM 交代收尾，否则对端永远等不到那条流的终局信号
     */
    TEST(QuicStreamLayer, DropsPendingDataOnStopSending)
    {
        QuicStreamLayer layer(makeEstablishedLayer());
        EXPECT_EQ(layer.writeStreamData(0x03, bytesOf("abcdef"), false), 6U);
        EXPECT_TRUE(layer.hasOutgoingFrames());

        QuicStopSendingFrame stopSending;
        stopSending.streamId             = 0x03;
        stopSending.applicationErrorCode = 0x200;
        EXPECT_TRUE(layer.onStopSendingFrame(stopSending).has_value());
        const std::optional<QuicAbortedStream> aborted = layer.takeAbortedStream();
        ASSERT_HAS_VALUE(aborted);
        EXPECT_EQ(aborted->streamId, 0x03U);
        EXPECT_FALSE(aborted->isResetByPeer) << "叫停说的是「对端不再收」，报成复位会让上层以为对端保证过什么";
        const Collected collected = collect(layer, 1200);
        EXPECT_TRUE(framesOfType<QuicStreamFrame>(collected.frames).empty()) << "叫停之后不再排数据帧";
        EXPECT_EQ(framesOfType<QuicResetStreamFrame>(collected.frames).size(), 1U);
        EXPECT_EQ(layer.writeStreamData(0x03, bytesOf("ghi"), false), 0U) << "叫停之后不再收写";
    }

    /**
     * @brief 收尾之后不能重复写，零长非 FIN 的写也不进队列
     */
    TEST(QuicStreamLayer, RefusesWritesAfterFinalAndEmptyWrites)
    {
        QuicStreamLayer layer(makeEstablishedLayer());
        EXPECT_EQ(layer.writeStreamData(0x03, bytesOf("abc"), true), 3U);
        EXPECT_EQ(layer.writeStreamData(0x03, bytesOf("def"), false), 0U);
        EXPECT_TRUE(layer.hasOutgoingFrames());

        QuicStreamLayer fresh(makeEstablishedLayer());
        EXPECT_EQ(fresh.writeStreamData(0x03, std::vector<std::uint8_t>{}, false), 0U);
        EXPECT_FALSE(fresh.hasOutgoingFrames()) << "空写不该留下一条永远发不出去队列项";
    }

    /**
     * @brief 任何预算下编出来的字节数都不超出预算，含窗口更新与数据帧混排的那一包
     */
    TEST(QuicStreamLayer, NeverExceedsByteBudget)
    {
        // 窗口只有 64：消费掉一半就会同时欠下一条 MAX_DATA 与一条 MAX_STREAM_DATA
        QuicStreamLayer layer(makeParameters(64, 64, 64, 64, 4, 4));
        layer.adoptPeerParameters(makeParameters(65536, 65536, 65536, 65536, 4, 4));
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, 0, std::vector<std::uint8_t>(32, 'a'))).has_value());
        drainDeliveries(layer, 0x00);
        layer.releaseReceiveWindow(0x00, 32);
        EXPECT_TRUE(layer.hasOutgoingFrames());
        // 待发量要大于整轮预算之和：否则扫到大预算时队列早空了，超一档的长度域就看不出来
        EXPECT_EQ(layer.writeStreamData(0x03, std::vector<std::uint8_t>(80000, 'b'), false), 80000U);

        for (std::size_t budget = 1; budget <= 400; ++budget)
        {
            const Collected collected = collect(layer, budget);
            EXPECT_LE(collected.frames.size(), budget) << "预算 " << budget << " 字节，实际编出 " << collected.frames.size();
            EXPECT_TRUE(layer.hasOutgoingFrames()) << "预算扫到 " << budget << " 时待发已被清空，后面的轮次是空转";
        }
    }

    /**
     * @brief 本端放弃一条流的发送侧：作废待发与在途，编一条 RESET_STREAM 出去（§4.5、§13.3）
     * @details 收尾长度按「已上线的字节」算，不是上层写过的总数——报一个对端没见过的偏移，
     *          它按越界处理就会把整条连接判死
     */
    TEST(QuicStreamLayer, EmitsResetStreamWhenLocalSendIsAbandoned)
    {
        QuicStreamLayer layer(makeEstablishedLayer());
        EXPECT_EQ(layer.writeStreamData(0x01, bytesOf("abcde"), false), 5U);
        const Collected sent = collect(layer, 1200);
        ASSERT_EQ(framesOfType<QuicStreamFrame>(sent.frames).size(), 1U) << "用例前提：5 字节先上线";

        layer.resetStreamSending(0x01, 0x010b);
        EXPECT_TRUE(layer.hasOutgoingFrames());
        const Collected                         aborted = collect(layer, 1200);
        const std::vector<QuicResetStreamFrame> resets  = framesOfType<QuicResetStreamFrame>(aborted.frames);
        ASSERT_EQ(resets.size(), 1U);
        EXPECT_EQ(resets.front().streamId, 0x01U);
        EXPECT_EQ(resets.front().applicationErrorCode, 0x010bU);
        EXPECT_EQ(resets.front().finalSize, 5U);
        EXPECT_TRUE(framesOfType<QuicStreamFrame>(aborted.frames).empty()) << "作废之后不该再排数据帧";
        ASSERT_EQ(aborted.announcements.size(), 1U);
        EXPECT_TRUE(aborted.announcements.front().isResetStream);
        EXPECT_EQ(layer.writeStreamData(0x01, bytesOf("fgh"), false), 0U) << "复位之后不再收写";
    }

    /**
     * @brief 判丢的在途数据不重发：那一侧的收尾交给 RESET_STREAM 交代（§3.5）
     */
    TEST(QuicStreamLayer, DoesNotRetransmitDataAfterLocalReset)
    {
        QuicStreamLayer layer(makeEstablishedLayer());
        EXPECT_EQ(layer.writeStreamData(0x01, bytesOf("hello"), false), 5U);
        const Collected sent = collect(layer, 1200);
        ASSERT_EQ(sent.ranges.size(), 1U);

        layer.resetStreamSending(0x01, 0x010b);
        layer.onSendRangesLost(sent.ranges);
        const Collected afterLoss = collect(layer, 1200);
        EXPECT_TRUE(framesOfType<QuicStreamFrame>(afterLoss.frames).empty()) << "判丢的段不该排回待发";
        EXPECT_EQ(framesOfType<QuicResetStreamFrame>(afterLoss.frames).size(), 1U);
    }

    /**
     * @brief 宣告在途不重发、判丢补发同一份、确认之后落定（§13.3「发到被确认为止」且内容不许变）
     */
    TEST(QuicStreamLayer, RetransmitsResetStreamOnlyWhileUnacknowledged)
    {
        QuicStreamLayer layer(makeEstablishedLayer());
        layer.resetStreamSending(0x01, 0x010b);

        const Collected first = collect(layer, 1200);
        ASSERT_EQ(first.announcements.size(), 1U);
        EXPECT_FALSE(collect(layer, 1200).hasFrames) << "在途期间不重复发同一份宣告";
        EXPECT_FALSE(layer.hasOutgoingFrames()) << "在途的宣告不该把出包循环吊住";

        layer.onStreamAnnouncementsLost(first.announcements);
        const std::vector<QuicResetStreamFrame> resent = framesOfType<QuicResetStreamFrame>(collect(layer, 1200).frames);
        ASSERT_EQ(resent.size(), 1U);
        EXPECT_EQ(resent.front().applicationErrorCode, 0x010bU);
        EXPECT_EQ(resent.front().finalSize, 0U) << "补发的内容必须与第一份一致";

        const Collected second = collect(layer, 1200);
        layer.onStreamAnnouncementsAcknowledged(second.announcements);
        EXPECT_FALSE(layer.hasOutgoingFrames()) << "已确认的宣告这辈子不再发第二遍";
        EXPECT_FALSE(collect(layer, 1200).hasFrames);
    }

    /**
     * @brief FIN 已经上线之后不再复位：那种情况对端迟早收齐，补 RESET 是自相矛盾
     */
    TEST(QuicStreamLayer, SkipsResetOnceFinalMarkerIsSent)
    {
        QuicStreamLayer layer(makeEstablishedLayer());
        EXPECT_EQ(layer.writeStreamData(0x01, bytesOf("abc"), true), 3U);
        static_cast<void>(collect(layer, 1200));

        layer.resetStreamSending(0x01, 0x010b);
        EXPECT_TRUE(framesOfType<QuicResetStreamFrame>(collect(layer, 1200).frames).empty());
    }

    /**
     * @brief FIN 还排在队列里（上层已交出收尾、尚未上线）时也不复位：抢一份 RESET 会把收尾字节作废
     * @details h3 侧「先把 413 完整交出去、再请对端停发」正依赖这一点：那时 FIN 通常还没上线
     */
    TEST(QuicStreamLayer, SkipsResetWhenFinalIsQueuedButNotSent)
    {
        QuicStreamLayer layer(makeEstablishedLayer());
        EXPECT_EQ(layer.writeStreamData(0x01, bytesOf("abc"), true), 3U);

        layer.resetStreamSending(0x01, 0x010b);
        const Collected collected = collect(layer, 1200);
        EXPECT_TRUE(framesOfType<QuicResetStreamFrame>(collected.frames).empty()) << "不该抢出一份 RESET";
        EXPECT_EQ(framesOfType<QuicStreamFrame>(collected.frames).size(), 1U) << "排队中的收尾字节要照发";
    }

    /**
     * @brief 收到 STOP_SENDING 就要回一条 RESET_STREAM，错误码照抄（§3.5 的 MUST）
     * @details 只作废队列不作废发送侧的话，对端会一直等那条流的收尾信号；本端被叫停之后
     *          不可能再发 FIN，所以收尾只能由 RESET_STREAM 给出
     */
    TEST(QuicStreamLayer, AnswersStopSendingWithResetStream)
    {
        QuicStreamLayer layer(makeEstablishedLayer());
        EXPECT_EQ(layer.writeStreamData(0x01, bytesOf("hello"), false), 5U);
        static_cast<void>(collect(layer, 1200));

        QuicStopSendingFrame stopSending;
        stopSending.streamId             = 0x01;
        stopSending.applicationErrorCode = 0x010b;
        EXPECT_TRUE(layer.onStopSendingFrame(stopSending).has_value());

        const std::vector<QuicResetStreamFrame> resets = framesOfType<QuicResetStreamFrame>(collect(layer, 1200).frames);
        ASSERT_EQ(resets.size(), 1U);
        EXPECT_EQ(resets.front().applicationErrorCode, 0x010bU) << "错误码照抄对端的停发请求";
        EXPECT_EQ(resets.front().finalSize, 5U);
    }

    /**
     * @brief 请对端停发：编一条 STOP_SENDING，对端复位之后就不必再发（§3.5）
     */
    TEST(QuicStreamLayer, EmitsStopSendingForIncomingStreamUntilItIsTerminal)
    {
        QuicStreamLayer layer(makeEstablishedLayer());
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, 0, bytesOf("abc"))).has_value());
        layer.stopStreamReceiving(0x00, 0x010b);

        const Collected                         collected = collect(layer, 1200);
        const std::vector<QuicStopSendingFrame> stops     = framesOfType<QuicStopSendingFrame>(collected.frames);
        ASSERT_EQ(stops.size(), 1U);
        EXPECT_EQ(stops.front().streamId, 0x00U);
        EXPECT_EQ(stops.front().applicationErrorCode, 0x010bU);
        ASSERT_EQ(collected.announcements.size(), 1U);
        EXPECT_FALSE(collected.announcements.front().isResetStream);

        QuicResetStreamFrame reset;
        reset.streamId  = 0x00;
        reset.finalSize = 3;
        EXPECT_TRUE(layer.onResetStreamFrame(reset).has_value());
        // 让那条宣告重新变成待发：若它没被撤下，这一轮就会把一帧多余的 STOP_SENDING 发出去
        layer.onStreamAnnouncementsLost(collected.announcements);
        EXPECT_TRUE(framesOfType<QuicStopSendingFrame>(collect(layer, 1200).frames).empty()) << "对端已复位，停发请求不再必要";
    }

    /**
     * @brief 本端没有入站记账的流不必请它停发：那种流上对端本来就不发字节
     */
    TEST(QuicStreamLayer, IgnoresStopRequestForStreamWithoutIncomingState)
    {
        QuicStreamLayer layer(makeEstablishedLayer());
        layer.stopStreamReceiving(0x03, 0x010b);
        layer.stopStreamReceiving(0x08, 0x010b);
        EXPECT_FALSE(layer.hasOutgoingFrames());
        EXPECT_FALSE(collect(layer, 1200).hasFrames);
    }

    /**
     * @brief 预算装不下一帧宣告时，它得留在待发里等下一包（§13.3 不能丢信号）
     */
    TEST(QuicStreamLayer, KeepsAbortAnnouncementPendingWhenBudgetIsTooSmall)
    {
        QuicStreamLayer layer(makeEstablishedLayer());
        layer.resetStreamSending(0x01, 0x010b);
        // 一条 RESET_STREAM 至少五字节：三字节预算必须整帧退回
        EXPECT_FALSE(collect(layer, 3).hasFrames);
        EXPECT_TRUE(layer.hasOutgoingFrames()) << "被挤掉的宣告不能当成已经发过";
        EXPECT_EQ(framesOfType<QuicResetStreamFrame>(collect(layer, 1200).frames).size(), 1U);
    }

    namespace
    {
        /// 对端发起的第 n 条双向流的流号（同类每隔 4 一条，§2.1）
        std::uint64_t peerBidirectionalStreamIdOf(const std::size_t index)
        {
            return static_cast<std::uint64_t>(index) * 4U;
        }

        /**
         * @brief 走完整一条「请求收齐、响应发完并被确认」的往返
         * @details 三件事按上层的真实顺序做：交付完正文、把额度还回来、把响应的 FIN 编出去并确认。
         *          回收判据要的就是这三件都齐，缺一件都不该摘
         * @param layer 被测流层
         * @param requestIndex 这是第几条对端双向流
         * @param requestByteCount 请求正文长度
         */
        void runCompletedRequestRoundTrip(QuicStreamLayer &layer, const std::size_t requestIndex, const std::size_t requestByteCount)
        {
            const std::uint64_t             streamId = peerBidirectionalStreamIdOf(requestIndex);
            const std::vector<std::uint8_t> request(requestByteCount, 'r');
            EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(streamId, 0, request, true)).has_value());
            while (layer.hasDeliveries())
            {
                static_cast<void>(layer.takeDelivery());
            }
            layer.releaseReceiveWindow(streamId, requestByteCount);

            const std::vector<std::uint8_t> response = bytesOf("ok");
            static_cast<void>(layer.writeStreamData(streamId, response, true));
            // 第一轮编帧把 FIN 排进包里，确认之后才谈得上「本端发完且对端收到了」
            const Collected firstRound = collect(layer, 1200);
            layer.onSendRangesAcknowledged(firstRound.ranges);
            layer.onStreamAnnouncementsAcknowledged(firstRound.announcements);
            // 第二轮编帧顺路做回收：此刻两侧都无事可做
            static_cast<void>(collect(layer, 1200));
        }
    } // namespace

    /**
     * @brief 入站侧先结清并被摘掉，不许挡住同一条流的响应：收与发各记一条作废边界
     * @details 服务端的真实顺序就是「读完请求 → 隔几拍才写响应」，中间那几拍会把入站记录摘掉。
     *          若两侧共用一条边界，响应写进来就会被当成「往已作废的流上写」而一分不收
     */
    TEST(QuicStreamLayer, RetiredReceiveSideDoesNotBlockTheResponse)
    {
        QuicStreamLayer                 layer(makeEstablishedLayer());
        const std::vector<std::uint8_t> request = bytesOf("payload");
        ASSERT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, 0, request, true)).has_value());
        while (layer.hasDeliveries())
        {
            static_cast<void>(layer.takeDelivery());
        }
        // 上层读完了正文：入站侧就此结清，下面这轮编帧会把它摘掉
        layer.releaseReceiveWindow(0x00, request.size());
        static_cast<void>(collect(layer, 1200));
        EXPECT_EQ(layer.trackedStreamCount(), 0U) << "入站侧没被摘掉，这条用例就没走到「先收口」那一面";

        // 响应这才开始写：出站记录是新建的，不该被入站侧那条边界挡掉
        EXPECT_EQ(layer.writeStreamData(0x00, bytesOf("done"), true), 4U) << "入站侧已作废被当成了整条流已作废";
        const Collected responded = collect(layer, 1200);
        EXPECT_FALSE(responded.ranges.empty()) << "响应没有编进包里";
        EXPECT_EQ(layer.trackedStreamCount(), 1U) << "响应还在途，出站记录必须留着";

        layer.onSendRangesAcknowledged(responded.ranges);
        static_cast<void>(collect(layer, 1200));
        EXPECT_EQ(layer.trackedStreamCount(), 0U) << "响应确认后两侧都该不再记账";
    }

    /**
     * @brief 两侧都收口、额度也还清的对端流要被忘掉，别让两张表随做过的请求数一直长
     * @details 一条 HTTP/3 请求就是一条双向流：入站记请求、出站记响应。此前这两条记录一辈子不摘，
     *          单连接的账与每包编帧的扫描长度都按请求总数线性涨
     */
    TEST(QuicStreamLayer, ForgetsPeerStreamsOnceBothSidesAreSettled)
    {
        QuicStreamLayer layer(makeEstablishedLayer());

        runCompletedRequestRoundTrip(layer, 0, 8);
        EXPECT_EQ(layer.trackedStreamCount(), 0U) << "一次完整的往返之后两侧记录都该摘掉";
        EXPECT_FALSE(layer.hasOutgoingFrames());
    }

    /**
     * @brief 连着跑一百条请求，被记着的流数不随请求数增长
     * @details 单条往返的断言容易放过「只摘一侧」这类退化，这里看总量：不回收的话读数是 200
     */
    TEST(QuicStreamLayer, KeepsStreamTableBoundedAcrossManyRequests)
    {
        QuicStreamLayer layer(makeLocalParameters());
        layer.adoptPeerParameters(makePeerParameters());

        constexpr std::size_t requestCount = 100;
        for (std::size_t requestIndex = 0; requestIndex < requestCount; ++requestIndex)
        {
            runCompletedRequestRoundTrip(layer, requestIndex, 16);
        }
        EXPECT_EQ(layer.trackedStreamCount(), 0U) << "每条请求都留下记录，连接越长账越大";
    }

    /**
     * @brief 摘掉的流再收到迟到帧不判错、也不重新记一份；上层往它写数据一律拒收
     * @details 摘记录之后本层就没了「这条流收过多少」的凭据：把它当新流会带着全新的额度，
     *          对端合法的重传当场被误判成 FLOW_CONTROL_ERROR（§4.5），连接的账也会被重复推进
     */
    TEST(QuicStreamLayer, IgnoresLateFramesForRetiredPeerStream)
    {
        QuicStreamLayer layer(makeEstablishedLayer());
        runCompletedRequestRoundTrip(layer, 0, 8);
        ASSERT_EQ(layer.trackedStreamCount(), 0U) << "没摘掉就测不到迟到帧这一路";

        // 与请求正文等长的一次重复投递：偏移 0、带 FIN
        const std::vector<std::uint8_t> replay(8, 'r');
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(peerBidirectionalStreamIdOf(0), 0, replay, true)).has_value()) << "已收口的流上迟到帧被当成了违规";
        // 越界的一段同样忽略：本层已不记得收尾长度，判错的成本是把好连接杀掉
        const std::vector<std::uint8_t> beyond(64, 'x');
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(peerBidirectionalStreamIdOf(0), 8, beyond, true)).has_value());
        // 对端的 STOP_SENDING 也不该把这条流又激活：凭空回一条收尾长度为 0 的 RESET_STREAM 会误导对端
        QuicStopSendingFrame stopSending;
        stopSending.streamId             = peerBidirectionalStreamIdOf(0);
        stopSending.applicationErrorCode = 0x010b;
        EXPECT_TRUE(layer.onStopSendingFrame(stopSending).has_value());
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(peerBidirectionalStreamIdOf(1), 0, replay, true)).has_value()) << "回收不该挡住真正的新流";

        EXPECT_EQ(layer.trackedStreamCount(), 1U) << "迟到帧与停发都不该留下记账，只有新流的那条入站记录该在";
        EXPECT_FALSE(layer.hasAbortedStreams()) << "被忽略的停发不该又排给上层一条已作废的流";
    }

    /**
     * @brief 收与发两侧各自判定要不要摘：另一侧没收口不得拖住这一侧，反之也不得提前摘
     * @details 判据被放松就会造出真缺陷——额度没还清就摘入站记录，上层随后报回来的字节会连同额度
     *          一起被丢掉，连接级窗口就此不再前进（对端永久等不到 MAX_DATA）
     */
    TEST(QuicStreamLayer, KeepsTheUnsettledSideOfAStream)
    {
        // 其一：响应的 FIN 已发完并确认（出站可摘），但正文的额度上层还没报回来（入站必须留）
        QuicStreamLayer                 unpaidWindow(makeEstablishedLayer());
        const std::vector<std::uint8_t> request = bytesOf("payload");
        ASSERT_TRUE(unpaidWindow.onStreamFrame(makeStreamFrame(0x00, 0, request, true)).has_value());
        while (unpaidWindow.hasDeliveries())
        {
            static_cast<void>(unpaidWindow.takeDelivery());
        }
        static_cast<void>(unpaidWindow.writeStreamData(0x00, bytesOf("ok"), true));
        const Collected unpaidRound = collect(unpaidWindow, 1200);
        unpaidWindow.onSendRangesAcknowledged(unpaidRound.ranges);
        static_cast<void>(collect(unpaidWindow, 1200));
        EXPECT_EQ(unpaidWindow.trackedStreamCount(), 1U) << "出站侧该摘，入站侧要留：只剩入站这一条";

        // 补上那份额度，下一轮编帧就该把它也摘掉
        unpaidWindow.releaseReceiveWindow(0x00, request.size());
        static_cast<void>(collect(unpaidWindow, 1200));
        EXPECT_EQ(unpaidWindow.trackedStreamCount(), 0U) << "额度还清之后入站记录没有留下的理由";

        // 其二：入站已结清，响应却还整段挂在待发队列里
        QuicStreamLayer unsent(makeEstablishedLayer());
        ASSERT_TRUE(unsent.onStreamFrame(makeStreamFrame(0x00, 0, request, true)).has_value());
        while (unsent.hasDeliveries())
        {
            static_cast<void>(unsent.takeDelivery());
        }
        unsent.releaseReceiveWindow(0x00, request.size());
        static_cast<void>(unsent.writeStreamData(0x00, bytesOf("ok"), true));
        EXPECT_TRUE(unsent.hasOutgoingFrames()) << "正文还没上线，这条流明明还有事";
        static_cast<void>(collect(unsent, 1200));
        // 这一轮编帧把正文排进包里但未确认：入站侧结清可摘，出站侧还有未确认的在途账
        EXPECT_EQ(unsent.trackedStreamCount(), 1U) << "还没确认的正文不该被当成已收口";
    }

    /**
     * @brief 判丢会把 FIN 退回未收尾，出站记录不得被摘；重发确认之后才摘
     * @details 确认与判丢是两条相反的路：只按「曾上线过」摘记录，重发就找不到归属了
     */
    TEST(QuicStreamLayer, KeepsStreamWhoseFinalSegmentWasLost)
    {
        QuicStreamLayer                 layer(makeEstablishedLayer());
        const std::vector<std::uint8_t> request = bytesOf("payload");
        ASSERT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, 0, request, true)).has_value());
        while (layer.hasDeliveries())
        {
            static_cast<void>(layer.takeDelivery());
        }
        layer.releaseReceiveWindow(0x00, request.size());
        static_cast<void>(layer.writeStreamData(0x00, bytesOf("ok"), true));
        const Collected round = collect(layer, 1200);
        ASSERT_FALSE(round.ranges.empty()) << "这一包没带上响应正文，用例就没走到判丢";

        layer.onSendRangesLost(round.ranges);
        const Collected resent = collect(layer, 1200);
        EXPECT_FALSE(resent.ranges.empty()) << "判丢之后没有重发，用例就没测到「留着是为了重发」";
        // 这一轮里入站侧已结清被摘掉，出站侧带着未确认的在途账必须留着
        EXPECT_EQ(layer.trackedStreamCount(), 1U) << "还要重发的出站记录不该被摘掉";

        layer.onSendRangesAcknowledged(resent.ranges);
        static_cast<void>(collect(layer, 1200));
        EXPECT_EQ(layer.trackedStreamCount(), 0U) << "重发确认后仍不摘，就等于没修";
    }

    /**
     * @brief 交付队列在「取一个、再塞一个」交错之后仍严格按先入先出交出，一项不丢也不重
     * @details 交付队列现在自己管读位置、读到过半才回收前面那段；摘除点正是最容易丢项或错序的地方，
     *          所以要用足够多的项把几次回收跑出来，而不是只测一条交付
     */
    TEST(QuicStreamLayer, DeliversInOrderAcrossInterleavedPushAndTake)
    {
        QuicStreamLayer       layer(makeEstablishedLayer());
        constexpr std::size_t firstBatchCount  = 40;
        constexpr std::size_t interleavedCount = 20;

        for (std::size_t index = 0; index < firstBatchCount; ++index)
        {
            const std::vector<std::uint8_t> oneByte{static_cast<std::uint8_t>(index)};
            ASSERT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, index, oneByte)).has_value()) << "第 " << index << " 段没被收下";
        }

        std::size_t expectedNextByte = 0;
        for (std::size_t index = 0; index < interleavedCount; ++index)
        {
            const std::optional<QuicStreamDelivery> delivery = layer.takeDelivery();
            ASSERT_HAS_VALUE(delivery) << "交错第 " << index << " 次取交付就取空了";
            ASSERT_FALSE(delivery->bytes.empty());
            EXPECT_EQ(delivery->bytes.front(), expectedNextByte++) << "交错取到的顺序不对";

            const std::vector<std::uint8_t> oneByte{static_cast<std::uint8_t>(firstBatchCount + index)};
            ASSERT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, firstBatchCount + index, oneByte)).has_value());
        }

        // 有界轮询：游标一旦错乱，交付队列会永远取不空，用例应当红而不是挂住
        for (std::size_t drainIndex = 0; drainIndex < firstBatchCount + interleavedCount && layer.hasDeliveries(); ++drainIndex)
        {
            const std::optional<QuicStreamDelivery> delivery = layer.takeDelivery();
            if (!delivery.has_value())
            {
                break;
            }
            ASSERT_FALSE(delivery->bytes.empty());
            EXPECT_EQ(delivery->bytes.front(), expectedNextByte++) << "收尾取到的顺序不对或漏了项";
        }
        EXPECT_EQ(expectedNextByte, firstBatchCount + interleavedCount) << "有交付没被取走，或被重复取走";
        EXPECT_FALSE(layer.hasDeliveries()) << "取完不该还剩着队列非空";
    }

    namespace
    {
        /**
         * @brief 把一条对端双向流推到「交付过一段、随后被对端复位」的状态
         * @details 复位时乱序缓存里还压着一段不连续的尾部：那段再也不会交付，上层也就永远不会为它
         *          报回额度
         * @param layer 被测流层
         * @param streamId 目标流号
         * @param deliveredByteCount 连续送达、已交给上层的字节数
         * @param bufferedByteCount 压在乱序缓存里的尾部字节数（与已送达段之间留 3 字节空洞）
         * @return std::size_t 上层能为这条流报回来的字节数，即已送达的那一段
         */
        std::size_t feedStreamUpToPeerReset(QuicStreamLayer &layer, const std::uint64_t streamId, const std::size_t deliveredByteCount, const std::size_t bufferedByteCount)
        {
            const std::vector<std::uint8_t> delivered(deliveredByteCount, 'd');
            EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(streamId, 0, delivered)).has_value());
            const std::uint64_t             bufferedOffset = deliveredByteCount + 3U;
            const std::vector<std::uint8_t> buffered(bufferedByteCount, 'b');
            EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(streamId, bufferedOffset, buffered)).has_value());
            while (layer.hasDeliveries())
            {
                static_cast<void>(layer.takeDelivery());
            }

            QuicResetStreamFrame reset;
            reset.streamId             = streamId;
            reset.applicationErrorCode = 0x010c;
            reset.finalSize            = bufferedOffset + bufferedByteCount;
            EXPECT_TRUE(layer.onResetStreamFrame(reset).has_value());
            return deliveredByteCount;
        }

        /**
         * @brief 本端往一条对端流写半截响应，随后被对端用 STOP_SENDING 叫停
         * @param layer 被测流层
         * @param streamId 目标流号
         */
        void stopOurSendSideOn(QuicStreamLayer &layer, const std::uint64_t streamId)
        {
            static_cast<void>(layer.writeStreamData(streamId, bytesOf("part"), false));
            QuicStopSendingFrame stopSending;
            stopSending.streamId             = streamId;
            stopSending.applicationErrorCode = 0x010b;
            EXPECT_TRUE(layer.onStopSendingFrame(stopSending).has_value());
        }
    } // namespace

    /**
     * @brief 被对端复位的入站流也要能被摘掉：客户端中途取消不该留下永久记账
     * @details 复位不置 isFinished，只按「收齐并交付完」判就会把这条记录留一辈子。改认
     *          「报回来的 + 作废的 == 见过的最大偏移」之后，缓存里那段不连续的尾部不再挡路
     */
    TEST(QuicStreamLayer, ForgetsIncomingStreamThatPeerReset)
    {
        QuicStreamLayer   layer(makeEstablishedLayer());
        const std::size_t delivered = feedStreamUpToPeerReset(layer, 0x00, 5, 4);
        ASSERT_TRUE(layer.hasAbortedStreams()) << "复位没排给上层，用例就没走到被打断这一路";

        layer.releaseReceiveWindow(0x00, delivered);
        static_cast<void>(collect(layer, 1200));
        EXPECT_EQ(layer.trackedStreamCount(), 0U) << "作废的那段挡住了结清判定";

        // 摘掉之后迟到的一段与重复的复位都不该把它又激活
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(0x00, 0, std::vector<std::uint8_t>(12, 'x'), true)).has_value());
        QuicResetStreamFrame again;
        again.streamId  = 0x00;
        again.finalSize = 12;
        EXPECT_TRUE(layer.onResetStreamFrame(again).has_value());
        EXPECT_EQ(layer.trackedStreamCount(), 0U) << "已作废的流上重复的复位又记了一份账";
    }

    /**
     * @brief 复位不等于随手可摘：已交付的那一段还没报回额度时，入站记录必须留着
     * @details 摘早了，上层随后报回来的字节会连同额度一起被丢掉，连接级窗口就此停住
     */
    TEST(QuicStreamLayer, KeepsResetIncomingStreamUntilWindowIsReported)
    {
        QuicStreamLayer layer(makeEstablishedLayer());
        static_cast<void>(feedStreamUpToPeerReset(layer, 0x00, 5, 4));

        static_cast<void>(collect(layer, 1200));
        EXPECT_EQ(layer.trackedStreamCount(), 1U) << "作废量把未报回的额度一起算成了已结清";

        layer.releaseReceiveWindow(0x00, 3);
        static_cast<void>(collect(layer, 1200));
        EXPECT_EQ(layer.trackedStreamCount(), 1U) << "只报回一半也不该摘";

        layer.releaseReceiveWindow(0x00, 2);
        static_cast<void>(collect(layer, 1200));
        EXPECT_EQ(layer.trackedStreamCount(), 0U) << "凑齐了还不摘，就等于没修";
    }

    /**
     * @brief 被对端叫停的出站流，等本端的 RESET_STREAM 落定之后也要被摘掉
     * @details 客户端不再读响应是公网路上最常见的收场：只认「FIN 已确认」的话这类记录一辈子不摘
     */
    TEST(QuicStreamLayer, ForgetsOutgoingStreamOnceResetIsAcknowledged)
    {
        QuicStreamLayer layer(makeEstablishedLayer());
        stopOurSendSideOn(layer, 0x00);

        const Collected resetRound = collect(layer, 1200);
        ASSERT_EQ(framesOfType<QuicResetStreamFrame>(resetRound.frames).size(), 1U) << "叫停之后没编出 RESET_STREAM";
        ASSERT_EQ(resetRound.announcements.size(), 1U);

        // 宣告还在途：摘了记录，重发就找不到归属了
        static_cast<void>(collect(layer, 1200));
        EXPECT_EQ(layer.trackedStreamCount(), 1U) << "还没落定的 RESET_STREAM 不该被当成已收口";

        layer.onStreamAnnouncementsAcknowledged(resetRound.announcements);
        static_cast<void>(collect(layer, 1200));
        EXPECT_EQ(layer.trackedStreamCount(), 0U) << "复位确认后这条出站记录没有留下的理由";

        // 摘掉之后对端的迟到额度与又一次叫停都不该把它建回来
        QuicMaxStreamDataFrame maxStreamData;
        maxStreamData.streamId          = 0x00;
        maxStreamData.maximumStreamData = 4096;
        EXPECT_TRUE(layer.onMaxStreamDataFrame(maxStreamData).has_value());
        stopOurSendSideOn(layer, 0x00);
        EXPECT_EQ(layer.trackedStreamCount(), 0U) << "已作废的流出站侧被迟到帧激活了";
    }

    /**
     * @brief 连着跑五十条「以打断收场」的请求，被记着的流数不随请求数增长
     * @details 每条都同时走两个出口：请求流被对端复位、响应流被对端叫停。少摘任一侧，读数都会随
     *          轮次往上走
     */
    TEST(QuicStreamLayer, KeepsStreamTableBoundedAcrossAbortedRequests)
    {
        QuicStreamLayer       layer(makeEstablishedLayer());
        constexpr std::size_t requestCount = 50;
        for (std::size_t requestIndex = 0; requestIndex < requestCount; ++requestIndex)
        {
            const std::uint64_t streamId  = peerBidirectionalStreamIdOf(requestIndex);
            const std::size_t   delivered = feedStreamUpToPeerReset(layer, streamId, 5, 4);
            layer.releaseReceiveWindow(streamId, delivered);
            stopOurSendSideOn(layer, streamId);

            const Collected resetRound = collect(layer, 1200);
            layer.onStreamAnnouncementsAcknowledged(resetRound.announcements);
            static_cast<void>(collect(layer, 1200));
            ASSERT_EQ(layer.trackedStreamCount(), 0U) << "第 " << requestIndex << " 轮之后仍有记录没被摘掉";
        }
    }

    namespace
    {
        /**
         * @brief 把一条本端双向流的发送侧推到「带 FIN 的那段已确认」
         * @param layer 被测流层
         * @param streamId 目标流号
         */
        void finishLocalSendSide(QuicStreamLayer &layer, const std::uint64_t streamId)
        {
            const std::vector<std::uint8_t> request = bytesOf("request");
            EXPECT_EQ(layer.writeStreamData(streamId, request, true), request.size()) << "本端双向流的正文没被收下";
            const Collected sent = collect(layer, 1200);
            ASSERT_FALSE(sent.ranges.empty()) << "带 FIN 的那段没排进包里";
            layer.onSendRangesAcknowledged(sent.ranges);
        }

        /**
         * @brief 把对端在本端双向流上的响应收完、交付完并还清额度
         * @param layer 被测流层
         * @param streamId 目标流号
         * @param responseByteCount 响应长度
         */
        void receiveLocalResponse(QuicStreamLayer &layer, const std::uint64_t streamId, const std::size_t responseByteCount)
        {
            const std::vector<std::uint8_t> response(responseByteCount, 'p');
            EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(streamId, 0, response, true)).has_value()) << "对端回的数据被当成了违规";
            while (layer.hasDeliveries())
            {
                static_cast<void>(layer.takeDelivery());
            }
            layer.releaseReceiveWindow(streamId, responseByteCount);
        }
    } // namespace

    /**
     * @brief 本端发起的双向流两侧都结清后要被摘掉
     * @details 客户端每条请求都是一条本端发起的双向流：入站侧记响应、出站侧记请求。两侧都收口后
     *          若仍留着，长连接上的两张表就会按请求数一直长
     */
    TEST(QuicStreamLayer, ForgetsLocallyInitiatedBidirectionalStreamOnceSettled)
    {
        QuicStreamLayer layer(makeEstablishedLayer());
        const auto      opened = layer.openBidirectionalStream();
        ASSERT_HAS_VALUE(opened);
        const std::uint64_t streamId = *opened;

        finishLocalSendSide(layer, streamId);
        receiveLocalResponse(layer, streamId, 2);
        EXPECT_EQ(layer.trackedStreamCount(), 2U) << "回收还没发生，两侧记录都该在";

        static_cast<void>(collect(layer, 1200));
        EXPECT_EQ(layer.trackedStreamCount(), 0U) << "两侧都结清之后本端双向流的记录没有留下的理由";
    }

    /**
     * @brief 本端双向流乱序结清：后开的先摘、先开的后摘，边界最终折成连续前缀
     * @details 先结清的那个序号落在空洞里，只有前面那条也结清之后边界才能一次折过去；
     *          两次结清之间，已摘掉的流号靠空洞认出来，不许按新流建回去
     */
    TEST(QuicStreamLayer, RetiresLocallyInitiatedBidirectionalStreamsOutOfOrder)
    {
        QuicStreamLayer layer(makeLocalParameters(), QuicConnectionRole::Client);
        layer.adoptPeerParameters(makePeerParameters());
        const auto first  = layer.openBidirectionalStream();
        const auto second = layer.openBidirectionalStream();
        ASSERT_HAS_VALUE(first);
        ASSERT_HAS_VALUE(second);
        const std::uint64_t firstId  = *first;
        const std::uint64_t secondId = *second;
        EXPECT_EQ(firstId, 0x00U);
        EXPECT_EQ(secondId, 0x04U);

        // 后开的 0x04 先发完并确认：这一轮编帧会把它的出站记录摘掉
        finishLocalSendSide(layer, secondId);
        static_cast<void>(collect(layer, 1200));
        EXPECT_EQ(layer.trackedStreamCount(), 1U) << "0x04 的发送侧该摘，0x00 的出站记录还在";

        // 发送侧已作废不影响对端继续回数据：这是本端双向流与本端单向流的分界
        receiveLocalResponse(layer, secondId, 2);
        EXPECT_EQ(layer.trackedStreamCount(), 2U) << "0x04 的入站记录该建出来，0x00 的出站记录还没结清";
        static_cast<void>(collect(layer, 1200));
        EXPECT_EQ(layer.trackedStreamCount(), 1U) << "0x04 两侧都结清该摘，0x00 还在";

        // 0x04 已不在表里：迟到段要靠空洞认出来，不能按新流建回去
        const std::vector<std::uint8_t> replay = bytesOf("late");
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(secondId, 1, replay)).has_value()) << "空洞里的迟到帧被当成了违规";
        EXPECT_EQ(layer.trackedStreamCount(), 1U) << "迟到帧把已摘掉的 0x04 又建了回来";

        finishLocalSendSide(layer, firstId);
        receiveLocalResponse(layer, firstId, 2);
        static_cast<void>(collect(layer, 1200));
        EXPECT_EQ(layer.trackedStreamCount(), 0U) << "两条流都结清之后记录该清空";

        // 边界已折到 2：先开的与后开的两条迟到段都认得出
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(firstId, 0, replay)).has_value());
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(secondId, 0, replay)).has_value());
        EXPECT_EQ(layer.trackedStreamCount(), 0U) << "边界之下与空洞里的流号都不该被重新记账";
        EXPECT_FALSE(layer.hasOutgoingFrames()) << "迟到帧不该留下待发的额度或宣告";
    }

    /**
     * @brief 本端双向流摘掉之后，迟到的 STREAM、额度与停发都不许把它建回来，也不许报错
     * @details 摘记录之后本层就没了这条流收过多少的凭据：按新流建一份会带着全新的额度，
     *          对端合法的重传当场被误判成 FLOW_CONTROL_ERROR（§4.5）
     */
    TEST(QuicStreamLayer, IgnoresLateFramesForRetiredLocalBidirectionalStream)
    {
        QuicStreamLayer layer(makeEstablishedLayer());
        const auto      opened = layer.openBidirectionalStream();
        ASSERT_HAS_VALUE(opened);
        const std::uint64_t streamId = *opened;

        finishLocalSendSide(layer, streamId);
        receiveLocalResponse(layer, streamId, 2);
        static_cast<void>(collect(layer, 1200));
        ASSERT_EQ(layer.trackedStreamCount(), 0U) << "没摘掉就测不到迟到帧这一路";

        const std::vector<std::uint8_t> late = bytesOf("xy");
        EXPECT_TRUE(layer.onStreamFrame(makeStreamFrame(streamId, 2, late)).has_value()) << "已结清的本端双向流上迟到帧被当成了违规";
        QuicMaxStreamDataFrame maxStreamData;
        maxStreamData.streamId          = streamId;
        maxStreamData.maximumStreamData = 4096;
        EXPECT_TRUE(layer.onMaxStreamDataFrame(maxStreamData).has_value()) << "迟到的额度不该被判错";
        QuicStopSendingFrame stopSending;
        stopSending.streamId             = streamId;
        stopSending.applicationErrorCode = 0x010b;
        EXPECT_TRUE(layer.onStopSendingFrame(stopSending).has_value()) << "迟到的停发不该被判错";

        EXPECT_EQ(layer.trackedStreamCount(), 0U) << "迟到帧又给已结清的流建了一份记录";
        EXPECT_FALSE(layer.hasAbortedStreams()) << "已发完的流不该因为迟到停发又排给上层";
        EXPECT_FALSE(layer.hasOutgoingFrames()) << "迟到帧不该留下待发的 RESET_STREAM 或额度";
        EXPECT_EQ(layer.writeStreamData(streamId, late, false), 0U) << "上游再往已结清的流写数据该被拒收";
        layer.resetStreamSending(streamId, 0x010b);
        EXPECT_EQ(layer.trackedStreamCount(), 0U) << "复位一个已结清的流不该把记录建回来";
        EXPECT_FALSE(layer.hasOutgoingFrames()) << "复位一个已结清的流不该编出 RESET_STREAM";
    }

    /**
     * @brief 对照：本端单向控制流即使发完并确认也要留在表里
     * @details 控制流与 QPACK 流各一条，数量与连接寿命无关；摘掉它反而会让后续写入无处落账
     */
    TEST(QuicStreamLayer, KeepsLocallyInitiatedUnidirectionalControlStream)
    {
        QuicStreamLayer layer(makeEstablishedLayer());
        const auto      opened = layer.openUnidirectionalStream();
        ASSERT_HAS_VALUE(opened);
        const std::uint64_t streamId = *opened;

        const std::vector<std::uint8_t> control = bytesOf("ctrl");
        EXPECT_EQ(layer.writeStreamData(streamId, control, true), control.size());
        const Collected sent = collect(layer, 1200);
        ASSERT_FALSE(sent.ranges.empty()) << "控制流的数据没排进包里";
        layer.onSendRangesAcknowledged(sent.ranges);
        static_cast<void>(collect(layer, 1200));
        EXPECT_EQ(layer.trackedStreamCount(), 1U) << "本端单向流是常驻记录，不该被回收";
    }

    /**
     * @brief 被打断的流号也按先入先出交给上层，交错取放同样不丢项
     * @details 取号队列同样自己管读位置、读到过半才回收前面那段；这条走一串复位，把回收那条路反复跑
     *          出来，顺序错或漏一项都会在对照里露出来
     */
    TEST(QuicStreamLayer, AbortedStreamsComeOutInOrderAcrossInterleavedTakeAndPush)
    {
        QuicStreamLayer       layer(makeEstablishedLayer());
        constexpr std::size_t abortedStreamCount = 30;

        for (std::size_t index = 0; index < abortedStreamCount / 2; ++index)
        {
            static_cast<void>(feedStreamUpToPeerReset(layer, peerBidirectionalStreamIdOf(index), 3, 4));
        }

        std::size_t expectedNextIndex  = 0;
        std::size_t nextNewStreamIndex = abortedStreamCount / 2;
        // 有界轮询而不是 while(还有)：取放的游标一旦错乱，队列会永远取不空，用例应当红而不是挂住
        for (std::size_t takeIndex = 0; takeIndex < abortedStreamCount && layer.hasAbortedStreams(); ++takeIndex)
        {
            const std::optional<QuicAbortedStream> abortedStream = layer.takeAbortedStream();
            ASSERT_HAS_VALUE(abortedStream);
            EXPECT_EQ(abortedStream->streamId, peerBidirectionalStreamIdOf(expectedNextIndex)) << "取回的流号顺序不对";
            ++expectedNextIndex;
            // 取一个再塞一个新的：读位置因此反复过半，回收那条路才会被反复走到。塞的必须是还没用过
            // 的流号，否则这条队列里就会出现同一序号的两条记录，比对的是重复而不是顺序
            if (nextNewStreamIndex < abortedStreamCount)
            {
                static_cast<void>(feedStreamUpToPeerReset(layer, peerBidirectionalStreamIdOf(nextNewStreamIndex), 3, 4));
                ++nextNewStreamIndex;
            }
        }
        EXPECT_EQ(expectedNextIndex, abortedStreamCount) << "有一串被打断的流没被交给上层";
        EXPECT_FALSE(layer.hasAbortedStreams()) << "取完不该还剩着队列非空";
    }

    /**
     * @brief 钉住：MAX_STREAMS 只抬它那一类流的上限，且不增大的通告一律忽略（§4.6）
     * @details 单向与双向各记一本账：取错一档等于「对端抬双向流数」却让本端多开出单向流。
     *          原文还要求「通告过更小的上限没有效果」，因此这里既不许降级也不许报错。
     */
    TEST(QuicStreamLayer, MaxStreamsFramesApplyToTheirOwnStreamClass)
    {
        // 对端：双向 1 条、单向 1 条
        QuicStreamLayer layer(makeParameters(4096, 1024, 1024, 1024, 4, 4));
        layer.adoptPeerParameters(makeParameters(8192, 2048, 2048, 2048, 1, 1));

        // 本端（服务端）发起的流号：双向 1、5、9…，单向 3、7…（§2.1 的方向位）
        const std::vector<std::uint8_t> payload = bytesOf("x");
        EXPECT_EQ(layer.writeStreamData(1, payload, false), 1U) << "第一条双向流在对端额度内";
        EXPECT_EQ(layer.writeStreamData(5, payload, false), 0U) << "双向额度只有一条";
        ASSERT_TRUE(layer.openUnidirectionalStream().has_value()) << "第一条单向流在对端额度内";
        EXPECT_FALSE(layer.openUnidirectionalStream().has_value()) << "单向额度只有一条";

        QuicMaxStreamsFrame unidirectionalBoost;
        unidirectionalBoost.isUnidirectional = true;
        unidirectionalBoost.maximumStreams   = 3;
        ASSERT_TRUE(layer.onMaxStreamsFrame(unidirectionalBoost).has_value());

        // 单向抬到 3 条：能再开两条，且双向额度一条也没多——两条判据合起来才挡得住「取错一档」
        ASSERT_TRUE(layer.openUnidirectionalStream().has_value());
        ASSERT_TRUE(layer.openUnidirectionalStream().has_value());
        EXPECT_FALSE(layer.openUnidirectionalStream().has_value()) << "单向额度到 3 条为止";
        EXPECT_EQ(layer.writeStreamData(5, payload, false), 0U) << "单向的 MAX_STREAMS 不该动双向那本账";

        QuicMaxStreamsFrame bidirectionalBoost;
        bidirectionalBoost.isUnidirectional = false;
        bidirectionalBoost.maximumStreams   = 2;
        ASSERT_TRUE(layer.onMaxStreamsFrame(bidirectionalBoost).has_value());
        EXPECT_EQ(layer.writeStreamData(5, payload, false), 1U) << "双向抬到 2 条之后第二条流可写";

        // 不增大的通告按 §4.6 忽略：既不把额度收回，也不报错
        QuicMaxStreamsFrame shrink;
        shrink.isUnidirectional = false;
        shrink.maximumStreams   = 1;
        EXPECT_TRUE(layer.onMaxStreamsFrame(shrink).has_value());
        EXPECT_EQ(layer.writeStreamData(5, payload, false), 1U) << "已抬上去的双向额度不该被更小的通告收回去";
        EXPECT_FALSE(layer.openUnidirectionalStream().has_value()) << "双向的收缩也不该动单向那本账";
    }

    /**
     * @brief 钉住：超过 2^60 的流数上限以 FRAME_ENCODING_ERROR 收口，且原额度保持不变（§4.6）
     * @details 流号按「上限 * 4 + 首号」算，上限过界就会算出变长整数表达不了的流号（§16），
     *          所以规范把这条界定为 MUST；收下它等于让本端自己去发非法流号。
     */
    TEST(QuicStreamLayer, RejectsAbsurdStreamLimitsAndKeepsTheAdvertisedCredit)
    {
        QuicStreamLayer layer(makeParameters(4096, 1024, 1024, 1024, 4, 4));
        layer.adoptPeerParameters(makeParameters(8192, 2048, 2048, 2048, 4, 1));
        ASSERT_TRUE(layer.openUnidirectionalStream().has_value());
        EXPECT_FALSE(layer.openUnidirectionalStream().has_value()) << "起点：单向只有一条";

        QuicMaxStreamsFrame absurd;
        absurd.isUnidirectional = true;
        absurd.maximumStreams   = (std::uint64_t{1} << 60) + 1;
        const auto rejected     = layer.onMaxStreamsFrame(absurd);
        ASSERT_FALSE(rejected.has_value());
        EXPECT_EQ(rejected.error().errorCode, 0x07) << "0x07 即 FRAME_ENCODING_ERROR（§4.6 的 MUST）";
        EXPECT_NE(rejected.error().reasonPhrase.find("2^60"), std::string::npos) << rejected.error().reasonPhrase;
        EXPECT_FALSE(layer.openUnidirectionalStream().has_value()) << "被拒的通告不该把额度抬上去";

        // 恰好 2^60 是允许的上界：收下它，之后的正常通告也照常处理
        QuicMaxStreamsFrame boundary;
        boundary.isUnidirectional = true;
        boundary.maximumStreams   = std::uint64_t{1} << 60;
        EXPECT_TRUE(layer.onMaxStreamsFrame(boundary).has_value()) << "2^60 本身合法";
        EXPECT_TRUE(layer.openUnidirectionalStream().has_value()) << "边界之内就该把额度抬起来";
    }
} // namespace AsynGyanis::Net
