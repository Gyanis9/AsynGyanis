/**
 * @file Http2Connection.h
 * @brief HTTP/2 连接层状态机（RFC 9113 §3.4/§4/§5/§6/§8.1）：前奏与 SETTINGS 协商、头块拼接与请求语义校验、流状态与并发上限、响应发送与发送方向流控记账
 * @author Gyanis
 * @date 2026-09-13
 * @version 1.0.0
 * @copyright Copyright (c) . All rights reserved.
 */

#pragma once

#include "AsynGyanisExport.h"

#include "Net/Http/Message/HttpHeaderFieldStore.h"
#include "Net/Http/Message/HttpParserLimits.h"
#include "Net/Http2/Hpack.h"
#include "Net/Http2/Http2Frame.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace AsynGyanis::Net
{
    // ============================================================================
    // HTTP/2 连接层（RFC 9113 §3.4/§4/§5/§6/§8.1）
    //
    // 本层是纯状态机：不绑 socket、不接 HttpServer、不碰 ALPN。字节进 feedBytes()、字节出
    // takeOutgoingBytes()，请求与正文按事件交出；所有入口都不阻塞、不 co_await——等对端的响应
    // （窗口、SETTINGS ACK、PING）不由本层等待，驱动顺序见 Http2Connection 的类说明。
    // 帧层与 HPACK 层各管一段（单帧合法性、头块压缩），跨帧的流状态、窗口与语义校验都在本层。
    //
    // 不做流优先级（这是决定，不是待办）：本层收下 PRIORITY 帧与 HEADERS 的 PRIORITY 位之后
    // 只做规范要求的那部分处理，不建优先级树、也不按权重调度。依据是 RFC 9113：§5.3.2 明写
    // 「This update to HTTP/2 deprecates the priority signaling defined in RFC 7540」，§5.3.1 给了
    // 理由（「the prioritization signaling in RFC 7540 was not successful」，且有「Many server
    // deployments ignored client signals」的既成事实）；留下的强制处理只有「帧字段与若干必判」，
    // 为的是与仍在使用该信号的实现互通——即：长度必为 5、流号非 0、自依赖必须拒（§5.3.1，
    // 由帧层判），其余照收即弃。RFC 9218 的 `Priority` 头与 PRIORITY_UPDATE 帧属于扩展：
    // 未知帧类型按 §4.1 必须忽略（解码器原样交出、本层不解释），因此也不需要在帧类型表里列名。
    // 将来若要按 RFC 9218 调度，落点是「收下 Priority 头/PRIORITY_UPDATE → 排一条请求顺序」，
    // 与本节无冲突；在那之前，忽略优先级是合法且与主流服务端一致的形状。
    // ============================================================================

    /// 客户端前奏的 24 字节（RFC 9113 §3.4）：服务端必须先原样收到它，之后的字节才按帧解释
    inline constexpr std::string_view kHttp2ConnectionPreface = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";

    // 窗口初值与上限两条常量在 Http2Frame.h：那是角色中立的协议数值，服务端与客户端两侧共用一份

    /**
     * @brief 一条流的状态（RFC 9113 §5.1 的状态机，本端不实现推送故没有 reserved 两态）
     *
     * @note 新增取值一律追加在末尾；本枚举会出现在上层的观测与日志里。
     */
    enum class Http2StreamState
    {
        Idle,             ///< 未开启：对端发出该流号的 HEADERS 才离开此态
        Open,             ///< 双向可收发
        HalfClosedRemote, ///< 对端已 END_STREAM：本端仍可发响应，对端不得再发 DATA/HEADERS
        HalfClosedLocal,  ///< 本端已 END_STREAM：本端不再发正文，对端还能发它的正文
        Closed            ///< 已终止：RST_STREAM（任一端）或双向 END_STREAM
    };

    /**
     * @brief 整条连接的状态
     *
     * @note 新增取值一律追加在末尾。
     */
    enum class Http2ConnectionState
    {
        AwaitingPreface,  ///< 还在收 24 字节前奏，此刻不解释任何帧
        AwaitingSettings, ///< 前奏已收齐、初始 SETTINGS 已发出，等对端自己的 SETTINGS
        Open,             ///< 协商完成：新流、正文、响应都可处理
        Closing,          ///< 关闭中：本端已发收尾 GOAWAY 或已收到对端 GOAWAY，不再受理新流，既有流继续收发
        Failed            ///< 违反协议或突破本端上限：粘滞错误态，按 errorCode() 收场
    };

    /**
     * @brief 一次 Http2Connection::feedBytes() 调用的结论
     *
     * @note 与 Http2FrameDecodeStatus 的区别：本层没有「一帧就绪」这一态——帧、请求、正文、待发
     *       字节都由 take*() 取走，feedBytes() 只回答「还要不要继续喂」与「是不是已经失败」。
     * @note 新增取值一律追加在末尾。
     */
    enum class Http2ConnectionFeedStatus
    {
        NeedMore, ///< 本段字节已消费完：可以继续读网络字节后再次喂入（不代表没有产出）
        Failed    ///< 连接进入粘滞失败态：写出 takeOutgoingBytes() 后按 errorCode() 收场
    };

    /**
     * @brief 一次响应发送（响应头或响应正文）的结论
     *
     * @details 响应发送的失败分两类，调用方要采取的处置完全不同：只作废这一条流（对端已取消、本端已收尾，
     *          或本端没能应答而主动中止该流——连接继续服务其它流）与连接不可用（写出待发字节后收口整条连接）。
     *          一处调用写错参数不该把同连接上别人在途的请求一起带走，所以「本端没能应答」也归在前一类里。
     * @note 新增取值一律追加在末尾。
     */
    enum class Http2ResponseSendStatus
    {
        Sent,                  ///< 已排入待发字节或该流的发送队列（窗口不足时留在队列里，等对端 WINDOW_UPDATE 后由本层续发）
        StreamNotWritable,     ///< 该流已不可写响应：不在账本里、已终止（对端 RST_STREAM 或双向 END_STREAM）、本端已收尾或已安排 END_STREAM；本条流不再需要响应，连接继续服务其它流
        ConnectionUnavailable, ///< 连接尚未完成协商或已失败：整条连接不可再用，调用方应写出待发字节后收口
        Rejected,              ///< 本次调用的状态码或响应头不合规：本层已按 INTERNAL_ERROR 中止这条流（RST_STREAM 已排入待发字节），连接照旧
        HeaderListTooLarge     ///< 响应头列表越过对端通告的 SETTINGS_MAX_HEADER_LIST_SIZE：本层已按 INTERNAL_ERROR 中止这条流，连接照旧
    };

    /**
     * @brief 连接层配置：本端通告的 SETTINGS 参数与几项本地资源上限
     *
     * @details 每项后面的括号是取值来源：规范初始值取自 RFC 9113 §6.5.2，本端策略项是本实现选定的
     *          有限值（规范对这两项不设初值，等于「不限」，那会让对端能无限消耗本端内存）。
     * @note 构造 Http2Connection 时按值取走一份，没有运行期更换的入口：上限若中途变紧，同一条流的
     *       前后两段会按不同尺子判定。
     */
    struct ASYN_NET_API Http2ConnectionConfiguration
    {
        std::uint32_t headerTableSize{kHpackDefaultDynamicTableSizeByteCount}; ///< SETTINGS_HEADER_TABLE_SIZE（§6.5.2 初值 4096），同时是本端 HPACK 解码器动态表的上限
        /// SETTINGS_ENABLE_PUSH（§6.5.2 初值 1）：本片不实现推送，取 0 如实告知对端不必预留。
        /// 服务端推送不做（这是决定，不是待办）：业界已弃用这一机制（Chrome 早已移除、主流服务端
        /// 相继下线），`ENABLE_PUSH=0` 是正确的对外承诺而不是能力的欠缺；对端仍推 PUSH_PROMISE 按
        /// §6.6 判 PROTOCOL_ERROR（有用例钉住）。真要做时的落点是「上一条附加的保序流 + 服务端侧的
        /// 主动发起」，与本节不冲突——但在那之前，本项保持 0。
        std::uint32_t enablePush{0};
        std::uint32_t maximumConcurrentStreams{100};                       ///< SETTINGS_MAX_CONCURRENT_STREAMS（§6.5.2 初值不限）：本端策略上限，超出回 REFUSED_STREAM
        std::uint32_t initialWindowSize{kHttp2InitialWindowSizeByteCount}; ///< SETTINGS_INITIAL_WINDOW_SIZE（§6.5.2 初值 65535）：本端允许对端每条流先发的字节数
        std::uint32_t maximumFrameSize{kHttp2DefaultMaximumFrameSize};     ///< SETTINGS_MAX_FRAME_SIZE（§6.5.2 初值 16384，合法区间 [16384, 16777215]）：本端可接收的单帧负载上限
        /// SETTINGS_MAX_HEADER_LIST_SIZE（§6.5.2 初值不限）：本端策略上限，算式按 §6.5.2 的「名长 + 值长 + 32」。
        /// 出厂值与 `HttpParserLimits::maximumHeaderBlockLength` 同为 64 KiB，与 h3 的
        /// `Http3ConnectionConfiguration::maximumFieldSectionSizeByteCount` 同档——三条通道对同一个头块体量
        /// 先给出同一个数，运维再按哪一把尺收紧都另有一道闸门（parser_limits 那条在 h2 也判，见
        /// Http2Connection::acceptRequestHeaderFields）
        std::uint32_t maximumHeaderListSize{64U * 1024U};
        std::uint32_t enableConnectProtocol{1};                 ///< SETTINGS_ENABLE_CONNECT_PROTOCOL（RFC 8441 §3）：1 表示本端接受带 :protocol 的扩展 CONNECT（WebSocket over h2）
        std::size_t   maximumHeaderBlockByteCount{16U * 1024U}; ///< 本端策略：单个头块（HEADERS 与其 CONTINUATION 片段之和）的压缩后字节上限，防对端用无限 CONTINUATION 撑内存
        std::size_t   maximumTotalConsumedByteCount{0};         ///< 本端策略：本连接累计消费字节上限，0 表示不限；开着时超过即按 ENHANCE_YOUR_CALM 收场
    };

    /**
     * @brief 连接层交出的一个请求（RFC 9113 §8.2）
     *
     * @details 只装 HTTP/2 语义：四个伪头各自成字段、普通头部按到达顺序原样保留（可重复头部不合并），
     *          因此未知方法原文与 :scheme 都不会在交接中丢失。接线层再用一个显式映射把它转成
     *          HttpRequest（:authority → host、:path → uri、「HTTP/2」→ 版本），两边语义都不被改写。
     */
    struct ASYN_NET_API Http2Request
    {
        std::uint32_t streamId{0}; ///< 该请求所属的流号，回响应时按它定位
        std::string   method;      ///< :method 原文（未知方法原样保留）
        std::string   scheme;      ///< :scheme 原文；CONNECT 请求为空
        std::string   path;        ///< :path 原文；CONNECT 请求为空
        std::string   authority;   ///< :authority 原文；对端没带时为空
        /// 普通头部，按到达顺序，名已校验为小写。与 HttpRequest 同一套存储，接线层整块换走、不逐字段抄
        HttpHeaderFieldStore headerFields;
        bool                 hasBody{false}; ///< 请求头未带 END_STREAM：正文会随 takeReceivedData() 交出
        /// 本端不收这一场请求头部，上层按 431 应答而不是派发路由。两把尺交出的是两种形状：HPACK 那把
        /// （RFC 9113 §6.5.2 的「名长 + 值长 + 32」）越限时连接层根本不解析字段，交回的请求是空的；
        /// intake 按 parser_limits 判的两支（条数、名与值净字节）字段仍在 `headerFields` 里，只是不派发
        bool isHeaderListTooLarge{false};
        /// 请求目标（:path）超出 parser_limits.maximum_uri_length：字段照常交出，
        /// 上层按 414 应答（RFC 9110 §15.5.15），与 431 那条分开是因为病因不同——
        /// 431 让客户端去减头部，而这里要缩的是 URL
        std::size_t headerFieldTotal{0};   ///< 这一场头部记了几条（伪头一并计入）：尾部头块要与它累加才判得出 parser_limits 的条数上限
        std::size_t headerNetByteTotal{0}; ///< 这一场头部的名与值净字节：同样要与尾部头块累加，否则 `maximum_header_block_length` 也能被拆开绕过
        bool        isUriTooLong{false};
        std::string protocol; ///< :protocol 原文（RFC 8441 的扩展 CONNECT）；普通请求为空
    };

    /**
     * @brief 从对端收到的一段正文（DATA 帧的应用数据），或一枚尾部头块收尾时的那条收口信号
     * @details 正文片与尾部头块共用这一条事件通道：尾部头块必须自带 END_STREAM（RFC 9113 §8.1），
     *          「正文收齐」与「尾部字段到齐」天然是同一时刻，再造一条通道反而要排先后。代价是调用方
     *          必须先看 trailerFields 再消费 data。
     * @note flowControlByteCount 记的是线上占用而不是 data.size()：padding 也计入（§6.9.1），
     *       归还额度必须按它报量，否则对端窗口会慢慢漏光。
     */
    struct ASYN_NET_API Http2ReceivedData
    {
        std::uint32_t streamId{0};             ///< 数据所属的流号
        std::string   data;                    ///< 应用数据；空串表示零长 DATA 帧（§6.1 允许，常见于带 END_STREAM 的收尾帧）
        bool          endStream{false};        ///< 对端在这片数据上置了 END_STREAM：该流的对端方向到此为止
        std::size_t   flowControlByteCount{0}; ///< 本片占用的流控字节数：DATA 帧负载原长（含 padding，§6.9.1 要求 padding 也计入）
        /// 这条流到此为止时一并交出的尾部字段（RFC 9113 §8.1 的 trailing header 块），按线上到达顺序。
        /// 只有尾部头块造出的那条收口信号会非空——尾部头块必须自带 END_STREAM（§8.1），因此「正文收齐」
        /// 与「尾部字段到齐」天然是同一件事，不需要另一条事件通道去排先后。
        /// 定界与路由字段（content-length、host）以及伪头由连接层判错、作废整条流，
        /// 能出现在这里的只有合法字段；连接级字段同样按 h1 那张表拒掉
        std::vector<HpackHeaderField> trailerFields;
    };

    /**
     * @brief HTTP/2 连接层状态机（服务端角色）
     *
     * @details 一个实例持有整条连接的协议状态。上层按「读字节 → feedBytes() → takeOutgoingBytes() 写出 →
     *          takeRequests()/takeReceivedData() 交业务 → sendResponse*() → 再取字节」驱动；本层既不阻塞
     *          也不 co_await，窗口不足的数据留在发送队列，收到 WINDOW_UPDATE 后在同一入口内续发；接收方向
     *          由上层用 creditReceivedData() 回报消费量。
     * @note 流状态判定表（RFC 9113 §5.1、§5.1.1）：从未开启（idle）的流只接受 HEADERS 与 PRIORITY，
     *       其余帧（DATA/WINDOW_UPDATE/RST_STREAM/CONTINUATION）判连接错误 PROTOCOL_ERROR；新流号必须
     *       为奇数且严格大于所有已用过的流号，偶数或倒退一律连接错误 PROTOCOL_ERROR。
     * @note 已终止的流分两种处置：本端或对端 RST_STREAM 掉的流，其上的帧一律忽略（对端可能还没看到
     *       RST_STREAM，回敬 RST 只会变成风暴，§5.1「closed」段允许忽略）；双向 END_STREAM 正常终止的
     *       流，只有 WINDOW_UPDATE/RST_STREAM/PRIORITY 可忽略（§5.1 明确要求），其余按连接错误
     *       STREAM_CLOSED 收场。
     * @note 半关（remote）的流再收到 DATA 或 HEADERS 是流错误 STREAM_CLOSED：RST_STREAM 该流，连接继续
     *       服务其它流；请求语义不合规（伪头、连接特定头、头名大写等）同样是流错误 PROTOCOL_ERROR。
     *
     * @warning 连接进入失败态后不再消费任何字节：调用方必须写出 takeOutgoingBytes() 里的 GOAWAY（错误码
     *          即 errorCode()）后收场，继续喂字节只会一直得到 Failed。
     * @warning 接收方向流控由调用方驱动：takeReceivedData() 交出正文后，调用方必须对每片调用
     *          creditReceivedData()（按 flowControlByteCount 报量），否则对端的发送窗口耗尽后会
     *          停在半途等窗口，大请求永远收不完。本层不做尾部头块的内容解释、不建优先级树、
     *          不实现服务端推送；超过窗口的 DATA 按 §6.9.1 判连接错误 FLOW_CONTROL_ERROR。
     */
    class ASYN_NET_API Http2Connection
    {
    public:
        /**
         * @brief 每连接控制帧（PING / SETTINGS / RST_STREAM）令牌桶：桶容量（毫帧单位，1 帧 = 1000）
         * @details RFC 9113 §10.5 点名的洪泛源里，这三类直接花本端的时间或强制本端生成回帧
         *          （PING 必须应答、SETTINGS 每条都要 ACK、RST_STREAM 要停止流并结账）；原文明写
         *          "Implementations SHOULD track the use of these features and set limits on their
         *          use. An endpoint MAY treat activity that is suspicious as a connection error
         *          (Section 5.4.1) of type ENHANCE_YOUR_CALM." 容量取 1000 帧：合法瞬时风暴
         *          （浏览器导航取消一批流、客户端重启后补一轮 PING）全落在桶里；洪泛（每秒万级
         *          起步）会在秒级内把桶打穿。单位取毫帧是为了回填能走整数：每秒回填的帧数
         *          恰好等于每毫秒回填的毫帧数
         */
        static constexpr std::int64_t kControlFrameBucketCapacityMilliFrames = 1000 * 1000;

        /// 令牌桶回填速率（帧/秒，同时也是毫帧/毫秒），语义见上一条
        static constexpr std::int64_t kControlFrameBucketRefillPerSecondFrames = 100;

        /**
         * @brief 构造连接状态机：本端取一份配置，协议状态回到「等前奏」
         * @param configuration 连接层配置；默认值对应规范的初始 SETTINGS 取值与本端策略上限
         * @param parserLimits 请求 intake 的资源上限，与 h1/h3 共用同一份配置：本层据此判
         *        `maximumHeaderCount`（一场请求头部的字段条数）与 `maximumUriLength`（`:path` 的长度）。
         *        缺省值就是 HttpParserLimits 的出厂值，因此只想要协议层的对端不接它也一样跑。
         * @throws Base::InvalidArgumentException 配置错误：enablePush 不是 0/1，或 maximumFrameSize
         *         不在 [16384, 16777215] 内——后者会被本端通告成一个非法的 SETTINGS_MAX_FRAME_SIZE
         */
        explicit Http2Connection(Http2ConnectionConfiguration configuration = {}, HttpParserLimits parserLimits = {});

        /**
         * @brief 校验一份连接配置是否可用，不可用即抛出并说清是哪一项
         * @param configuration 待校验的配置
         * @throws Base::InvalidArgumentException ENABLE_PUSH 或 ENABLE_CONNECT_PROTOCOL 不是 0/1，
         *         或 MAX_FRAME_SIZE 落在 RFC 9113 §6.5.2 的合法区间 [16384, 16777215] 之外
         * @details 构造函数会调它，服务器侧的 setHttp2Configuration() 也调它：同一份判据只写一处。
         *          让服务器在设置时就拒绝，是因为按构造时机检查的表现是「第一条连接进来才炸」，
         *          部署方在启动日志里看不到任何异常
         */
        static void validateConfiguration(const Http2ConnectionConfiguration &configuration);

        /**
         * @brief 析构函数：成员都是按值的标准容器，无额外资源需要回收。
         */
        ~Http2Connection() = default;

        // 禁拷贝：本对象持有 HPACK 编解码器与流账本，复制一份会让两份动态表各自演进，
        // 后续索引在两边指向不同条目，且两条连接的字节流并不相同
        Http2Connection(const Http2Connection &) = delete;

        Http2Connection &operator=(const Http2Connection &) = delete;

        /**
         * @brief 喂入一段网络字节，推进状态机
         *
         * @details 前奏按字节比对（不满 24 字节就是 NeedMore），之后交给帧解码器逐帧处理；每一帧都会被
         *          就地解释——协商、拼头块、校验请求、记账窗口，并把要回的帧追加进待发字节。
         * @param data 数据起始指针；length 为 0 时可以是空指针
         * @param length 数据长度，单位字节
         * @return Http2ConnectionFeedStatus NeedMore 表示本段已消费完（产出用 take*() 取），
         *         Failed 表示连接已进入粘滞失败态（本段剩余字节不再消费）
         * @note 同一个入口处理任意切分方式：逐字节喂与一次性喂对协议状态的影响完全一致
         */
        Http2ConnectionFeedStatus feedBytes(const char *data, std::size_t length);

        /**
         * @brief 取走待发字节（含初始 SETTINGS、ACK、RST_STREAM、GOAWAY、响应头与正文）
         * @return std::string 自上次取走以来累积的全部字节，按生成顺序拼接；没有待发字节时为空串
         * @note 取走即清空；上层在每次 feedBytes() 与每个响应入口调用之后都应当调用它一次
         */
        [[nodiscard]] std::string takeOutgoingBytes();

        /**
         * @brief 还有多少已经生成的响应字节没能送到对端
         * @details 供会话收口时判断「这条连接是否有响应排好了却没发完」：既数已经拼进待发缓冲、
         *          一次都没写出去的字节，也数卡在流控上仍躺在各条流队列里的正文（后者压根没到
         *          套接字，写侧永远不会报错，只有这里看得见）。只读，不取走任何缓冲。
         * @return std::size_t 未送出的字节数；0 表示已生成的响应全都交了出去
         */
        [[nodiscard]] std::size_t unsentResponseByteCount() const noexcept;

        /**
         * @brief 把刚取走的待发缓冲还回来复用（容量留下、字节清空）
         * @param buffer 之前 takeOutgoingBytes() 取走的那个字符串（按右值移交）
         * @note 写完之后还回来，下一条响应就不必再分配一整块：take 走的那份容量原本随返回值一起
         *       析构，而 h2 的每条响应至少要交两次待发字节（响应头+正文、控制帧）。
         *       内部此刻已有新的待发字节时直接丢弃这份缓冲（不能覆盖在途数据）
         */
        void recycleOutgoingBytes(std::string &&buffer) noexcept;

        /**
         * @brief 取走已校验通过的请求
         * @return std::vector<Http2Request> 按到达顺序排列的请求；没有新请求时为空
         * @note 取走即清空。请求在头块的 END_HEADERS 收齐、语义校验通过后才出现；同一流后续的正文
         *       走 takeReceivedData()。新一轮事件的落点是上一批还回来的备用缓冲，容量跨批续用
         */
        [[nodiscard]] std::vector<Http2Request> takeRequests();

        /**
         * @brief 把刚取走的请求向量还回来复用容量
         * @param buffer 之前 takeRequests() 取走的那个向量（按右值移交）
         * @note 约定与 recycleOutgoingBytes() 一致：遍历完再还，本端只留容量、清掉剩下的空壳元素。
         *       期间已解出新的待交请求时覆盖仍然不可能——那份缓冲转入备用槽，下一次取走时接上容量
         */
        void recycleRequests(std::vector<Http2Request> &&buffer) noexcept;

        /**
         * @brief 取走已收到的正文片段
         * @return std::vector<Http2ReceivedData> 按到达顺序排列的片段；没有新片段时为空
         * @note 取走即清空。零长 DATA 帧同样会出现（可能只为了带 END_STREAM）
         * @note 取走只是「交付」，不代表消费：调用方处理完每片之后必须调 creditReceivedData()
         *       把窗口还回去，见该方法的说明
         */
        [[nodiscard]] std::vector<Http2ReceivedData> takeReceivedData();

        /**
         * @brief 把刚取走的正文向量还回来复用容量（约定同 recycleRequests）
         * @param buffer 之前 takeReceivedData() 取走的那个向量（按右值移交）
         */
        void recycleReceivedData(std::vector<Http2ReceivedData> &&buffer) noexcept;

        /**
         * @brief 报告已消费的对端正文，按量把接收窗口还回去
         *
         * @details 调用方消费掉 takeReceivedData() 交出的片段后调用它（每片一次），本层据此把连接级
         *          与流级接收窗口补回（RFC 9113 §6.9.1），窗口因此不会随请求体量单调耗尽。
         *          为了不逐帧回敬，累计未还的字节达到该窗口初始值的一半才发一次 WINDOW_UPDATE。
         *
         * @param streamId 正文所属的流号，取自 Http2ReceivedData::streamId
         * @param byteCount 本次消费的字节数，取 Http2ReceivedData::flowControlByteCount（含 padding）
         * @param errorText 可选输出参数：失败时的中文原因（进入调用时先清空）
         * @return true 已记入接收窗口（可能还没到发 WINDOW_UPDATE 的阈值）
         * @return false 用法错误，没有改动任何状态：连接已失败或已进入失败态前不可用，或
         *         byteCount 超过窗口上限 2^31-1（原因写在 errorText 里）
         * @note 该流已经终止（对端 RST 或双向 END_STREAM）时只还连接级窗口：对已终止流的流级
         *       WINDOW_UPDATE 会被对端按 §5.1 忽略，发了也没有意义
         */
        [[nodiscard]] bool creditReceivedData(std::uint32_t streamId, std::size_t byteCount, std::string *errorText = nullptr);

        /**
         * @brief 本端发起收尾：发一个 NO_ERROR 的 GOAWAY，通告此后不再受理新流
         *
         * @details 通告里带的是本端已处理的最大对端流号（§6.8）：该号之前的流本端照旧做完，之后新开的
         *          流一律回 RST_STREAM REFUSED_STREAM，对端据此可以放心在新连接上重试。
         *          本层不因这次通告关闭连接，也不等待既有流——收口时机由调用方决定。
         * @param reason 中文原因，写进 GOAWAY 的调试数据，供对端排查
         * @param errorText 可选输出参数：失败时的中文原因（进入调用时先清空）
         * @return true 已把 GOAWAY 排进待发字节，连接转入 Closing
         * @return false 没有写入任何字节：连接尚未完成协商（还在等前奏或对端 SETTINGS）、已经在关闭中、
         *         或已进入失败态（连接错误的 GOAWAY 已经发过一次），原因写在 errorText 里
         */
        [[nodiscard]] bool sendGoAway(std::string_view reason, std::string *errorText = nullptr);

        /**
         * @brief 本端主动按连接错误收口：把带 errorCode 的 GOAWAY 排进待发字节并转入失败态
         *
         * @details 用于本端判定连接不能继续的情形（例如对端在约定时限内没有 ACK 本端 SETTINGS，
         *          RFC 9113 §6.5.3 的 SETTINGS_TIMEOUT）。与收尾通告 sendGoAway() 的区别在错误码与
         *          连接去向：本方法带非 NO_ERROR 的错误码，并把连接置为粘滞失败态（此后不再解释字节）。
         * @param errorCode 要回给对端的错误码；不能取 NoError（§7 的 NO_ERROR 属收尾通告，请改用 sendGoAway()）
         * @param reason 中文原因，同时是 GOAWAY 的调试数据
         * @param errorText 可选输出参数：失败时的中文原因（进入调用时先清空）
         * @return true 已把 GOAWAY 排进待发字节，连接转入 Failed
         * @return false 没有写入任何字节：errorCode 是 NoError，或连接已经失败过（GOAWAY 只发一次）
         */
        [[nodiscard]] bool failConnection(Http2ErrorCode errorCode, std::string_view reason, std::string *errorText = nullptr);

        /**
         * @brief 请对端无错地中止某条流的发送：发 RST_STREAM(NO_ERROR) 并终止该流
         *
         * @details 用于「响应已经完整发出、不再需要请求正文」的情形——最典型的是请求正文超限后的 413：
         *          RFC 9113 §8.1 明确允许服务端在发完完整响应后，用一个 NO_ERROR 的 RST_STREAM
         *          请对端中止发送请求正文，本端因此不必把剩余的字节白收一遍再丢掉。与 failStream()
         *          的区别只在错误码与语义：那条路是「这条流出错了」，本条是「这条流不需要了」。
         * @param streamId 目标流号
         * @param reason 中文原因，只写进 lastStreamErrorMessage() 供排查（不发给对端）
         * @param errorText 可选输出参数：失败时的中文原因（进入调用时先清空）
         * @param errorCode 要发的 RST_STREAM 错误码。默认 NO_ERROR＝「这条流不需要了」；
         *        收到畸形报文时调用方传 PROTOCOL_ERROR 之类，语义就切成「这条流出错了」——
         *        线上只有一个字节不同，收口路径（终止流、丢队列、还账）完全一样，故共用一个入口
         * @return true 已把 RST_STREAM 排进待发字节并终止该流
         * @return false 没有写入任何字节：连接状态不允许收发、流不在账本里或已经终止
         */
        [[nodiscard]] bool abortStream(std::uint32_t streamId, std::string_view reason, std::string *errorText = nullptr, Http2ErrorCode errorCode = Http2ErrorCode::NoError);

        /**
         * @brief 本端初始 SETTINGS 是否还没被对端 ACK
         * @details 对端在约定时限内一直不回 ACK 属连接错误（RFC 9113 §6.5.3 的 SETTINGS_TIMEOUT）；
         *          上层据此把连接的空闲截止时间切到握手期专项限额，超时即收口。
         * @return true 本端已发出 SETTINGS 且还没收到它的 ACK
         * @return false 初始 SETTINGS 还没发（未收齐前奏），或已经被 ACK
         */
        [[nodiscard]] bool hasSettingsAwaitingAcknowledgement() const noexcept;

        /**
         * @brief 取最近一次发出 SETTINGS 的时刻
         * @return std::chrono::steady_clock::time_point 发 SETTINGS 的时刻；从没发过时返回默认时刻
         *         （steady_clock 的起点，对任何「现在」都为过去），供上层算 SETTINGS 超时
         * @note 用 steady_clock 而非系统时钟：超时判定不能因为系统时间被改写而提前或滞后
         */
        [[nodiscard]] std::chrono::steady_clock::time_point lastSettingsSentTime() const noexcept;

        /**
         * @brief 取当前请求头预算的绝对起始时刻
         *
         * @details 头块总时限要从 HEADERS 的到达时刻起算，而不是从最近一次读取起算：逐帧慢速的
         *          CONTINUATION 每来一段都会刷新上层按读取间隔设的读超时，只有绝对起点能约束总时长。
         *          起点覆盖三种情形：头块正在拼接、HEADERS 帧本身只到一部分字节、连接已协商完成
         *          但还没收到过任何 HEADERS（首个请求头的预算从这一刻起算）。
         * @return std::optional<std::chrono::steady_clock::time_point> 起始时刻；三种情形都不成立时为空
         */
        [[nodiscard]] std::optional<std::chrono::steady_clock::time_point> pendingHeaderBlockStartedAt() const noexcept;

        /**
         * @brief 取当前请求头预算归属的流号
         * @details 头块拼接态与半帧 HEADERS 各按自己的帧报出流号；首个请求头尚未出现时不归属任何流。
         * @return std::uint32_t 流号；没有可归属的头块或半帧、以及半帧 HEADERS 的帧头还没到齐时为 0
         *         （对端流号非 0，0 不可能是合法取值）
         */
        [[nodiscard]] std::uint32_t pendingHeaderBlockStreamId() const noexcept;

        /**
         * @brief 在某条流上发响应头
         *
         * @details 头列表按「:status 在最前（§8.3 伪头必须先于普通头部）+ 调用方给的字段」交给
         *          HpackEncoder 编码，再按对端通告的 MAX_FRAME_SIZE 切成 HEADERS 与若干 CONTINUATION
         *          （§4.3、§6.10）；endStream 置位时 END_STREAM 落在 HEADERS 上，该流随即进入半关（local）。
         * @param streamId 目标流号，必须是本连接账本里仍可发响应的流
         * @param statusCode 响应状态码，取值 100..999
         * @param headerFields 除 :status 外的响应头，名必须全小写且不含连接特定头（§8.2）
         * @param endStream 响应是否到此结束（无正文）
         * @param errorText 可选输出参数：失败时的中文原因（进入调用时先清空）
         * @return Http2ResponseSendStatus Sent 已排入待发字节（窗口不影响头块，HEADERS 不受流控）；
         *         StreamNotWritable 该流已被对端取消、已终止或本端已收尾（停掉这条流即可，连接继续）；
         *         ConnectionUnavailable 连接尚未协商完成或已失败；Rejected 状态码或响应头不合规，本层已中止这条流；
         *         HeaderListTooLarge 响应头越过对端通告的上限，本层已中止这条流
         * @note 除 Rejected 与 HeaderListTooLarge 外，返回非 Sent 时不写入任何字节——那两类各排出一帧
         *       RST_STREAM（对端还在等这条流的响应，不给个结论它只能等到超时）。调用方按返回值决定是
         *       只停这条流还是收口整条连接，不要只看 errorText（原因文本只供日志与排查）
         */
        [[nodiscard]] Http2ResponseSendStatus sendResponseHeaders(std::uint32_t streamId, std::uint32_t statusCode, const std::vector<HpackHeaderField> &headerFields,
                                                                  bool endStream, std::string *errorText = nullptr);

        /**
         * @brief 在某条流上发尾部头块（trailing HEADERS），并以此收尾本端方向
         *
         * @details RFC 9113 §8.1 把尾部头块的形状钉死：它必须自带 END_STREAM，且不得含伪头与连接
         *          特定字段。因此调用顺序是固定的——正文那一片 DATA 不许带 END_STREAM，尾部头块才是这条
         *          流的最后一个帧；没有正文时可以只有头部块加尾部头块。本方法自己置 END_STREAM，
         *          不提供开关参数：给一个能把协议写坏的开关不如不给。
         * @param streamId 目标流，必须是本端仍可写的流
         * @param trailerFields 尾部字段，按给定顺序编码（名须全小写、非伪头、非连接特定，见 HttpResponse::addTrailerField）
         * @param errorText 可选输出参数：失败时的中文原因（进入调用时先清空）
         * @return Http2ResponseSendStatus Sent 已排入待发字节并结束本端方向；StreamNotWritable 该流已终止或
         *         本端已收尾（连接继续）；ConnectionUnavailable 连接尚未协商完成或已失败；
         *         Rejected 字段形状非法，本层已按 INTERNAL_ERROR 中止这条流；
         *         HeaderListTooLarge 越过对端通告的 SETTINGS_MAX_HEADER_LIST_SIZE，本层已中止这条流
         * @note 返回非 Sent 时不写任何字节（Rejected 与 HeaderListTooLarge 各排出一帧 RST_STREAM），
         *       且本端方向不会被收尾：调用方要么补一个裸的零长度 DATA 收尾，要么按结论停掉这条流
         */
        [[nodiscard]] Http2ResponseSendStatus sendResponseTrailers(std::uint32_t streamId, const std::vector<HpackHeaderField> &trailerFields, std::string *errorText = nullptr);

        /**
         * @brief 在某条流上发响应正文
         *
         * @details 该流队列已空、且这一段能在一帧内同时通过两个窗口时，直接从 data 成帧上线；否则先进
         *          该流的发送队列，再按「连接级窗口、流级窗口、对端 MAX_FRAME_SIZE」三者取小尽量出帧
         *          （§5.2.2、§6.9），窗口不足的部分等对端 WINDOW_UPDATE 进来后由 feedBytes() 续发。
         *          两条路上 END_STREAM 都只落在排空后的最后一帧上，窗口不足时不会提前把流半关掉。
         * @param streamId 目标流号，必须是本端仍可发正文的流（Open 或 HalfClosedRemote）
         * @param data 正文片段，按「指针 + 长度」取，可含 NUL 与任意二进制
         * @param endStream 本片之后本端不再发正文（本片可能因窗口不足尚未出帧）
         * @param errorText 可选输出参数：失败时的中文原因（进入调用时先清空）
         * @return Http2ResponseSendStatus Sent 已排入待发字节或发送队列（可能一帧都没出，需等 WINDOW_UPDATE）；
         *         StreamNotWritable 该流已被对端取消、已终止，或本端已收尾/已安排 END_STREAM（多余的正文按原样
         *         退回调用方，停掉这条流即可，连接继续）；ConnectionUnavailable 连接尚未协商完成或已失败
         * @note 返回非 Sent 时不改动任何状态、也不写入任何字节；调用方按返回值决定是只停这条流还是收口整条连接
         */
        [[nodiscard]] Http2ResponseSendStatus sendResponseData(std::uint32_t streamId, std::string_view data, bool endStream, std::string *errorText = nullptr);

        /**
         * @brief 取当前连接状态
         * @return Http2ConnectionState 连接状态；失败态之后恒为 Failed
         */
        [[nodiscard]] Http2ConnectionState state() const noexcept;

        /**
         * @brief 判断连接是否已经失败
         * @return true 表示发生过连接错误（不可恢复，须按 errorCode() 终止连接）
         */
        [[nodiscard]] bool hasFailed() const noexcept;

        /**
         * @brief 取本次失败的错误码
         * @details 与写进 GOAWAY 的错误码是同一个值（流级错误不进这里：那类错误只 RST_STREAM 单条流）
         * @return Http2ErrorCode 错误码；未失败时为 NoError
         */
        [[nodiscard]] Http2ErrorCode errorCode() const noexcept;

        /**
         * @brief 取本次失败的中文原因
         * @return 面向使用者的错误文本；未失败时为空串
         */
        [[nodiscard]] std::string errorMessage() const;

        /**
         * @brief 取最近一次流级错误的中文原因
         * @details 流级错误（RST_STREAM）不回给调用方任何返回值，原因只在这里可见，供日志与排查使用
         * @return 中文原因；还没发生过流级错误时为空串
         */
        /**
         * @brief 累计有多少条流因「请求头不合规」被本端拒掉
         * @details 这类流不交出请求、不回响应，因此既不进总请求数也不进状态码计数——h1 与 h3 都把它
         *          记进 badRequestCount（对端送来一条本端无法解释的请求头，就是坏请求），h2 此前在
         *          指标上是零：对端拿畸形头部连发，读到的曲线什么都没有。本读口就是给上层补这笔账的，
         *          上层按「比上次读到的多了几条」逐条落账。
         * @note 逐条的中文原因仍只在 lastStreamErrorMessage() 里留最近一条（本层不为记账排事件队列）
         * @return std::uint64_t 本连接生命周期内被拒的请求头条数
         */
        [[nodiscard]] std::uint64_t rejectedRequestHeaderFieldCount() const noexcept;

        [[nodiscard]] std::string lastStreamErrorMessage() const;

        /**
         * @brief 查一条流的状态
         * @param streamId 流号
         * @param streamState 输出参数：该流的状态，仅在返回 true 时有效
         * @return true 账本里还有这条流（含刚终止、仍在「忽略窗口」内的流）
         * @return false 本端从没见过这个流号，或它已终止很久（记录已被上限挤掉）
         */
        [[nodiscard]] bool tryGetStreamState(std::uint32_t streamId, Http2StreamState &streamState) const noexcept;

        /**
         * @brief 取当前活动流数
         * @return std::size_t Open 与两个半关状态的流数（按 §5.1.2 的算式，正是并发上限的判据）
         */
        [[nodiscard]] std::size_t openStreamCount() const noexcept;

        /**
         * @brief 取一条流上「窗口不足排队」的正文字节数
         * @param streamId 流号
         * @return 仍占着本端内存的待发字节数（含已出帧但尚未压缩掉的前缀）；流不在账本里时为 0
         * @details 窗口耗尽时 sendResponseData() 只排队不出帧，对端又长期不发 WINDOW_UPDATE 的话
         *          这份队列就是唯一还在涨的东西。流式发送方据此自设上界，别让它无限堆内存
         */
        [[nodiscard]] std::size_t pendingResponseByteCount(std::uint32_t streamId) const noexcept;

        /**
         * @brief 取本连接上所有流排队正文的合计字节数
         * @return std::size_t 各流 `pendingResponseByteCount` 之和
         * @details 会话的待发闸门有两条：单流一条、整条连接一条。缺后者时「逐流各卡一点」是条与并发流数
         *          同增的乘法——100 条流各压 1 MiB 就是 100 MiB，单流上限挡不住它
         */
        [[nodiscard]] std::size_t totalPendingResponseByteCount() const noexcept;

        /**
         * @brief 查对端在 SETTINGS 里通告过的参数
         * @param identifier 目标参数标识
         * @param value 输出参数：参数取值，仅在返回 true 时有效
         * @return true 对端通告过该参数
         * @return false 对端没带该参数（按规范的初始值处理），不是错误
         */
        [[nodiscard]] bool tryGetPeerSetting(Http2SettingIdentifier identifier, std::uint32_t &value) const noexcept;

        /**
         * @brief 取对端发来的 GOAWAY
         * @param payload 输出参数：GOAWAY 负载，仅在返回 true 时有效
         * @return true 对端发过 GOAWAY（连接已进入 Closing：不再受理新流）
         * @return false 还没收到过 GOAWAY
         */
        [[nodiscard]] bool tryGetPeerGoAway(Http2GoAwayPayload &payload) const;

    private:
        /**
         * @brief 一条流被终止的方式：之后的帧落在它上面时，判「忽略」还是「判错」全看这一个字
         * @details RFC 9113 §5.1「closed」段把两种终止分得很清：收到对端的 RST_STREAM 之后再来的帧
         *          按流错误 STREAM_CLOSED 处理；发出 RST_STREAM 之后再来的帧则 MUST ignore（那些帧
         *          撤不回来）。两者共用一个布尔分不开，故按方向摊成三个取值。
         */
        enum class StreamTermination
        {
            Completed,    ///< 双向 END_STREAM 正常收尾
            ResetByPeer,  ///< 对端发来 RST_STREAM，本端只是接受了这次取消
            ResetByLocal, ///< 本端发出 RST_STREAM（拒新流、流错误、请对端别再发正文）
        };

        /**
         * @brief 落在已终止流上的一帧该怎样处置
         */
        enum class TerminatedStreamFrameVerdict
        {
            Ignore,         ///< 什么也不回：撤不回来的在途帧，或对端还没看到本端的终止帧
            ResetStream,    ///< 按流错误 STREAM_CLOSED 回敬一枚 RST_STREAM（只回一次）
            FailConnection, ///< 按连接错误 STREAM_CLOSED 收尾整条连接
        };

        /**
         * @brief 账本里的一条流：含已终止的流，用于区分「忽略」与「判错」
         * @details 已终止的流留在表里而不是删掉：§5.1 对落在已终止流上的帧分三种处置（忽略、回
         *          RST_STREAM、连接错误），没有记录就分不清这条流是「从没开过」还是「开过并已结束」。
         * @note 发送缓冲用游标推进而不是每帧整段搬移（pendingDataOffset），已消费过半才压缩一次，
         *       整条队列摊销 O(1)；记录数受已用流号与并发上限约束，不会无限增长。
         */
        struct StreamRecord
        {
            std::uint32_t     streamId{0};                                           ///< 流号
            Http2StreamState  state{Http2StreamState::Idle};                         ///< 当前状态
            StreamTermination termination{StreamTermination::Completed};             ///< 终止方式（未终止时无人读它）
            std::int64_t      sendWindowByteCount{kHttp2InitialWindowSizeByteCount}; ///< 本端可发送的流级窗口，可为负（§6.9.2 要求允许并等 WINDOW_UPDATE 救回来）
            std::string       pendingData;                                           ///< 窗口不足时排队的正文
            /// 已交给对端的前缀长度（游标语义）：出帧后只推进游标，不整段搬移缓冲；
            /// 已消费过半才整段压缩一次，每次搬移的字节数不超过已消费量，整条队列摊销 O(1)
            std::size_t  pendingDataOffset{0};
            bool         isEndStreamPending{false};                                ///< 队列排空后是否还要补一个 END_STREAM
            std::int64_t receiveWindowByteCount{kHttp2InitialWindowSizeByteCount}; ///< 本端已通告的流级接收窗口：对端还能发的字节数，扣成负数即 FLOW_CONTROL_ERROR
            std::size_t  pendingReceiveCreditByteCount{0};                         ///< 已消费、还没用 WINDOW_UPDATE 还回去的字节数

            /**
             * @brief 队列里还有没发出去的正文吗
             * @return true 游标之后仍有字节
             */
            [[nodiscard]] bool hasPendingData() const noexcept
            {
                return pendingDataOffset < pendingData.size();
            }
        };

        /**
         * @brief 头块拼接的用途：解完这批字段后该怎么用
         *
         * @details 无论哪种用途都要把字节交给 HpackDecoder：头块里的「带增量索引」表示会改动动态表，
         *          跳过一次解码就与对端编码器的表永久错位。
         */
        enum class HeaderBlockPurpose
        {
            Request,  ///< 新请求：过了校验就交出请求对象
            Trailers, ///< 尾部头块：按 §8.3 校验语法，字段随那条 END_STREAM 收口信号交出
            Discard   ///< 已拒绝或已终止的流：解完即丢，只为让动态表与对端同步
        };

        /**
         * @brief 发初始 SETTINGS：把配置里的六项参数按 §6.5.2 的参数标识顺序写出
         */
        void sendInitialSettings();

        /**
         * @brief 处理一帧
         * @param frame 帧层交出的帧，负载按移动收下
         * @return true 连接可以继续；false 连接已进入失败态，调用方应停止消费字节
         */
        [[nodiscard]] bool handleFrame(Http2Frame frame);

        /**
         * @brief 处理 DATA 帧：落到活动流上就是正文，其余按流状态判定表处置
         * @param frame 帧层交出的帧，负载按移动收下（正文不再在「帧 → 解析结果」之间整段拷贝一次）
         */
        [[nodiscard]] bool handleDataFrame(Http2Frame &&frame);

        /**
         * @brief 处理 DATA 帧（按 const 引用收帧，留给既有调用点与用例）
         * @param frame 帧层交出的帧；内部先拷一份再转调右值重载，正文因此多一次整段拷贝
         */
        [[nodiscard]] bool handleDataFrame(const Http2Frame &frame);

        /**
         * @brief 处理 HEADERS 帧：新流、尾部头块、或按流状态判定表处置
         */
        [[nodiscard]] bool handleHeadersFrame(const Http2Frame &frame);

        /**
         * @brief 处理 PRIORITY 帧：本片不建优先级树，只校验流号奇偶后忽略
         */
        [[nodiscard]] bool handlePriorityFrame(const Http2Frame &frame);

        /**
         * @brief 处理 RST_STREAM 帧：关掉该流并丢弃其待发数据
         */
        [[nodiscard]] bool handleRstStreamFrame(const Http2Frame &frame);

        /**
         * @brief 处理 SETTINGS 帧：ACK 只允许匹配一次，非 ACK 则记账并回 ACK
         */
        [[nodiscard]] bool handleSettingsFrame(const Http2Frame &frame);

        /**
         * @brief 处理 PING 帧：非 ACK 必须按 §6.7 原样回声，未请求过的 ACK 忽略
         */
        [[nodiscard]] bool handlePingFrame(const Http2Frame &frame);

        /**
         * @brief 处理 GOAWAY 帧：记下对端通告并转入 Closing
         */
        [[nodiscard]] bool handleGoAwayFrame(const Http2Frame &frame);

        /**
         * @brief 处理 WINDOW_UPDATE 帧：连接级与流级窗口各自记账，溢出即 FLOW_CONTROL_ERROR
         */
        [[nodiscard]] bool handleWindowUpdateFrame(const Http2Frame &frame);

        /**
         * @brief 处理 CONTINUATION 帧：续进当前头块，END_HEADERS 时收尾
         */
        [[nodiscard]] bool handleContinuationFrame(const Http2Frame &frame);

        /**
         * @brief 开始拼接一个头块（HEADERS 帧到达时调用），END_HEADERS 已置位则当场收尾
         * @param streamId 该头块所属的流
         * @param purpose 解完这批字段后的用途
         * @param endStream HEADERS 是否带了 END_STREAM
         * @param firstFragment 本帧携带的头块片段
         * @param endHeaders HEADERS 是否带了 END_HEADERS
         * @return true 连接可以继续
         */
        [[nodiscard]] bool beginHeaderBlock(std::uint32_t streamId, HeaderBlockPurpose purpose, bool endStream, std::string_view firstFragment, bool endHeaders);

        /**
         * @brief 把一段头块片段追加进拼接缓冲，并判本端字节上限
         */
        [[nodiscard]] bool appendHeaderBlockFragment(std::string_view fragment);

        /**
         * @brief 清掉头块拼接态与起始时刻：块已收齐，头块总时限不再适用
         */
        void clearHeaderBlockAssembly() noexcept;

        /**
         * @brief 头块拼完：交 HpackDecoder 解码，再按用途校验与交出
         */
        [[nodiscard]] bool finishHeaderBlock();

        /**
         * @brief 校验并落定一个请求：伪头齐全、顺序、重复、未知伪头、连接特定头、头名全小写，
         *        以及请求目标的长度与这一场头部的字段条数
         * @param headerFields 解码后的头列表（按到达顺序）
         * @param request 输出参数：通过校验的请求对象（进入调用时先清空）
         * @param errorText 输出参数：失败时的中文原因（进入调用时先清空）
         * @return true 头列表是一个合法的请求
         * @details 不再是 static：它要读本端落定的 `HttpParserLimits`（`maximumHeaderCount` 与
         *          `maximumUriLength`），而这两个闸门在 h1/h3 上一直是按配置生效的——h2 此前只判
         *          头块字节数，同一个配置键在三条通道上给出三种强度。越限的两种形态都不算协议错误：
         *          字段条数超上限把请求标成「头块过大」（上层 431），`:path` 太长标成 `isUriTooLong`
         *          （上层 414），两者都只作废那一条流。
         */
        [[nodiscard]] bool acceptRequestHeaderFields(const std::vector<HpackHeaderFieldView> &headerFields, Http2Request &request, std::string *errorText);

        /**
         * @brief 按方法判请求目标的取值形态：origin-form 必须以 / 开头，asterisk-form 只给 OPTIONS
         * @param method 已经过 token 校验的 :method
         * @param path :path 的取值
         * @param errorText 输出参数：失败时的中文原因（进入调用时先清空）
         * @return true 取值形态与方法相配
         * @details CONNECT 与带 :protocol 的扩展 CONNECT 在调用点之前已按各自的伪头规则返回，
         *          走到这里的方法都要求 origin-form；`*` 只有 OPTIONS 能用（RFC 9112 §3.2.4）。
         *          origin-form 的起点是 /（RFC 9112 §3.2.1 的 absolute-path），h3 的 :path 走同一条
         *          口径（RFC 9114 §4.3.1）。
         */
        [[nodiscard]] static bool acceptRequestTargetPath(std::string_view method, std::string_view path, std::string *errorText);

        /**
         * @brief 校验尾部头块的语法：禁止伪头、连接特定头与定界/路由字段（content-length、host），
         *        头名必须全小写
         * @param headerFields 解码后的头列表（按到达顺序）
         * @param errorText 输出参数：失败时的中文原因（进入调用时先清空）
         * @return true 头列表是一个合法的尾部头块
         */
        [[nodiscard]] static bool acceptTrailerHeaderFields(const std::vector<HpackHeaderFieldView> &headerFields, std::string *errorText);

        /**
         * @brief 按 §8.2 校验一条待发响应头的头名（token、全小写、非连接特定头）与头值字节
         * @param name 头名（调用方给的名字，不做大小写归一化）
         * @param value 头值
         * @param errorText 输出参数：失败时的中文原因（进入调用时先清空）
         * @return true 可以发送
         */
        [[nodiscard]] static bool acceptResponseHeaderField(std::string_view name, std::string_view value, std::string *errorText);

        /**
         * @brief 把对端的 SETTINGS 参数逐个记账并落到本端行为上
         * @param payload 已解析的 SETTINGS 帧（非 ACK）
         * @return true 参数全部合法；false 连接已失败（取值非法或窗口溢出）
         */
        [[nodiscard]] bool applyPeerSettings(const Http2SettingsPayload &payload);

        /**
         * @brief 开一条新流：状态 Open，发送窗口取对端通告的初值
         */
        void openStream(std::uint32_t streamId);

        /**
         * @brief 记下对端的 END_STREAM：Open 转半关（remote），半关（local）则整条终止
         */
        void noteRemoteEndStream(StreamRecord &stream);

        /**
         * @brief 记下本端的 END_STREAM：Open 转半关（local），半关（remote）则整条终止
         */
        void noteLocalEndStream(StreamRecord &stream);

        /**
         * @brief 把流置为 Closed 并记进终止窗口（同一流号之后的帧据此判「忽略」还是「判错」）
         * @param stream 待终止的流
         * @param termination 终止方式：正常收尾、被对端复位、被本端复位——三者在「之后又收到帧」时的
         *        处置各不相同（§5.1），故记方向而不只记「是不是 RST_STREAM」
         */
        void terminateStream(StreamRecord &stream, StreamTermination termination);

        /**
         * @brief 把一条已终止的流号记进终止窗口，超出上限时挤掉最旧的记录
         * @param streamId 已终止的流号
         */
        void rememberTerminatedStream(std::uint32_t streamId);

        /**
         * @brief 拒绝一条新流：回 RST_STREAM REFUSED_STREAM，并把它记成「已用过且已终止」
         * @param streamId 被拒绝的流号
         * @param reason 中文原因，写进 lastStreamErrorMessage() 供上层排查
         */
        void refuseNewStream(std::uint32_t streamId, std::string reason);

        /**
         * @brief 判一条已终止流上的帧该忽略、该回敬流错误，还是该判连接错误
         * @details 三条判据都出自 RFC 9113 §5.1「closed」段，区别只在终止方式（见 StreamTermination）。
         *          回敬只发生一次：本端一旦发出 RST_STREAM，这条流的终止方式就转成本端复位，其后的帧
         *          一律忽略——§5.4.2 的「Normally SHOULD NOT send more than one RST_STREAM」要的正是这样。
         * @param stream 已终止的流记录（就地可把 ResetByPeer 改成 ResetByLocal）
         * @param frameType 落在它上面的帧类型
         * @return TerminatedStreamFrameVerdict 本帧的处置
         */
        [[nodiscard]] static TerminatedStreamFrameVerdict judgeFrameOnTerminatedStream(StreamRecord &stream, Http2FrameType frameType);

        /**
         * @brief 校验流号奇偶：本端不推送，偶数流号只可能属于服务端的对端，收到即意外流号
         * @param streamId 待校验的流号（非 0 由帧层保证）
         * @param errorText 输出参数：失败时的中文原因（进入调用时先清空）
         * @return true 是合法的对端流号（奇数）
         */
        [[nodiscard]] static bool acceptPeerStreamIdParity(std::uint32_t streamId, std::string *errorText);

        /**
         * @brief 递增连接级发送窗口，溢出即 FLOW_CONTROL_ERROR（§6.9.1）
         * @param increment 对端通告的增量（非 0 由帧层保证）
         * @return true 已递增；false 连接已失败
         */
        [[nodiscard]] bool increaseConnectionSendWindow(std::uint32_t increment);

        /**
         * @brief 递增流级发送窗口，溢出即 FLOW_CONTROL_ERROR（§6.9.1）
         * @param stream 目标流
         * @param increment 对端通告的增量（非 0 由帧层保证）
         * @return true 已递增；false 连接已失败
         */
        [[nodiscard]] bool increaseStreamSendWindow(StreamRecord &stream, std::uint32_t increment);

        /**
         * @brief 把消费掉的字节还给连接级接收窗口，够阈值就发一个 WINDOW_UPDATE
         * @param byteCount 本次消费的字节数
         */
        void creditConnectionReceiveWindow(std::size_t byteCount);

        /**
         * @brief 把消费掉的字节还给某条流的接收窗口，够阈值就发一个 WINDOW_UPDATE
         * @param stream 目标流；传空指针或已终止的流时只记账，不发流级帧
         * @param byteCount 本次消费的字节数
         */
        void creditStreamReceiveWindow(StreamRecord *stream, std::size_t byteCount);

        /**
         * @brief 判累计未还的字节够不够发一次 WINDOW_UPDATE
         * @param pendingByteCount 该窗口上累计未还的字节数
         * @param advertisedWindowByteCount 该窗口对本端通告的初始值
         * @return true 达到阈值，应当发一次 WINDOW_UPDATE
         */
        [[nodiscard]] static bool isReceiveCreditWorthFlushing(std::size_t pendingByteCount, std::uint32_t advertisedWindowByteCount) noexcept;

        /**
         * @brief 尽量把一条流的待发正文按窗口与分片上限发出去
         * @param stream 目标流；队列排空且有待发的 END_STREAM 时补一个零长 DATA 帧收尾
         */
        void pumpSendQueue(StreamRecord &stream);

        /**
         * @brief 对账本里所有活动流各跑一次 pumpSendQueue()（窗口或分片上限变大后调用）
         */
        void pumpAllSendQueues();

        /**
         * @brief 量一份头块是否越过对端通告的 SETTINGS_MAX_HEADER_LIST_SIZE
         * @details 算式只有一处（§6.5.2：每项名长 + 值长 + 32，头部块最前面那一项伪头同样算一项），
         *          响应头与尾部头块共用：两处各写一遍的话，改了一处忘了另一处，就会只有一类头块受这条
         *          对端承诺的上限保护。越限时由本层只中止这一条流——多数实现把超限当成连接级错误处理，
         *          那会把同一条连接上别人在途的请求一起带走。
         * @param fields 头部块里的普通字段（按上线顺序）
         * @param pseudoName 排在最前的伪头名（":status"）；传空串表示这一项不存在（尾部头块没有伪头）
         * @param pseudoValue 该伪头的取值；pseudoName 为空时忽略
         * @param peerLimitOut 可选输出参数：回填对端通告的上限字节数，供调用方拼中文原因；
         *                     对端没通告这项时被置为 0
         * @return 越限时返回整份头列表的字节数，未越限（含对端根本没通告这项）返回 std::nullopt
         */
        [[nodiscard]] std::optional<std::size_t> oversizeAgainstPeerHeaderListLimit(const std::vector<HpackHeaderField> &fields, std::string_view pseudoName,
                                                                                    std::string_view pseudoValue, std::uint32_t *peerLimitOut) const;

        /**
         * @brief 发一个头块：按对端 MAX_FRAME_SIZE 切成 HEADERS + 若干 CONTINUATION
         * @param streamId 目标流
         * @param headerBlock 已编码的头块
         * @param endStream END_STREAM 是否落在 HEADERS 上
         */
        void emitHeaderBlock(std::uint32_t streamId, const std::string &headerBlock, bool endStream);

        /**
         * @brief 把一帧追加进待发字节
         * @param frameBytes 完整帧字节，按移动收下
         */
        void appendOutgoing(std::string frameBytes);

        /**
         * @brief 把一帧直接拼进待发字节（载荷已在手时用）
         * @details 与 appendOutgoing 的差别只在省掉一份「帧头+载荷」临时串：DATA 帧的载荷本就是
         *          待发缓冲里的一段，先拼临时串再搬过来等于整段白拷一遍。帧布局仍只由
         *          `appendHttp2Frame` 一处定义。
         * @param type 帧类型
         * @param flags 标志位
         * @param streamId 流号；连接级帧传 0
         * @param payload 负载字节，同步拷进待发缓冲后才返回
         */
        void appendOutgoingFrame(Http2FrameType type, std::uint8_t flags, std::uint32_t streamId, std::string_view payload);

        /**
         * @brief 取对端通告的 MAX_FRAME_SIZE
         * @return std::uint32_t 对端通告值；对端还没通告时取规范的初始值 16384（§6.5.2）
         */
        [[nodiscard]] std::uint32_t peerMaximumFrameSize() const noexcept;

        /**
         * @brief 取对端通告的 SETTINGS_INITIAL_WINDOW_SIZE
         * @return std::uint32_t 对端通告值；对端还没通告时取规范的初始值 65535
         */
        [[nodiscard]] std::uint32_t peerInitialWindowSize() const noexcept;

        /**
         * @brief 在账本里按流号找流
         * @param streamId 流号
         * @return 流记录的指针；不在账本里时返回 nullptr
         */
        [[nodiscard]] StreamRecord *findStream(std::uint32_t streamId) noexcept;

        /**
         * @brief 按流号找一条仍在收发（非 Closed）的流
         * @param streamId 流号
         * @return 流记录的指针；不在账本里或已终止时返回 nullptr
         */
        [[nodiscard]] StreamRecord *findActiveStream(std::uint32_t streamId) noexcept;

        /**
         * @brief 取本张 GOAWAY 该通告的 last-stream-id
         * @details RFC 9113 §6.8 要求多张 GOAWAY 的 last-stream-id 不得增大：首张把当时的
         *          最高流号记下来，后续各张取它与当前最高流号的较小者。Closing 期间被拒的
         *          新流仍会推高最高流号，不夹住就会超过首张。
         * @return std::uint32_t 本张 GOAWAY 的 last-stream-id
         */
        [[nodiscard]] std::uint32_t goAwayLastStreamId() noexcept;

        /**
         * @brief 统一记一次连接级失败：置粘滞失败态并把原因写进 GOAWAY
         * @param errorCode 要回给对端的错误码
         * @param reason 中文原因（同时是 GOAWAY 的调试数据）
         */
        void fail(Http2ErrorCode errorCode, std::string reason);

        /**
         * @brief 记一次协议错误并返回 false，供「判错即退出」的分支直接 return
         * @param reason 中文原因
         * @return false 恒定，便于调用方 `return failProtocol(...)`
         */
        [[nodiscard]] bool failProtocol(std::string reason);

        /**
         * @brief 记一帧控制帧并判它是否越过每连接频次额度（RFC 9113 §10.5 的 SHOULD）
         * @details 整数令牌桶：按距上次的毫秒数回填（毫帧 = 毫秒数 × 每秒帧数），封顶桶容量；
         *          扣不出 1 帧即判超量，fail(ENHANCE_YOUR_CALM) 并返回 false。桶只在所属事件
         *          循环线程上碰（本类线程契约），不需要同步
         * @param frameKindName 帧类型名（只进失败原因文本）
         * @return true 额度内（本帧已扣）；false 已超量（连接已被置成失败态，调用方直接收口）
         */
        [[nodiscard]] bool consumeControlFrameBudget(std::string_view frameKindName);

        /**
         * @brief 统一记一次流级失败：回 RST_STREAM 并终止该流，连接继续
         * @param stream 目标流
         * @param errorCode 要回给对端的错误码
         * @param reason 中文原因，记进 lastStreamErrorMessage()
         */
        void failStream(StreamRecord &stream, Http2ErrorCode errorCode, std::string reason);

        Http2ConnectionConfiguration m_configuration{}; ///< 构造时按值落定的配置，没有运行期更换的入口
        /// 请求 intake 的资源上限（字段条数与请求目标长度），与 h1/h3 同一份配置、同一把尺
        HttpParserLimits                      m_parserLimits{};
        Http2ConnectionState                  m_state{Http2ConnectionState::AwaitingPreface}; ///< 连接状态
        std::size_t                           m_prefaceByteCount{0};                          ///< 已收到的前奏字节数
        std::size_t                           m_outstandingSettingsCount{0};                  ///< 本端已发出、还没被 ACK 的 SETTINGS 数（ACK 只允许匹配一次）
        std::chrono::steady_clock::time_point m_lastSettingsSentTime{};                       ///< 最近一次发出 SETTINGS 的时刻，供上层算 SETTINGS_TIMEOUT
        Http2ErrorCode                        m_errorCode{Http2ErrorCode::NoError};           ///< 连接级失败的错误码（也是 GOAWAY 里带上的码）
        std::string                           m_errorMessage;                                 ///< 连接级失败的中文原因
        std::string                           m_lastStreamErrorMessage;                       ///< 最近一次流级错误的中文原因
        std::uint64_t                         m_rejectedRequestHeaderFieldCount{0};           ///< 因请求头不合规被拒的流条数，见 rejectedRequestHeaderFieldCount()
        std::int64_t                          m_controlFrameBucketMilliFrames{kControlFrameBucketCapacityMilliFrames}; ///< 控制帧令牌桶余额（毫帧），见 consumeControlFrameBudget
        std::chrono::steady_clock::time_point m_controlFrameBucketRefreshedAt{}; ///< 上次回填时刻；默认零值在首次消费时按「已过去很久」封顶成满桶

        Http2FrameDecoder m_frameDecoder; ///< 帧解码器：单帧合法性由它把关
        HpackDecoder      m_hpackDecoder; ///< 请求方向的头块解码器，动态表与对端编码器同步演进
        HpackEncoder      m_encoder;      ///< 响应方向的头块编码器，动态表与对端解码器同步演进

        bool               m_isAssemblingHeaderBlock{false};                    ///< 是否正在拼一个头块（期间只收同流 CONTINUATION）
        std::uint32_t      m_pendingHeaderStreamId{0};                          ///< 正在拼的头块所属的流号
        HeaderBlockPurpose m_pendingHeaderPurpose{HeaderBlockPurpose::Request}; ///< 正在拼的头块的用途
        bool               m_pendingHeaderEndStream{false};                     ///< 正在拼的头块是否带 END_STREAM
        std::string        m_pendingHeaderBlock;                                ///< 正在拼的头块字节

        /// 正在拼的头块的绝对起始时刻：与拼接态同生共死，上层据此算头块总时限的剩余预算
        std::optional<std::chrono::steady_clock::time_point> m_pendingHeaderBlockStartedAt{};
        /// 半帧的起始时刻：帧还没收齐时也要让头块预算有绝对起点
        std::optional<std::chrono::steady_clock::time_point> m_partialFrameStartedAt{};
        /// 连接进入 Open 的时刻：首个请求头预算从这里起算
        std::optional<std::chrono::steady_clock::time_point> m_firstRequestHeaderStartedAt{};
        bool                                                 m_hasReceivedRequestHeader{false}; ///< 是否已收到过 HEADERS

        std::vector<HpackHeaderFieldView> m_decodedHeaderFields; ///< 头块解码的落点（视图）：表容量跨头块留着，字段本身每次解码重写
        HpackFieldArena                   m_headerFieldArena;    ///< 视图引用的字节池：容量跨头块复用，字段名值不再各要两条字符串

        std::map<std::uint32_t, StreamRecord> m_streams;               ///< 流账本：含刚终止的流
        std::vector<std::uint32_t>            m_terminatedStreamIds{}; ///< 终止顺序，用于给账本里已终止的记录设上限
        bool          m_hasEvictedTerminatedStreamRecord{false};       ///< 是否挤掉过终止流的记录：挤掉过就再也断不出「这条流号从未被开过」，idle 流上的违约帧只能宽容忽略
        std::size_t   m_openStreamCount{0};                            ///< Open 与两个半关状态的流数（并发上限的判据）
        std::uint32_t m_highestPeerStreamId{0};                        ///< 对端已用过的最大流号：判「严格递增」与 GOAWAY 的 last-stream-id
        std::int64_t  m_connectionSendWindowByteCount{kHttp2InitialWindowSizeByteCount};    ///< 连接级发送窗口（只受 WINDOW_UPDATE 影响，§6.9.2）
        std::int64_t  m_connectionReceiveWindowByteCount{kHttp2InitialWindowSizeByteCount}; ///< 本端已通告的连接级接收窗口：对端还能发的字节数，扣成负数即 FLOW_CONTROL_ERROR
        std::size_t   m_pendingConnectionReceiveCreditByteCount{0};                         ///< 已消费、还没用 WINDOW_UPDATE 还回去的连接级字节数
        std::map<std::uint16_t, std::uint32_t> m_peerSettings;                              ///< 对端 SETTINGS 记账（标识 → 取值，重复出现以来值为准）
        bool                                   m_hasPeerGoAway{false};                      ///< 是否已收到对端 GOAWAY
        Http2GoAwayPayload                     m_peerGoAway{};                              ///< 对端 GOAWAY 的负载

        /// 本端首张 GOAWAY 通告的 last-stream-id：后续各张以它为上限（§6.8 要求不得增大）
        std::optional<std::uint32_t> m_goAwayLastStreamId{};

        std::string                    m_outgoingBytes;       ///< 待发字节：由 takeOutgoingBytes() 一次取走
        std::vector<Http2Request>      m_pendingRequests;     ///< 已校验通过、等着被取走的请求
        std::vector<Http2ReceivedData> m_pendingReceivedData; ///< 已收到、等着被取走的正文片段
        /// 上一批还回来、暂存的那一份事件缓冲（只保容量）：取下一批时以它作落点，
        /// 处理期间又攒出新事件的「忙批」也照样把容量续上。至多留一份，多留只会让闲置容量跟着调用节奏长
        std::vector<Http2Request>      m_spareRequests{};
        std::vector<Http2ReceivedData> m_spareReceivedData{};
    };
} // namespace AsynGyanis::Net
