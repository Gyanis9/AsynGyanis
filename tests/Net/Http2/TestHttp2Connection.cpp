// TestHttp2Connection.cpp —— HTTP/2 连接层状态机（RFC 9113 §3.4/§4/§5/§6/§8.1）的单元测试
//
// 覆盖六块：
//   1) 前奏与 SETTINGS 协商：24 字节前奏的分段喂入与不匹配判错、初始 SETTINGS 的六个字段逐项对照、
//      首个帧必须是 SETTINGS、ACK 只能匹配一次、非法参数取值（§6.5.2）；
//   2) 头块拼接与请求语义：CONTINUATION 续帧、中间插帧判错、伪头齐全/顺序/重复/未知、连接特定头、
//      头名大写与非 token 字符、CONNECT 的例外规则（§8.3–§8.3.1、§8.5）；
//   3) 流状态与并发：奇数且严格递增的流号、并发上限回 REFUSED_STREAM、RST 与双向 END_STREAM 两种终止
//      各自的「忽略 / 判错」处置、GOAWAY 之后拒收新流（§5.1、§5.1.1、§5.1.2、§6.8）；
//   4) 响应发送：:status 排在最前（编码字节里对应静态表索引 8）、DATA 末片带 END_STREAM、
//      按对端 MAX_FRAME_SIZE 分片；发送入口按结论区分「该流已被对端取消/终止」与「连接不可用」；
//   5) 发送方向流控：窗口不足不出帧、WINDOW_UPDATE 与 SETTINGS_INITIAL_WINDOW_SIZE 续发、
//      连接级与流级窗口取小、窗口溢出判 FLOW_CONTROL_ERROR（§5.2、§6.9）；
//   6) 契约面：失败入口不写字节、错误出参可操作、逐字节喂入与一次性喂入结果一致；
//   7) 握手期状态：SETTINGS 待 ACK 可查询（含发帧时刻）、failConnection() 按指定错误码收口。
// 请求方向的头部字节有一部分直接取自规范：RFC 7541 C.3.1/C.4.1 的两个请求头块 dump 用作「黄金字节」，
// 其余请求头块由用例按静态表索引手工拼出（片段与取值都标了出处）。用例不起网络、不依赖外部服务。
//
// 逐项对照：帧类型与标志常量、静态表索引均取自 RFC 9113 §6 与 RFC 7541 Appendix A。

#include "Net/Http2/Http2ClientConnection.h"
#include "Net/Http2/Http2Connection.h"

#include "NetTestSupport.h"

