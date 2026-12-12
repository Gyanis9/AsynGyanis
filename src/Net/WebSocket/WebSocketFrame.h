/**
 * @file WebSocketFrame.h
 * @brief WebSocket（RFC 6455 §5）帧的编码与增量解码
 * @author Gyanis
 * @date 2026-09-13
 * @version 1.0.0
 * @copyright Copyright (c) . All rights reserved.
 */

#pragma once

#include "AsynGyanisExport.h"

#include "Base/Exception/InvalidArgumentException.h"
#include "Base/Exception/LogicException.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace AsynGyanis::Net
{
    // ============================================================================
    // WebSocket 帧编解码（RFC 6455 §5）
    //
    // 两个方向都在这里：服务端会话用 encodeWebSocketFrame（不带掩码）与 WebSocketFrameDecoder
    // （要求对端带掩码），出站客户端用带掩码键的编码与同一台解码器的「对端不得带掩码」档。
    // 一台解码器加一个方向档，而不是另写一份客户端解码器：掩码校验、分片重组与上限判定这三件事
    // 必须两个方向逐字同解，两份实现早晚会在某个边界上分叉。
    // ============================================================================

    /**
     * @brief WebSocket 帧的操作码（RFC 6455 §5.2）
     *
     * @details 0x0-0x2 是数据帧，0x8-0xA 是控制帧；0x3-0x7 与 0xB-0xF 保留未用，收到即判错。
     * @note 新增取值一律追加在末尾：这些数值直接对应线上帧首字节的低 4 位，改动既有取值
     *       等于改变协议本身。
     */
    enum class WebSocketOpCode : std::uint8_t
    {
        Continuation = 0x0, ///< 继续帧：分片消息的后续片段，不单独构成一条消息
        Text         = 0x1, ///< 文本帧：负载是 UTF-8 文本
        Binary       = 0x2, ///< 二进制帧：负载是任意字节
        Close        = 0x8, ///< 关闭帧：发起关闭握手，负载可选地含两字节状态码与原因
        Ping         = 0x9, ///< 心跳帧：对端应以 Pong 回应
        Pong         = 0xA  ///< 心跳应答帧
    };

    /**
     * @brief 一个完整的 WebSocket 帧
     *
     * @details 编码器的入参形态与解码器的产出形态共用同一个结构：编码时 isFinal 由调用方决定，
     *          解码时它恒为 true（见 WebSocketFrameDecoder）。
     */
    struct ASYN_NET_API WebSocketFrame
    {
        WebSocketOpCode opCode{WebSocketOpCode::Text}; ///< 操作码；解码器只交出数据消息与完整控制帧，不会是 Continuation
        bool            isFinal{true};                 ///< 是否消息末帧；解码器重组后才交付，因此恒为 true
        bool            isCompressed{false};           ///< 负载是否按 permessage-deflate 压缩过（RFC 7692）；控制帧恒为 false
        std::string     payload;                       ///< 负载：Text 为文本，Binary 为任意字节，控制帧不超过 125 字节
    };

    /// 控制帧负载上限 125 字节（RFC 6455 §5.5）：控制帧要能塞进一个 IP 分片，故不随消息体积增长
    inline constexpr std::size_t kWebSocketMaximumControlPayloadLength = 125;

    /// Close 帧负载里状态码占的字节数（大端，RFC 6455 §5.5.1）：原因文本从它之后开始
    inline constexpr std::size_t kWebSocketCloseCodeByteLength = 2;

    /// 正常关闭状态码（RFC 6455 §7.4.1）
    inline constexpr std::uint16_t kWebSocketNormalClosureCode = 1000;

    /// 协议错误状态码：帧格式违规（掩码缺失、RSV 非 0、未定义操作码等）
    inline constexpr std::uint16_t kWebSocketProtocolErrorCode = 1002;

    /// 负载数据非法状态码：文本帧负载不是合法 UTF-8（RFC 6455 §7.4.1）
    inline constexpr std::uint16_t kWebSocketInvalidPayloadDataCode = 1007;

    /**
     * @brief Close 帧的状态码能不能出现在线上（收与发共用同一张表）
     *
     * @details 两个方向的合法集合在规范里就是同一份：§7.4.1 列出的那些码，加上 §7.4.2 留给实现自定的
     *          3000-4999 段。1004、1005、1006、1015 与 1016-2999 段都不得上线——收侧遇到非法码要按协议
     *          错误收口，发侧发出非法码会把一次正常关闭变成对端的协议错误，业务想看的关闭原因也就丢了。
     *          判据只在这一处：服务端会话与出站客户端各写一张表，迟早会在某个保留段上分叉。
     *
     * @param closeCode 状态码原值（从线上或业务参数取来）
     * @return true 允许出现在线上
     */
    [[nodiscard]] ASYN_NET_API bool isAllowedWebSocketCloseCode(const std::uint16_t closeCode) noexcept;

    /**
     * @brief 拼一条 Close 帧的负载：两字节大端状态码 + 原因文本（RFC 6455 §5.5.1）
     *
     * @details 只做拼装，不判状态码能不能上线、也不判原因是不是合法 UTF-8——那两个判据属于会话层，
     *          服务端与出站客户端各有自己的拒绝文案。线上顺序只有这一份实现：把字节序写反的帧
     *          对端只会读出一个不相干的号码，而这正是「为什么被关」的唯一依据。
     *
     * @param statusCode 状态码原值，本函数不校验它的取值
     * @param reason 原因文本，按「指针 + 长度」取，可为空；长度上限由调用方判
     * @return std::string 2 + reason.size() 字节的负载
     */
    [[nodiscard]] ASYN_NET_API std::string buildWebSocketClosePayload(const std::uint16_t statusCode, const std::string_view reason);

    /**
     * @brief 「对端 Close 负载」的裁定结果（见 classifyWebSocketClosePayload）
     * @details 回帧码与对端原值分成两格，是刻意的：一个是本侧该写的结论（replyCode），另一个是
     *          对端实际说过什么（peerCode/peerReason）。业务往往要按对端那个码分档收尾、却只能
     *          答回一个合法码，两者合成一格就会把事实丢掉。
     * @note peerCode 为空表示对端根本没交出状态码（负载为空或只有 1 字节），与「交了 1005」区分开；
     *       peerReason 只在合法 UTF-8 时保留——非法那串可能带控制码，转出去等于把日志注入的原料递给业务
     */
    struct ASYN_NET_API WebSocketCloseVerdict
    {
        std::uint16_t                replyCode{kWebSocketNormalClosureCode}; ///< 本侧回帧要写的状态码
        std::optional<std::uint16_t> peerCode{};                             ///< 对端交来的原始状态码（没交时为空）
        std::string                  peerReason{};                           ///< 对端的原因文本（仅合法 UTF-8 时保留）
    };

    /**
     * @brief 按 RFC 6455 §5.5.1 / §7.4.1 裁定「对端 Close 的负载」：回什么码、记什么值
     * @details 收侧判定只在这一处，服务端会话与出站客户端共用（两张表迟早会在某个保留段上分叉）：
     *          负载只有 1 字节（状态码缺失）与禁止上线的保留码回 1002，原因文本不是合法 UTF-8 回 1007，
     *          其余把对端那个码原样答回；空负载回 1000 且不记码。`peerCode` 是原值、与回帧分档
     *          独立（业务据此分档收尾）；`peerReason` 只在合法 UTF-8 时非空——非法那串可能带控制码，
     *          交出去等于把日志注入的原料递给业务。
     * @param payload Close 帧的负载原文
     * @return WebSocketCloseVerdict 回帧码与要记录的对端原值
     */
    [[nodiscard]] ASYN_NET_API WebSocketCloseVerdict classifyWebSocketClosePayload(std::string_view payload);

    /**
     * @brief 一帧的 4 字节掩码键（RFC 6455 §5.3）
     * @details 出站客户端每帧要换一个由密码学随机源取出的键；写成独立类型是为了让
     *          「谁去取随机数」留在会话层，编码器只管按给定键异或——编码器因此仍可被用例用固定键驱动。
     */
    struct ASYN_NET_API WebSocketMaskKey
    {
        std::array<std::uint8_t, 4> bytes{}; ///< 键的 4 字节，按线上顺序（帧头的掩码键域是大端原样）
    };

    /**
     * @brief 把一帧编码成线上的字节序列
     *
     * @details 负载长度按 7 / 16 / 64 位三档编码，64 位档的最高位必须为 0（RFC 6455 §5.2）。
     *          掩码位与键由 `maskKey` 决定：不传就是服务端 → 客户端方向（该方向一律不掩码），
     *          传了就是客户端 → 服务端方向，MASK 位置 1 并把负载按 4 字节循环异或（RFC 6455 §5.1/§5.3）。
     * @param opCode 操作码
     * @param payload 负载字节，按「指针 + 长度」取，可以含 NUL 与任意二进制
     * @param isFinal 是否末帧；数据帧分片时后续片段要传 false 并改用 Continuation
     * @param isCompressed 负载是否已按 permessage-deflate 压缩（RFC 7692）：置位即写出 RSV1。
     *        只有协商过该扩展时才可传 true，且只能用在数据消息的首帧上
     * @param maskKey 本帧的掩码键；空表示不掩码（服务端方向）。键必须由密码学随机源逐帧新取，
     *        复用同一把键或全零键都等于放弃 §5.3 要防的那种中间设施重放
     * @return std::string 完整帧字节（首字节 + 长度 [+ 掩码键] + 负载），可直接写入连接
     * @throws Base::InvalidArgumentException 用法错误：控制帧负载超 125 字节、控制帧要求分片
     *         （isFinal 为 false）、opCode 不是 RFC 6455 定义过的取值，或要求压缩的不是数据消息首帧
     * @note 文本帧负载的 UTF-8 合法性不在本层校验：编码器只保证帧格式，内容语义由上层负责
     */
    [[nodiscard]] ASYN_NET_API std::string encodeWebSocketFrame(WebSocketOpCode opCode, std::string_view payload, bool isFinal = true, bool isCompressed = false,
                                                                std::optional<WebSocketMaskKey> maskKey = std::nullopt);

    /**
     * @brief 一次 WebSocketFrameDecoder::parse() 调用的结论状态
     *
     * @details 判定顺序固定为「先看是否已产出帧 → 再看是否已失败 → 其余为需要更多数据」，
     *          与 HttpParser 的 ParseStatus 同构且三态互斥穷尽。
     * @note Frame 是唯一的完成证据：取走之前再喂数据一字节不吃；Error 粘滞（除非 reset()），
     *       其中「超限」这一子类由 WebSocketFrameDecoder::isLimitExceeded() 区分。
     */
    enum class WebSocketDecodeStatus
    {
        NeedMore, ///< 数据不足，需要继续读取网络字节后再次调用 parse()
        Frame,    ///< 一帧（或一条重组后的消息）已就绪，此刻才允许调用 takeFrame()
        Error     ///< 对端违反 RFC 6455，解码器进入粘滞错误态，调用方应关闭连接
    };

    /**
     * @brief 解码器对「对端这一帧该不该带掩码」的判据档位（RFC 6455 §5.1）
     *
     * @details 掩码方向是协议规定的，不是可协商的：客户端 → 服务端必须带掩码，
     *          服务端 → 客户端必须不带。两个方向共用一台解码器，各取一档，
     *          于是这一条协议规则在两个方向上只有一份实现。
     * @note 新增取值一律追加在末尾：档位写进了用例的断言与配置文案。
     */
    enum class WebSocketMaskingRequirement
    {
        PeerMustMask,   ///< 对端是客户端（服务端的默认档）：未掩码一律判错
        PeerMustNotMask ///< 对端是服务端（出站客户端的档）：带掩码一律判错
    };

    /**
     * @brief WebSocket 帧增量解码器（两个方向共用一台；掩码档位见 `WebSocketMaskingRequirement`）
     *
     * @details 逐字节推进，任意字节边界都能切开续上（含切在掩码键中间、扩展长度中间、负载中间）。
     *          产出的是完整消息：分片消息在此重组后才交付，因此 takeFrame() 交出的帧 opCode
     *          绝不是 Continuation、isFinal 恒为 true；控制帧各自单独成帧。
     *
     * @note 掩码这一格按档位判（RFC 6455 §5.1）：默认档 `PeerMustMask` 是服务端视角——客户端帧
     *       未掩码一律判错；`PeerMustNotMask` 是出站客户端视角——服务端帧带掩码一律判错。
     *       两边都当场判错而不是「容忍一下」：掩码是这条连接上防止中间设施按 HTTP 报文缓存并重放
     *       帧内容的唯一防线，而「服务端发来的帧带掩码」意味着对面根本不是本端认识的那套规则。
     *       掩码按 4 字节循环异或解除；未掩码那一路一个异或都不做。
     * @note RSV 位的口径：RSV2/RSV3 一律必须为 0；RSV1 只有在协商过 permessage-deflate
     *       （见 setPerMessageDeflateEnabled()）且出现在数据消息首帧上时才允许。
     * @note 控制帧插在分片消息中间是允许的（RFC 6455 §5.4：control frames MAY be injected in the
     *       middle of a fragmented message）：它单独成帧交付，分片状态与已攒下的负载都不受影响。
     *       本层唯一的从严处是控制帧自身不得分片、也不得压缩。
     *
     * @warning 负载按「指针 + 长度」处理，可含 NUL 与任意字节；文本帧的 UTF-8 合法性、
     *          Close 帧的状态码与原因文本都不在本层校验，由上层（会话）负责。
     */
    class ASYN_NET_API WebSocketFrameDecoder
    {
    public:
        /// 分片消息重组后的总上限 8 MiB：与 HttpParser 的请求体上限同档，防止用无限分片撑爆内存
        static constexpr std::size_t kMaximumMessagePayloadLength = 8ull * 1024 * 1024;

        /// 单帧负载上限：取的就是消息总上限那一个数。原先这里另设 1 MiB，于是「一条 4 MiB 的消息
        /// 拆成 4 片收、整片发来却按 1009 断掉」——而浏览器与多数客户端是一条消息一帧发的
        /// （Chrome 只在自身分片策略下才拆），这种自相矛盾的限制只伤互操作，不省内存：最坏情况
        /// 本来就是消息总上限那一档（无限分片同样能攒到它）
        static constexpr std::size_t kMaximumFramePayloadLength = kMaximumMessagePayloadLength;

        /**
         * @brief 设定本解码器接受的一条消息（与单个帧）的字节上限
         *
         * @details 出厂值是上面那个类常量，运行期可换：8 MiB 是本端的胃口而不是协议约束，
         *          业务确要收更大的消息时应当能配置（`HttpParserLimits::maximumWebsocketMessageSize`），
         *          而不是改框架重编。设定发生在建连接对象时，不在一条消息收到一半时改——
         *          同一条消息的前后两段会用不同尺子判定，与 HTTP 解析器「配置构造时固定」同一条理由。
         * @param maximumMessagePayloadBytes 上限字节数；0 表示不设上限
         */
        void setMaximumMessagePayloadLength(std::size_t maximumMessagePayloadBytes) noexcept;

        /// @brief 读回当下生效的一条消息字节上限；0 表示不设上限
        [[nodiscard]] std::size_t maximumMessagePayloadLength() const noexcept;

        /**
         * @brief 构造解码器：全部状态为初态，可直接开始解码。
         */
        WebSocketFrameDecoder() = default;

        /**
         * @brief 打开/关闭 permessage-deflate 支持（默认关闭）
         *
         * @details 关闭时 RSV1 与 RSV2/RSV3 一样即判错——「没协商就不得使用扩展」是 RFC 6455 §5.2
         *          的硬要求，放行会让本端接受一条自己解不开的消息。打开后 RSV1 只允许出现在
         *          数据消息的首帧上：控制帧与继续帧带 RSV1 依然判错。
         * @param enabled 是否已就该扩展达成一致
         * @note 必须在喂入任何字节之前设置：解码器已开始工作时改这个开关会让同一条消息的前后
         *       判断不一致
         */
        void setPerMessageDeflateEnabled(bool enabled) noexcept;

        /**
         * @brief 设定本端要求对端遵守的掩码档位（默认 `PeerMustMask`，即服务端视角）
         *
         * @details 出站客户端要把它换成 `PeerMustNotMask`：那一侧的帧来自服务端，按 RFC 6455 §5.1
         *          必须不带掩码，带掩码就是对面没照本端的规则说话。
         * @param requirement 本端所站的一侧对掩码的要求
         * @note 与 `setPerMessageDeflateEnabled()` 同一条纪律：必须在喂入任何字节之前设置。
         *       档位是「我是哪一方」的事实，不是可以中途改的胃口——改在一帧的中间会让同一帧的
         *       头与体按两套规则解读。
         */
        void setMaskingRequirement(WebSocketMaskingRequirement requirement) noexcept;

        /**
         * @brief 读回当下生效的掩码档位
         * @return WebSocketMaskingRequirement 生效档位；构造后未设过就是 `PeerMustMask`
         */
        [[nodiscard]] WebSocketMaskingRequirement maskingRequirement() const noexcept;

        /**
         * @brief 析构函数：成员都是按值的标准容器，无额外资源需要回收。
         */
        ~WebSocketFrameDecoder() = default;

        // 禁拷贝：解码器内部持有「解码到一半」的状态与已产出待取走的帧，
        // 复制一份会把这个状态静默分叉成两份，而两边的字节流并不相同
        WebSocketFrameDecoder(const WebSocketFrameDecoder &) = delete;

        WebSocketFrameDecoder &operator=(const WebSocketFrameDecoder &) = delete;

        /**
         * @brief 喂入一段字节，推进解码
         *
         * @details 状态判定三步互斥且穷尽：已有产出待取走 → 直接返回 Frame 且一字节不吃；
         *          已失败 → 返回 Error 且一字节不吃；否则逐字节推进，一产出帧就停下——
         *          剩下的字节属于下一帧，由调用方按 consumedByteCount() 挪掉后重新喂入。
         * @param data 数据起始指针，调用方保证可读
         * @param length 数据长度，单位字节
         * @retval WebSocketDecodeStatus::Frame 一帧已就绪，等待 takeFrame() 取走
         * @retval WebSocketDecodeStatus::NeedMore 本段字节已全部消费，帧还没收齐
         * @retval WebSocketDecodeStatus::Error 对端违反 RFC 6455，粘滞到 reset() 为止
         * @see takeFrame(), consumedByteCount(), errorMessage(), isLimitExceeded()
         */
        WebSocketDecodeStatus parse(const char *data, std::size_t length);

        /**
         * @brief 取回最近一次 parse() 实际消费的字节数
         *
         * @details 这是「本帧到哪里结束」的唯一出处：返回 Frame 时，喂进去的数据里前
         *          consumedByteCount() 个字节属于这一帧，排在后面的属于下一帧（本次调用一个都没吃）。
         * @return std::size_t 已消费字节数；错误态、或已产出帧未取走时再次 parse() 时为 0
         */
        [[nodiscard]] std::size_t consumedByteCount() const;

        /**
         * @brief 取走已产出的帧，并清除待取走标记
         *
         * @details 取走后解码器才能接受下一次 parse()：产出与取走之间的数据一律不消费，
         *          否则剩下的字节会被当成下一帧的开头，把已产出的帧改坏。
         * @return WebSocketFrame 产出的帧，负载按移动移交（不额外拷贝）
         * @throws Base::LogicException 用法错误：当前没有待取走的帧（parse() 未返回过 Frame）
         */
        [[nodiscard]] WebSocketFrame takeFrame();

        /**
         * @brief 重置解码器状态，以便接着解码下一段字节流
         * @details 清空半成品帧、已产出待取走的帧与粘滞错误标记，回到初态。
         */
        void reset();

        /**
         * @brief 检查解码器是否处于错误状态。
         * @return true 表示发生过错误（含超出资源上限），false 表示无错误
         */
        [[nodiscard]] bool hasError() const;

        /**
         * @brief 检查本次错误是否由资源上限触发。
         * @details 与 hasError() 联合使用可从 Error 里分出「超限」这一子类：超限说明帧格式合法、
         *          只是体量越界，上层可据此回 1009（消息过大）而不是 1002（协议错误）。
         * @return true 表示错误由单帧上限或消息总上限造成
         */
        [[nodiscard]] bool isLimitExceeded() const;

        /**
         * @brief 获取错误信息描述（若有）。
         * @return 面向使用者的中文错误文本；无错误时为空串
         */
        [[nodiscard]] std::string errorMessage() const;

    private:
        /**
         * @brief 解码所处的阶段
         */
        enum class Stage
        {
            FirstByte,       ///< 正在收帧首字节（FIN、RSV 与操作码）
            LengthFirstByte, ///< 正在收第二个字节（掩码位与 7 位长度）
            ExtendedLength,  ///< 正在收 16 位或 64 位扩展长度（大端）
            MaskKey,         ///< 正在收 4 字节掩码键
            Payload,         ///< 正在收负载
            Failed           ///< 已失败：错误粘滞到 reset()
        };

        /**
         * @brief 校验帧首字节并进入长度阶段
         * @details RSV 位、操作码、控制帧不得分片，以及分片状态是否与操作码自洽都在这里判。
         * @param firstByte 帧首字节
         * @return true 合法
         */
        [[nodiscard]] bool acceptFirstByte(std::uint8_t firstByte);

        /**
         * @brief 校验第二个字节并定下负载长度
         * @param secondByte 帧的第二字节（掩码位 + 7 位长度）
         * @return true 合法
         */
        [[nodiscard]] bool acceptLengthFirstByte(std::uint8_t secondByte);

        /**
         * @brief 把刚追加进缓冲的那段负载按本帧的键相位解掩码（未掩码那一路是空操作）
         * @param payloadSink 本帧负载落点的引用（控制帧与数据帧各自的缓冲）
         * @param appendedBegin 本段在落点里的起始下标
         * @param chunkLength 本段长度，单位字节
         */
        void applyMaskToAppendedPayload(std::string &payloadSink, std::size_t appendedBegin, std::size_t chunkLength);

        /**
         * @brief 长度定下之后进入哪一站：带掩码的收 4 字节键，不带的直接进负载
         * @details 未掩码且长度为零时在这里就交付帧——键域不存在，等不到「键收齐」那一刻。
         */
        void enterKeyOrPayloadStage();

        /**
         * @brief 按定下来的负载长度校验单帧上限与消息总上限
         * @param payloadLength 本帧声明的负载长度，单位字节
         * @return true 未超限
         */
        [[nodiscard]] bool acceptPayloadLength(std::uint64_t payloadLength);

        /**
         * @brief 一帧的负载收齐：据此交付消息或继续累积分片
         */
        void completeFrame();

        /**
         * @brief 统一的失败记录：置粘滞错误态并补上中文前缀
         * @param isLimitExceeded 本次失败是否由资源上限触发
         * @param reason 中文失败详情（不含前缀）
         */
        void recordFailure(bool isLimitExceeded, std::string reason);

        /**
         * @brief 清空单帧的解析暂存（容器只清内容、保留容量，供下一帧复用）
         */
        void clearFrameScratch() noexcept;

        Stage                       m_stage{Stage::FirstByte};    ///< 当前阶段
        std::uint8_t                m_opCodeValue{0};             ///< 本帧操作码的原始取值（长度校验要靠它区分控制帧）
        bool                        m_isFinal{true};              ///< 本帧的 FIN 位
        std::uint64_t               m_payloadLength{0};           ///< 本帧声明的负载长度，单位字节
        std::size_t                 m_extendedLengthByteCount{0}; ///< 扩展长度还需读的字节数（16 位档 2、64 位档 8）
        std::size_t                 m_extendedLengthBytesSeen{0}; ///< 扩展长度已读字节数
        std::array<std::uint8_t, 4> m_maskKey{};                  ///< 本帧的 4 字节掩码键（未掩码那一路是全零，且一个异或都不做）
        bool                        m_isMasked{false};            ///< 本帧是否带掩码键：决定要不要走 MaskKey 阶段与要不要异或，逐帧从长度首字节取
        WebSocketMaskingRequirement m_maskingRequirement{WebSocketMaskingRequirement::PeerMustMask}; ///< 本端要求对端遵守的掩码档位
        std::size_t                 m_maskKeyBytesSeen{0};                                           ///< 掩码键已读字节数
        std::size_t                 m_framePayloadBytesSeen{0};                                      ///< 本帧已收负载字节数（掩码按它循环取值）

        /// 负载落点：未分片时是本帧负载，分片消息进行中时是「已重组的部分」，
        /// 因此重组不需要第二份缓冲，也不会多一次拷贝
        std::string m_payloadBuffer;
        /// 控制帧的负载落点：与 m_payloadBuffer 分开，因为控制帧可以插在分片消息中间（RFC 6455 §5.4），
        /// 共用一块缓冲会把已经重组了一半的消息冲掉
        std::string    m_controlPayloadBuffer;
        bool           m_isFragmentedMessageInProgress{false}; ///< 是否正处在一条分片消息中间
        bool           m_isPerMessageDeflateEnabled{false};    ///< 是否已协商 permessage-deflate（决定 RSV1 是否合法）
        bool           m_isCurrentMessageCompressed{false};    ///< 当前这条消息的首帧是否置了 RSV1；消息交付时随帧交出并复位
        std::uint8_t   m_fragmentedMessageOpCodeValue{0};      ///< 分片消息首帧的操作码，重组后作为整条消息的操作码
        WebSocketFrame m_pendingFrame;                         ///< 已产出待取走的帧
        bool           m_hasPendingFrame{false};               ///< 是否已有产出待取走

        bool        m_hasError{false};        ///< 是否已发生解码错误
        bool        m_isLimitExceeded{false}; ///< 本次失败是否由资源上限触发
        std::string m_errorMessage;           ///< 面向使用者的中文错误描述
        std::size_t m_consumedByteCount{0};   ///< 最近一次 parse() 实际消费的字节数

        /// 一条消息与单个帧的字节上限，出厂值是 kMaximumMessagePayloadLength，会话在建连接对象时
        /// 按 HttpParserLimits::maximumWebsocketMessageSize 交下来；0 表示不设上限
        std::size_t m_maximumMessagePayloadBytes{kMaximumMessagePayloadLength};
    };
} // namespace AsynGyanis::Net