#include "Http2TestSupport.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace AsynGyanis::Net
{
    namespace
    {
        /**
         * @brief 由字节序列拼出二进制文本（定义见 NetTestSupport.h）
         */
        using AsynGyanis::Net::TestSupport::makeBytes;

        /**
         * @brief 把 32 位无符号数按大端写成 4 字节（定义见 NetTestSupport.h）
         */
        using AsynGyanis::Net::TestSupport::makeBigEndian32;

        /**
         * @brief 手拼 9 字节帧头
         * @details 未定义帧类型（不属于 RFC 9113 §6）的帧只能这样构造：编码器按契约拒绝产出它们。
         * @param payloadLength 负载长度
         * @param typeValue 帧类型取值
         * @param flags 标志位
         * @param streamId 流号字段
         * @return std::string 9 字节帧头
         */
        std::string makeFrameHeaderBytes(const std::uint32_t payloadLength, const unsigned char typeValue, const unsigned char flags, const std::uint32_t streamId)
        {
            std::string header;
            header.push_back(static_cast<char>((payloadLength >> 16) & 0xFFU));
            header.push_back(static_cast<char>((payloadLength >> 8) & 0xFFU));
            header.push_back(static_cast<char>(payloadLength & 0xFFU));
            header.push_back(static_cast<char>(typeValue));
            header.push_back(static_cast<char>(flags));
            for (int shiftBitCount = 24; shiftBitCount >= 0; shiftBitCount -= 8)
            {
                header.push_back(static_cast<char>((streamId >> shiftBitCount) & 0xFFU));
            }
            return header;
        }

        /**
         * @brief 用编码器拼出一帧（定义见 Http2TestSupport.h）
         */
        using AsynGyanis::Net::TestSupport::makeFrame;

        /**
         * @brief 取一个具名 SETTINGS 参数
         * @param identifier 参数标识
         * @param value 参数取值
         * @return Http2Setting 参数项
         */
        Http2Setting namedSetting(const Http2SettingIdentifier identifier, const std::uint32_t value)
        {
            return Http2Setting{.identifier = static_cast<std::uint16_t>(identifier), .value = value};
        }

        /**
         * @brief 拼一个 SETTINGS 帧（不带 ACK）
         * @param parameters 参数列表，按给定顺序写出
         * @return std::string 完整帧字节
         */
        std::string makeSettingsFrame(const std::vector<Http2Setting> &parameters)
        {
            Http2SettingsPayload payload;
            payload.parameters = parameters;
            return encodeHttp2SettingsFrame(payload);
        }

        /**
         * @brief 拼一个空的 SETTINGS ACK 帧（定义见 Http2TestSupport.h）
         */
        using AsynGyanis::Net::TestSupport::makeSettingsAckFrame;

        /**
         * @brief 编一个索引字段表示（定义见 Http2TestSupport.h）
         */
        using AsynGyanis::Net::TestSupport::hpackIndexedField;

        /**
         * @brief 编一个字面量字段表示（定义见 Http2TestSupport.h）
         */
        using AsynGyanis::Net::TestSupport::hpackLiteralField;

        /**
         * @brief 编一个「带增量索引的字面量」，名字与值都是字面量（RFC 7541 §6.2.1 的名字索引 0）
         * @param name 头名（原样写出，用例靠它构造非法名）
         * @param value 头值
         * @return std::string 编码结果
         */
        std::string hpackLiteralField(const std::string_view name, const std::string_view value)
        {
            std::string bytes = encodeHpackInteger(0, 6, 0x40);
            appendHpackString(bytes, name);
            appendHpackString(bytes, value);
            return bytes;
        }

        /**
         * @brief 拼一个合法的最小 GET 请求头块
         * @details 索引取自 RFC 7541 Appendix A：2 是 :method: GET、6 是 :scheme: http、4 是 :path: /、
         *          1 是只带名字的 :authority（值只能由字面量给出）。
         * @return std::string 头块字节
         */
        std::string makeMinimalGetRequestBlock()
        {
            std::string headerBlock;
            headerBlock += hpackIndexedField(2);
            headerBlock += hpackIndexedField(6);
            headerBlock += hpackIndexedField(4);
            headerBlock += hpackLiteralField(1, "example.com");
            return headerBlock;
        }

        /**
         * @brief 拼一个不带 END_STREAM 的 POST 请求头块（用于造出还在等正文的流）
         * @return std::string 头块字节
         */
        std::string makePostRequestBlock()
        {
            std::string headerBlock;
            headerBlock += hpackLiteralField(2, "POST");
            headerBlock += hpackIndexedField(6);
            headerBlock += hpackLiteralField(4, "/upload");
            headerBlock += hpackLiteralField(1, "example.com");
            return headerBlock;
        }

        /**
         * @brief RFC 7541 C.3.1「First Request」的头块字节（未启用 Huffman）
         * @details 规范原文的 hex dump 是 8286 8441 0f77 7777 2e65 7861 6d70 6c65 2e63 6f6d，
         *          解出的头列表是 :method: GET、:scheme: http、:path: /、:authority: www.example.com。
         * @return std::string 头块字节
         */
        std::string makeRfc7541FirstRequestBlock()
        {
            return makeBytes({0x82, 0x86, 0x84, 0x41, 0x0f, 0x77, 0x77, 0x77, 0x2e, 0x65, 0x78, 0x61, 0x6d, 0x70, 0x6c, 0x65, 0x2e, 0x63, 0x6f, 0x6d});
        }

        /**
         * @brief RFC 7541 C.4.1「First Request」的头块字节（:authority 的值用 Huffman 编码）
         * @details 规范原文的 hex dump 是 8286 8441 8cf1 e3c2 e5f2 3a6b a0ab 90f4 ff：头列表与 C.3.1 相同，
         *          只有值 "www.example.com" 换成了 12 字节 Huffman 码。
         * @return std::string 头块字节
         */
        std::string makeRfc7541HuffmanFirstRequestBlock()
        {
            return makeBytes({0x82, 0x86, 0x84, 0x41, 0x8c, 0xf1, 0xe3, 0xc2, 0xe5, 0xf2, 0x3a, 0x6b, 0xa0, 0xab, 0x90, 0xf4, 0xff});
        }

        /**
         * @brief 把一段字节喂给连接状态机
         * @param connection 连接状态机
         * @param bytes 本次喂入的字节
         * @return Http2ConnectionFeedStatus 本次结论
         */
        Http2ConnectionFeedStatus feed(Http2Connection &connection, const std::string_view bytes)
        {
            return connection.feedBytes(bytes.data(), bytes.size());
        }

        /**
         * @brief 完成前奏与首个 SETTINGS，并取走服务端吐出的初始 SETTINGS 与 ACK
         * @details 握手是所有后续用例的前置。本函数只做「喂进去、取出来」并钉住「两个控制帧」，
         *          逐字段对照见 EmitsInitialSettingsAndAcknowledgementAfterThePreface。
         * @param connection 连接状态机
         * @param peerSettings 对端首个 SETTINGS 带的参数
         */
        void completeHandshake(Http2Connection &connection, const std::vector<Http2Setting> &peerSettings = {})
        {
            const std::string inputBytes = std::string(kHttp2ConnectionPreface) + makeSettingsFrame(peerSettings);
            EXPECT_EQ(feed(connection, inputBytes), Http2ConnectionFeedStatus::NeedMore);
            EXPECT_FALSE(connection.hasFailed()) << connection.errorMessage();
            EXPECT_EQ(connection.state(), Http2ConnectionState::Open) << connection.errorMessage();
            static_cast<void>(connection.takeOutgoingBytes());
        }

        /**
         * @brief 用帧解码器把一整串字节解成帧序列
         * @details 复用帧层解码器：服务端吐出的字节必须能被上一片的解码器原样解回来，这本身就是一条对照。
         * @param bytes 完整帧字节序列
         * @return std::vector<Http2Frame> 按顺序解出的帧
         */
        std::vector<Http2Frame> parseFrames(const std::string_view bytes)
        {
            Http2FrameDecoder       decoder;
            std::vector<Http2Frame> frames;
            std::size_t             offsetByteCount = 0;
            while (offsetByteCount < bytes.size())
            {
                const Http2FrameDecodeStatus status = decoder.parse(bytes.data() + offsetByteCount, bytes.size() - offsetByteCount);
                EXPECT_EQ(status, Http2FrameDecodeStatus::Frame) << "服务端吐出的字节解不出帧：" << decoder.errorMessage();
                if (status != Http2FrameDecodeStatus::Frame)
                {
                    break;
                }
                offsetByteCount += decoder.consumedByteCount();
                frames.push_back(decoder.takeFrame());
            }
            return frames;
        }

        /**
         * @brief 用一个新解码器解一段响应头块
         * @details 本端的 HpackEncoder 与对端解码器成对演进，用例里的「对端」就是这里的解码器实例。
         * @param headerBlock 头块字节
         * @return std::vector<HpackHeaderField> 解出的头列表
         */
        std::vector<HpackHeaderField> decodeResponseHeaderBlock(const std::string_view headerBlock)
        {
            HpackDecoder                  decoder;
            std::vector<HpackHeaderField> headerFields;
            EXPECT_TRUE(decoder.decode(headerBlock, headerFields)) << "响应头块解不开：" << decoder.errorMessage();
            return headerFields;
        }

        /**
         * @brief 在解码后的头列表里找一条头值（定义见 Http2TestSupport.h）
         */
        using AsynGyanis::Net::TestSupport::findHeaderValue;

        /**
         * @brief 取一段字节里出现的全部 RST_STREAM 帧
         * @param connection 连接状态机
         * @return std::vector<Http2Frame> RST_STREAM 帧列表
         */
        std::vector<Http2Frame> takeRstStreamFrames(Http2Connection &connection)
        {
            std::vector<Http2Frame> resetFrames;
            for (Http2Frame &frame: parseFrames(connection.takeOutgoingBytes()))
            {
                if (frame.header.type == Http2FrameType::RstStream)
                {
                    resetFrames.push_back(std::move(frame));
                }
            }
            return resetFrames;
        }

        /**
         * @brief 断言一段字节以 GOAWAY 收尾，并交出其中的错误码
         * @param bytes 服务端吐出的字节
         * @return Http2ErrorCode GOAWAY 里带的错误码；没有 GOAWAY 时用例已被记为失败
         */
        Http2ErrorCode takeGoAwayErrorCode(const std::string_view bytes)
        {
            const std::vector<Http2Frame> frames = parseFrames(bytes);
            EXPECT_FALSE(frames.empty()) << "连接级失败必须让对端看见（至少一个 GOAWAY）";
            if (frames.empty())
            {
                return Http2ErrorCode::NoError;
            }
            EXPECT_EQ(frames.back().header.type, Http2FrameType::GoAway) << "最后一个控制帧应当是 GOAWAY";
            Http2GoAwayPayload payload;
            std::string        errorText;
            EXPECT_TRUE(parseHttp2GoAwayPayload(frames.back(), payload, &errorText)) << errorText;
            return payload.errorCode;
        }

        /**
         * @brief 断言一次请求被流错误拒绝：连接还在、该流被 RST_STREAM、且没有交出请求
         * @param connection 连接状态机
         * @param streamId 被拒绝的流号
         * @return std::string 流级错误的中文原因
         */
        std::string expectStreamRejected(Http2Connection &connection, const std::uint32_t streamId)
        {
            EXPECT_FALSE(connection.hasFailed()) << "请求头不合规是流错误，连接应当继续：" << connection.errorMessage();
            EXPECT_EQ(connection.state(), Http2ConnectionState::Open);
            const std::vector<Http2Frame> resetFrames = takeRstStreamFrames(connection);
            EXPECT_EQ(resetFrames.size(), 1U) << "被拒绝的流应当收到一个 RST_STREAM";
            if (!resetFrames.empty())
            {
                EXPECT_EQ(resetFrames.front().header.streamId, streamId);
                Http2RstStreamPayload payload;
                std::string           errorText;
                EXPECT_TRUE(parseHttp2RstStreamPayload(resetFrames.front(), payload, &errorText)) << errorText;
                EXPECT_EQ(payload.errorCode, Http2ErrorCode::ProtocolError);
            }
            Http2StreamState streamState{};
            EXPECT_TRUE(connection.tryGetStreamState(streamId, streamState));
            EXPECT_EQ(streamState, Http2StreamState::Closed);
            EXPECT_FALSE(connection.lastStreamErrorMessage().empty()) << "流级错误必须留下可排查的中文原因";
            return connection.lastStreamErrorMessage();
        }

        /**
         * @brief 喂一帧并核对本端回敬的 RST_STREAM：恰好一枚、落在流 1 上、错误码是 STREAM_CLOSED
         * @param connection 目标连接
         * @param frameBytes 要喂的完整帧
         * @param frameDescription 这帧叫什么，只用来把失败信息指到具体那一帧
         * @return true 连接收下这帧并按流错误回了那一枚
         */
        bool feedsAndAnswersStreamClosed(Http2Connection &connection, const std::string &frameBytes, const std::string_view frameDescription)
        {
            if (feed(connection, frameBytes) != Http2ConnectionFeedStatus::NeedMore)
            {
                ADD_FAILURE() << frameDescription << " 之后连接应当收下它并继续（不判死整条连接）";
                return false;
            }
            const std::vector<Http2Frame> resetFrames = takeRstStreamFrames(connection);
            if (resetFrames.size() != 1U || resetFrames.front().header.streamId != 1U)
            {
                ADD_FAILURE() << frameDescription << " 之后本端应当只回敬一枚落在流 1 上的 RST_STREAM，实收 " << resetFrames.size() << " 枚";
                return false;
            }
            Http2RstStreamPayload payload;
            std::string           errorText;
            if (!parseHttp2RstStreamPayload(resetFrames.front(), payload, &errorText))
            {
                ADD_FAILURE() << frameDescription << " 的回帧不是合法的 RST_STREAM：" << errorText;
                return false;
            }
            EXPECT_EQ(payload.errorCode, Http2ErrorCode::StreamClosed) << frameDescription << " 的流错误码";
            return true;
        }
    } // namespace

    /**
     * @brief 钉住：前奏收齐后本端发出的初始 SETTINGS 逐字段等于配置默认值，对端 SETTINGS 被回 ACK
     */
    TEST(Http2Connection, EmitsInitialSettingsAndAcknowledgementAfterThePreface)
    {
        Http2Connection   connection;
        const std::string inputBytes = std::string(kHttp2ConnectionPreface) + makeSettingsFrame({namedSetting(Http2SettingIdentifier::HeaderTableSize, 8192)});
        EXPECT_EQ(feed(connection, inputBytes), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_FALSE(connection.hasFailed()) << connection.errorMessage();
        EXPECT_EQ(connection.state(), Http2ConnectionState::Open);
        EXPECT_EQ(connection.openStreamCount(), 0U);

        const std::vector<Http2Frame> frames = parseFrames(connection.takeOutgoingBytes());
        ASSERT_EQ(frames.size(), 2U) << "前奏之后本端应当只发初始 SETTINGS 与 ACK";
        EXPECT_EQ(frames[0].header.type, Http2FrameType::Settings);
        EXPECT_EQ(frames[0].header.flags, 0U);
        EXPECT_EQ(frames[0].header.streamId, 0U);

        Http2SettingsPayload initialSettings;
        std::string          errorText;
        ASSERT_TRUE(parseHttp2SettingsPayload(frames[0], initialSettings, &errorText)) << errorText;
        // 七项本端参数按 §6.5.2 的参数标识顺序逐项对照，取值来源是 Http2ConnectionConfiguration 的默认值
        const std::vector<std::pair<Http2SettingIdentifier, std::uint32_t>> expectedParameters = {
                {Http2SettingIdentifier::HeaderTableSize, static_cast<std::uint32_t>(kHpackDefaultDynamicTableSizeByteCount)},
                {Http2SettingIdentifier::EnablePush, 0U},
                {Http2SettingIdentifier::MaxConcurrentStreams, 100U},
                {Http2SettingIdentifier::InitialWindowSize, kHttp2InitialWindowSizeByteCount},
                {Http2SettingIdentifier::MaxFrameSize, kHttp2DefaultMaximumFrameSize},
                {Http2SettingIdentifier::MaxHeaderListSize, 64U * 1024U}, // 与 HttpParserLimits::maximumHeaderBlockLength 同档，两数相等的判据在下面那条用例
                {Http2SettingIdentifier::EnableConnectProtocol, 1U}};
        ASSERT_EQ(initialSettings.parameters.size(), expectedParameters.size());
        for (std::size_t index = 0; index < expectedParameters.size(); ++index)
        {
            EXPECT_EQ(initialSettings.parameters[index].identifier, static_cast<std::uint16_t>(expectedParameters[index].first)) << "初始 SETTINGS 第 " << index << " 项的标识不符";
            EXPECT_EQ(initialSettings.parameters[index].value, expectedParameters[index].second) << "初始 SETTINGS 第 " << index << " 项的取值不符";
        }

        // 对端 SETTINGS 的应答：ACK 置位、负载为空、流号为 0（§6.5.3）
        EXPECT_EQ(frames[1].header.type, Http2FrameType::Settings);
        EXPECT_EQ(frames[1].header.flags, kHttp2FlagAcknowledge);
        EXPECT_EQ(frames[1].header.streamId, 0U);
        EXPECT_TRUE(frames[1].payload.empty()) << "ACK 的负载必须为空（§6.5）";

        // 对端参数记账：HEADER_TABLE_SIZE 被记下来（它决定本端编码器动态表的上限）
        std::uint32_t peerSettingValue = 0;
        ASSERT_TRUE(connection.tryGetPeerSetting(Http2SettingIdentifier::HeaderTableSize, peerSettingValue));
        EXPECT_EQ(peerSettingValue, 8192U);
        EXPECT_FALSE(connection.tryGetPeerSetting(Http2SettingIdentifier::MaxFrameSize, peerSettingValue));
    }

    /**
     * @brief 钉住：前奏不满 24 字节时状态机只等待，一个字节都不发出
     */
    TEST(Http2Connection, WaitsForTheCompletePrefaceBeforeReplying)
    {
        Http2Connection   connection;
        const std::string preface(kHttp2ConnectionPreface);
        EXPECT_EQ(feed(connection, preface.substr(0, 23)), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_EQ(connection.state(), Http2ConnectionState::AwaitingPreface);
        EXPECT_TRUE(connection.takeOutgoingBytes().empty()) << "前奏没收齐之前不得发出任何字节";

        EXPECT_EQ(feed(connection, preface.substr(23)), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_EQ(connection.state(), Http2ConnectionState::AwaitingSettings);
        const std::vector<Http2Frame> frames = parseFrames(connection.takeOutgoingBytes());
        ASSERT_EQ(frames.size(), 1U);
        EXPECT_EQ(frames[0].header.type, Http2FrameType::Settings);
    }

    /**
     * @brief 钉住：前奏字节不匹配即判 PROTOCOL_ERROR，并以带同一错误码的 GOAWAY 收场
     */
    TEST(Http2Connection, RejectsPrefaceThatDivergesFromTheFixedBytes)
    {
        Http2Connection connection;
        EXPECT_EQ(feed(connection, "GET / HTTP/1.1\r\nHost: example.com\r\n"), Http2ConnectionFeedStatus::Failed);
        EXPECT_TRUE(connection.hasFailed());
        EXPECT_EQ(connection.state(), Http2ConnectionState::Failed);
        EXPECT_EQ(connection.errorCode(), Http2ErrorCode::ProtocolError);
        EXPECT_NE(connection.errorMessage().find("前奏"), std::string::npos) << connection.errorMessage();
        EXPECT_EQ(takeGoAwayErrorCode(connection.takeOutgoingBytes()), Http2ErrorCode::ProtocolError);

        // 失败态粘滞：随后的合法字节不再被解释，也不会把连接救回来
        EXPECT_EQ(feed(connection, std::string(kHttp2ConnectionPreface)), Http2ConnectionFeedStatus::Failed);
        EXPECT_EQ(connection.errorCode(), Http2ErrorCode::ProtocolError);
    }

    /**
     * @brief 钉住：前奏之后的第一个帧必须是 SETTINGS（§3.4），其它类型判 PROTOCOL_ERROR
     */
    TEST(Http2Connection, RejectsFirstFrameThatIsNotSettings)
    {
        Http2Connection   connection;
        const std::string inputBytes = std::string(kHttp2ConnectionPreface) + makeFrame(Http2FrameType::Ping, 0, 0, std::string(8, 'P'));
        EXPECT_EQ(feed(connection, inputBytes), Http2ConnectionFeedStatus::Failed);
        EXPECT_EQ(connection.errorCode(), Http2ErrorCode::ProtocolError);
        EXPECT_NE(connection.errorMessage().find("第一个帧"), std::string::npos) << connection.errorMessage();
        EXPECT_EQ(takeGoAwayErrorCode(connection.takeOutgoingBytes()), Http2ErrorCode::ProtocolError);

        // SETTINGS ACK 同样不算「客户端自己的 SETTINGS」：前奏里必须是它自己的那份参数
        Http2Connection ackFirst;
        EXPECT_EQ(feed(ackFirst, std::string(kHttp2ConnectionPreface) + makeSettingsAckFrame()), Http2ConnectionFeedStatus::Failed);
        EXPECT_EQ(ackFirst.errorCode(), Http2ErrorCode::ProtocolError);
        EXPECT_NE(ackFirst.errorMessage().find("SETTINGS"), std::string::npos) << ackFirst.errorMessage();
    }

    /**
     * @brief 钉住：对端的 SETTINGS ACK 只能匹配一次，多余的 ACK 判 PROTOCOL_ERROR
     */
    TEST(Http2Connection, RejectsSettingsAcknowledgementWithoutOutstandingSettings)
    {
        Http2Connection connection;
        completeHandshake(connection);

        // 首个 ACK 匹配本端刚发的初始 SETTINGS（§6.5.3）
        EXPECT_EQ(feed(connection, makeSettingsAckFrame()), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_FALSE(connection.hasFailed()) << connection.errorMessage();
        EXPECT_TRUE(connection.takeOutgoingBytes().empty()) << "ACK 的应答应当是静默的";

        // 已经没有待确认的 SETTINGS：再来一个 ACK 就是多余的
        EXPECT_EQ(feed(connection, makeSettingsAckFrame()), Http2ConnectionFeedStatus::Failed);
        EXPECT_EQ(connection.errorCode(), Http2ErrorCode::ProtocolError);
        EXPECT_NE(connection.errorMessage().find("ACK"), std::string::npos) << connection.errorMessage();
    }

    /**
     * @brief 钉住：SETTINGS 的非法取值按 §6.5.2 各自判错（ENABLE_PUSH/INITIAL_WINDOW_SIZE/MAX_FRAME_SIZE）
     */
    TEST(Http2Connection, RejectsIllegalSettingValues)
    {
        struct IllegalSettingSample
        {
            Http2Setting     setting;           ///< 对端发来的非法参数
            Http2ErrorCode   expectedErrorCode; ///< 期望的连接错误码
            std::string_view expectedText;      ///< 错误文案里必须出现的关键词
        };

        const std::vector<IllegalSettingSample> samples = {
                {namedSetting(Http2SettingIdentifier::EnablePush, 2U), Http2ErrorCode::ProtocolError, "ENABLE_PUSH"},
                {namedSetting(Http2SettingIdentifier::EnablePush, 0xFFFFFFFFU), Http2ErrorCode::ProtocolError, "ENABLE_PUSH"},
                {namedSetting(Http2SettingIdentifier::InitialWindowSize, 0x80000000U), Http2ErrorCode::FlowControlError, "INITIAL_WINDOW_SIZE"},
                {namedSetting(Http2SettingIdentifier::MaxFrameSize, 16383U), Http2ErrorCode::ProtocolError, "MAX_FRAME_SIZE"},
                {namedSetting(Http2SettingIdentifier::MaxFrameSize, 16777216U), Http2ErrorCode::ProtocolError, "MAX_FRAME_SIZE"}};

        for (std::size_t index = 0; index < samples.size(); ++index)
        {
            Http2Connection   connection;
            const std::string inputBytes = std::string(kHttp2ConnectionPreface) + makeSettingsFrame({samples[index].setting});
            EXPECT_EQ(feed(connection, inputBytes), Http2ConnectionFeedStatus::Failed) << "第 " << index << " 个样本本应判错";
            EXPECT_EQ(connection.errorCode(), samples[index].expectedErrorCode) << "第 " << index << " 个样本的错误码不符";
            EXPECT_NE(connection.errorMessage().find(samples[index].expectedText), std::string::npos) << "第 " << index << " 个样本的文案：" << connection.errorMessage();
            EXPECT_EQ(takeGoAwayErrorCode(connection.takeOutgoingBytes()), samples[index].expectedErrorCode) << "第 " << index << " 个样本的 GOAWAY 错误码与 errorCode() 不一致";
        }
    }

    /**
     * @brief 钉住：未知的 SETTINGS 参数标识按 §6.5.2 忽略，但要记进账本，且不影响 ACK
     */
    TEST(Http2Connection, IgnoresUnknownSettingIdentifiers)
    {
        Http2Connection   connection;
        const std::string inputBytes = std::string(kHttp2ConnectionPreface) +
                                       makeSettingsFrame({Http2Setting{.identifier = 0x99U, .value = 7U}, namedSetting(Http2SettingIdentifier::MaxFrameSize, 32768U)});
        EXPECT_EQ(feed(connection, inputBytes), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_FALSE(connection.hasFailed()) << connection.errorMessage();

        const std::vector<Http2Frame> frames = parseFrames(connection.takeOutgoingBytes());
        ASSERT_EQ(frames.size(), 2U) << "仍然只发初始 SETTINGS 与 ACK";
        EXPECT_EQ(frames[1].header.flags, kHttp2FlagAcknowledge);

        std::uint32_t peerSettingValue = 0;
        // 未定义标识也要记账：将来排查「对端用了哪些扩展」时只有账本这一处可看
        ASSERT_TRUE(connection.tryGetPeerSetting(static_cast<Http2SettingIdentifier>(0x99U), peerSettingValue));
        EXPECT_EQ(peerSettingValue, 7U);
        ASSERT_TRUE(connection.tryGetPeerSetting(Http2SettingIdentifier::MaxFrameSize, peerSettingValue));
        EXPECT_EQ(peerSettingValue, 32768U);
    }

    /**
     * @brief 钉住：RFC 7541 C.3.1 的请求头块（黄金字节）能解出四个伪头，END_STREAM 落在 HEADERS 上
     */
    TEST(Http2Connection, DeliversRequestFromRfc7541NonHuffmanSample)
    {
        Http2Connection connection;
        completeHandshake(connection);

        const std::string headersFrame = makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, makeRfc7541FirstRequestBlock());
        EXPECT_EQ(feed(connection, headersFrame), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_FALSE(connection.hasFailed()) << connection.errorMessage();

        const std::vector<Http2Request> requests = connection.takeRequests();
        ASSERT_EQ(requests.size(), 1U);
        EXPECT_EQ(requests[0].streamId, 1U);
        EXPECT_EQ(requests[0].method, "GET");
        EXPECT_EQ(requests[0].scheme, "http");
        EXPECT_EQ(requests[0].path, "/");
        EXPECT_EQ(requests[0].authority, "www.example.com");
        EXPECT_FALSE(requests[0].hasBody) << "END_STREAM 在 HEADERS 上：这是一个没有正文的请求";
        EXPECT_TRUE(requests[0].headerFields.empty()) << "这份样本里没有普通头部";
        EXPECT_EQ(connection.openStreamCount(), 1U);

        Http2StreamState streamState{};
        ASSERT_TRUE(connection.tryGetStreamState(1U, streamState));
        EXPECT_EQ(streamState, Http2StreamState::HalfClosedRemote);
        EXPECT_TRUE(connection.takeOutgoingBytes().empty()) << "合规请求不该引出任何控制帧";
    }

    /**
     * @brief 钉住：请求的普通头部按到达顺序原样留着，可重复头部不合并，伪头不混进来
     * @details 这份存储是接线层整块换给 HttpRequest 的那一份，顺序与重复在这里丢了就再也找不回来
     */
    TEST(Http2Connection, KeepsRegularHeaderFieldsInArrivalOrder)
    {
        Http2Connection connection;
        completeHandshake(connection);

        std::string headerBlock = makeMinimalGetRequestBlock();
        headerBlock += hpackLiteralField("x-multi", "a=1");
        headerBlock += hpackLiteralField("cookie", "sid=7");
        headerBlock += hpackLiteralField("x-multi", "b=2");
        const std::string headersFrame = makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, headerBlock);
        EXPECT_EQ(feed(connection, headersFrame), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_FALSE(connection.hasFailed()) << connection.errorMessage();

        const std::vector<Http2Request> requests = connection.takeRequests();
        ASSERT_EQ(requests.size(), 1U);
        const HttpHeaderFieldStore &headerFields = requests[0].headerFields;
        EXPECT_EQ(headerFields.values("x-multi"), (std::vector<std::string>{"a=1", "b=2"})) << "可重复头部被合并了：两条都该原样留着";
        EXPECT_EQ(headerFields.firstValueView("x-multi").value_or("<缺失>"), "a=1") << "按名取值应取到达顺序的第一条";
        EXPECT_FALSE(headerFields.contains(":path")) << "伪头不该进普通头部的存储，它们各自成字段";

        // 整表的顺序是接线层序列化与业务遍历的读法，单独核对成一条串：换错方向或漏一条都会立刻显形
        std::string orderedPairs;
        headerFields.forEachField([&orderedPairs](const std::string_view name, const std::string_view value)
                                  { orderedPairs += std::string(name) + "=" + std::string(value) + ";"; });
        EXPECT_EQ(orderedPairs, "x-multi=a=1;cookie=sid=7;x-multi=b=2;");
    }

    /**
     * @brief 钉住：RFC 9218 的 `Priority` 头原样交给业务，本层不按它调度（「不做优先级」是决定，见头注释）
     * @details 「忽略优先级」的可观测形状有两条，本用例各钉一条：①该头是普通头字段，必须原样进业务
     *          （它不是伪头，不该被未知伪头那条规则误拒）；②到达顺序即交付顺序——后到的请求哪怕声明了
     *          更高的优先级（`u=0` 最高、`u=7` 最低）也不会被提前交付。RFC 9113 §5.3.2 已把 RFC 7540 的
     *          优先级信号废弃，忽略它是合法实现；将来真按 RFC 9218 调度时，②这一条会先红，正是要的
     * @note 对照：自依赖必拒（HEADERS 的 PRIORITY 位与 PRIORITY 帧两条路）在帧层有用例
     *       （`Http2Frame.RejectsPriorityDependingOnItsOwnStream`），未知伪头 `:priority` 按 §8.3.1
     *       判畸形也有既有用例（`RejectsMalformedRequestHeaderFields` 的「未知伪头」样本）——本条不重复
     */
    TEST(Http2Connection, PassesTheRfc9218PriorityFieldThroughWithoutSchedulingOnIt)
    {
        Http2Connection connection;
        completeHandshake(connection);

        // 流 1 声明最低优先级（u=7）、流 3 声明最高（u=0）：若按优先级调度，交付顺序必须反过来
        std::string lowPriorityBlock = makeMinimalGetRequestBlock();
        lowPriorityBlock += hpackLiteralField("priority", "u=7");
        const std::string lowPriorityFrame = makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, lowPriorityBlock);

        std::string highPriorityBlock = makeMinimalGetRequestBlock();
        highPriorityBlock += hpackLiteralField("priority", "u=0, i");
        const std::string highPriorityFrame = makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 3U, highPriorityBlock);

        EXPECT_EQ(feed(connection, lowPriorityFrame), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_EQ(feed(connection, highPriorityFrame), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_FALSE(connection.hasFailed()) << connection.errorMessage();

        const std::vector<Http2Request> requests = connection.takeRequests();
        ASSERT_EQ(requests.size(), 2U);
        EXPECT_EQ(requests[0].streamId, 1U) << "后到的高优先级请求被提前交付：本层不做优先级调度";
        EXPECT_EQ(requests[1].streamId, 3U);
        EXPECT_EQ(requests[0].headerFields.firstValueView("priority").value_or("<缺失>"), "u=7") << "Priority 头必须原样交给业务";
        EXPECT_EQ(requests[1].headerFields.firstValueView("priority").value_or("<缺失>"), "u=0, i");
    }

    /**
     * @brief 钉住：还回来的请求向量只被接走容量；本端已另攒出新待交请求时那份缓冲丢弃而不覆盖
     * @details 漏了这道判断的话，回收会把「已经交出去还没处理完的旧请求」换进本端，结果同一条请求被
     *          交付两次、而刚解出来的那条直接消失——两头都错且现场无任何报错。
     */
    TEST(Http2Connection, RecycledRequestBufferNeverOverwritesNewerPendingRequests)
    {
        Http2Connection connection;
        completeHandshake(connection);
        const auto feedRequest = [&connection](const std::uint32_t streamId)
        { return feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, streamId, makeMinimalGetRequestBlock())); };

        // 正常路径：取空、还空，本端只留那份容量
        ASSERT_EQ(feedRequest(1U), Http2ConnectionFeedStatus::NeedMore);
        std::vector<Http2Request> firstTake = connection.takeRequests();
        ASSERT_EQ(firstTake.size(), 1U);
        firstTake.clear();
        connection.recycleRequests(std::move(firstTake));
        ASSERT_EQ(feedRequest(3U), Http2ConnectionFeedStatus::NeedMore);
        std::vector<Http2Request> secondTake = connection.takeRequests();
        ASSERT_EQ(secondTake.size(), 1U) << "还回来的空向量上追加新请求时把新的弄丢了";
        EXPECT_EQ(secondTake[0].streamId, 3U);

        // 手里那份还带着没处理完的旧请求，此时本端又解出一条新的：回收只能丢弃
        std::vector<Http2Request> staleBuffer = std::move(secondTake);
        ASSERT_EQ(feedRequest(5U), Http2ConnectionFeedStatus::NeedMore);
        connection.recycleRequests(std::move(staleBuffer));

        const std::vector<Http2Request> thirdTake = connection.takeRequests();
        ASSERT_EQ(thirdTake.size(), 1U) << "回收覆盖了本端刚解出的请求，或对旧向量做了二次交付";
        EXPECT_EQ(thirdTake[0].streamId, 5U);
    }

    /**
     * @brief 钉住：处理期间攒出新事件时的「忙批回收」也不丢容量——下一批事件的落点直接带上它
     * @details 不能覆盖新事件（上一条管着）不等于那份缓冲只能进垃圾桶：收进备用槽后，
     *          下一批事件落在同样的容量上，稳态不必每批另要一块堆
     */
    TEST(Http2Connection, BusyRecycleCarriesBufferCapacityIntoTheNextTake)
    {
        Http2Connection connection;
        completeHandshake(connection);
        const auto feedRequest = [&connection](const std::uint32_t streamId)
        { return feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, streamId, makeMinimalGetRequestBlock())); };

        // 先攒一批够大的：容量小于下一批的判据就分不出「复用」与「重分配」
        constexpr std::uint32_t kBatchStreamCount = 8U;
        for (std::uint32_t index = 0; index < kBatchStreamCount; ++index)
        {
            ASSERT_EQ(feedRequest(2U * index + 1U), Http2ConnectionFeedStatus::NeedMore);
        }
        std::vector<Http2Request> firstTake = connection.takeRequests();
        ASSERT_EQ(firstTake.size(), kBatchStreamCount);
        const std::size_t batchCapacity = firstTake.capacity();
        firstTake.clear();

        // 处理期间又解出一条：此时 pending 非空，回收只能走「不覆盖」那一支
        ASSERT_EQ(feedRequest(2U * kBatchStreamCount + 1U), Http2ConnectionFeedStatus::NeedMore);
        connection.recycleRequests(std::move(firstTake));

        std::vector<Http2Request> secondTake = connection.takeRequests();
        ASSERT_EQ(secondTake.size(), 1U);
        EXPECT_EQ(secondTake[0].streamId, 2U * kBatchStreamCount + 1U);

        // 再攒一条新事件并取走：这一批的落点应当就是上一份备用的容量
        ASSERT_EQ(feedRequest(2U * kBatchStreamCount + 3U), Http2ConnectionFeedStatus::NeedMore);
        const std::vector<Http2Request> thirdTake = connection.takeRequests();
        ASSERT_EQ(thirdTake.size(), 1U);
        EXPECT_GE(thirdTake.capacity(), batchCapacity) << "忙批回收把缓冲扔了：下一批事件又在一块缩水的容量上增长";
    }

    /**
     * @brief 钉住：还回来的正文片段向量只被接走容量；本端已另攒出新片段时那份缓冲丢弃而不覆盖
     * @details 与上面那条请求向量是同一条契约、同一个失效形状：漏了这道判断会把「已交出去还没处理完
     *          的旧片段」换进本端——旧片段被二次交付、刚到的那片直接消失，两头都不报错。
     * @note 证伪：把 `recycleReceivedData` 改成不经闸门直接换，本条红。做这一步之前，同一处缺陷在
     *       523 例（WebSocket|Http2|Http3|HttpSession|StreamingBody|HotPath）里全绿——请求向量那侧
     *       有姊妹用例管着，正文这侧原本没有人认领
     */
    TEST(Http2Connection, RecycledBodyBufferNeverOverwritesNewerPendingData)
    {
        Http2Connection connection;
        completeHandshake(connection);
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, makePostRequestBlock())), Http2ConnectionFeedStatus::NeedMore);
        ASSERT_EQ(connection.takeRequests().size(), 1U) << "POST 的 HEADERS 没解出请求，正文没有可挂的流";

        const auto feedBody = [&connection](const std::string_view chunk) { return feed(connection, makeFrame(Http2FrameType::Data, 0, 1U, chunk)); };

        // 正常路径：取空、还空，本端只留那份容量
        ASSERT_EQ(feedBody("abc"), Http2ConnectionFeedStatus::NeedMore);
        std::vector<Http2ReceivedData> firstTake = connection.takeReceivedData();
        ASSERT_EQ(firstTake.size(), 1U);
        firstTake.clear();
        connection.recycleReceivedData(std::move(firstTake));
        ASSERT_EQ(feedBody("def"), Http2ConnectionFeedStatus::NeedMore);
        std::vector<Http2ReceivedData> secondTake = connection.takeReceivedData();
        ASSERT_EQ(secondTake.size(), 1U) << "还回来的空向量上追加新片段时把新的弄丢了";
        EXPECT_EQ(secondTake[0].data, "def");

        // 手里那份还带着没处理完的旧片段，此时本端又解出一片新的：回收只能丢弃
        std::vector<Http2ReceivedData> staleBuffer = std::move(secondTake);
        ASSERT_EQ(feedBody("ghi"), Http2ConnectionFeedStatus::NeedMore);
        connection.recycleReceivedData(std::move(staleBuffer));

        const std::vector<Http2ReceivedData> thirdTake = connection.takeReceivedData();
        ASSERT_EQ(thirdTake.size(), 1U) << "回收覆盖了本端刚解出的正文片段，或对旧片段做了二次交付";
        EXPECT_EQ(thirdTake[0].data, "ghi");
    }

    /**
     * @brief 钉住：RFC 7541 C.4.1 的 Huffman 版请求头块（黄金字节）解出同一个 :authority
     */
    TEST(Http2Connection, DeliversRequestFromRfc7541HuffmanSample)
    {
        Http2Connection connection;
        completeHandshake(connection);

        const std::string headersFrame = makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, makeRfc7541HuffmanFirstRequestBlock());
        EXPECT_EQ(feed(connection, headersFrame), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_FALSE(connection.hasFailed()) << connection.errorMessage();

        const std::vector<Http2Request> requests = connection.takeRequests();
        ASSERT_EQ(requests.size(), 1U);
        EXPECT_EQ(requests[0].method, "GET");
        EXPECT_EQ(requests[0].path, "/");
        EXPECT_EQ(requests[0].authority, "www.example.com") << "Huffman 编码的 :authority 应当被解回原文";
    }

    /**
     * @brief 钉住：一个头块可以跨 HEADERS 与多个 CONTINUATION，END_HEADERS 之前不交出请求
     */
    TEST(Http2Connection, JoinsHeaderBlockFragmentsAcrossContinuationFrames)
    {
        Http2Connection connection;
        completeHandshake(connection);

        const std::string headerBlock = makeMinimalGetRequestBlock();
        ASSERT_GT(headerBlock.size(), 4U);
        const std::size_t firstLength  = headerBlock.size() / 3U;
        const std::size_t secondLength = headerBlock.size() / 3U;
        const std::string firstPart    = headerBlock.substr(0, firstLength);
        const std::string secondPart   = headerBlock.substr(firstLength, secondLength);
        const std::string thirdPart    = headerBlock.substr(firstLength + secondLength);

        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream, 1U, firstPart)), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_TRUE(connection.takeRequests().empty()) << "END_HEADERS 之前不得交出请求";
        EXPECT_TRUE(connection.pendingHeaderBlockStartedAt().has_value()) << "HEADERS 已到而 END_HEADERS 未到时应报正在拼头块";
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Continuation, 0, 1U, secondPart)), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_TRUE(connection.takeRequests().empty());
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Continuation, kHttp2FlagEndHeaders, 1U, thirdPart)), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_FALSE(connection.pendingHeaderBlockStartedAt().has_value()) << "头块收齐后总时限的起点必须清掉，否则正常连接会被头块预算误杀";

        const std::vector<Http2Request> requests = connection.takeRequests();
        ASSERT_EQ(requests.size(), 1U);
        EXPECT_EQ(requests[0].path, "/");
        EXPECT_EQ(requests[0].authority, "example.com");
        EXPECT_FALSE(connection.hasFailed()) << connection.errorMessage();
    }

    /**
     * @brief 钉住：头块未收完时插入任何其它帧都判 PROTOCOL_ERROR（§6.10）
     */
    TEST(Http2Connection, RejectsFrameInterleavedInsideHeaderBlock)
    {
        Http2Connection connection;
        completeHandshake(connection);
        const std::string headerBlock = makeMinimalGetRequestBlock();
        ASSERT_GT(headerBlock.size(), 2U);

        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, 0, 1U, headerBlock.substr(0, 1U))), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_TRUE(connection.pendingHeaderBlockStartedAt().has_value());
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Ping, 0, 0, std::string(8, 'Q'))), Http2ConnectionFeedStatus::Failed);
        EXPECT_EQ(connection.errorCode(), Http2ErrorCode::ProtocolError);
        EXPECT_NE(connection.errorMessage().find("CONTINUATION"), std::string::npos) << connection.errorMessage();
        EXPECT_FALSE(connection.pendingHeaderBlockStartedAt().has_value()) << "失败连接不该继续报「正在拼头块」";
        EXPECT_EQ(takeGoAwayErrorCode(connection.takeOutgoingBytes()), Http2ErrorCode::ProtocolError);

        // 没有前置 HEADERS 的 CONTINUATION 同样判错（§6.10）
        Http2Connection orphan;
        completeHandshake(orphan);
        EXPECT_EQ(feed(orphan, makeFrame(Http2FrameType::Continuation, kHttp2FlagEndHeaders, 1U, "ab")), Http2ConnectionFeedStatus::Failed);
        EXPECT_EQ(orphan.errorCode(), Http2ErrorCode::ProtocolError);
        EXPECT_NE(orphan.errorMessage().find("前置"), std::string::npos) << orphan.errorMessage();
    }

    /**
     * @brief 钉住：伪头与头名的各类不合规都按流错误 PROTOCOL_ERROR 拒绝，连接继续服务其它流
     */
    TEST(Http2Connection, RejectsMalformedRequestHeaderFields)
    {
        struct MalformedRequestSample
        {
            std::string      description;  ///< 样本说明（诊断输出用）
            std::string      headerBlock;  ///< 请求头块字节
            std::string_view expectedText; ///< 错误文案里必须出现的关键词
        };

        const std::string                   validPseudoFields = hpackIndexedField(2) + hpackIndexedField(6) + hpackIndexedField(4);
        std::vector<MalformedRequestSample> samples;
        samples.push_back({"缺少 :path", hpackIndexedField(2) + hpackIndexedField(6) + hpackLiteralField(1, "example.com"), "缺少 :path"});
        samples.push_back({"缺少 :scheme", hpackIndexedField(2) + hpackIndexedField(4) + hpackLiteralField(1, "example.com"), "缺少 :scheme"});
        samples.push_back({"缺少 :method", hpackIndexedField(6) + hpackIndexedField(4) + hpackLiteralField(1, "example.com"), "缺少 :method"});
        samples.push_back({":method 重复", hpackIndexedField(2) + hpackLiteralField(2, "POST") + hpackIndexedField(6) + hpackIndexedField(4), "出现了两次"});
        samples.push_back({"未知伪头", validPseudoFields + hpackLiteralField(":foo", "1"), "未知伪头"});
        samples.push_back({"伪头排在普通头部之后", hpackLiteralField("x-test", "1") + validPseudoFields, "普通头部之后"});
        samples.push_back({"头名含大写字母", validPseudoFields + hpackLiteralField("X-Test", "1"), "含大写字母"});
        samples.push_back({"头名含非 token 字符", validPseudoFields + hpackLiteralField("x test", "1"), "token"});
        samples.push_back({"头值含 CR", validPseudoFields + hpackLiteralField("x-test", "a\rb"), "控制字符"});
        samples.push_back({"连接特定头 connection", validPseudoFields + hpackLiteralField("connection", "keep-alive"), "连接特定头"});
        samples.push_back({"连接特定头 keep-alive", validPseudoFields + hpackLiteralField("keep-alive", "timeout=5"), "连接特定头"});
        samples.push_back({"连接特定头 proxy-connection", validPseudoFields + hpackLiteralField("proxy-connection", "keep-alive"), "连接特定头"});
        samples.push_back({"连接特定头 transfer-encoding", validPseudoFields + hpackLiteralField(57, "chunked"), "连接特定头"});
        samples.push_back({"连接特定头 upgrade", validPseudoFields + hpackLiteralField("upgrade", "h2c"), "连接特定头"});
        samples.push_back({"te 取值不是 trailers", validPseudoFields + hpackLiteralField("te", "gzip"), "te"});
        samples.push_back({":path 为空", hpackIndexedField(2) + hpackIndexedField(6) + hpackLiteralField(4, ""), ":path"});
        samples.push_back({"非 OPTIONS 用星号形式当目标", hpackIndexedField(2) + hpackIndexedField(6) + hpackLiteralField(4, "*"), "asterisk-form"});
        samples.push_back({":scheme 首字符不是字母", hpackIndexedField(2) + hpackLiteralField(6, "1http") + hpackIndexedField(4), "协议名"});
        samples.push_back({":scheme 里带冒号", hpackIndexedField(2) + hpackLiteralField(6, "ht:tp") + hpackIndexedField(4), "协议名"});
        samples.push_back({":path 带裸 #（片段）", hpackIndexedField(2) + hpackIndexedField(6) + hpackLiteralField(4, "/a#b"), "不允许的字符"});
        samples.push_back({":path 带反斜杠", hpackIndexedField(2) + hpackIndexedField(6) + hpackLiteralField(4, "/a\\b"), "不允许的字符"});

        for (const MalformedRequestSample &sample: samples)
        {
            Http2Connection connection;
            completeHandshake(connection);
            EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, sample.headerBlock)), Http2ConnectionFeedStatus::NeedMore)
                    << "样本「" << sample.description << "」不该判连接错误";
            EXPECT_TRUE(connection.takeRequests().empty()) << "样本「" << sample.description << "」不该交出请求";
            const std::string streamErrorMessage = expectStreamRejected(connection, 1U);
            EXPECT_NE(streamErrorMessage.find(sample.expectedText), std::string::npos) << "样本「" << sample.description << "」的流级原因：" << streamErrorMessage;

            // 连接必须还能服务其它流：换一个流号再发一个合法请求
            EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 3U, makeMinimalGetRequestBlock())),
                      Http2ConnectionFeedStatus::NeedMore);
            const std::vector<Http2Request> requests = connection.takeRequests();
            ASSERT_EQ(requests.size(), 1U) << "样本「" << sample.description << "」之后其它流仍应当被服务";
            EXPECT_EQ(requests[0].streamId, 3U);
        }
    }

    /**
     * @brief 星号形式只挡「不是 OPTIONS」：OPTIONS 自己用它当目标时必须照常交出请求
     * @details 上一批样本里那条 GET + "*" 的反面判据。写成「凡 "*" 都拒」会让本框架没法应答
     *          RFC 9112 §3.2.4 里唯一合法使用该形式的请求，而 h1 侧是同一条口径（只放行 OPTIONS）。
     */
    TEST(Http2Connection, AcceptsAsteriskPathForOptions)
    {
        Http2Connection connection;
        completeHandshake(connection);

        const std::string optionsBlock = hpackLiteralField(2, "OPTIONS") + hpackIndexedField(6) + hpackLiteralField(1, "example.com") + hpackLiteralField(4, "*");
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, optionsBlock)), Http2ConnectionFeedStatus::NeedMore);

        const std::vector<Http2Request> requests = connection.takeRequests();
        ASSERT_EQ(requests.size(), 1U) << "OPTIONS 的星号目标被误拒了";
        EXPECT_EQ(requests[0].method, "OPTIONS");
        EXPECT_EQ(requests[0].path, "*") << "星号要原样交给上层，路由与 OPTIONS 应答看到的是同一个目标";
    }

    /**
     * @brief 钉住：`te` 的取值按 token 比，不按字节比
     * @details 上一批那条「te 取值不是 trailers」样本的反面判据：把闸门写成「字节不等于小写 trailers
     *          就拒」，这一条会在 `Trailers` 那格红。RFC 9113 §8.2.2 只放行 trailers，但比较的是
     *          token（大小写不敏感，RFC 9110 §5.6.2），字段值两侧的 OWS 也不算内容（§5.5）——
     *          h3 一直这么判，h2 此前按字节比，同一条请求在两条通道上一个被收、一个被 RST。
     */
    TEST(Http2Connection, AcceptsTeTrailersRegardlessOfCaseAndPadding)
    {
        for (const std::string_view teValue: {"trailers", "Trailers", "TRAILERS", " trailers "})
        {
            Http2Connection connection;
            completeHandshake(connection);

            const std::string headerBlock = makeMinimalGetRequestBlock() + hpackLiteralField("te", teValue);
            EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, headerBlock)), Http2ConnectionFeedStatus::NeedMore)
                    << "te 取值「" << teValue << "」被判成畸形";

            const std::vector<Http2Request> requests = connection.takeRequests();
            ASSERT_EQ(requests.size(), 1U) << "te 取值「" << teValue << "」合规范却被拒了：流被打掉，请求没交出去";
            EXPECT_EQ(requests[0].streamId, 1U);
        }
    }

    /**
     * @brief 请求目标里的百分号编码与未编码 UTF-8 在 h2 上也照收
     * @details 三条入站通路共用一份字符集判据，而「未编码的 UTF-8 必须收」这一半此前只有 h1 与 h3
     *          有用例钉着：h2 这侧少了对照，将来谁把判据收紧（或把 `#` 的排除删掉），h2 一路不会红。
     */
    TEST(Http2Connection, AcceptsPercentEncodedAndUtf8RequestTarget)
    {
        for (const std::string_view path: {"/caf%C3%A9", "/caf\303\251", "/a%23b"})
        {
            Http2Connection connection;
            completeHandshake(connection);

            const std::string headerBlock = hpackIndexedField(2) + hpackIndexedField(6) + hpackLiteralField(4, path);
            EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, headerBlock)), Http2ConnectionFeedStatus::NeedMore)
                    << "这条 :path 本该收下：" << path;

            const std::vector<Http2Request> requests = connection.takeRequests();
            ASSERT_EQ(requests.size(), 1U) << "这条 :path 被拒了：" << path;
            EXPECT_EQ(requests[0].path, path) << "收下的目标要原样交给上层，编码形态不该被改写";
        }
    }

    /**
     * @brief 钉住：CONNECT 的例外规则（§8.3）——:scheme/:path 必须缺席、:authority 必须存在
     */
    TEST(Http2Connection, AcceptsConnectWithoutSchemeAndPath)
    {
        Http2Connection connection;
        completeHandshake(connection);

        // 合法的 CONNECT：只有 :method 与 :authority
        std::string connectBlock = hpackLiteralField(2, "CONNECT") + hpackLiteralField(1, "example.com:443");
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, connectBlock)), Http2ConnectionFeedStatus::NeedMore);
        const std::vector<Http2Request> requests = connection.takeRequests();
        ASSERT_EQ(requests.size(), 1U);
        EXPECT_EQ(requests[0].method, "CONNECT");
        EXPECT_EQ(requests[0].authority, "example.com:443");
        EXPECT_TRUE(requests[0].scheme.empty()) << "CONNECT 请求没有 :scheme";
        EXPECT_TRUE(requests[0].path.empty()) << "CONNECT 请求没有 :path";

        // 带了 :path 的 CONNECT 不合规
        std::string illegalConnectBlock = hpackLiteralField(2, "CONNECT") + hpackLiteralField(1, "example.com:443") + hpackIndexedField(4);
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 3U, illegalConnectBlock)), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_TRUE(connection.takeRequests().empty());
        EXPECT_NE(expectStreamRejected(connection, 3U).find("CONNECT"), std::string::npos);

        // 缺 :authority 的 CONNECT 同样不合规
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 5U, hpackLiteralField(2, "CONNECT"))),
                  Http2ConnectionFeedStatus::NeedMore);
        EXPECT_TRUE(connection.takeRequests().empty());
        EXPECT_NE(expectStreamRejected(connection, 5U).find("CONNECT"), std::string::npos);
    }

    /**
     * @brief 钉住：非 CONNECT 的 :path 必须是 origin-form，以 / 开头
     * @details RFC 9112 §3.2.1 的 absolute-path 与 RFC 9114 §4.3.1 都把起点定在 /，h2 此前只查
     *          字符集，`no-slash` 这类目标会一路走到路由。同一条资源因为走哪条通道而被认成两个，
     *          路由与缓存键跟着分家。
     * @note 证伪：把「以 / 开头」这一条摘掉，本用例在「请求被交出」与 RST 两处红。
     */
    TEST(Http2Connection, RejectsRequestPathWithoutLeadingSlash)
    {
        Http2Connection connection;
        completeHandshake(connection);

        const std::string headerBlock = hpackLiteralField(2, "GET") + hpackIndexedField(6) + hpackLiteralField(4, "no-slash") + hpackLiteralField(1, "example.com");
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, headerBlock)), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_TRUE(connection.takeRequests().empty()) << "没有前导斜杠的目标被当成请求交了出去";
        EXPECT_NE(expectStreamRejected(connection, 1U).find("以 / 开头"), std::string::npos) << "拒因要指出 origin-form 的起点是 /";

        // 连接仍在服务：换一条流给出合法路径，请求照常交出
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 3U, makeMinimalGetRequestBlock())),
                  Http2ConnectionFeedStatus::NeedMore);
        const std::vector<Http2Request> requests = connection.takeRequests();
        ASSERT_EQ(requests.size(), 1U) << "一条畸形路径把整条连接的服务能力带走了";
        EXPECT_EQ(requests[0].path, "/");
    }

    /**
     * @brief 钉住：斜杠要求不波及两个例外——OPTIONS 的星号目标与不带 :path 的 CONNECT
     * @details asterisk-form 只属于 OPTIONS（RFC 9112 §3.2.4）；CONNECT 按 RFC 9113 §8.5 要求省略
     *          :path。两条例外在伪头判定里各自提前返回，以 / 开头的约束只能落在其余方法上。
     */
    TEST(Http2Connection, AcceptsAsteriskPathAndPathlessConnect)
    {
        Http2Connection optionsConnection;
        completeHandshake(optionsConnection);
        const std::string optionsBlock = hpackLiteralField(2, "OPTIONS") + hpackIndexedField(6) + hpackLiteralField(1, "example.com") + hpackLiteralField(4, "*");
        EXPECT_EQ(feed(optionsConnection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, optionsBlock)), Http2ConnectionFeedStatus::NeedMore);
        const std::vector<Http2Request> optionsRequests = optionsConnection.takeRequests();
        ASSERT_EQ(optionsRequests.size(), 1U) << "OPTIONS 的星号目标被斜杠要求误伤了";
        EXPECT_EQ(optionsRequests[0].path, "*");

        Http2Connection connectConnection;
        completeHandshake(connectConnection);
        const std::string connectBlock = hpackLiteralField(2, "CONNECT") + hpackLiteralField(1, "example.com:443");
        EXPECT_EQ(feed(connectConnection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, connectBlock)), Http2ConnectionFeedStatus::NeedMore);
        const std::vector<Http2Request> connectRequests = connectConnection.takeRequests();
        ASSERT_EQ(connectRequests.size(), 1U) << "不带 :path 的 CONNECT 被斜杠要求误伤了";
        EXPECT_EQ(connectRequests[0].method, "CONNECT");
        EXPECT_TRUE(connectRequests[0].path.empty()) << "CONNECT 的 :path 本来就该缺席（RFC 9113 §8.5）";
    }

    /**
     * @brief 钉住：头列表超出本端通告的 SETTINGS_MAX_HEADER_LIST_SIZE 只作废那一条流，连接照旧服务
     * @details 依据：RFC 9113 §10.5.1「收不下这一条头块的服务端可以回 431（Request Header Fields Too
     *          Large），且头块必须被处理完以保证连接状态一致」。上限是本端策略而非对端把压缩上下文
     *          弄坏，因此既不粘滞解码器也不该终止连接——旧口径下一条超大头部就能打掉整条连接上所有
     *          在跑的流，那是一枚远程可发的拒绝服务。
     */
    TEST(Http2Connection, RejectsHeaderListBeyondTheAdvertisedLimitOnThatStreamOnly)
    {
        // 预算取 256 字节：最小 GET 请求块（177 字节）过得去，再叠一条 400 字节字面量就撑爆
        Http2ConnectionConfiguration configuration;
        configuration.maximumHeaderListSize = 256U;
        Http2Connection connection(configuration);
        completeHandshake(connection);

        const std::string normalHeaderBlock    = makeMinimalGetRequestBlock();
        const std::string oversizedHeaderBlock = normalHeaderBlock + hpackLiteralField("x-big", std::string(400, 'a'));

        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, oversizedHeaderBlock)), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_FALSE(connection.hasFailed()) << connection.errorMessage();

        const std::vector<Http2Request> rejectedRequests = connection.takeRequests();
        ASSERT_EQ(rejectedRequests.size(), 1U) << "越限的头块仍要交给上层，由它按 431 应答";
        EXPECT_TRUE(rejectedRequests.front().isHeaderListTooLarge);
        EXPECT_EQ(rejectedRequests.front().streamId, 1U);
        EXPECT_TRUE(rejectedRequests.front().method.empty()) << "越限的头块不交出任何字段";
        EXPECT_TRUE(rejectedRequests.front().headerFields.empty());

        // 同一连接上随后那条正常请求必须照常交出来：这是旧实现跑不到的一步（连接已经死了）
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 3U, normalHeaderBlock)), Http2ConnectionFeedStatus::NeedMore);
        const std::vector<Http2Request> followingRequests = connection.takeRequests();
        ASSERT_EQ(followingRequests.size(), 1U);
        EXPECT_FALSE(followingRequests.front().isHeaderListTooLarge);
        EXPECT_EQ(followingRequests.front().method, "GET");
        EXPECT_FALSE(connection.hasFailed()) << connection.errorMessage();

        // 越限不该发出 GOAWAY：连接没有故障
        for (const Http2Frame &frame: parseFrames(connection.takeOutgoingBytes()))
        {
            EXPECT_NE(frame.header.type, Http2FrameType::GoAway) << "只作废一条流不该把整条连接判死";
        }

        // 上限是配置项：同一个请求块在默认配置下必须通过
        Http2Connection defaults;
        completeHandshake(defaults);
        EXPECT_EQ(feed(defaults, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, oversizedHeaderBlock)), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_FALSE(defaults.hasFailed()) << defaults.errorMessage();
        EXPECT_EQ(defaults.takeRequests().size(), 1U);
    }

    /**
     * @brief 钉住：parser_limits 的「字段条数」闸门在 h2 上同样生效
     * @details 这个配置键此前只有 h1 与 h3 在判：h2 只判头块的字节数，于是同一个键在三条通道上
     *          给出三种强度——运维照 h1 那个数调整台机器，h2 上一条 16 KiB 的头块可以塞进上千条
     *          一次性头部，全部原样交给业务去遍历。计数口径照 h3：这一场请求头部里的字段数，伪头也算一条。
     */
    TEST(Http2Connection, RejectsRequestWithMoreHeaderFieldsThanParserLimitAllows)
    {
        HttpParserLimits parserLimits;
        parserLimits.maximumHeaderCount = 4;
        Http2Connection connection(Http2ConnectionConfiguration{}, parserLimits);
        completeHandshake(connection);

        // 最小 GET 请求块正好是 4 条（:method/:scheme/:path/:authority）：等于上限要放行
        const std::string atLimitBlock = makeMinimalGetRequestBlock();
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, atLimitBlock)), Http2ConnectionFeedStatus::NeedMore);
        const std::vector<Http2Request> atLimitRequests = connection.takeRequests();
        ASSERT_EQ(atLimitRequests.size(), 1U);
        EXPECT_FALSE(atLimitRequests.front().isHeaderListTooLarge) << "恰好等于上限的请求不该被判越限";

        // 再多一条就超上限：仍交给上层（由它按 431 收口），而不是把连接判死
        const std::string aboveLimitBlock = atLimitBlock + hpackLiteralField("x-extra", "1");
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 3U, aboveLimitBlock)), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_FALSE(connection.hasFailed()) << connection.errorMessage();
        const std::vector<Http2Request> aboveLimitRequests = connection.takeRequests();
        ASSERT_EQ(aboveLimitRequests.size(), 1U) << "越限的字段条数仍要交给上层，由它按 431 应答";
        EXPECT_TRUE(aboveLimitRequests.front().isHeaderListTooLarge);
        EXPECT_EQ(aboveLimitRequests.front().streamId, 3U);
        for (const Http2Frame &frame: parseFrames(connection.takeOutgoingBytes()))
        {
            EXPECT_NE(frame.header.type, Http2FrameType::GoAway) << "条数越限不该把整条连接判死";
        }

        // 缺省上限（100 条）下同一块请求照常通过：这条闸门只在配置收紧时出现
        Http2Connection defaults;
        completeHandshake(defaults);
        EXPECT_EQ(feed(defaults, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, aboveLimitBlock)), Http2ConnectionFeedStatus::NeedMore);
        const std::vector<Http2Request> defaultRequests = defaults.takeRequests();
        ASSERT_EQ(defaultRequests.size(), 1U);
        EXPECT_FALSE(defaultRequests.front().isHeaderListTooLarge) << "缺省上限（100 条）下这条 5 字段的请求不该被判越限";
    }

    /**
     * @brief 钉住：parser_limits 的「头块字节数」闸门在 h2 上同样生效
     * @details 这条配置键此前只有 h1 与 h3 在判：h2 只按 SETTINGS 通告的那个值放行，于是运维照 h1 那个
     *          数把整台机器收紧时，h2 仍按另一把尺收——同一个键在三种通道上不同解。计数口径照 h3：名与值
     *          的净字节，伪头一并计入（HPACK 那侧「每条 +32」是协议另给的一把尺，两者并排取更紧的一方）。
     *          下面的字节数按块内容算：`:method: GET` 10 + `:scheme: http` 11 + `:path: /` 6 +
     *          `:authority: example.com` 21 = 48（静态索引 6 给的是 http，不是 https）。
     */
    TEST(Http2Connection, RejectsRequestWithHeaderBlockOverParserByteLimit)
    {
        HttpParserLimits parserLimits;
        parserLimits.maximumHeaderBlockLength = 65;
        Http2Connection connection(Http2ConnectionConfiguration{}, parserLimits);
        completeHandshake(connection);

        // 48 + 「x-extra」的 7 + 10 = 65，恰好等于上限要放行
        const std::string atLimitBlock = makeMinimalGetRequestBlock() + hpackLiteralField("x-extra", "0123456789");
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, atLimitBlock)), Http2ConnectionFeedStatus::NeedMore);
        const std::vector<Http2Request> atLimitRequests = connection.takeRequests();
        ASSERT_EQ(atLimitRequests.size(), 1U);
        EXPECT_FALSE(atLimitRequests.front().isHeaderListTooLarge) << "净字节恰好等于上限的头块不该被判越限";

        // 多一个字节：仍交上层按 431 收口，连接与其余流照旧
        const std::string aboveLimitBlock = makeMinimalGetRequestBlock() + hpackLiteralField("x-extra", "01234567890");
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 3U, aboveLimitBlock)), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_FALSE(connection.hasFailed()) << connection.errorMessage();
        const std::vector<Http2Request> aboveLimitRequests = connection.takeRequests();
        ASSERT_EQ(aboveLimitRequests.size(), 1U) << "字节数越限也要把请求交给上层，由它按 431 应答";
        EXPECT_TRUE(aboveLimitRequests.front().isHeaderListTooLarge);
        EXPECT_EQ(aboveLimitRequests.front().streamId, 3U);

        // 缺省上限（64 KiB）下同一块请求照常通过：这条闸门只在配置收紧时出现
        Http2Connection defaults;
        completeHandshake(defaults);
        EXPECT_EQ(feed(defaults, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, aboveLimitBlock)), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_FALSE(defaults.hasFailed()) << defaults.errorMessage();
        const std::vector<Http2Request> defaultRequests = defaults.takeRequests();
        ASSERT_EQ(defaultRequests.size(), 1U);
        EXPECT_FALSE(defaultRequests.front().isHeaderListTooLarge) << "缺省上限（64 KiB）下这 66 字节的头块不该被判越限";
    }

    /**
     * @brief 钉住：h2 这一侧的头列表出厂上限与 parser_limits 同数
     * @details 三条通道对「同一个头块体量」先要给出同一个出厂数，运维才谈得上用一个键调整台机器：
     *          h1 与 h3 只吃 parser_limits，h2 多一道随 SETTINGS 宣告的闸门，两数不同就会让 h2 提前
     *          撞墙（原先是 16 KiB 对 64 KiB）。`HpackDecoderLimits` 与出站 h2 客户端的 Config 默认值
     *          也要钉：两处都给同一个 64 KiB，使用方还能按 Config 收紧或放宽。改了任一处的默认值这条
     *          用例就红。
     */
    TEST(Http2Connection, AdvertisesHeaderListSizeMatchingTheParserBlockLimit)
    {
        EXPECT_EQ(Http2ConnectionConfiguration{}.maximumHeaderListSize, HttpParserLimits{}.maximumHeaderBlockLength);
        EXPECT_EQ(HpackDecoderLimits{}.maximumHeaderListByteCount, HttpParserLimits{}.maximumHeaderBlockLength)
                << "HPACK 解码器的出厂上限比另两条通道小会让同一个响应换个协议解不开";
        EXPECT_EQ(Http2ClientConnection::Config{}.maximumHeaderListByteCount, HttpParserLimits{}.maximumHeaderBlockLength) << "出站 h2 客户端缺省的头列表上限要跟另两条通道同档";
    }

    /**
     * @brief 钉住：`:path` 超出 parser_limits.maximum_uri_length 时标成 414 那一类，而不是 431
     * @details h1 与 h3 都按这个键判请求目标，h2 此前完全不判（HPACK 的单值字节上限是另一把尺，
     *          与配置键无关）。状态码要分开的理由见 RFC 9110 §15.5.15：431 让客户端去减头部，
     *          而这里要缩的是 URL。
     */
    TEST(Http2Connection, MarksRequestTargetOverParserUriLimitAsUriTooLong)
    {
        HttpParserLimits parserLimits;
        parserLimits.maximumUriLength = 8;
        Http2Connection connection(Http2ConnectionConfiguration{}, parserLimits);
        completeHandshake(connection);

        // 恰好 8 字节的路径放行（:path 的索引号是 4，值按字面量给）
        const std::string atLimitBlock = hpackIndexedField(2) + hpackIndexedField(6) + hpackLiteralField(4, "/1234567") + hpackLiteralField(1, "example.com");
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, atLimitBlock)), Http2ConnectionFeedStatus::NeedMore);
        const std::vector<Http2Request> atLimitRequests = connection.takeRequests();
        ASSERT_EQ(atLimitRequests.size(), 1U);
        EXPECT_FALSE(atLimitRequests.front().isUriTooLong) << "恰好等于上限的请求目标不该被判越限";
        EXPECT_EQ(atLimitRequests.front().path, "/1234567");

        // 多一个字节：交出的请求带 isUriTooLong，字段本身照常交出（上层要按 414 而不是 431 收口）
        const std::string aboveLimitBlock = hpackIndexedField(2) + hpackIndexedField(6) + hpackLiteralField(4, "/12345678") + hpackLiteralField(1, "example.com");
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 3U, aboveLimitBlock)), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_FALSE(connection.hasFailed()) << connection.errorMessage();
        const std::vector<Http2Request> aboveLimitRequests = connection.takeRequests();
        ASSERT_EQ(aboveLimitRequests.size(), 1U);
        EXPECT_TRUE(aboveLimitRequests.front().isUriTooLong);
        EXPECT_FALSE(aboveLimitRequests.front().isHeaderListTooLarge) << "请求目标太长是 414 那一类，不该混进 431";
        EXPECT_EQ(aboveLimitRequests.front().path, "/12345678");
    }

    /**
     * @brief 钉住：单个头块（HEADERS 与 CONTINUATION 之和）超过本端字节上限即判 ENHANCE_YOUR_CALM
     */
    TEST(Http2Connection, RejectsHeaderBlockOverTheLocalAssemblyLimit)
    {
        Http2ConnectionConfiguration configuration;
        configuration.maximumHeaderBlockByteCount = 8U;
        Http2Connection connection(configuration);
        completeHandshake(connection);

        const std::string headerBlock = makeMinimalGetRequestBlock();
        ASSERT_GT(headerBlock.size(), 8U);
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream, 1U, headerBlock.substr(0, 8U))), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_TRUE(connection.pendingHeaderBlockStartedAt().has_value());
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Continuation, kHttp2FlagEndHeaders, 1U, headerBlock.substr(8U))), Http2ConnectionFeedStatus::Failed);
        EXPECT_EQ(connection.errorCode(), Http2ErrorCode::EnhanceYourCalm);
        EXPECT_NE(connection.errorMessage().find("头块压缩后"), std::string::npos) << connection.errorMessage();
        EXPECT_FALSE(connection.pendingHeaderBlockStartedAt().has_value()) << "拼接越限收口后不该继续报「正在拼头块」";
    }

    /**
     * @brief 钉住：被拒的请求头在连接层留一笔上层读得到的计数
     * @details 会话按这个累计值补 `badRequestCount` 的账（h1/h3 在同一处都记，h2 此前指标为零）。
     *          这条钉的是计数本身：只随「请求头被拒」涨，不随正常请求、正文或窗口事件涨——
     *          多记会把好请求报成坏请求，少记就是这次要修的那个隐形。
     */
    TEST(Http2Connection, CountsRejectedRequestHeaderFields)
    {
        Http2Connection connection;
        completeHandshake(connection);
        EXPECT_EQ(connection.rejectedRequestHeaderFieldCount(), 0U);

        // 只有 :method 与 :scheme 的头块：缺 :path，按 RFC 9113 §8.3.1 属畸形请求
        const std::string malformedBlock = hpackIndexedField(2) + hpackIndexedField(7);
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, malformedBlock)), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_TRUE(connection.takeRequests().empty()) << "畸形的头块不该交出请求";
        EXPECT_EQ(connection.rejectedRequestHeaderFieldCount(), 1U) << "被拒的请求头没有落账";

        // 第二条同样畸形：累计到 2（会话侧按差值逐条记账，靠的就是这个累计语义）
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 3U, malformedBlock)), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_EQ(connection.rejectedRequestHeaderFieldCount(), 2U);

        // 正常请求不累加
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 5U, makeMinimalGetRequestBlock())),
                  Http2ConnectionFeedStatus::NeedMore);
        ASSERT_EQ(connection.takeRequests().size(), 1U);
        EXPECT_EQ(connection.rejectedRequestHeaderFieldCount(), 2U) << "好请求被记成了坏请求";
    }

    /**
     * @brief 钉住：对端交来的头名与头值不会把控制字节原样带进本端的错误串
     *
     * @details 这些原因串会经 `lastStreamErrorMessage()` 落进 `LOG_ERROR` 那一行，而日志的一条记录
     *          对应一行：带 CR/LF 的头名原样进去，对端就能往本进程的日志里塞第二行（伪造的那半行
     *          可以顶着别的时间戳与级别），或用一个回车改写行首。h3 那侧早就过 `Base::escapeForLog`，
     *          h2 此前是把 `field.name` 直接 format 进去——同一套折法在两处各写一遍，迟早分叉成
     *          「一条挡得住 NUL、另一条挡不住」，这条把两边钉成同一个形状。
     */
    TEST(Http2Connection, EscapesPeerHeaderTextBeforeItReachesTheReasonString)
    {
        struct EscapeSample
        {
            std::string description;    ///< 样本说明（诊断输出用）
            std::string headerBlock;    ///< 请求头块字节
            std::string expectedEscape; ///< 折好之后必须出现在原因里的片段
        };

        const std::string               validPseudoFields = hpackIndexedField(2) + hpackIndexedField(6) + hpackIndexedField(4);
        const std::vector<EscapeSample> samples           = {
                // 普通头名里塞 CRLF：这里正是「非 token 字符」被拒的那一步，名字本身还没经过任何字符集校验
                {"头名含 CRLF", validPseudoFields + hpackLiteralField("x\r\ny", "1"), R"(x\x0D\x0Ay)"},
                // 未知伪头同理：伪头分支不看 token 性，名字可以是任意字节
                {"未知伪头含 LF", validPseudoFields + hpackLiteralField(":\nbad", "1"), R"(:\x0Abad)"},
                // te 的取值在对端声明的白名单比对里就被写进文案，那时它还没过值字符集校验
                {"te 取值含 CR 与伪造行", validPseudoFields + hpackLiteralField("te", "gzip\r\nINJECTED 1"), R"(gzip\x0D\x0AINJECTED 1)"},
                // NUL：按 C 字符串取日志的采集器会把后半截静默丢掉，所以也必须折开
                {"头名含 NUL", validPseudoFields + hpackLiteralField(std::string("x\0y", 3), "1"), R"(x\x00y)"},
        };

        for (const EscapeSample &sample: samples)
        {
            Http2Connection connection;
            completeHandshake(connection);
            // 伪头补齐 authority，让请求只在这一个畸形字段上失败
            const std::string headerBlock = sample.headerBlock + hpackLiteralField(1, "example.com");
            EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, headerBlock)), Http2ConnectionFeedStatus::NeedMore)
                    << "样本「" << sample.description << "」不该判连接错误";
            EXPECT_TRUE(connection.takeRequests().empty()) << "样本「" << sample.description << "」不该交出请求";

            const std::string reason = expectStreamRejected(connection, 1U);
            EXPECT_NE(reason.find(sample.expectedEscape), std::string::npos) << "样本「" << sample.description << "」的原因里没看到折开的形态：" << reason;
            // 反向判据：原始控制字节一个都不许留着，否则这行日志仍可被对端续写
            EXPECT_EQ(reason.find('\r'), std::string::npos) << "原因里带着原始回车：" << reason;
            EXPECT_EQ(reason.find('\n'), std::string::npos) << "原因里带着原始换行：" << reason;
            EXPECT_EQ(reason.find('\0'), std::string::npos) << "原因里带着原始 NUL：" << reason;
        }
    }

    /**
     * @brief 钉住请求头 content-length 的取值口径：非十进制取值、重复且冲突都按流错误拒绝
     * @details 与 h1 侧同一口径（RFC 9110 §8.6）：长度有歧义时中间设备与业务可能各按一种读法理解
     *          正文边界，正是请求走私的形态。这是流错误而不是连接错误：RST_STREAM 这条流，
     *          连接继续服务其它流。
     */
    TEST(Http2Connection, RejectsMalformedAndConflictingRequestContentLength)
    {
        const auto expectStreamRejected = [](const std::string &headerBlock)
        {
            Http2Connection connection;
            completeHandshake(connection);
            EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, headerBlock)), Http2ConnectionFeedStatus::NeedMore);
            EXPECT_TRUE(connection.takeRequests().empty()) << "长度有歧义的请求不得交给业务";

            const std::vector<Http2Frame> resetFrames = takeRstStreamFrames(connection);
            ASSERT_EQ(resetFrames.size(), 1U) << "应当中止这条流";
            Http2RstStreamPayload payload;
            std::string           errorText;
            ASSERT_TRUE(parseHttp2RstStreamPayload(resetFrames.front(), payload, &errorText)) << errorText;
            EXPECT_EQ(payload.errorCode, Http2ErrorCode::ProtocolError);
            EXPECT_FALSE(connection.hasFailed()) << "流错误不该终止连接：" << connection.errorMessage();
        };

        // 取值不是十进制数字
        expectStreamRejected(makeMinimalGetRequestBlock() + hpackLiteralField("content-length", "5x"));

        // 重复出现且前后冲突（5 与 6）
        expectStreamRejected(makeMinimalGetRequestBlock() + hpackLiteralField("content-length", "5") + hpackLiteralField("content-length", "6"));
    }

    /**
     * @brief 钉住 Host 与 :authority 必须指向同一个实体（RFC 9113 §8.3.1）
     * @details 不一致时按畸形中止这条流而不交给业务：本端选虚拟主机读的是 Host，而一个按 :authority
     *          分诊的前端会把同一个请求送到另一个站点——两份说法就是请求走私的入口。
     *          反向那一半同样要紧：归一化（去端口、折小写、去结尾根点）之后指同一实体的写法不能被拒，
     *          否则 `Host: example.com.` 这类合规范的写法会被自家闸门打掉，而拒错了比不拒更难查。
     */
    TEST(Http2Connection, RejectsHostHeaderDisagreeingWithAuthority)
    {
        const auto expectStreamRejected = [](const std::string &headerBlock)
        {
            Http2Connection connection;
            completeHandshake(connection);
            EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, headerBlock)), Http2ConnectionFeedStatus::NeedMore);
            EXPECT_TRUE(connection.takeRequests().empty()) << "权威说法有分歧的请求不得交给业务";

            const std::vector<Http2Frame> resetFrames = takeRstStreamFrames(connection);
            ASSERT_EQ(resetFrames.size(), 1U) << "应当中止这条流";
            Http2RstStreamPayload payload;
            std::string           errorText;
            ASSERT_TRUE(parseHttp2RstStreamPayload(resetFrames.front(), payload, &errorText)) << errorText;
            EXPECT_EQ(payload.errorCode, Http2ErrorCode::ProtocolError);
            EXPECT_FALSE(connection.hasFailed()) << "流错误不该终止连接：" << connection.errorMessage();
        };

        // 指向另一个实体
        expectStreamRejected(makeMinimalGetRequestBlock() + hpackLiteralField("host", "other.example"));

        const auto expectStreamAccepted = [](const std::string &headerBlock)
        {
            Http2Connection connection;
            completeHandshake(connection);
            EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, headerBlock)), Http2ConnectionFeedStatus::NeedMore);
            EXPECT_EQ(connection.takeRequests().size(), 1U) << "归一化之后同一个实体，不该被自家闸门拒掉";
        };

        // 大小写与结尾根点：两种 FQDN 写法指同一个站点
        expectStreamAccepted(makeMinimalGetRequestBlock() + hpackLiteralField("host", "EXAMPLE.com."));
        expectStreamAccepted(makeMinimalGetRequestBlock() + hpackLiteralField("host", "example.com"));
        // 端口不参与这一判：本端把这一对只当「是不是同一个实体」，而选虚拟主机用的同一份键本来就去端口
        expectStreamAccepted(makeMinimalGetRequestBlock() + hpackLiteralField("host", "example.com:8443"));
    }

    /**
     * @brief 钉住 :authority 与 host 的取值必须合 `uri-host[:端口]` 语法（与 h1 的 Host、h3 的两条通路同一份判据）
     * @details RFC 9113 §8.3.1 明写 http/https 的 :authority MUST NOT 带 userinfo，其余字符集取自
     *          RFC 9110 §7.2 的 `Host = uri-host [ ":" port ]`。判据本体住在 `findAuthorityFieldDefect`，
     *          h1/h2/h3 三条通道共用——同一个字节串走不同通道得出两种权威结论，就等于把「这条请求送到
     *          哪个站点」交给承载方式决定。两条通路各打一遍：只判 :authority 而放过同样非法的 host，
     *          是本端自己造出的分歧。
     */
    TEST(Http2Connection, RejectsAuthorityFieldsViolatingHostGrammar)
    {
        const auto expectStreamRejected = [](const std::string &headerBlock)
        {
            Http2Connection connection;
            completeHandshake(connection);
            static_cast<void>(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, headerBlock)));
            EXPECT_TRUE(connection.takeRequests().empty()) << "权威段不合法的请求不得交给业务";

            const std::vector<Http2Frame> resetFrames = takeRstStreamFrames(connection);
            ASSERT_EQ(resetFrames.size(), 1U) << "应当中止这条流";
            Http2RstStreamPayload payload;
            std::string           errorText;
            ASSERT_TRUE(parseHttp2RstStreamPayload(resetFrames.front(), payload, &errorText)) << errorText;
            EXPECT_EQ(payload.errorCode, Http2ErrorCode::ProtocolError);
        };

        const auto expectStreamAccepted = [](const std::string &headerBlock)
        {
            Http2Connection connection;
            completeHandshake(connection);
            EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, headerBlock)), Http2ConnectionFeedStatus::NeedMore);
            EXPECT_EQ(connection.takeRequests().size(), 1U) << "合语法的权威段被自家闸门拒了";
        };

        // 只改 :authority 的那一份写法：伪头带值
        const auto makeBlockWithAuthority = [](const std::string_view authorityValue)
        { return hpackIndexedField(2) + hpackIndexedField(6) + hpackIndexedField(4) + hpackLiteralField(1, authorityValue); };
        // 只改 host 的那一份写法：不带 :authority，把判据逼到普通字段那一支
        const auto makeBlockWithHost = [](const std::string_view hostValue)
        { return hpackIndexedField(2) + hpackIndexedField(6) + hpackIndexedField(4) + hpackLiteralField("host", hostValue); };

        for (const std::string_view invalidAuthority:
             {"user@example.com", "example.com/path", "example.com?x=1", "example.com#frag", "exa mple.com", "example.com:80:80", "example.com:http", "ex%a.com", "[::1", "[::1]x"})
        {
            expectStreamRejected(makeBlockWithAuthority(invalidAuthority));
            expectStreamRejected(makeBlockWithHost(invalidAuthority));
        }

        for (const std::string_view validAuthority:
             {"example.com", "Example.COM", "example.com.", "example.com:8443", "[::1]:8443", "xn--80ak6aa92e.com", "a_b.example.com", "127.0.0.1"})
        {
            expectStreamAccepted(makeBlockWithAuthority(validAuthority));
            expectStreamAccepted(makeBlockWithHost(validAuthority));
        }
    }

    /**
     * @brief 钉住重复 host 必须指向同一实体（RFC 9110 §7.2）：取值不一致按畸形中止这条流
     * @details 没有 :authority 可判时正是缺的那半格：两条不同的 host 此前会原样交给业务、选站取首条，
     *          而前端与共享缓存可能按另一条分诊——两份说法各走各的就是请求走私的入口。反向那一半
     *          同样要紧：归一化（去端口、折小写、去结尾根点）之后指同一实体的多条 host 不能被拒。
     */
    TEST(Http2Connection, RejectsConflictingDuplicateHostHeaders)
    {
        const auto expectStreamRejected = [](const std::string &headerBlock)
        {
            Http2Connection connection;
            completeHandshake(connection);
            EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, headerBlock)), Http2ConnectionFeedStatus::NeedMore);
            EXPECT_TRUE(connection.takeRequests().empty()) << "权威说法有分歧的请求不得交给业务";

            const std::vector<Http2Frame> resetFrames = takeRstStreamFrames(connection);
            ASSERT_EQ(resetFrames.size(), 1U) << "应当中止这条流";
            Http2RstStreamPayload payload;
            std::string           errorText;
            ASSERT_TRUE(parseHttp2RstStreamPayload(resetFrames.front(), payload, &errorText)) << errorText;
            EXPECT_EQ(payload.errorCode, Http2ErrorCode::ProtocolError);
            EXPECT_FALSE(connection.hasFailed()) << "流错误不该终止连接：" << connection.errorMessage();
        };

        const auto expectStreamAccepted = [](const std::string &headerBlock)
        {
            Http2Connection connection;
            completeHandshake(connection);
            EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, headerBlock)), Http2ConnectionFeedStatus::NeedMore);
            EXPECT_EQ(connection.takeRequests().size(), 1U) << "归一化之后同一个实体，不该被自家闸门拒掉";
        };

        // 不带 :authority 的最小 GET（:method GET + :scheme http + :path /）：把判据逼到「多条 host 之间」那一半
        const auto makeAuthoritylessGetBlock = []() { return hpackIndexedField(2) + hpackIndexedField(6) + hpackIndexedField(4); };

        // 两份 host 各说一套：必须在 intake 就被拒
        expectStreamRejected(makeAuthoritylessGetBlock() + hpackLiteralField("host", "first.example") + hpackLiteralField("host", "second.example"));
        // 带 :authority 时两条 host 里有一条与它不一致：与权威判据合起来覆盖两半
        expectStreamRejected(makeMinimalGetRequestBlock() + hpackLiteralField("host", "example.com") + hpackLiteralField("host", "other.example"));

        // 归一化之后同一实体：大小写、结尾根点、端口都不构成新的实体（与 :authority 那条判据同一份口径）
        expectStreamAccepted(makeAuthoritylessGetBlock() + hpackLiteralField("host", "EXAMPLE.com.") + hpackLiteralField("host", "example.com:8443"));
        // 与 :authority 指向同一实体的重复 host：取值一致即放行
        expectStreamAccepted(makeMinimalGetRequestBlock() + hpackLiteralField("host", "example.com") + hpackLiteralField("host", "EXAMPLE.com."));
    }

    /**
     * @brief 钉住：正文按 DATA 帧逐片交出，末片的 END_STREAM 把对端方向半关
     */
    TEST(Http2Connection, DeliversReceivedBodyDataAsSeparateEvents)
    {
        Http2Connection connection;
        completeHandshake(connection);

        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, makePostRequestBlock())), Http2ConnectionFeedStatus::NeedMore);
        const std::vector<Http2Request> requests = connection.takeRequests();
        ASSERT_EQ(requests.size(), 1U);
        EXPECT_EQ(requests[0].method, "POST");
        EXPECT_EQ(requests[0].path, "/upload");
        EXPECT_TRUE(requests[0].hasBody) << "HEADERS 没带 END_STREAM：正文随后会到";

        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Data, 0, 1U, "abc")), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Data, kHttp2FlagEndStream, 1U, "def")), Http2ConnectionFeedStatus::NeedMore);
        const std::vector<Http2ReceivedData> bodyParts = connection.takeReceivedData();
        ASSERT_EQ(bodyParts.size(), 2U);
        EXPECT_EQ(bodyParts[0].streamId, 1U);
        EXPECT_EQ(bodyParts[0].data, "abc");
        EXPECT_FALSE(bodyParts[0].endStream);
        EXPECT_EQ(bodyParts[1].data, "def");
        EXPECT_TRUE(bodyParts[1].endStream);

        Http2StreamState streamState{};
        ASSERT_TRUE(connection.tryGetStreamState(1U, streamState));
        EXPECT_EQ(streamState, Http2StreamState::HalfClosedRemote);

        // 空 DATA 帧也要交出（它可能只是为了带 END_STREAM）
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Data, kHttp2FlagEndStream, 1U, "")), Http2ConnectionFeedStatus::NeedMore);
        const std::vector<Http2Frame> resetFrames = takeRstStreamFrames(connection);
        EXPECT_EQ(resetFrames.size(), 1U) << "对端已经在流 1 上 END_STREAM，再发 DATA 是流错误 STREAM_CLOSED";
        Http2RstStreamPayload payload;
        std::string           errorText;
        ASSERT_TRUE(parseHttp2RstStreamPayload(resetFrames.front(), payload, &errorText)) << errorText;
        EXPECT_EQ(payload.errorCode, Http2ErrorCode::StreamClosed);
        EXPECT_FALSE(connection.hasFailed()) << "流错误不该终止连接：" << connection.errorMessage();
    }

    /**
     * @brief 钉住：响应头与两片正文的出帧顺序、:status 的编码字节、末片 DATA 带 END_STREAM
     */
    TEST(Http2Connection, SendsResponseHeadersAndDataFramesInOrder)
    {
        Http2Connection connection;
        completeHandshake(connection);
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, makeRfc7541FirstRequestBlock())),
                  Http2ConnectionFeedStatus::NeedMore);
        ASSERT_EQ(connection.takeRequests().size(), 1U);

        std::string errorText;
        ASSERT_EQ(connection.sendResponseHeaders(1U, 200U, {{"content-type", "text/plain"}}, false, &errorText), Http2ResponseSendStatus::Sent) << errorText;
        ASSERT_EQ(connection.sendResponseData(1U, "Hello, ", false, &errorText), Http2ResponseSendStatus::Sent) << errorText;
        ASSERT_EQ(connection.sendResponseData(1U, "world!", true, &errorText), Http2ResponseSendStatus::Sent) << errorText;

        const std::vector<Http2Frame> frames = parseFrames(connection.takeOutgoingBytes());
        ASSERT_EQ(frames.size(), 3U) << "响应头 + 两片正文";
        EXPECT_EQ(frames[0].header.type, Http2FrameType::Headers);
        EXPECT_EQ(frames[0].header.streamId, 1U);
        EXPECT_EQ(frames[0].header.flags, kHttp2FlagEndHeaders) << "响应有正文，END_STREAM 不该落在 HEADERS 上";
        // :status: 200 命中静态表索引 8（RFC 7541 Appendix A），编码成单字节 0x88
        ASSERT_FALSE(frames[0].payload.empty());
        EXPECT_EQ(frames[0].payload.front(), static_cast<char>(0x88));
        const std::vector<HpackHeaderField> responseFields = decodeResponseHeaderBlock(frames[0].payload);
        ASSERT_GE(responseFields.size(), 2U);
        EXPECT_EQ(responseFields[0].name, ":status") << "伪头必须排在最前（§8.3）";
        EXPECT_EQ(responseFields[0].value, "200");
        EXPECT_EQ(findHeaderValue(responseFields, "content-type"), "text/plain");

        EXPECT_EQ(frames[1].header.type, Http2FrameType::Data);
        EXPECT_EQ(frames[1].payload, "Hello, ");
        EXPECT_EQ(frames[1].header.flags, 0U);
        EXPECT_EQ(frames[2].header.type, Http2FrameType::Data);
        EXPECT_EQ(frames[2].payload, "world!");
        EXPECT_EQ(frames[2].header.flags, kHttp2FlagEndStream) << "末片 DATA 必须带 END_STREAM";

        // 请求与响应都 END_STREAM：这条流整条终止
        Http2StreamState streamState{};
        ASSERT_TRUE(connection.tryGetStreamState(1U, streamState));
        EXPECT_EQ(streamState, Http2StreamState::Closed);
        EXPECT_EQ(connection.openStreamCount(), 0U);
    }

    /**
     * @brief 钉住：正文按对端通告的 SETTINGS_MAX_FRAME_SIZE 分片
     */
    TEST(Http2Connection, SplitsResponseDataByPeerMaximumFrameSize)
    {
        Http2Connection connection;
        completeHandshake(connection, {namedSetting(Http2SettingIdentifier::MaxFrameSize, kHttp2DefaultMaximumFrameSize)});
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, makeMinimalGetRequestBlock())),
                  Http2ConnectionFeedStatus::NeedMore);
        static_cast<void>(connection.takeRequests());

        // 24000 字节 > 16384：必须切成两帧，末片带 END_STREAM
        const std::string body(24000U, 'x');
        std::string       errorText;
        ASSERT_EQ(connection.sendResponseData(1U, body, true, &errorText), Http2ResponseSendStatus::Sent) << errorText;
        const std::vector<Http2Frame> frames = parseFrames(connection.takeOutgoingBytes());
        ASSERT_EQ(frames.size(), 2U);
        EXPECT_EQ(frames[0].payload.size(), static_cast<std::size_t>(kHttp2DefaultMaximumFrameSize));
        EXPECT_EQ(frames[1].payload.size(), body.size() - static_cast<std::size_t>(kHttp2DefaultMaximumFrameSize));
        EXPECT_EQ(frames[1].header.flags, kHttp2FlagEndStream);
        EXPECT_EQ(frames[0].payload + frames[1].payload, body) << "分片必须无损还原";
    }

    /**
     * @brief 钉住：响应头块超过对端 MAX_FRAME_SIZE 时拆成 HEADERS + CONTINUATION（§4.3、§6.10）
     */
    TEST(Http2Connection, SplitsResponseHeaderBlockAcrossContinuationFrames)
    {
        Http2Connection connection;
        completeHandshake(connection);
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, makeMinimalGetRequestBlock())),
                  Http2ConnectionFeedStatus::NeedMore);
        static_cast<void>(connection.takeRequests());

        // 一条 20000 字节的响应头值：编码后必然超过 16384 的单帧上限
        const std::string bigValue(20000U, 'v');
        std::string       errorText;
        ASSERT_EQ(connection.sendResponseHeaders(1U, 200U, {{"x-big", bigValue}}, false, &errorText), Http2ResponseSendStatus::Sent) << errorText;
        const std::vector<Http2Frame> frames = parseFrames(connection.takeOutgoingBytes());
        ASSERT_EQ(frames.size(), 2U) << "头块放不进一帧时必须续 CONTINUATION";
        EXPECT_EQ(frames[0].header.type, Http2FrameType::Headers);
        EXPECT_EQ(frames[0].header.streamId, 1U);
        EXPECT_EQ(frames[0].header.flags, 0U) << "END_HEADERS 不在第一帧上";
        EXPECT_EQ(frames[0].payload.size(), static_cast<std::size_t>(kHttp2DefaultMaximumFrameSize));
        EXPECT_EQ(frames[1].header.type, Http2FrameType::Continuation);
        EXPECT_EQ(frames[1].header.flags, kHttp2FlagEndHeaders);
        EXPECT_EQ(frames[1].header.streamId, 1U);

        // 拼接回来的头块必须原样解出 :status 与那条大头部。对端的解码器按它自己的字段长度上限建：
        // 本用例要验的是「头块跨帧拼接」，因此把上限放大到装得下这 20000 字节的值。
        HpackDecoder                  peerDecoder(HpackDecoderLimits{.maximumDynamicTableSizeByteCount = kHpackDefaultDynamicTableSizeByteCount,
                                                                     .maximumHeaderListByteCount       = 64U * 1024U,
                                                                     .maximumHeaderFieldNameLength     = 256U,
                                                                     .maximumHeaderFieldValueLength    = 64U * 1024U});
        std::vector<HpackHeaderField> responseFields;
        std::string                   decodeErrorText;
        ASSERT_TRUE(peerDecoder.decode(frames[0].payload + frames[1].payload, responseFields, &decodeErrorText)) << decodeErrorText;
        EXPECT_EQ(findHeaderValue(responseFields, ":status"), "200");
        EXPECT_EQ(findHeaderValue(responseFields, "x-big"), bigValue);
    }

    /**
     * @brief 钉住：连接级的待发合计把各条流的排队加起来，某条流排空后跟着回落
     * @details 会话的待发闸门有一道按整条连接算的，读的就是这个数。只有单流那道闸时，
     *          「逐流各卡一点」是条与并发流数同增的乘法，绕得开单流上限
     */
    TEST(Http2Connection, TotalsPendingResponseBytesAcrossStreams)
    {
        Http2Connection connection;
        completeHandshake(connection, {namedSetting(Http2SettingIdentifier::InitialWindowSize, 5U)});
        for (const std::uint32_t streamId: {1U, 3U})
        {
            ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, streamId, makeMinimalGetRequestBlock())),
                      Http2ConnectionFeedStatus::NeedMore);
        }
        static_cast<void>(connection.takeRequests());
        static_cast<void>(connection.takeOutgoingBytes());
        EXPECT_EQ(connection.totalPendingResponseByteCount(), 0U) << "还没写正文就不该有排队";

        std::string errorText;
        ASSERT_EQ(connection.sendResponseData(1U, std::string(40U, 'a'), false, &errorText), Http2ResponseSendStatus::Sent) << errorText;
        ASSERT_EQ(connection.sendResponseData(3U, std::string(40U, 'b'), false, &errorText), Http2ResponseSendStatus::Sent) << errorText;

        // 每条流只出得去 5 字节（流级窗口名额），整段缓冲仍占着本端内存：合计要等于两条流之和
        EXPECT_EQ(connection.pendingResponseByteCount(1U), 40U);
        EXPECT_EQ(connection.pendingResponseByteCount(3U), 40U);
        EXPECT_EQ(connection.totalPendingResponseByteCount(), 80U) << "连接级闸门看的是合计，逐流各卡一点也要算进来";

        // 一条流的窗口放开、排空，合计跟着回落；另一条不受影响
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::WindowUpdate, 0, 1U, makeBigEndian32(35U))), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_EQ(connection.pendingResponseByteCount(1U), 0U);
        EXPECT_EQ(connection.totalPendingResponseByteCount(), 40U);
    }

    /**
     * @brief 钉住：一帧装得下、两个窗口都放行时，正文直接成帧且窗口照实扣
     * @details 直接成帧与排队续发两条路必须交出逐字相同的字节，判据取仓库自己的 DATA 帧编码器；
     *          窗口扣错会由后半段「还差一字节只能排队」当场报出来。这条优化省掉的是排队那一趟
     *          整段往返与一次按正文长度现取的分配（实测 16 KiB 多 160 ns、256 KiB 多 3.8 µs），
     *          那一面由微基准的 h2-body-enqueue-* 两对用例守。
     */
    TEST(Http2Connection, FramesFittingSegmentWithoutParkingItAndChargesTheWindow)
    {
        Http2Connection connection;
        // 流级窗口 10 字节（§6.9.2：peer 的 SETTINGS_INITIAL_WINDOW_SIZE 只改流级窗口，连接级仍是 65535）
        completeHandshake(connection, {namedSetting(Http2SettingIdentifier::InitialWindowSize, 10U)});
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, makeMinimalGetRequestBlock())),
                  Http2ConnectionFeedStatus::NeedMore);
        static_cast<void>(connection.takeRequests());
        static_cast<void>(connection.takeOutgoingBytes());

        std::string       errorText;
        const std::string fittingSegment(10U, 'a');
        ASSERT_EQ(connection.sendResponseData(1U, fittingSegment, false, &errorText), Http2ResponseSendStatus::Sent) << errorText;
        EXPECT_EQ(connection.takeOutgoingBytes(), encodeHttp2DataFrame(fittingSegment, false, 1U)) << "直接成帧的字节与队列路不一致";
        EXPECT_EQ(connection.pendingResponseByteCount(1U), 0U) << "这一段已整帧排出，却仍有正文挂在该流队列上";

        // 窗口已被上一段用满：这一字节只能排队，且收尾标记不能提前落到流上
        ASSERT_EQ(connection.sendResponseData(1U, "z", true, &errorText), Http2ResponseSendStatus::Sent) << errorText;
        EXPECT_TRUE(connection.takeOutgoingBytes().empty()) << "流级窗口已耗尽，却仍然出了帧";
        EXPECT_EQ(connection.pendingResponseByteCount(1U), 1U) << "排队的那一字节没留在该流队列里";

        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::WindowUpdate, 0, 1U, makeBigEndian32(1U))), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_EQ(connection.takeOutgoingBytes(), encodeHttp2DataFrame("z", true, 1U)) << "窗口还回来后续发的末片字节不对（END_STREAM 应落在它上面）";
        Http2StreamState streamState{};
        ASSERT_TRUE(connection.tryGetStreamState(1U, streamState));
        EXPECT_EQ(streamState, Http2StreamState::Closed) << "两端都交出了 END_STREAM，这条流该终止（§5.1）";
    }

    /**
     * @brief 钉住：没有正文只收尾时，直接成帧那一路与队列路交出同一个零长 DATA 帧
     * @details 零长段是「本端结束这条流」的唯一写法之一，两路都必须交出一个带 END_STREAM 的空 DATA 帧，
     *          且它不占窗口（§6.1）
     */
    TEST(Http2Connection, FramesEmptyEndingSegmentAsZeroLengthData)
    {
        Http2Connection connection;
        completeHandshake(connection);
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, makeMinimalGetRequestBlock())),
                  Http2ConnectionFeedStatus::NeedMore);
        static_cast<void>(connection.takeRequests());
        static_cast<void>(connection.takeOutgoingBytes());

        std::string errorText;
        ASSERT_EQ(connection.sendResponseData(1U, "", true, &errorText), Http2ResponseSendStatus::Sent) << errorText;
        EXPECT_EQ(connection.takeOutgoingBytes(), encodeHttp2DataFrame(std::string_view{}, true, 1U));
    }

    /**
     * @brief 钉住：流级窗口不足的数据不出帧，窗口以 WINDOW_UPDATE 或 SETTINGS 增量还回来后续发
     */
    TEST(Http2Connection, HoldsDataUntilTheStreamWindowAllowsSending)
    {
        Http2Connection connection;
        completeHandshake(connection, {namedSetting(Http2SettingIdentifier::InitialWindowSize, 10U)});
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, makeMinimalGetRequestBlock())),
                  Http2ConnectionFeedStatus::NeedMore);
        static_cast<void>(connection.takeRequests());

        std::string errorText;
        ASSERT_EQ(connection.sendResponseData(1U, std::string(30U, 'a'), true, &errorText), Http2ResponseSendStatus::Sent) << errorText;
        std::vector<Http2Frame> frames = parseFrames(connection.takeOutgoingBytes());
        ASSERT_EQ(frames.size(), 1U) << "只有 10 字节的名额，第二帧不该出现";
        EXPECT_EQ(frames[0].payload.size(), 10U);
        EXPECT_EQ(frames[0].header.flags, 0U) << "队列里还有数据，END_STREAM 不许提前发";
        static_cast<void>(connection.takeReceivedData());

        // 对端把 SETTINGS_INITIAL_WINDOW_SIZE 调到 15（增量 +5）：ACK 之后续发 5 字节
        EXPECT_EQ(feed(connection, makeSettingsFrame({namedSetting(Http2SettingIdentifier::InitialWindowSize, 15U)})), Http2ConnectionFeedStatus::NeedMore);
        frames = parseFrames(connection.takeOutgoingBytes());
        ASSERT_EQ(frames.size(), 2U) << "先回 SETTINGS ACK，再续发正文";
        EXPECT_EQ(frames[0].header.type, Http2FrameType::Settings);
        EXPECT_EQ(frames[0].header.flags, kHttp2FlagAcknowledge);
        EXPECT_EQ(frames[1].header.type, Http2FrameType::Data);
        EXPECT_EQ(frames[1].payload.size(), 5U);

        // 流级窗口补 7 字节：再发 7
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::WindowUpdate, 0, 1U, makeBigEndian32(7U))), Http2ConnectionFeedStatus::NeedMore);
        frames = parseFrames(connection.takeOutgoingBytes());
        ASSERT_EQ(frames.size(), 1U);
        EXPECT_EQ(frames[0].payload.size(), 7U);

        // 连接级窗口的更新解不开流级窗口已用尽的流
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::WindowUpdate, 0, 0, makeBigEndian32(20U))), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_TRUE(connection.takeOutgoingBytes().empty()) << "流级窗口是 0，连接级窗口再大也发不出去";

        // 流级窗口补 8 字节：正好排空队列，END_STREAM 落在这一帧上
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::WindowUpdate, 0, 1U, makeBigEndian32(8U))), Http2ConnectionFeedStatus::NeedMore);
        frames = parseFrames(connection.takeOutgoingBytes());
        ASSERT_EQ(frames.size(), 1U);
        EXPECT_EQ(frames[0].payload.size(), 8U);
        EXPECT_EQ(frames[0].header.flags, kHttp2FlagEndStream);
        EXPECT_EQ(frames[0].payload, std::string(8U, 'a'));
        Http2StreamState streamState{};
        ASSERT_TRUE(connection.tryGetStreamState(1U, streamState));
        EXPECT_EQ(streamState, Http2StreamState::Closed);
    }

    /**
     * @brief 钉住：连接级窗口同样卡住发送，必须等它的 WINDOW_UPDATE 才续发
     */
    TEST(Http2Connection, HoldsDataUntilTheConnectionWindowCatchesUp)
    {
        Http2Connection connection;
        completeHandshake(connection);
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, makeMinimalGetRequestBlock())),
                  Http2ConnectionFeedStatus::NeedMore);
        static_cast<void>(connection.takeRequests());

        // 70000 字节 > 连接级窗口的 65535：先发满窗口，剩下的排队
        const std::string body(70000U, 'b');
        std::string       errorText;
        ASSERT_EQ(connection.sendResponseData(1U, body, true, &errorText), Http2ResponseSendStatus::Sent) << errorText;
        std::size_t sentByteCount = 0;
        for (const Http2Frame &frame: parseFrames(connection.takeOutgoingBytes()))
        {
            EXPECT_EQ(frame.header.type, Http2FrameType::Data);
            sentByteCount += frame.payload.size();
        }
        EXPECT_EQ(sentByteCount, static_cast<std::size_t>(kHttp2InitialWindowSizeByteCount)) << "一次最多只能送出连接级窗口的大小";

        // 只补流级窗口：连接级窗口已用尽，仍然发不出去
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::WindowUpdate, 0, 1U, makeBigEndian32(100U))), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_TRUE(connection.takeOutgoingBytes().empty()) << "连接级窗口是 0，流级窗口再大也发不出去";

        // 连接级窗口补 10000，但流级窗口只剩 100：这一轮只能续发 100 字节
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::WindowUpdate, 0, 0, makeBigEndian32(10000U))), Http2ConnectionFeedStatus::NeedMore);
        std::vector<Http2Frame> frames = parseFrames(connection.takeOutgoingBytes());
        ASSERT_EQ(frames.size(), 1U);
        EXPECT_EQ(frames[0].payload.size(), 100U);
        EXPECT_EQ(frames[0].header.flags, 0U) << "队列里还剩 4365 字节，END_STREAM 不许提前发";

        // 流级窗口补足剩下的 4365：队列排空，END_STREAM 落在最后一帧上
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::WindowUpdate, 0, 1U, makeBigEndian32(4365U))), Http2ConnectionFeedStatus::NeedMore);
        frames = parseFrames(connection.takeOutgoingBytes());
        ASSERT_EQ(frames.size(), 1U);
        EXPECT_EQ(frames[0].payload.size(), 4365U);
        EXPECT_EQ(frames[0].header.flags, kHttp2FlagEndStream);
    }

    /**
     * @brief 钉住：消费掉对端正文后按量回 WINDOW_UPDATE（连接级与流级各一条），没到阈值就先攒着
     */
    TEST(Http2Connection, CreditsConsumedDataWithWindowUpdates)
    {
        Http2Connection connection;
        completeHandshake(connection);
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, makePostRequestBlock())), Http2ConnectionFeedStatus::NeedMore);
        static_cast<void>(connection.takeRequests());

        // 三片共 32868 字节：单帧不超过 16384，总量超过半个窗口（32767）但不越接收窗口，不该判错
        const std::string firstChunk(16384U, 'a');
        const std::string secondChunk(16384U, 'b');
        const std::string thirdChunk(100U, 'c');
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Data, 0, 1U, firstChunk)), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Data, 0, 1U, secondChunk)), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Data, kHttp2FlagEndStream, 1U, thirdChunk)), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_FALSE(connection.hasFailed()) << connection.errorMessage();

        const std::vector<Http2ReceivedData> receivedData = connection.takeReceivedData();
        ASSERT_EQ(receivedData.size(), 3U);
        EXPECT_EQ(receivedData[0].data, firstChunk);
        EXPECT_EQ(receivedData[0].flowControlByteCount, firstChunk.size()) << "流控账要按帧负载原长记";
        EXPECT_TRUE(receivedData[2].endStream);

        std::string errorText;
        // 第一片消费完还没到半个窗口：按阈值策略先攒着，一个字节都不发
        ASSERT_TRUE(connection.creditReceivedData(1U, receivedData[0].flowControlByteCount, &errorText)) << errorText;
        EXPECT_TRUE(connection.takeOutgoingBytes().empty()) << "没到半个窗口的消费量不该逐帧回敬 WINDOW_UPDATE";

        // 第二片消费完累计 32768 >= 32767：连接级与流级各回一条，增量就是累计消费量
        ASSERT_TRUE(connection.creditReceivedData(1U, receivedData[1].flowControlByteCount, &errorText)) << errorText;
        const std::vector<Http2Frame> updateFrames = parseFrames(connection.takeOutgoingBytes());
        ASSERT_EQ(updateFrames.size(), 2U) << "连接级与流级窗口都要还";
        EXPECT_EQ(updateFrames[0].header.streamId, 0U) << "先还连接级窗口";
        EXPECT_EQ(updateFrames[1].header.streamId, 1U) << "再还流级窗口";
        for (const Http2Frame &frame: updateFrames)
        {
            EXPECT_EQ(frame.header.type, Http2FrameType::WindowUpdate);
            Http2WindowUpdatePayload payload;
            std::string              parseErrorText;
            ASSERT_TRUE(parseHttp2WindowUpdatePayload(frame, payload, &parseErrorText)) << parseErrorText;
            EXPECT_EQ(payload.windowSizeIncrement, firstChunk.size() + secondChunk.size()) << "增量应当等于这一段累计消费量";
        }

        // 第三片（100 字节）消费掉：没到下一轮阈值，仍然不发帧
        ASSERT_TRUE(connection.creditReceivedData(1U, receivedData[2].flowControlByteCount, &errorText)) << errorText;
        EXPECT_TRUE(connection.takeOutgoingBytes().empty());

        // 契约面：连接失败之后不再受理消费回报
        Http2Connection failedConnection;
        completeHandshake(failedConnection);
        ASSERT_EQ(feed(failedConnection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 2U, makeMinimalGetRequestBlock())),
                  Http2ConnectionFeedStatus::Failed);
        static_cast<void>(failedConnection.takeOutgoingBytes());
        EXPECT_FALSE(failedConnection.creditReceivedData(2U, 16U, &errorText));
        EXPECT_FALSE(errorText.empty()) << "失败必须给出中文原因";
        EXPECT_TRUE(failedConnection.creditReceivedData(2U, 0U, &errorText)) << "零字节消费是空操作，不算失败";
    }

    /**
     * @brief 钉住：对端发出的 DATA 突破接收窗口时判连接错误 FLOW_CONTROL_ERROR（§6.9.1）
     */
    TEST(Http2Connection, RejectsDataBeyondTheReceiveWindow)
    {
        Http2Connection connection;
        completeHandshake(connection);
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, makePostRequestBlock())), Http2ConnectionFeedStatus::NeedMore);
        static_cast<void>(connection.takeRequests());

        // 帧层单帧上限是 16384，因此用 4 片凑出 65536 > 65535：最后一片必然把窗口扣成负数
        const std::string chunk(16384U, 'x');
        for (int frameIndex = 0; frameIndex < 3; ++frameIndex)
        {
            EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Data, 0, 1U, chunk)), Http2ConnectionFeedStatus::NeedMore);
            EXPECT_FALSE(connection.hasFailed()) << "前 3 片应当合法：" << connection.errorMessage();
        }
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Data, 0, 1U, chunk)), Http2ConnectionFeedStatus::Failed);
        EXPECT_EQ(connection.errorCode(), Http2ErrorCode::FlowControlError);
        EXPECT_NE(connection.errorMessage().find("接收窗口"), std::string::npos) << connection.errorMessage();
        EXPECT_EQ(takeGoAwayErrorCode(connection.takeOutgoingBytes()), Http2ErrorCode::FlowControlError);
    }

    /**
     * @brief 钉住：已终止流上被忽略的在途 DATA 也要把连接级窗口还回去（否则连接窗口会被慢慢吃掉）
     */
    TEST(Http2Connection, ReturnsConnectionWindowForIgnoredDataOnTerminatedStreams)
    {
        Http2Connection connection;
        completeHandshake(connection);

        // 本端因为请求头不合规 RST 掉流 1：其后到达的 DATA 属于对端的在途数据，按 §5.1 忽略
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, hpackIndexedField(2) + hpackIndexedField(6))),
                  Http2ConnectionFeedStatus::NeedMore);
        EXPECT_EQ(takeRstStreamFrames(connection).size(), 1U);

        // 攒够半个连接窗口（32767）的忽略数据：连接级窗口必须因此回一次 WINDOW_UPDATE
        const std::string chunk(16384U, 'y');
        for (int frameIndex = 0; frameIndex < 3; ++frameIndex)
        {
            EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Data, 0, 1U, chunk)), Http2ConnectionFeedStatus::NeedMore);
        }
        EXPECT_FALSE(connection.hasFailed()) << connection.errorMessage();
        EXPECT_TRUE(connection.takeReceivedData().empty()) << "已终止的流不再交出正文";

        const std::vector<Http2Frame> updateFrames = parseFrames(connection.takeOutgoingBytes());
        ASSERT_EQ(updateFrames.size(), 1U) << "被丢弃的正文消费在连接级窗口上，应当回一条 WINDOW_UPDATE";
        EXPECT_EQ(updateFrames[0].header.type, Http2FrameType::WindowUpdate);
        EXPECT_EQ(updateFrames[0].header.streamId, 0U) << "流已终止：只还连接级窗口，不发流级帧";
    }

    /**
     * @brief 钉住：窗口增益导致窗口超过 2^31-1 时按 §6.9.1 分「流级 RST_STREAM / 连接级 GOAWAY」两种了结
     * @details 旧断言把流级溢出也判成连接错误（GOAWAY + 连接失败），依据是 §6.9.1 的原文：
     *          「If a sender receives a WINDOW_UPDATE that causes a flow-control window to exceed this
     *          maximum, it MUST terminate either the stream or the connection, as appropriate. For
     *          streams, the sender sends a RST_STREAM with an error code of FLOW_CONTROL_ERROR; for the
     *          connection, a GOAWAY frame with an error code of FLOW_CONTROL_ERROR is sent.」
     *          按旧行为，一个对端只要对某条流发一次越界的 WINDOW_UPDATE，就能带走整条连接上所有在途流。
     *          h2spec 的 6.9.1.3 判的就是这个（Expected: RST_STREAM(FLOW_CONTROL_ERROR)）。
     */
    TEST(Http2Connection, RejectsWindowUpdateThatOverflowsTheWindow)
    {
        const std::string maximumIncrement = "\x7f\xff\xff\xff"; // 2^31-1
        // 连接级窗口溢出：65535 + (2^31-1) 超过上限
        Http2Connection connectionLevel;
        completeHandshake(connectionLevel);
        EXPECT_EQ(feed(connectionLevel, makeFrame(Http2FrameType::WindowUpdate, 0, 0, maximumIncrement)), Http2ConnectionFeedStatus::Failed);
        EXPECT_EQ(connectionLevel.errorCode(), Http2ErrorCode::FlowControlError);
        EXPECT_NE(connectionLevel.errorMessage().find("连接级发送窗口"), std::string::npos) << connectionLevel.errorMessage();

        // 流级窗口溢出：流窗口初值 65535，同样加上 2^31-1 就越界——但只该结这条流
        Http2Connection streamLevel;
        completeHandshake(streamLevel);
        ASSERT_EQ(feed(streamLevel, makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, makePostRequestBlock())), Http2ConnectionFeedStatus::NeedMore);
        const Http2ConnectionFeedStatus overflowStatus = feed(streamLevel, makeFrame(Http2FrameType::WindowUpdate, 0, 1U, maximumIncrement));
        EXPECT_EQ(overflowStatus, Http2ConnectionFeedStatus::NeedMore) << "流级溢出不该让连接进入失败态（失败只结这条流）";
        EXPECT_NE(streamLevel.errorCode(), Http2ErrorCode::FlowControlError);

        const std::vector<Http2Frame> resetFrames = takeRstStreamFrames(streamLevel);
        ASSERT_EQ(resetFrames.size(), 1U) << "流级窗口溢出应当只回一条 RST_STREAM";
        EXPECT_EQ(resetFrames.front().header.streamId, 1U);
        Http2RstStreamPayload reset;
        std::string           resetErrorText;
        ASSERT_TRUE(parseHttp2RstStreamPayload(resetFrames.front(), reset, &resetErrorText)) << resetErrorText;
        EXPECT_EQ(reset.errorCode, Http2ErrorCode::FlowControlError);
    }

    /**
     * @brief 钉住：窗口正好等于 2^31-1 合法，再多 1 字节才判错（边界取上界本身而不是上界加一）
     */
    TEST(Http2Connection, AcceptsWindowExactlyAtTheLimit)
    {
        Http2Connection connection;
        completeHandshake(connection, {namedSetting(Http2SettingIdentifier::InitialWindowSize, kHttp2MaximumWindowSizeByteCount)});
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, makePostRequestBlock())), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_FALSE(connection.hasFailed()) << "2^31-1 是合法窗口：" << connection.errorMessage();

        // 再加 1 字节就越界：§6.9.1 对流级要求 RST_STREAM(FLOW_CONTROL_ERROR)，连接继续服务其它流
        // （旧断言把它写成连接失败，与下面 RejectsWindowUpdateThatOverflowsTheWindow 一并更正）
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::WindowUpdate, 0, 1U, makeBigEndian32(1U))), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_FALSE(connection.hasFailed()) << "流级窗口越界只该结这条流：" << connection.errorMessage();
        const std::vector<Http2Frame> resetFrames = takeRstStreamFrames(connection);
        ASSERT_EQ(resetFrames.size(), 1U);
        Http2RstStreamPayload reset;
        std::string           resetErrorText;
        ASSERT_TRUE(parseHttp2RstStreamPayload(resetFrames.front(), reset, &resetErrorText)) << resetErrorText;
        EXPECT_EQ(reset.errorCode, Http2ErrorCode::FlowControlError);
    }

    /**
     * @brief 钉住：并发流数达到上限时新流回 REFUSED_STREAM，腾出名额后其余流照常服务（§5.1.2）
     */
    TEST(Http2Connection, RefusesStreamsBeyondMaximumConcurrentStreams)
    {
        Http2ConnectionConfiguration configuration;
        configuration.maximumConcurrentStreams = 2U;
        Http2Connection connection(configuration);
        completeHandshake(connection);

        // 两条流都不带 END_STREAM：它们会一直占着并发名额
        for (const std::uint32_t streamId: {1U, 3U})
        {
            EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, streamId, makePostRequestBlock())), Http2ConnectionFeedStatus::NeedMore);
        }
        EXPECT_EQ(connection.openStreamCount(), 2U);
        EXPECT_EQ(connection.takeRequests().size(), 2U);

        // 第三条流被拒：REFUSED_STREAM，且不交出请求
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 5U, makePostRequestBlock())), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_FALSE(connection.hasFailed()) << "并发超限是流错误，连接继续：" << connection.errorMessage();
        EXPECT_TRUE(connection.takeRequests().empty());
        const std::vector<Http2Frame> resetFrames = takeRstStreamFrames(connection);
        ASSERT_EQ(resetFrames.size(), 1U);
        EXPECT_EQ(resetFrames.front().header.streamId, 5U);
        Http2RstStreamPayload payload;
        std::string           errorText;
        ASSERT_TRUE(parseHttp2RstStreamPayload(resetFrames.front(), payload, &errorText)) << errorText;
        EXPECT_EQ(payload.errorCode, Http2ErrorCode::RefusedStream);
        EXPECT_NE(connection.lastStreamErrorMessage().find("并发流数"), std::string::npos) << connection.lastStreamErrorMessage();
        Http2StreamState streamState{};
        ASSERT_TRUE(connection.tryGetStreamState(5U, streamState));
        EXPECT_EQ(streamState, Http2StreamState::Closed);

        // 对端 RST 掉流 1 之后，流 7 又能被服务
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::RstStream, 0, 1U, makeBigEndian32(8U))), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_EQ(connection.openStreamCount(), 1U);
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 7U, makeMinimalGetRequestBlock())),
                  Http2ConnectionFeedStatus::NeedMore);
        const std::vector<Http2Request> requests = connection.takeRequests();
        ASSERT_EQ(requests.size(), 1U);
        EXPECT_EQ(requests[0].streamId, 7U);
    }

    /**
     * @brief 钉住：RST_STREAM 终止过的流，其上的在途帧一律忽略（不判错、不回帧）
     */
    TEST(Http2Connection, IgnoresFramesOnStreamsTerminatedByReset)
    {
        Http2Connection connection;
        completeHandshake(connection);

        // 本端因为请求头不合规 RST 掉流 1
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, hpackIndexedField(2) + hpackIndexedField(6))),
                  Http2ConnectionFeedStatus::NeedMore);
        EXPECT_EQ(takeRstStreamFrames(connection).size(), 1U);

        // 对端可能还没看到 RST_STREAM：它在这条流上补发的帧必须被忽略而不是再判错
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Data, 0, 1U, "late")), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::WindowUpdate, 0, 1U, makeBigEndian32(16U))), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::RstStream, 0, 1U, makeBigEndian32(8U))), Http2ConnectionFeedStatus::NeedMore);
        // 头块同样被丢弃，但字节必须解码：带增量索引的表示已经改动了本端解码器的动态表
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, makeMinimalGetRequestBlock())),
                  Http2ConnectionFeedStatus::NeedMore);

        EXPECT_FALSE(connection.hasFailed()) << connection.errorMessage();
        EXPECT_TRUE(connection.takeRequests().empty()) << "已终止的流不再交出请求";
        EXPECT_TRUE(connection.takeReceivedData().empty()) << "已终止的流不再交出正文";
        EXPECT_TRUE(connection.takeOutgoingBytes().empty()) << "忽略语义下不得回敬任何控制帧";
    }

    /**
     * @brief 钉住：对端 RST_STREAM 之后再来的 DATA / HEADERS 按流错误 STREAM_CLOSED 回敬，且只回敬一次
     * @details §5.1「closed」段把两种终止分开写：本端发过 RST 之后的帧 MUST ignore（那些帧对端撤不
     *          回来）；而收到对端的 RST 之后再来的帧要按流错误 STREAM_CLOSED 处理。TCP 按序到达保证
     *          后者排在那枚 RST 之后，属明知故犯，不能沿用前一支的宽容——h2spec 5.1/8 与 5.1/9 判的就是
     *          这里，原先一律忽略的表现是对端超时。回敬一次就把终止方式改记成「本端复位」，其后的同类帧
     *          转为忽略（§5.4.2：一个流上通常不该发第二枚 RST_STREAM）。
     */
    TEST(Http2Connection, AnswersStreamClosedOnceForFramesAfterPeerReset)
    {
        Http2Connection connection;
        completeHandshake(connection);
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, makePostRequestBlock())), Http2ConnectionFeedStatus::NeedMore);
        static_cast<void>(connection.takeRequests());
        static_cast<void>(connection.takeOutgoingBytes());

        // 对端取消这条流：此刻本端不该回敬任何东西（§5.4.2 明令不得因 RST_STREAM 回敬 RST_STREAM）
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::RstStream, 0, 1U, makeBigEndian32(8U))), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_TRUE(connection.takeOutgoingBytes().empty());

        ASSERT_TRUE(feedsAndAnswersStreamClosed(connection, makeFrame(Http2FrameType::Data, 0, 1U, "late"), "取消之后补发的 DATA"));
        EXPECT_FALSE(connection.hasFailed()) << "这是流错误，连接应当继续：" << connection.errorMessage();

        // 第二条同类帧不再回敬：同一件事说一遍就够
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Data, 0, 1U, "again")), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_TRUE(takeRstStreamFrames(connection).empty()) << "回敬只发生一次";
        EXPECT_TRUE(connection.takeOutgoingBytes().empty()) << "第二次之后回到忽略语义，不该再回任何帧";

        // 头块走同一条判据：换一个连接重做一遍，取消之后补发的 HEADERS 同样回敬一枚
        Http2Connection headerCase;
        completeHandshake(headerCase);
        ASSERT_EQ(feed(headerCase, makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, makePostRequestBlock())), Http2ConnectionFeedStatus::NeedMore);
        static_cast<void>(headerCase.takeRequests());
        static_cast<void>(headerCase.takeOutgoingBytes());
        ASSERT_EQ(feed(headerCase, makeFrame(Http2FrameType::RstStream, 0, 1U, makeBigEndian32(8U))), Http2ConnectionFeedStatus::NeedMore);
        static_cast<void>(headerCase.takeOutgoingBytes());
        ASSERT_TRUE(feedsAndAnswersStreamClosed(headerCase, makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, makeMinimalGetRequestBlock()), "取消之后补发的 HEADERS"));
        // 那一块照样被解码丢弃：动态表是连接级状态，跳过解码会把错位留给后面所有流的头块
        EXPECT_FALSE(headerCase.hasFailed()) << headerCase.errorMessage();
    }

    /**
     * @brief 钉住：双向 END_STREAM 正常终止的流上，只有窗口/复位类帧可忽略，DATA 判连接错误 STREAM_CLOSED
     */
    TEST(Http2Connection, RejectsFramesAfterEndStreamOnCompletedStreams)
    {
        Http2Connection connection;
        completeHandshake(connection);
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, makeMinimalGetRequestBlock())),
                  Http2ConnectionFeedStatus::NeedMore);
        static_cast<void>(connection.takeRequests());
        std::string errorText;
        ASSERT_EQ(connection.sendResponseHeaders(1U, 204U, {}, true, &errorText), Http2ResponseSendStatus::Sent) << errorText;
        static_cast<void>(connection.takeOutgoingBytes());

        // §5.1「closed」段：这两类帧必须忽略（对端可能还没看到 END_STREAM/RST_STREAM）
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::WindowUpdate, 0, 1U, makeBigEndian32(16U))), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::RstStream, 0, 1U, makeBigEndian32(8U))), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_FALSE(connection.hasFailed()) << connection.errorMessage();
        EXPECT_TRUE(connection.takeOutgoingBytes().empty());

        // DATA 落在已正常终止的流上则是连接错误 STREAM_CLOSED
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Data, 0, 1U, "x")), Http2ConnectionFeedStatus::Failed);
        EXPECT_EQ(connection.errorCode(), Http2ErrorCode::StreamClosed);
        EXPECT_EQ(takeGoAwayErrorCode(connection.takeOutgoingBytes()), Http2ErrorCode::StreamClosed);
    }

    /**
     * @brief 钉住：偶数流号与倒退的流号都判连接错误 PROTOCOL_ERROR（§5.1.1）
     */
    TEST(Http2Connection, RejectsEvenAndBackwardStreamIdentifiers)
    {
        // 偶数流号属于服务端方向：本端不推送，收到即意外流号
        Http2Connection evenStream;
        completeHandshake(evenStream);
        EXPECT_EQ(feed(evenStream, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 2U, makeMinimalGetRequestBlock())),
                  Http2ConnectionFeedStatus::Failed);
        EXPECT_EQ(evenStream.errorCode(), Http2ErrorCode::ProtocolError);
        EXPECT_NE(evenStream.errorMessage().find("偶数"), std::string::npos) << evenStream.errorMessage();

        // 新流号必须严格大于所有已用过的流号：先开 3，再想开 1 就是倒退
        Http2Connection backwardStream;
        completeHandshake(backwardStream);
        EXPECT_EQ(feed(backwardStream, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 3U, makeMinimalGetRequestBlock())),
                  Http2ConnectionFeedStatus::NeedMore);
        EXPECT_EQ(backwardStream.takeRequests().size(), 1U);
        EXPECT_EQ(feed(backwardStream, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, makeMinimalGetRequestBlock())),
                  Http2ConnectionFeedStatus::Failed);
        EXPECT_EQ(backwardStream.errorCode(), Http2ErrorCode::ProtocolError);
        EXPECT_NE(backwardStream.errorMessage().find("严格递增"), std::string::npos) << backwardStream.errorMessage();
    }

    /**
     * @brief 钉住：idle 流上的 DATA/WINDOW_UPDATE/RST_STREAM 判 PROTOCOL_ERROR，PRIORITY 才允许忽略
     */
    TEST(Http2Connection, RejectsStreamFramesOnIdleStreams)
    {
        // 从未开启的流上出现 DATA（§5.1「idle」段只允许 HEADERS 与 PRIORITY）
        Http2Connection idleData;
        completeHandshake(idleData);
        EXPECT_EQ(feed(idleData, makeFrame(Http2FrameType::Data, 0, 5U, "x")), Http2ConnectionFeedStatus::Failed);
        EXPECT_EQ(idleData.errorCode(), Http2ErrorCode::ProtocolError);
        EXPECT_NE(idleData.errorMessage().find("idle"), std::string::npos) << idleData.errorMessage();

        // 从未开启的流上出现 WINDOW_UPDATE
        Http2Connection idleWindowUpdate;
        completeHandshake(idleWindowUpdate);
        EXPECT_EQ(feed(idleWindowUpdate, makeFrame(Http2FrameType::WindowUpdate, 0, 5U, makeBigEndian32(16U))), Http2ConnectionFeedStatus::Failed);
        EXPECT_EQ(idleWindowUpdate.errorCode(), Http2ErrorCode::ProtocolError);

        // 从未开启的流上出现 RST_STREAM
        Http2Connection idleReset;
        completeHandshake(idleReset);
        EXPECT_EQ(feed(idleReset, makeFrame(Http2FrameType::RstStream, 0, 5U, makeBigEndian32(8U))), Http2ConnectionFeedStatus::Failed);
        EXPECT_EQ(idleReset.errorCode(), Http2ErrorCode::ProtocolError);
    }

    /**
     * @brief 钉住：对端跳过的流号仍算 idle 流违约，不能被「记录已挤出」这条宽容规则咽下
     * @details §5.1.1 只要求新流号严格递增，跳号合法，因此「流号不超过已用最大值」推不出「这条流开过」。
     *          账本还完整（一条终止记录都没挤掉）时本端能断定它从未开启，必须按 §5.1 回 PROTOCOL_ERROR。
     */
    TEST(Http2Connection, RejectsFramesOnStreamIdentifiersThePeerSkipped)
    {
        // 三条连接各测一种帧：判错之后连接即失效，同一对象上接着喂别的帧什么也测不出来
        const auto openOnlySeventhStream = [](Http2Connection &connection)
        {
            completeHandshake(connection);
            // 对端只用过流 7：流 1/3/5 从未出现，却都小于「本端已用过的最大对端流号」
            ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 7U, makeMinimalGetRequestBlock())),
                      Http2ConnectionFeedStatus::NeedMore);
            static_cast<void>(connection.takeRequests());
        };

        Http2Connection dataConnection;
        openOnlySeventhStream(dataConnection);
        EXPECT_EQ(feed(dataConnection, makeFrame(Http2FrameType::Data, 0, 5U, "x")), Http2ConnectionFeedStatus::Failed);
        EXPECT_EQ(dataConnection.errorCode(), Http2ErrorCode::ProtocolError);
        EXPECT_NE(dataConnection.errorMessage().find("从未开启"), std::string::npos) << dataConnection.errorMessage();

        Http2Connection windowUpdateConnection;
        openOnlySeventhStream(windowUpdateConnection);
        EXPECT_EQ(feed(windowUpdateConnection, makeFrame(Http2FrameType::WindowUpdate, 0, 5U, makeBigEndian32(16U))), Http2ConnectionFeedStatus::Failed);
        EXPECT_EQ(windowUpdateConnection.errorCode(), Http2ErrorCode::ProtocolError);

        Http2Connection resetConnection;
        openOnlySeventhStream(resetConnection);
        EXPECT_EQ(feed(resetConnection, makeFrame(Http2FrameType::RstStream, 0, 5U, makeBigEndian32(8U))), Http2ConnectionFeedStatus::Failed);
        EXPECT_EQ(resetConnection.errorCode(), Http2ErrorCode::ProtocolError);
    }

    /**
     * @brief 钉住：终止记录被挤出账本之后，该流上的迟到帧退回「按已终止流忽略」且照还连接级窗口
     * @details 收紧 idle 流的判错不能把代价落到这里：账本一旦不完整就无从证明对端开过哪条流，只能宽容。
     *          先断言记录确实已被挤掉，实现里的窗口值将来调大时这条用例不会静默退化成测「保留记录」那一档
     */
    TEST(Http2Connection, StillIgnoresFramesOnStreamsWhoseRecordsWereEvicted)
    {
        // 与实现里的 kTerminatedStreamMemoryCount 同值：多开两条才能把最早的记录挤出货架
        constexpr std::uint32_t kTerminatedRecordStreamCount = 256U;

        Http2Connection connection;
        completeHandshake(connection);
        for (std::uint32_t streamId = 1U; streamId <= kTerminatedRecordStreamCount * 2U + 1U; streamId += 2U)
        {
            ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, streamId, makeMinimalGetRequestBlock())),
                      Http2ConnectionFeedStatus::NeedMore)
                    << "流 " << streamId;
            static_cast<void>(connection.takeRequests());
            // 由对端 RST 关闭：本端不再持有该流的活状态，记录进终止窗口
            ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::RstStream, 0, streamId, makeBigEndian32(8U))), Http2ConnectionFeedStatus::NeedMore) << "流 " << streamId;
            static_cast<void>(connection.takeOutgoingBytes());
        }

        Http2StreamState streamState{};
        ASSERT_FALSE(connection.tryGetStreamState(1U, streamState)) << "前提没成立：流 1 的记录应已被挤出账本";

        const std::string chunk(16384U, 'y');
        for (int frameIndex = 0; frameIndex < 3; ++frameIndex)
        {
            EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Data, 0, 1U, chunk)), Http2ConnectionFeedStatus::NeedMore);
        }
        EXPECT_FALSE(connection.hasFailed()) << connection.errorMessage();

        const std::vector<Http2Frame> updateFrames = parseFrames(connection.takeOutgoingBytes());
        ASSERT_EQ(updateFrames.size(), 1U) << "被丢弃的正文消费在连接级窗口上，应当回一条 WINDOW_UPDATE";
        EXPECT_EQ(updateFrames[0].header.type, Http2FrameType::WindowUpdate);
    }

    /**
     * @brief 钉住：PRIORITY 在任何流上都被接受（不建流、不回帧），未知帧类型按 §4.1 忽略
     */
    TEST(Http2Connection, IgnoresPriorityAndUnknownFrameTypes)
    {
        Http2Connection connection;
        completeHandshake(connection);

        Http2Priority priority;
        priority.streamDependency = 0U;
        priority.weight           = 10U;
        EXPECT_EQ(feed(connection, encodeHttp2PriorityFrame(priority, 5U)), Http2ConnectionFeedStatus::NeedMore);
        Http2StreamState streamState{};
        EXPECT_FALSE(connection.tryGetStreamState(5U, streamState)) << "PRIORITY 不得开启流（§5.3）";
        EXPECT_EQ(connection.openStreamCount(), 0U);

        // 未定义类型 0x55：编码器按契约拒绝产出，只能手拼帧头（§4.1 要求忽略）
        const std::string unknownFrame = makeFrameHeaderBytes(3U, 0x55U, 0U, 0U) + "abc";
        EXPECT_EQ(feed(connection, unknownFrame), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_FALSE(connection.hasFailed()) << connection.errorMessage();
        EXPECT_TRUE(connection.takeOutgoingBytes().empty());
        EXPECT_TRUE(connection.takeRequests().empty());
    }

    /**
     * @brief 钉住：客户端发 PUSH_PROMISE 判 PROTOCOL_ERROR（§8.2 只允许服务端推送）
     */
    TEST(Http2Connection, RejectsPushPromiseFromClient)
    {
        Http2Connection connection;
        completeHandshake(connection);
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::PushPromise, kHttp2FlagEndHeaders, 1U, std::string(4, '\0'))), Http2ConnectionFeedStatus::Failed);
        EXPECT_EQ(connection.errorCode(), Http2ErrorCode::ProtocolError);
        EXPECT_NE(connection.errorMessage().find("PUSH_PROMISE"), std::string::npos) << connection.errorMessage();
    }

    /**
     * @brief 钉住：PING 必须原样回声 8 字节，未请求过的 PING ACK 忽略
     */
    TEST(Http2Connection, EchoesPingAndIgnoresUnrequestedAcknowledgement)
    {
        Http2Connection connection;
        completeHandshake(connection);

        const std::string opaqueData = makeBytes({0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0xFF});
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Ping, 0, 0, opaqueData)), Http2ConnectionFeedStatus::NeedMore);
        const std::vector<Http2Frame> frames = parseFrames(connection.takeOutgoingBytes());
        ASSERT_EQ(frames.size(), 1U);
        EXPECT_EQ(frames[0].header.type, Http2FrameType::Ping);
        EXPECT_EQ(frames[0].header.flags, kHttp2FlagAcknowledge);
        EXPECT_EQ(frames[0].header.streamId, 0U);
        Http2PingPayload echo;
        std::string      errorText;
        ASSERT_TRUE(parseHttp2PingPayload(frames[0], echo, &errorText)) << errorText;
        EXPECT_TRUE(echo.isAcknowledgement);
        EXPECT_EQ(std::string(echo.opaqueData.begin(), echo.opaqueData.end()), opaqueData) << "8 字节必须原样回声（§6.7）";

        // 本片从不发 PING：对端主动送来的 ACK 忽略，不判错
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Ping, kHttp2FlagAcknowledge, 0, opaqueData)), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_FALSE(connection.hasFailed()) << connection.errorMessage();
        EXPECT_TRUE(connection.takeOutgoingBytes().empty());
    }

    /**
     * @brief 钉住：收到 GOAWAY 之后不再受理新流，既有流照常收尾（§6.8）
     */
    TEST(Http2Connection, StopsAcceptingNewStreamsAfterPeerGoAway)
    {
        Http2Connection connection;
        completeHandshake(connection);
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, makePostRequestBlock())), Http2ConnectionFeedStatus::NeedMore);
        static_cast<void>(connection.takeRequests());

        Http2GoAwayPayload goAwayPayload;
        goAwayPayload.lastStreamId = 1U;
        goAwayPayload.errorCode    = Http2ErrorCode::NoError;
        goAwayPayload.debugData    = "bye";
        EXPECT_EQ(feed(connection, encodeHttp2GoAwayFrame(goAwayPayload)), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_EQ(connection.state(), Http2ConnectionState::Closing);
        Http2GoAwayPayload receivedGoAway;
        ASSERT_TRUE(connection.tryGetPeerGoAway(receivedGoAway));
        EXPECT_EQ(receivedGoAway.lastStreamId, 1U);
        EXPECT_EQ(receivedGoAway.errorCode, Http2ErrorCode::NoError);

        // 新流一律拒绝：REFUSED_STREAM 让对端知道这条流没被处理
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 3U, makeMinimalGetRequestBlock())),
                  Http2ConnectionFeedStatus::NeedMore);
        EXPECT_TRUE(connection.takeRequests().empty());
        const std::vector<Http2Frame> resetFrames = takeRstStreamFrames(connection);
        ASSERT_EQ(resetFrames.size(), 1U);
        EXPECT_EQ(resetFrames.front().header.streamId, 3U);
        Http2RstStreamPayload payload;
        std::string           errorText;
        ASSERT_TRUE(parseHttp2RstStreamPayload(resetFrames.front(), payload, &errorText)) << errorText;
        EXPECT_EQ(payload.errorCode, Http2ErrorCode::RefusedStream);

        // 既有流还能收尾：GOAWAY 之前的流做完就行
        ASSERT_EQ(connection.sendResponseHeaders(1U, 200U, {}, true, &errorText), Http2ResponseSendStatus::Sent) << errorText;
        const std::vector<Http2Frame> responseFrames = parseFrames(connection.takeOutgoingBytes());
        ASSERT_EQ(responseFrames.size(), 1U);
        EXPECT_EQ(responseFrames[0].header.type, Http2FrameType::Headers);
        EXPECT_EQ(responseFrames[0].header.streamId, 1U);
        EXPECT_EQ(responseFrames[0].header.flags, kHttp2FlagEndStream | kHttp2FlagEndHeaders);
    }

    /**
     * @brief 钉住：对端 GOAWAY 不得抹掉首个请求头的预算起点
     * @details 先 SETTINGS 后 GOAWAY 是合法的收尾次序。连接转进 Closing 之后如果首个请求头的起点消失，
     *          对端再发 PING 就能在没有任何 HEADERS 的情况下把连接长期占住。
     */
    TEST(Http2Connection, KeepsFirstRequestDeadlineAfterPeerGoAway)
    {
        Http2Connection connection;
        completeHandshake(connection);
        const std::optional<std::chrono::steady_clock::time_point> startedAt = connection.pendingHeaderBlockStartedAt();
        ASSERT_TRUE(startedAt.has_value()) << "协商完成、还没收到 HEADERS 时就该有首个请求头的预算起点";

        Http2GoAwayPayload goAwayPayload;
        goAwayPayload.lastStreamId = 0U;
        goAwayPayload.errorCode    = Http2ErrorCode::NoError;
        EXPECT_EQ(feed(connection, encodeHttp2GoAwayFrame(goAwayPayload)), Http2ConnectionFeedStatus::NeedMore) << "对端 GOAWAY 是合法帧，不该判错";
        ASSERT_EQ(connection.state(), Http2ConnectionState::Closing) << "对端 GOAWAY 应把连接转入关闭中";

        EXPECT_EQ(connection.pendingHeaderBlockStartedAt(), startedAt) << "GOAWAY 不得抹掉首个请求头的预算起点，否则先发 GOAWAY 再发 PING 就能把连接挂住";
    }

    /**
     * @brief 钉住：PING 往返不得刷新首个请求头的预算起点
     * @details 预算是绝对起点加时限，不是「最近一次读」的滑动窗口；PING 只该产生回帧，不参与头块计时。
     */
    TEST(Http2Connection, PingDoesNotRefreshTheFirstRequestDeadline)
    {
        Http2Connection connection;
        completeHandshake(connection);
        const std::optional<std::chrono::steady_clock::time_point> startedAt = connection.pendingHeaderBlockStartedAt();
        ASSERT_TRUE(startedAt.has_value()) << "协商完成、还没收到 HEADERS 时就该有首个请求头的预算起点";

        EXPECT_EQ(feed(connection, encodeHttp2PingFrame(Http2PingPayload{})), Http2ConnectionFeedStatus::NeedMore) << "PING 是合法帧，不该判错";
        EXPECT_FALSE(connection.hasFailed()) << connection.errorMessage();
        EXPECT_EQ(connection.pendingHeaderBlockStartedAt(), startedAt) << "PING 只是一次控制帧往返，不得把首个请求头的预算起点往后推";
    }

    /**
     * @brief 钉住：首个请求收完之后，第二条流的 HEADERS 只到前 4 字节也要起算头块预算
     * @details 首个请求头的预算在第一条 HEADERS 进入头块拼接之后永久失效，此后只剩半帧 HEADERS 一条来源。
     *          帧头前 4 字节（3 字节长度 + 类型）到齐就足以认出 HEADERS；流号字节还没到，
     *          预算起点只能归属到连接。
     */
    TEST(Http2Connection, StartsHeaderBudgetAtThePartialHeadersFrameAfterAFirstRequest)
    {
        Http2Connection connection;
        completeHandshake(connection);
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, makeMinimalGetRequestBlock())),
                  Http2ConnectionFeedStatus::NeedMore)
                << "完整的首个请求本应被收下";
        ASSERT_EQ(connection.takeRequests().size(), 1U) << "首个请求没有解出来，首个请求头的预算不会失效";
        EXPECT_FALSE(connection.pendingHeaderBlockStartedAt().has_value()) << "首个请求收完之后，首个请求头的预算必须撤下";

        const std::string secondHeaders = makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 3U, makeMinimalGetRequestBlock());
        ASSERT_GT(secondHeaders.size(), std::size_t{4}) << "构造出来的 HEADERS 帧至少要有 4 字节可先喂";
        EXPECT_EQ(feed(connection, std::string_view(secondHeaders.data(), 4U)), Http2ConnectionFeedStatus::NeedMore) << "帧头只到 4 字节时本应继续等数据";
        EXPECT_TRUE(connection.pendingHeaderBlockStartedAt().has_value()) << "HEADERS 帧只到前 4 字节，头块预算也必须已经起算";
        EXPECT_EQ(connection.pendingHeaderBlockStreamId(), 0U) << "流号字节还没到，预算起点不能归属到任何流";

        EXPECT_EQ(feed(connection, std::string_view(secondHeaders.data() + 4U, kHttp2FrameHeaderByteCount - 4U)), Http2ConnectionFeedStatus::NeedMore)
                << "帧头收齐后仍缺负载，本应继续等数据";
        EXPECT_TRUE(connection.pendingHeaderBlockStartedAt().has_value()) << "帧头收齐后起点仍是同一帧的首字节";
        EXPECT_EQ(connection.pendingHeaderBlockStreamId(), 3U) << "帧头收齐后应能报出半帧 HEADERS 的流号";
        EXPECT_FALSE(connection.hasFailed()) << connection.errorMessage();
    }

    /**
     * @brief 钉住：先发收尾通告、随后因拒收新流而失败时，第二张 GOAWAY 的 last-stream-id 不得增大（§6.8）
     * @details 优雅 GOAWAY 通告 last-stream-id 1 之后，对端仍可能开新流：连接层回 REFUSED_STREAM，
     *          同时把最高流号推到 3。此刻若因头块超时之类的连接错误收口，第二张 GOAWAY 若直接取
     *          当前最高流号就会变成 3，超过首张。§6.8 要求多张 GOAWAY 的 last-stream-id 不得增大，
     *          因为对端可能已经把这些流上的请求重试到新连接。
     */
    TEST(Http2Connection, ClampsSecondGoAwayLastStreamIdToTheAdvertisedOne)
    {
        Http2Connection connection;
        completeHandshake(connection);
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, makePostRequestBlock())), Http2ConnectionFeedStatus::NeedMore);
        static_cast<void>(connection.takeRequests());

        std::string errorText;
        ASSERT_TRUE(connection.sendGoAway("达到单连接请求上限", &errorText)) << errorText;
        const std::vector<Http2Frame> firstFrames = parseFrames(connection.takeOutgoingBytes());
        ASSERT_EQ(firstFrames.size(), 1U);
        Http2GoAwayPayload firstPayload;
        ASSERT_TRUE(parseHttp2GoAwayPayload(firstFrames.front(), firstPayload, &errorText)) << errorText;
        EXPECT_EQ(firstPayload.lastStreamId, 1U);

        // 对端还没看到 GOAWAY：新流照开，本端拒收并把最高流号推到 3
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 3U, makeMinimalGetRequestBlock())),
                  Http2ConnectionFeedStatus::NeedMore);
        EXPECT_EQ(takeRstStreamFrames(connection).size(), 1U);

        ASSERT_TRUE(connection.failConnection(Http2ErrorCode::EnhanceYourCalm, "头块超出总时限", &errorText)) << errorText;
        const std::vector<Http2Frame> secondFrames = parseFrames(connection.takeOutgoingBytes());
        ASSERT_EQ(secondFrames.size(), 1U);
        ASSERT_EQ(secondFrames.front().header.type, Http2FrameType::GoAway);
        Http2GoAwayPayload secondPayload;
        ASSERT_TRUE(parseHttp2GoAwayPayload(secondFrames.front(), secondPayload, &errorText)) << errorText;
        EXPECT_EQ(secondPayload.errorCode, Http2ErrorCode::EnhanceYourCalm);
        EXPECT_LE(secondPayload.lastStreamId, firstPayload.lastStreamId) << "第二张 GOAWAY 的 last-stream-id 不得大于首张（§6.8）";
    }

    /**
     * @brief 钉住：尾部头块的字段随那条 END_STREAM 收口信号一起交出（§8.1）
     * @details 尾部头块必须自带 END_STREAM（§8.1），所以「正文收齐」与「尾部字段到齐」是同一件事，
     *          本层不为它另开一条事件通道。收口信号本身仍是零长的：上层只按 endStream 判定收齐，
     *          少了它，以尾部头块收尾的请求永远进不了路由。
     */
    TEST(Http2Connection, DeliversTrailerHeaderBlockFieldsWithTheClosingSignal)
    {
        Http2Connection connection;
        completeHandshake(connection);
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, makePostRequestBlock())), Http2ConnectionFeedStatus::NeedMore);
        static_cast<void>(connection.takeRequests());

        // 合法的尾部头块：字段落到收口信号上，流按 END_STREAM 半关
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, hpackLiteralField("x-checksum", "42"))),
                  Http2ConnectionFeedStatus::NeedMore);
        EXPECT_FALSE(connection.hasFailed()) << connection.errorMessage();
        EXPECT_TRUE(connection.takeRequests().empty()) << "尾部头块不是新请求";
        const std::vector<Http2ReceivedData> trailerData = connection.takeReceivedData();
        ASSERT_EQ(trailerData.size(), 1U) << "收尾信号必须交给上层：以尾部头块收尾的请求靠它才知道正文收齐了";
        EXPECT_EQ(trailerData[0].streamId, 1U);
        EXPECT_TRUE(trailerData[0].data.empty()) << "交出的只有收尾信号与尾部字段，正文一个字节都不补";
        EXPECT_TRUE(trailerData[0].endStream);
        EXPECT_EQ(trailerData[0].flowControlByteCount, 0U);
        // 定界与路由字段在前一步就是流错误，能走到交付路径的字段逐一按值交出
        ASSERT_EQ(trailerData[0].trailerFields.size(), 1U) << "尾部字段没交出来";
        EXPECT_EQ(trailerData[0].trailerFields[0].name, "x-checksum");
        EXPECT_EQ(trailerData[0].trailerFields[0].value, "42");
        Http2StreamState streamState{};
        ASSERT_TRUE(connection.tryGetStreamState(1U, streamState));
        EXPECT_EQ(streamState, Http2StreamState::HalfClosedRemote);
        EXPECT_TRUE(connection.takeOutgoingBytes().empty());

        // 尾部头块里出现伪头：流错误（§8.3 要求尾部头块不得含伪头）
        Http2Connection withPseudo;
        completeHandshake(withPseudo);
        ASSERT_EQ(feed(withPseudo, makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, makePostRequestBlock())), Http2ConnectionFeedStatus::NeedMore);
        static_cast<void>(withPseudo.takeRequests());
        EXPECT_EQ(feed(withPseudo, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, hpackIndexedField(8))), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_NE(expectStreamRejected(withPseudo, 1U).find("伪头"), std::string::npos);
    }

    /**
     * @brief 钉住：尾部头块里的路由与定界字段按流错误拒绝，收口信号也不交出
     * @details RFC 9110 §6.5.1 要求 content-length 与 host 在收到正文之前就能参与处理，不得作为
     *          trailer 发送。按 RFC 9113 §8.1.1 判成流错误，连接继续服务其它流；坏尾段不能把
     *          END_STREAM 收口信号交给上层，否则这条流会带着一份被截断的语义进路由。
     */
    TEST(Http2Connection, RejectsRoutingAndFramingFieldsInTrailerBlock)
    {
        for (const std::string_view field: {std::string_view{"host"}, std::string_view{"content-length"}})
        {
            Http2Connection connection;
            completeHandshake(connection);
            ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, makePostRequestBlock())), Http2ConnectionFeedStatus::NeedMore);
            static_cast<void>(connection.takeRequests());

            const std::string trailerBlock = hpackLiteralField(field, "999");
            EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, trailerBlock)), Http2ConnectionFeedStatus::NeedMore);
            const std::string rejectionText = expectStreamRejected(connection, 1U);
            EXPECT_NE(rejectionText.find(std::string(field)), std::string::npos);
            EXPECT_NE(rejectionText.find("RFC 9110"), std::string::npos) << rejectionText;
            EXPECT_TRUE(connection.takeReceivedData().empty()) << "坏尾段仍把收尾信号交给了上层";
        }
    }

    /**
     * @brief 钉住：不带 END_STREAM 的第二个 HEADERS 按畸形报文作废这一条流，连接与其余流照旧（RFC 9113 §8.1）
     * @details 尾部头块的定义就是「以一枚带 END_STREAM 的 HEADERS 开始」；没带收尾的那一枚既不终结消息、
     *          也不算正文，留着不判的话这条流只会一直等一个再也不会来的 END_STREAM——h2spec 8.1/1 看到的
     *          就是对端超时。判据落在 §8.1.1：畸形报文按流错误 PROTOCOL_ERROR 处理，牵连不到整条连接。
     */
    TEST(Http2Connection, RejectsTrailerHeaderBlockWithoutEndStream)
    {
        Http2Connection connection;
        completeHandshake(connection);
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, makePostRequestBlock())), Http2ConnectionFeedStatus::NeedMore);
        static_cast<void>(connection.takeRequests());
        static_cast<void>(connection.takeOutgoingBytes());

        // 第二个 HEADERS 只带 END_HEADERS：畸形 → 这条流被 RST，且没有任何一帧被当成正文收尾交出去
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, hpackLiteralField("x-checksum", "42"))), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_NE(expectStreamRejected(connection, 1U).find("END_STREAM"), std::string::npos);
        EXPECT_TRUE(connection.takeReceivedData().empty()) << "畸形的尾部头块不该被当成正文收尾的信号";
        EXPECT_TRUE(connection.takeRequests().empty()) << "尾部头块不是新请求";

        // 连接还要能服务别的流：这正是「流错误」与「连接错误」的分别
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 3U, makeMinimalGetRequestBlock())),
                  Http2ConnectionFeedStatus::NeedMore);
        const std::vector<Http2Request> followUpRequests = connection.takeRequests();
        ASSERT_EQ(followUpRequests.size(), 1U) << "一条流上的畸形报文不该挡住其它流";
        EXPECT_EQ(followUpRequests[0].streamId, 3U);
    }

    /**
     * @brief 钉住：不合规的响应只中止它那一条流，连接与同连接上其它流不受影响
     * @details 依据 RFC 9113 §5.4.2：RST_STREAM 作废一条流，连接照旧。原先这类用法错误连带把整条连接
     *          判死（会话按「连接不可用」收口），一处写错的参数会带走别人在途的请求。
     *          每条非法响应占一条新流——前一条被中止后，后一条仍要走同一条判据。
     */
    TEST(Http2Connection, RejectsIllegalResponseOnThatStreamOnly)
    {
        Http2Connection connection;
        completeHandshake(connection);
        std::string errorText = "脏数据";

        // 流不在账本里：这是「该流已不可写响应」，连接本身照旧可用——调用方据此只停这条流
        EXPECT_EQ(connection.sendResponseHeaders(1U, 200U, {}, true, &errorText), Http2ResponseSendStatus::StreamNotWritable);
        EXPECT_FALSE(errorText.empty()) << "失败必须给出可排查的中文原因";
        EXPECT_EQ(connection.sendResponseData(1U, "x", false, &errorText), Http2ResponseSendStatus::StreamNotWritable);
        EXPECT_FALSE(connection.hasFailed()) << "流级结论不得把连接判死";

        // 还没完成 SETTINGS 协商的连接整条不可用
        Http2Connection notNegotiated;
        EXPECT_EQ(notNegotiated.sendResponseHeaders(1U, 200U, {}, true, &errorText), Http2ResponseSendStatus::ConnectionUnavailable);
        EXPECT_NE(errorText.find("SETTINGS"), std::string::npos) << errorText;

        struct IllegalCase
        {
            std::uint32_t    statusCode;     ///< 交给响应入口的状态码
            std::string      headerName;     ///< 唯一那条响应头的名字
            std::string      headerValue;    ///< 唯一那条响应头的取值
            std::string_view reasonFragment; ///< 原因文案里必须出现的定位片段
        };
        // 状态码越界（两侧）、头名大写、连接特定头、头值含控制字符、调用方自己塞伪头
        const IllegalCase illegalCases[] = {
                IllegalCase{42U, "x-test", "1", "状态码"},     IllegalCase{1000U, "x-test", "1", "状态码"},
                IllegalCase{200U, "X-Test", "1", "X-Test"},    IllegalCase{200U, "connection", "keep-alive", "connection"},
                IllegalCase{200U, "x-test", "a\rb", "x-test"}, IllegalCase{200U, ":status", "200", ":status"},
        };
        constexpr std::uint32_t streamIds[] = {3U, 5U, 7U, 9U, 11U, 13U};

        std::size_t caseIndex = 0;
        for (const IllegalCase &testCase: illegalCases)
        {
            const std::uint32_t streamId = streamIds[caseIndex];
            ++caseIndex;
            ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, streamId, makeMinimalGetRequestBlock())),
                      Http2ConnectionFeedStatus::NeedMore)
                    << "流 " << streamId;
            static_cast<void>(connection.takeRequests());

            errorText = "脏数据";
            const std::vector<HpackHeaderField> headerFields{HpackHeaderField{testCase.headerName, testCase.headerValue}};
            EXPECT_EQ(connection.sendResponseHeaders(streamId, testCase.statusCode, headerFields, true, &errorText), Http2ResponseSendStatus::Rejected) << "流 " << streamId;
            EXPECT_FALSE(errorText.empty()) << "调用方必须自己拿到原因，不能只留在连接层的最后一行流错误里";
            EXPECT_NE(errorText.find(testCase.reasonFragment), std::string::npos) << errorText;

            const std::vector<Http2Frame> resetFrames = takeRstStreamFrames(connection);
            ASSERT_EQ(resetFrames.size(), 1U) << "每条非法响应只该中止自己那一条流";
            Http2RstStreamPayload resetPayload;
            std::string           resetErrorText;
            ASSERT_TRUE(parseHttp2RstStreamPayload(resetFrames.front(), resetPayload, &resetErrorText)) << resetErrorText;
            EXPECT_EQ(resetPayload.errorCode, Http2ErrorCode::InternalError);
            EXPECT_EQ(resetFrames.front().header.streamId, streamId);
        }

        EXPECT_FALSE(connection.hasFailed()) << "错在本端也只该作废一条流：" << connection.errorMessage();
        // 同一条连接上新的流照常应答：六条非法响应没有把连接判死，也没有提前通告收口
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 15U, makeMinimalGetRequestBlock())),
                  Http2ConnectionFeedStatus::NeedMore);
        static_cast<void>(connection.takeRequests());
        EXPECT_EQ(connection.sendResponseHeaders(15U, 200U, {{"content-type", "text/plain"}}, true, &errorText), Http2ResponseSendStatus::Sent) << errorText;
        for (const Http2Frame &frame: parseFrames(connection.takeOutgoingBytes()))
        {
            EXPECT_NE(frame.header.type, Http2FrameType::GoAway) << "一条非法响应不该通告整条连接收口";
        }
    }

    /**
     * @brief 钉住：本端已收尾的流上多余调用判「该流不可写」，既不写字节也不回头拆掉已交付的响应
     * @details 响应已经完整交出去，事后补一帧 RST_STREAM 等于告诉对端「刚才那份答复不算」（§5.1
     *          的流状态里本端已半关）；这类多余调用按原样退回调用方即可。
     */
    TEST(Http2Connection, ExtraCallsOnALocallyFinishedStreamChangeNothing)
    {
        Http2Connection connection;
        completeHandshake(connection);
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, makeMinimalGetRequestBlock())),
                  Http2ConnectionFeedStatus::NeedMore);
        static_cast<void>(connection.takeRequests());

        std::string errorText;
        ASSERT_EQ(connection.sendResponseHeaders(1U, 200U, {}, true, &errorText), Http2ResponseSendStatus::Sent) << errorText;
        static_cast<void>(connection.takeOutgoingBytes());

        EXPECT_EQ(connection.sendResponseHeaders(1U, 200U, {}, true, &errorText), Http2ResponseSendStatus::StreamNotWritable);
        EXPECT_FALSE(errorText.empty());
        EXPECT_TRUE(connection.takeOutgoingBytes().empty()) << "多余的响应不得写入任何字节";
        EXPECT_EQ(connection.sendResponseData(1U, "x", false, &errorText), Http2ResponseSendStatus::StreamNotWritable);
        EXPECT_FALSE(errorText.empty());
        EXPECT_TRUE(connection.takeOutgoingBytes().empty()) << "多余的正文不得写入任何字节";
        EXPECT_FALSE(connection.hasFailed());
    }

    /**
     * @brief 钉住：对端 RST_STREAM 后，发往该流的响应结论是 StreamNotWritable，连接可继续用（另一条流照旧收响应）
     */
    TEST(Http2Connection, ReportsStreamNotWritableWhenPeerResetsTheStream)
    {
        Http2Connection connection;
        completeHandshake(connection);

        // 两条并发流：流 1 请求头不带 END_STREAM（还在等正文），流 3 是完整请求
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, makePostRequestBlock())), Http2ConnectionFeedStatus::NeedMore);
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 3U, makeMinimalGetRequestBlock())),
                  Http2ConnectionFeedStatus::NeedMore);
        EXPECT_EQ(connection.takeRequests().size(), 2U);

        // 对端取消流 1（CANcel，§5.4.2）：该流被终止，账本里随即不可写
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::RstStream, 0, 1U, makeBigEndian32(static_cast<std::uint32_t>(Http2ErrorCode::Cancel)))),
                  Http2ConnectionFeedStatus::NeedMore);
        Http2StreamState resetStreamState{};
        ASSERT_TRUE(connection.tryGetStreamState(1U, resetStreamState));
        EXPECT_EQ(resetStreamState, Http2StreamState::Closed);
        EXPECT_FALSE(connection.hasFailed()) << connection.errorMessage();

        // 头与正文都给出 StreamNotWritable：调用方据此只停这条流，而不是收口整条连接
        std::string errorText;
        EXPECT_EQ(connection.sendResponseHeaders(1U, 200U, {}, false, &errorText), Http2ResponseSendStatus::StreamNotWritable);
        EXPECT_EQ(connection.sendResponseData(1U, "x", true, &errorText), Http2ResponseSendStatus::StreamNotWritable);
        EXPECT_TRUE(connection.takeOutgoingBytes().empty()) << "被取消的流上不得写出任何响应字节";

        // 连接照旧可用：流 3 的响应正常排出，连接不失败、也不转关闭中
        ASSERT_EQ(connection.sendResponseHeaders(3U, 200U, {}, false, &errorText), Http2ResponseSendStatus::Sent) << errorText;
        EXPECT_EQ(connection.sendResponseData(3U, "still-served", true, &errorText), Http2ResponseSendStatus::Sent) << errorText;
        EXPECT_FALSE(connection.hasFailed());
        EXPECT_EQ(connection.state(), Http2ConnectionState::Open) << "一条流被取消不该让连接进入关闭中或失败态";
        const std::vector<Http2Frame> frames = parseFrames(connection.takeOutgoingBytes());
        ASSERT_GE(frames.size(), 2U);
        for (const Http2Frame &frame: frames)
        {
            EXPECT_EQ(frame.header.streamId, 3U) << "被取消的流上不该出现任何响应帧";
        }
    }

    /**
     * @brief 钉住：对端 RST_STREAM 掉一条还有正文在发送队列里的流时，队列随之丢弃——连接窗口后来变大也放不出那些字节
     */
    TEST(Http2Connection, DiscardsQueuedResponseDataWhenPeerResetsTheStream)
    {
        Http2Connection connection;
        // 对端把流级初值调到 100000（大于连接级窗口 65535）：先被连接窗口卡住，队列里还剩正文，
        // 而该流的发送窗口仍为正——「连接窗口后来变大」因此能把残留数据放出来，正好用来钉住丢弃
        completeHandshake(connection, {namedSetting(Http2SettingIdentifier::InitialWindowSize, 100000U)});
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, makeMinimalGetRequestBlock())),
                  Http2ConnectionFeedStatus::NeedMore);
        static_cast<void>(connection.takeRequests());

        // 70000 字节 > 连接级窗口的 65535：先发满窗口，剩下的 4465 字节排队
        const std::string body(70000U, 'q');
        std::string       errorText;
        ASSERT_EQ(connection.sendResponseData(1U, body, true, &errorText), Http2ResponseSendStatus::Sent) << errorText;
        std::size_t sentByteCount = 0;
        for (const Http2Frame &frame: parseFrames(connection.takeOutgoingBytes()))
        {
            EXPECT_EQ(frame.header.type, Http2FrameType::Data);
            sentByteCount += frame.payload.size();
        }
        EXPECT_EQ(sentByteCount, static_cast<std::size_t>(kHttp2InitialWindowSizeByteCount)) << "一次最多只能送出连接级窗口的大小";

        // 对端取消这条流：队列里剩下的 4465 字节（以及待发的 END_STREAM）随终止一并丢弃
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::RstStream, 0, 1U, makeBigEndian32(static_cast<std::uint32_t>(Http2ErrorCode::Cancel)))),
                  Http2ConnectionFeedStatus::NeedMore);
        EXPECT_TRUE(connection.takeOutgoingBytes().empty()) << "被取消的流的待发数据不得再上线";
        Http2StreamState resetStreamState{};
        ASSERT_TRUE(connection.tryGetStreamState(1U, resetStreamState));
        EXPECT_EQ(resetStreamState, Http2StreamState::Closed);

        // 连接级窗口变大：账本里那条已终止的流不该把丢弃的字节放出来（它的流级窗口当时仍为正）
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::WindowUpdate, 0, 0, makeBigEndian32(4096U))), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_TRUE(connection.takeOutgoingBytes().empty()) << "连接窗口变大之后，被取消流上的残留数据不得被放出来";

        // 该流本身也再不可写，连接照旧可用
        EXPECT_EQ(connection.sendResponseData(1U, "x", true, &errorText), Http2ResponseSendStatus::StreamNotWritable);
        EXPECT_FALSE(connection.hasFailed()) << connection.errorMessage();
    }

    /**
     * @brief 钉住：SETTINGS 待 ACK 状态可查询、发帧时刻被记下，收到 ACK 后状态清除
     */
    TEST(Http2Connection, ReportsSettingsAwaitingAcknowledgementUntilThePeerAcknowledges)
    {
        Http2Connection connection;
        EXPECT_FALSE(connection.hasSettingsAwaitingAcknowledgement()) << "前奏还没到齐，本端还没发出 SETTINGS";

        // 前奏收齐即发初始 SETTINGS：此后状态为「待 ACK」，发帧时刻必须是刚刚
        const std::chrono::steady_clock::time_point beforePrefaceTime = std::chrono::steady_clock::now();
        EXPECT_EQ(feed(connection, std::string(kHttp2ConnectionPreface)), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_TRUE(connection.hasSettingsAwaitingAcknowledgement());
        EXPECT_GE(connection.lastSettingsSentTime(), beforePrefaceTime) << "发帧时刻必须落在前奏收齐之后";
        EXPECT_LE(connection.lastSettingsSentTime(), std::chrono::steady_clock::now());
        EXPECT_FALSE(connection.takeOutgoingBytes().empty()) << "此刻待发字节里应当是初始 SETTINGS";

        // 对端自己的 SETTINGS 到齐也不等于 ACK 到了：状态保持
        EXPECT_EQ(feed(connection, makeSettingsFrame({})), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_TRUE(connection.hasSettingsAwaitingAcknowledgement()) << "收到对端 SETTINGS 不代表本端 SETTINGS 被 ACK";

        // 收到 ACK 即清除
        EXPECT_EQ(feed(connection, makeSettingsAckFrame()), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_FALSE(connection.hasSettingsAwaitingAcknowledgement());
    }

    /**
     * @brief 钉住：failConnection() 以指定错误码把 GOAWAY 排进待发字节并转入失败态；NO_ERROR 与重复调用被拒
     */
    TEST(Http2Connection, FailsConnectionWithRequestedErrorCode)
    {
        Http2Connection connection;
        completeHandshake(connection);
        std::string errorText = "脏数据";

        // NO_ERROR 是收尾通告的码：failConnection() 必须拒绝，让调用方走 sendGoAway()
        EXPECT_FALSE(connection.failConnection(Http2ErrorCode::NoError, "正常收尾走 sendGoAway()", &errorText));
        EXPECT_NE(errorText.find("sendGoAway"), std::string::npos) << errorText;
        EXPECT_FALSE(connection.hasFailed());
        EXPECT_TRUE(connection.takeOutgoingBytes().empty()) << "被拒的调用不得写入任何字节";

        // 指定错误码：GOAWAY 带上它，连接转入粘滞失败态
        ASSERT_TRUE(connection.failConnection(Http2ErrorCode::SettingsTimeout, "对端没有 ACK 本端 SETTINGS", &errorText)) << errorText;
        EXPECT_TRUE(connection.hasFailed());
        EXPECT_EQ(connection.errorCode(), Http2ErrorCode::SettingsTimeout);
        EXPECT_NE(connection.errorMessage().find("ACK"), std::string::npos) << connection.errorMessage();
        EXPECT_EQ(takeGoAwayErrorCode(connection.takeOutgoingBytes()), Http2ErrorCode::SettingsTimeout);

        // 失败态粘滞：GOAWAY 只发一次，重复调用被拒
        EXPECT_FALSE(connection.failConnection(Http2ErrorCode::ProtocolError, "再来一次", &errorText));
        EXPECT_FALSE(errorText.empty());
        EXPECT_EQ(connection.errorCode(), Http2ErrorCode::SettingsTimeout) << "第一个原因才是根因，不得改写";
        EXPECT_TRUE(connection.takeOutgoingBytes().empty());
    }

    /**
     * @brief 钉住：以尾部头块收尾的正文会让上层看到一条零长、endStream 为 true 的片段
     * @details 上层（会话）只按 `Http2ReceivedData::endStream` 判定「正文收齐」，不读流状态；
     *          连接层若在尾部头块分支只把流置成 half-closed (remote) 而不产出这条收尾片段，
     *          这条请求会一直等不到收齐、永远不路由（客户端只能等到超时）
     */
    TEST(Http2Connection, ReportsBodyCompletionWhenTrailersEndTheStream)
    {
        Http2Connection connection;
        completeHandshake(connection);

        // POST 头块不带 END_STREAM：这条流还在等正文
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, makePostRequestBlock())), Http2ConnectionFeedStatus::NeedMore);
        ASSERT_EQ(connection.takeRequests().size(), 1U);
        EXPECT_TRUE(connection.takeReceivedData().empty()) << "还没收到正文";

        // 正文片段不带 END_STREAM：上层按它攒正文，但此刻还不知道正文收齐了
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Data, 0, 1U, "part")), Http2ConnectionFeedStatus::NeedMore);
        std::vector<Http2ReceivedData> receivedData = connection.takeReceivedData();
        ASSERT_EQ(receivedData.size(), 1U);
        EXPECT_EQ(receivedData[0].streamId, 1U);
        EXPECT_EQ(receivedData[0].data, "part");
        EXPECT_FALSE(receivedData[0].endStream) << "本片没有 END_STREAM：正文还没收齐";

        // 尾部头块带 END_STREAM（§8.1）：正文到此为止，必须让上层看到收尾
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, hpackLiteralField("x-trailer", "done"))),
                  Http2ConnectionFeedStatus::NeedMore);
        receivedData = connection.takeReceivedData();
        ASSERT_EQ(receivedData.size(), 1U) << "尾部头块必须带出一条收尾片段，否则上层永远等不到正文收齐";
        EXPECT_EQ(receivedData[0].streamId, 1U);
        EXPECT_TRUE(receivedData[0].data.empty()) << "收尾片段是零长的：尾部头块本身不是正文";
        EXPECT_TRUE(receivedData[0].endStream);
        EXPECT_EQ(receivedData[0].flowControlByteCount, 0U) << "零长片段不占流控窗口，不会让对端的窗口被多还";

        Http2StreamState streamState{};
        ASSERT_TRUE(connection.tryGetStreamState(1U, streamState));
        EXPECT_EQ(streamState, Http2StreamState::HalfClosedRemote) << "对端方向收尾，本端方向还开着";
        EXPECT_FALSE(connection.hasFailed()) << connection.errorMessage();

        // 本端照旧能在这条流上回响应：尾部头块只结束了对端方向
        std::string errorText;
        EXPECT_EQ(connection.sendResponseHeaders(1U, 200U, {}, true, &errorText), Http2ResponseSendStatus::Sent) << errorText;
    }

    /**
     * @brief 钉住：发完完整响应后可请对端中止请求正文——RST_STREAM(NO_ERROR) 只终止这条流，连接照旧可用，在途 DATA 被忽略
     */
    TEST(Http2Connection, RequestsPeerToAbortStreamAfterEarlyResponse)
    {
        Http2Connection connection;
        completeHandshake(connection);
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, makePostRequestBlock())), Http2ConnectionFeedStatus::NeedMore);
        static_cast<void>(connection.takeRequests());

        // 先发出完整响应（413）：正文超限时就是这样「先应答、再请对端别传了」
        std::string errorText = "脏数据";
        ASSERT_EQ(connection.sendResponseHeaders(1U, 413U, {}, true, &errorText), Http2ResponseSendStatus::Sent) << errorText;
        static_cast<void>(connection.takeOutgoingBytes());

        ASSERT_TRUE(connection.abortStream(1U, "响应已发出，不再需要剩余正文", &errorText)) << errorText;
        const std::vector<Http2Frame> abortFrames = parseFrames(connection.takeOutgoingBytes());
        ASSERT_EQ(abortFrames.size(), 1U) << "中止只发一条 RST_STREAM";
        EXPECT_EQ(abortFrames[0].header.type, Http2FrameType::RstStream);
        EXPECT_EQ(abortFrames[0].header.streamId, 1U);
        EXPECT_EQ(abortFrames[0].header.flags, 0) << "RST_STREAM 不带标志";

        // 错误码必须是 NO_ERROR：RFC 9113 §8.1 的「请对端无错地中止发送」，不是把这条流判成出错
        Http2RstStreamPayload payload;
        std::string           parseErrorText;
        ASSERT_TRUE(parseHttp2RstStreamPayload(abortFrames[0], payload, &parseErrorText)) << parseErrorText;
        EXPECT_EQ(payload.errorCode, Http2ErrorCode::NoError);

        Http2StreamState streamState{};
        ASSERT_TRUE(connection.tryGetStreamState(1U, streamState));
        EXPECT_EQ(streamState, Http2StreamState::Closed);
        EXPECT_FALSE(connection.hasFailed()) << "中止单流不该把连接判死";

        // 对端在收到 RST_STREAM 之前补发的 DATA：忽略、不判错，也不能再交给上层（流已终止）
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Data, 0, 1U, "late")), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_TRUE(connection.takeReceivedData().empty()) << "已终止流的正文不该再交给上层";
        EXPECT_FALSE(connection.hasFailed()) << connection.errorMessage();

        // 已经终止的流与不存在的流都拒绝中止，且不写任何字节
        static_cast<void>(connection.takeOutgoingBytes());
        EXPECT_FALSE(connection.abortStream(1U, "重复中止", &errorText));
        EXPECT_FALSE(errorText.empty()) << "失败必须给出可排查的中文原因";
        EXPECT_FALSE(connection.abortStream(99U, "不存在的流", &errorText));
        EXPECT_TRUE(connection.takeOutgoingBytes().empty()) << "被拒的调用不得写入任何字节";

        // 连接照旧可用：另一条流的信息性请求能正常应答
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 3U, makeMinimalGetRequestBlock())),
                  Http2ConnectionFeedStatus::NeedMore);
        EXPECT_EQ(connection.takeRequests().size(), 1U);
        ASSERT_EQ(connection.sendResponseHeaders(3U, 200U, {}, true, &errorText), Http2ResponseSendStatus::Sent) << errorText;
        EXPECT_EQ(connection.state(), Http2ConnectionState::Open) << "单流中止不该让连接进入关闭中或失败态";
    }

    /**
     * @brief 钉住：本端初始 SETTINGS 里必须通告 ENABLE_CONNECT_PROTOCOL = 1（RFC 8441 §3）
     * @details 客户端只有在看到这个参数之后才允许发扩展 CONNECT，因此它不能只在文档里支持
     */
    TEST(Http2Connection, AdvertisesExtendedConnectSupport)
    {
        Http2Connection connection;
        ASSERT_EQ(feed(connection, std::string(kHttp2ConnectionPreface)), Http2ConnectionFeedStatus::NeedMore);

        const std::vector<Http2Frame> frames        = parseFrames(connection.takeOutgoingBytes());
        const Http2Frame             *settingsFrame = nullptr;
        for (const Http2Frame &frame: frames)
        {
            if (frame.header.type == Http2FrameType::Settings)
            {
                settingsFrame = &frame;
                break;
            }
        }
        ASSERT_NE(settingsFrame, nullptr) << "前奏收齐后必须先发本端 SETTINGS";

        // SETTINGS 负载是 6 字节一组的「16 位标识 + 32 位取值」（§6.5）；这里手解，避免依赖被测实现
        bool hasExtendedConnectSetting = false;
        ASSERT_EQ(settingsFrame->payload.size() % 6U, 0U);
        for (std::size_t offset = 0; offset + 6U <= settingsFrame->payload.size(); offset += 6U)
        {
            const auto identifier =
                    static_cast<std::uint16_t>((static_cast<std::uint8_t>(settingsFrame->payload[offset]) << 8) | static_cast<std::uint8_t>(settingsFrame->payload[offset + 1]));
            const auto value = static_cast<std::uint32_t>(
                    (static_cast<std::uint8_t>(settingsFrame->payload[offset + 2]) << 24) | (static_cast<std::uint8_t>(settingsFrame->payload[offset + 3]) << 16) |
                    (static_cast<std::uint8_t>(settingsFrame->payload[offset + 4]) << 8) | static_cast<std::uint8_t>(settingsFrame->payload[offset + 5]));
            if (identifier == static_cast<std::uint16_t>(Http2SettingIdentifier::EnableConnectProtocol))
            {
                hasExtendedConnectSetting = true;
                EXPECT_EQ(value, 1U) << "ENABLE_CONNECT_PROTOCOL 必须通告 1，否则对端不该发扩展 CONNECT";
            }
        }
        EXPECT_TRUE(hasExtendedConnectSetting) << "初始 SETTINGS 里没有 ENABLE_CONNECT_PROTOCOL";
        EXPECT_FALSE(connection.hasFailed());
    }

    /**
     * @brief 钉住：带 :protocol=websocket 的扩展 CONNECT 能交到上层，且五个伪头各自到位（RFC 8441 §4）
     */
    TEST(Http2Connection, AcceptsExtendedConnectForWebSocketTunnel)
    {
        Http2Connection connection;
        completeHandshake(connection);

        // 扩展 CONNECT 的伪头集合与普通 CONNECT 相反：:scheme 与 :path 都必须出现
        std::string headerBlock;
        headerBlock += hpackLiteralField(2, "CONNECT");
        headerBlock += hpackIndexedField(6);
        headerBlock += hpackLiteralField(4, "/chat");
        headerBlock += hpackLiteralField(1, "localhost");
        headerBlock += hpackLiteralField(":protocol", "websocket");
        headerBlock += hpackLiteralField("sec-websocket-version", "13");
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, headerBlock)), Http2ConnectionFeedStatus::NeedMore);

        const std::vector<Http2Request> requests = connection.takeRequests();
        ASSERT_EQ(requests.size(), 1U) << "扩展 CONNECT 必须作为一条请求交出，而不是被当成畸形报文拒掉";
        EXPECT_EQ(requests[0].method, "CONNECT");
        EXPECT_EQ(requests[0].protocol, "websocket");
        EXPECT_EQ(requests[0].scheme, "http");
        EXPECT_EQ(requests[0].path, "/chat");
        EXPECT_EQ(requests[0].authority, "localhost");
        EXPECT_FALSE(connection.hasFailed()) << connection.errorMessage();
    }

    /**
     * @brief 钉住：本端把 ENABLE_CONNECT_PROTOCOL 通告成 0 时，带 :protocol 的请求按流错误拒掉
     * @details 通告与行为得是同一件事：只往初始 SETTINGS 里写那个数而 intake 不判，运维关掉它
     *          就只是一句假话——对端的隧道照建，面板上那道能力显示为关。RFC 8441 §3 把这条通路
     *          定义成按该参数选配，未开的一侧要按畸形请求出流错误
     */
    TEST(Http2Connection, RejectsExtendedConnectWhenConnectProtocolIsDisabled)
    {
        Http2Connection connection(Http2ConnectionConfiguration{.enableConnectProtocol = 0});
        completeHandshake(connection);

        // 伪头集合与那条放行用例逐字相同：唯一的差别就是本端没开这道能力
        std::string headerBlock;
        headerBlock += hpackLiteralField(2, "CONNECT");
        headerBlock += hpackIndexedField(6);
        headerBlock += hpackLiteralField(4, "/chat");
        headerBlock += hpackLiteralField(1, "localhost");
        headerBlock += hpackLiteralField(":protocol", "websocket");
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, headerBlock)), Http2ConnectionFeedStatus::NeedMore);

        EXPECT_TRUE(connection.takeRequests().empty()) << "本端未开启扩展 CONNECT，这条请求不该交给上层";
        EXPECT_NE(expectStreamRejected(connection, 1U).find(":protocol"), std::string::npos);
    }

    /**
     * @brief 钉住：:protocol 只允许出现在 CONNECT 上，且扩展 CONNECT 的 :scheme/:path/:authority 一个都不能少
     */
    TEST(Http2Connection, RejectsMisplacedOrIncompleteProtocolPseudoHeader)
    {
        // GET 带 :protocol：RFC 8441 §4 只把它定义给 CONNECT
        Http2Connection withGet;
        completeHandshake(withGet);
        std::string getBlock = makeMinimalGetRequestBlock() + hpackLiteralField(":protocol", "websocket");
        ASSERT_EQ(feed(withGet, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, getBlock)), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_TRUE(withGet.takeRequests().empty()) << "非 CONNECT 的 :protocol 不该交出请求";
        EXPECT_NE(expectStreamRejected(withGet, 1U).find(":protocol"), std::string::npos);

        // 扩展 CONNECT 缺 :path：普通 CONNECT 要求省略它，扩展 CONNECT 恰恰要求给出它
        Http2Connection withoutPath;
        completeHandshake(withoutPath);
        std::string noPathBlock;
        noPathBlock += hpackLiteralField(2, "CONNECT");
        noPathBlock += hpackIndexedField(6);
        noPathBlock += hpackLiteralField(1, "localhost");
        noPathBlock += hpackLiteralField(":protocol", "websocket");
        ASSERT_EQ(feed(withoutPath, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, noPathBlock)), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_TRUE(withoutPath.takeRequests().empty());
        EXPECT_NE(expectStreamRejected(withoutPath, 1U).find(":path"), std::string::npos);

        // 扩展 CONNECT 的 :path 存在但为空：RFC 9113 §8.3.1 要求 http/https 的 :path 非空
        Http2Connection withEmptyPath;
        completeHandshake(withEmptyPath);
        std::string emptyPathBlock;
        emptyPathBlock += hpackLiteralField(2, "CONNECT");
        emptyPathBlock += hpackIndexedField(6);
        emptyPathBlock += hpackLiteralField(":path", "");
        emptyPathBlock += hpackLiteralField(1, "localhost");
        emptyPathBlock += hpackLiteralField(":protocol", "websocket");
        ASSERT_EQ(feed(withEmptyPath, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, emptyPathBlock)), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_TRUE(withEmptyPath.takeRequests().empty());
        EXPECT_NE(expectStreamRejected(withEmptyPath, 1U).find(":path"), std::string::npos);

        // 扩展 CONNECT 的 :path 不以 / 开头：与普通请求共用 origin-form 判据
        Http2Connection withRelativePath;
        completeHandshake(withRelativePath);
        std::string relativePathBlock;
        relativePathBlock += hpackLiteralField(2, "CONNECT");
        relativePathBlock += hpackIndexedField(6);
        relativePathBlock += hpackLiteralField(":path", "chat");
        relativePathBlock += hpackLiteralField(1, "localhost");
        relativePathBlock += hpackLiteralField(":protocol", "websocket");
        ASSERT_EQ(feed(withRelativePath, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, relativePathBlock)),
                  Http2ConnectionFeedStatus::NeedMore);
        EXPECT_TRUE(withRelativePath.takeRequests().empty());
        EXPECT_NE(expectStreamRejected(withRelativePath, 1U).find(":path"), std::string::npos);

        // 值不是 token：协议名有语法要求，不能原样放过
        Http2Connection withBadValue;
        completeHandshake(withBadValue);
        std::string badValueBlock;
        badValueBlock += hpackLiteralField(2, "CONNECT");
        badValueBlock += hpackIndexedField(6);
        badValueBlock += hpackLiteralField(4, "/chat");
        badValueBlock += hpackLiteralField(1, "localhost");
        badValueBlock += hpackLiteralField(":protocol", "web socket");
        ASSERT_EQ(feed(withBadValue, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, badValueBlock)), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_TRUE(withBadValue.takeRequests().empty());
        EXPECT_NE(expectStreamRejected(withBadValue, 1U).find(":protocol"), std::string::npos);
    }

    /**
     * @brief 钉住：对端 SETTINGS 里的 ENABLE_CONNECT_PROTOCOL 只允许 0/1，其它取值按连接错误收场（RFC 8441 §3）
     */
    TEST(Http2Connection, RejectsIllegalEnableConnectProtocolSetting)
    {
        Http2Connection connection;
        ASSERT_EQ(feed(connection, std::string(kHttp2ConnectionPreface)), Http2ConnectionFeedStatus::NeedMore);
        const std::string clientSettings =
                encodeHttp2SettingsFrame(Http2SettingsPayload{.parameters = {{static_cast<std::uint16_t>(Http2SettingIdentifier::EnableConnectProtocol), 2U}}});
        EXPECT_EQ(feed(connection, clientSettings), Http2ConnectionFeedStatus::Failed);
        EXPECT_TRUE(connection.hasFailed());
        EXPECT_EQ(connection.errorCode(), Http2ErrorCode::ProtocolError);
        EXPECT_NE(connection.errorMessage().find("ENABLE_CONNECT_PROTOCOL"), std::string::npos) << connection.errorMessage();
    }

    /**
     * @brief 钉住：同一段字节逐字节喂与一次性喂，交出的请求、正文与待发字节完全一致
     */
    TEST(Http2Connection, ByteByByteFeedingMatchesSingleFeed)
    {
        const std::string headerBlock = makeMinimalGetRequestBlock();
        const std::size_t firstLength = headerBlock.size() / 2U;
        std::string       script(kHttp2ConnectionPreface);
        script += makeSettingsFrame({namedSetting(Http2SettingIdentifier::MaxFrameSize, 32768U)});
        script += makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, makeRfc7541FirstRequestBlock());
        script += makeFrame(Http2FrameType::Headers, 0, 3U, headerBlock.substr(0, firstLength));
        script += makeFrame(Http2FrameType::Continuation, kHttp2FlagEndHeaders, 3U, headerBlock.substr(firstLength));
        script += makeFrame(Http2FrameType::Data, 0, 3U, "body-");
        script += makeFrame(Http2FrameType::Data, kHttp2FlagEndStream, 3U, "follows");
        script += makeFrame(Http2FrameType::Ping, 0, 0, std::string(8, 'Z'));

        Http2Connection byteWise;
        Http2Connection singleShot;
        for (const char byteValue: script)
        {
            // 逐字节喂：每次只给一个字节，状态机必须自己把帧、头块与流状态拼起来
            EXPECT_EQ(byteWise.feedBytes(&byteValue, 1U), Http2ConnectionFeedStatus::NeedMore);
        }
        EXPECT_EQ(feed(singleShot, script), Http2ConnectionFeedStatus::NeedMore);

        const std::vector<Http2Request> byteWiseRequests   = byteWise.takeRequests();
        const std::vector<Http2Request> singleShotRequests = singleShot.takeRequests();
        ASSERT_EQ(byteWiseRequests.size(), 2U);
        ASSERT_EQ(singleShotRequests.size(), byteWiseRequests.size());
        for (std::size_t index = 0; index < byteWiseRequests.size(); ++index)
        {
            EXPECT_EQ(byteWiseRequests[index].streamId, singleShotRequests[index].streamId);
            EXPECT_EQ(byteWiseRequests[index].method, singleShotRequests[index].method);
            EXPECT_EQ(byteWiseRequests[index].path, singleShotRequests[index].path);
            EXPECT_EQ(byteWiseRequests[index].authority, singleShotRequests[index].authority);
            EXPECT_EQ(byteWiseRequests[index].hasBody, singleShotRequests[index].hasBody);
        }

        const std::vector<Http2ReceivedData> byteWiseBody   = byteWise.takeReceivedData();
        const std::vector<Http2ReceivedData> singleShotBody = singleShot.takeReceivedData();
        ASSERT_EQ(byteWiseBody.size(), 2U);
        ASSERT_EQ(singleShotBody.size(), byteWiseBody.size());
        for (std::size_t index = 0; index < byteWiseBody.size(); ++index)
        {
            EXPECT_EQ(byteWiseBody[index].streamId, singleShotBody[index].streamId);
            EXPECT_EQ(byteWiseBody[index].data, singleShotBody[index].data);
            EXPECT_EQ(byteWiseBody[index].endStream, singleShotBody[index].endStream);
        }

        EXPECT_FALSE(byteWise.hasFailed()) << byteWise.errorMessage();
        EXPECT_EQ(byteWise.state(), singleShot.state());
        EXPECT_EQ(byteWise.openStreamCount(), singleShot.openStreamCount());
        EXPECT_EQ(byteWise.takeOutgoingBytes(), singleShot.takeOutgoingBytes()) << "两种喂法吐出的字节必须逐字节相同";
    }
    /**
     * @brief 钉住：响应头列表越过对端通告的 SETTINGS_MAX_HEADER_LIST_SIZE 时只作废那一条流
     * @details 依据：§6.5.2 这项 SETTINGS 约束的正是「对端将收到的头列表」，越过它由对端决定处置，
     *          常见做法是收掉整条连接。本端把这条越界的响应收成一个流错误（INTERNAL_ERROR 的
     *          RST_STREAM），连接与同连接上其它在途请求都不该陪葬。本端没判定前，一条塞了大量
     *          Set-Cookie 的响应就能把别人的请求一起带走。
     */
    TEST(Http2Connection, RefusesResponseHeaderListBeyondThePeerAdvertisedLimit)
    {
        Http2Connection connection;
        // 对端只肯收 200 字节的头列表（:status 这项也算，算式是名长 + 值长 + 32）
        completeHandshake(connection, {Http2Setting{static_cast<std::uint16_t>(Http2SettingIdentifier::MaxHeaderListSize), 200U}});

        const auto requestBytes       = makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, makeMinimalGetRequestBlock());
        const auto secondRequestBytes = makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 3U, makeMinimalGetRequestBlock());
        ASSERT_EQ(feed(connection, requestBytes), Http2ConnectionFeedStatus::NeedMore);
        ASSERT_EQ(feed(connection, secondRequestBytes), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_EQ(connection.takeRequests().size(), 2U);

        // 越限的那条：:status 42 + x-big 的 5+300+32 = 379 字节 > 200
        std::string errorText;
        EXPECT_EQ(connection.sendResponseHeaders(1U, 200U, {{"x-big", std::string(300U, 'v')}}, true, &errorText), Http2ResponseSendStatus::HeaderListTooLarge) << errorText;
        // 原因必须同时交给调用方与连接层：只留一份的话，直接按 API 用这一层的调用方会拿到空串
        EXPECT_NE(errorText.find("SETTINGS_MAX_HEADER_LIST_SIZE"), std::string::npos) << errorText;
        EXPECT_FALSE(connection.hasFailed()) << "只该作废一条流，不该把连接判死：" << connection.errorMessage();
        EXPECT_NE(connection.lastStreamErrorMessage().find("SETTINGS_MAX_HEADER_LIST_SIZE"), std::string::npos) << connection.lastStreamErrorMessage();

        const std::vector<Http2Frame> resetFrames = takeRstStreamFrames(connection);
        ASSERT_EQ(resetFrames.size(), 1U) << "越限的响应应当只中止这一条流";
        Http2RstStreamPayload resetPayload;
        std::string           resetErrorText;
        ASSERT_TRUE(parseHttp2RstStreamPayload(resetFrames.front(), resetPayload, &resetErrorText)) << resetErrorText;
        EXPECT_EQ(resetPayload.errorCode, Http2ErrorCode::InternalError);
        EXPECT_EQ(resetFrames.front().header.streamId, 1U);

        // 同一条连接上另一条响应照发，且刚才那条流确实已经不可写
        EXPECT_EQ(connection.sendResponseHeaders(3U, 200U, {{"content-type", "text/plain"}}, true, &errorText), Http2ResponseSendStatus::Sent) << errorText;
        EXPECT_EQ(connection.sendResponseHeaders(1U, 200U, {}, true, &errorText), Http2ResponseSendStatus::StreamNotWritable);

        // 全程没有 GOAWAY：连接留着服务其它流
        for (const Http2Frame &frame: parseFrames(connection.takeOutgoingBytes()))
        {
            EXPECT_NE(frame.header.type, Http2FrameType::GoAway) << "一条越限的响应不该通告整条连接收口";
        }
    }

    /**
     * @brief 钉住：对端没通告 SETTINGS_MAX_HEADER_LIST_SIZE 时，本端不因这项判定而拒发响应
     * @details 初值是「不限」，且规范把这项定为建议值。没收到就必须按「不约束」处理，否则等于替对端
     *          编一个它没说过的上限。
     */
    TEST(Http2Connection, StillSendsOversizedResponsesWhenThePeerAdvertisesNoHeaderListLimit)
    {
        Http2Connection connection;
        completeHandshake(connection);
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, makeMinimalGetRequestBlock())),
                  Http2ConnectionFeedStatus::NeedMore);
        static_cast<void>(connection.takeRequests());

        std::string errorText;
        EXPECT_EQ(connection.sendResponseHeaders(1U, 200U, {{"x-big", std::string(20000U, 'v')}}, false, &errorText), Http2ResponseSendStatus::Sent) << errorText;
        EXPECT_FALSE(connection.hasFailed()) << connection.errorMessage();
    }

    /**
     * @brief 回收待发缓冲是两个方向：内部已攒出新帧时不许覆盖，内部空着时要把那份收下并清空
     * @details 会话的节奏是「取走 → 交套接字 → 还回来复用容量」。写侧挂起期间连接完全可能又产出
     *          帧（PING 的 ACK、下一条响应的头块），此时把那份取走之前的旧缓冲整块换过去，
     *          新帧就被覆盖成空串——对端从此等不到那段字节，而本地一句错误都不会有。
     * @note 证伪两头各摘一处：撤掉「非空即不回收」那道闸门 → 第一段红（ACK 消失，实测）；
     *       撤掉回收时的清空 → 第二段红（上一轮的旧字节被发出去）
     */
    TEST(Http2Connection, RecyclesOutgoingBufferOnlyWhenNothingNewIsPending)
    {
        Http2Connection connection;
        completeHandshake(connection);

        // 造一段待发并取走：会话此刻正把它往套接字上写
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Ping, 0, 0, std::string(8, 'Q'))), Http2ConnectionFeedStatus::NeedMore);
        std::string takenBuffer = connection.takeOutgoingBytes();
        ASSERT_FALSE(takenBuffer.empty()) << "夹具没造出待发字节，这条用例没测到东西";

        // 取走之后连接又产出了新帧：对端再发一条 PING，本端又欠一条 ACK
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Ping, 0, 0, std::string(8, 'S'))), Http2ConnectionFeedStatus::NeedMore);

        // 会话把早先取走的那份还回来——它不知道内部已经攒了新字节
        connection.recycleOutgoingBytes(std::move(takenBuffer));

        const std::vector<Http2Frame> survivingFrames = parseFrames(connection.takeOutgoingBytes());
        ASSERT_EQ(survivingFrames.size(), 1U) << "第二条 PING 的 ACK 被覆盖掉了：回收撞掉了在途的新帧";
        EXPECT_EQ(survivingFrames[0].header.type, Http2FrameType::Ping);

        // 另一头：内部空着时那份缓冲要真被收下并清空，否则上一轮的旧字节会跟着下一条帧一起发出去
        Http2Connection reusable;
        completeHandshake(reusable);
        ASSERT_EQ(feed(reusable, makeFrame(Http2FrameType::Ping, 0, 0, std::string(8, 'T'))), Http2ConnectionFeedStatus::NeedMore);
        std::string reusableBuffer = reusable.takeOutgoingBytes();
        ASSERT_FALSE(reusableBuffer.empty());
        reusableBuffer.assign("stale");
        reusable.recycleOutgoingBytes(std::move(reusableBuffer));

        ASSERT_EQ(feed(reusable, makeFrame(Http2FrameType::Ping, 0, 0, std::string(8, 'R'))), Http2ConnectionFeedStatus::NeedMore);
        const std::string outgoing = reusable.takeOutgoingBytes();
        EXPECT_EQ(outgoing.find("stale"), std::string::npos) << "回收没清空就收下：上一轮的旧字节被排进了待发";
        EXPECT_EQ(outgoing, makeFrame(Http2FrameType::Ping, kHttp2FlagAcknowledge, 0, std::string(8, 'R'))) << "回收后的缓冲没接着装新帧，或多了别的内容";
    }

    /**
     * @brief 钉住：「还没送出去的响应字节」两段都要数——待发缓冲与各条流的流控队列
     * @details 这个读数是 h2 会话收口时判「响应没送出去」的唯一依据（`countWriteAbortedConnection()`
     *          的触发条件），而流控队列那一段写侧永远不会报错：对端不再读、字节连帧都没拼出去，
     *          只有这里看得见。所以两段各自钉一次，数字按帧开销手算：19 = 9 字节帧头 + 10 字节负载，
     *          20 = 30 字节正文里被窗口挡住的那部分，29 = 9 字节帧头 + 20 字节负载。
     */
    TEST(Http2Connection, CountsUnsentResponseBytesInBothBufferAndStreamQueues)
    {
        Http2Connection connection;
        completeHandshake(connection, {namedSetting(Http2SettingIdentifier::InitialWindowSize, 10U)});
        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, makeMinimalGetRequestBlock())),
                  Http2ConnectionFeedStatus::NeedMore);
        static_cast<void>(connection.takeRequests());
        static_cast<void>(connection.takeOutgoingBytes());
        EXPECT_EQ(connection.unsentResponseByteCount(), 0U) << "刚把待发缓冲取空、也没有在飞的响应，读数该归零";

        std::string errorText;
        ASSERT_EQ(connection.sendResponseData(1U, std::string(30U, 'a'), true, &errorText), Http2ResponseSendStatus::Sent) << errorText;

        const std::string firstBatch = connection.takeOutgoingBytes();
        EXPECT_EQ(firstBatch.size(), 19U) << "窗口只有 10 字节，该只拼出一帧 DATA";
        EXPECT_EQ(connection.unsentResponseByteCount(), 20U) << "缓冲取空之后，卡在流控队列里的 20 字节必须是这个读数的全部——写侧永不报错的那一半只能在这里显形";

        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::WindowUpdate, 0, 1U, makeBigEndian32(20U))), Http2ConnectionFeedStatus::NeedMore);
        EXPECT_EQ(connection.unsentResponseByteCount(), 29U) << "队列排空后字节改落在待发缓冲里（9 字节帧头 + 20 字节负载），这段必须一起数进来";

        static_cast<void>(connection.takeOutgoingBytes());
        EXPECT_EQ(connection.unsentResponseByteCount(), 0U) << "字节已整批交给上层，读数不该还挂着";
    }
    /**
     * @brief 钉住：入站尾部头块越过 HPACK 的头列表上限时按流错误 ENHANCE_YOUR_CALM 收口，连接照旧
     * @details 与头部那场的处置分得很开是有原因的：响应此刻已经发出，没有 431 可回（RFC 9113 §10.5.1
     *          把「头块超出本端愿意处理的量」列为流错误 ENHANCE_YOUR_CALM 而非连接错误）。这一支此前
     *          无人直测——`Http2CleartextSession` 那两条累计用例走的是 `parser_limits` 那把尺，越限的
     *          请求还没派发，回得出 431；这一条走的是 `maximumHeaderListSize` 那把尺，越限的是已派发
     *          那条流的尾块。两把尺、两种处置，缺一条就会在「统一成 431」这类改动里被静默换掉，
     *          把响应已发出的流改成回一个发不出去的 431。
     *          数字：单个尾字段 `x-a` + 6000 字节值，按 §6.5.2 的「名长 + 值长 + 32」算 6035 字节，
     *          过 4096 的上限；头部那场四个字段合计远小于 4096，因此越限的只有尾块这一场。
     *          单条头值仍在上限之内（`parser_limits.maximum_header_field_value_length` 出厂 8 KiB），
     *          排除掉「其实是单条长度挡的」这一误读。
     */
    TEST(Http2Connection, RejectsOversizedInboundTrailerBlockWithAStreamError)
    {
        Http2ConnectionConfiguration configuration;
        configuration.maximumHeaderListSize = 4096U;
        Http2Connection connection(configuration);
        completeHandshake(connection);

        ASSERT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, makePostRequestBlock())), Http2ConnectionFeedStatus::NeedMore);
        ASSERT_EQ(connection.takeRequests().size(), 1U) << "POST 的头部那场没解出请求，尾块没有可挂的流";

        // 越限的尾块：不判定为连接错误（feed 仍回 NeedMore），也不把收口信号交给上层
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 1U, hpackLiteralField("x-a", std::string(6000U, 'v')))),
                  Http2ConnectionFeedStatus::NeedMore);
        EXPECT_FALSE(connection.hasFailed()) << "尾部头块越限是流错误，不该把整条连接带走：" << connection.errorMessage();
        EXPECT_TRUE(connection.takeReceivedData().empty()) << "被判死的流不该再交出收尾信号";

        const std::vector<Http2Frame> resetFrames = takeRstStreamFrames(connection);
        ASSERT_EQ(resetFrames.size(), 1U) << "越限的那条流要收到恰好一枚 RST_STREAM";
        EXPECT_EQ(resetFrames.front().header.streamId, 1U);
        Http2RstStreamPayload resetPayload;
        std::string           resetErrorText;
        ASSERT_TRUE(parseHttp2RstStreamPayload(resetFrames.front(), resetPayload, &resetErrorText)) << resetErrorText;
        EXPECT_EQ(resetPayload.errorCode, Http2ErrorCode::EnhanceYourCalm) << "头部越限回 431、尾部越限按流收口，两者都用本端愿意处理的量这一档";
        EXPECT_NE(connection.lastStreamErrorMessage().find("尾部头块"), std::string::npos) << connection.lastStreamErrorMessage();

        // 连接仍在服务其它流：换一个流号发一条正常请求，头部那场在这把尺之下
        EXPECT_EQ(feed(connection, makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream | kHttp2FlagEndHeaders, 3U, makeMinimalGetRequestBlock())),
                  Http2ConnectionFeedStatus::NeedMore);
        const std::vector<Http2Request> laterRequests = connection.takeRequests();
        ASSERT_EQ(laterRequests.size(), 1U) << "越限的流不该牵连其它流";
        EXPECT_FALSE(laterRequests.front().isHeaderListTooLarge) << "对照：正常头部那场不该被同一把尺挡下";
        EXPECT_EQ(laterRequests.front().streamId, 3U);
    }
} // namespace AsynGyanis::Net
