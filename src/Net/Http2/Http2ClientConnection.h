/**
 * @file Http2ClientConnection.h
 * @brief HTTP/2 客户端连接层：本端发前奏与 SETTINGS，按流提交请求并把响应组装回来
 * @author Gyanis
 * @date 2026-09-25
 * @version 1.0.0
 * @copyright Copyright (c) . All rights reserved.
 */
#pragma once

#include "AsynGyanisExport.h"

#include "Core/Coroutine/Mutex.h"
#include "Core/Coroutine/Task.h"
#include "Net/Http/Client/HttpOutboundConnectionPool.h"
#include "Net/Http/Message/HttpBodyChunk.h"
#include "Net/Http2/Hpack.h"
#include "Net/Http2/Http2Frame.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

namespace AsynGyanis::Net
{
    /**
     * @brief HTTP/2 客户端收到的响应：伪头与普通头分开留，正文按 DATA 拼回
     * @details 状态码单独留一格、headers 只装非伪头：伪头是路由用的元数据，和业务关心的字段混在一起，
     *          调用方每次都要自己跳过 `:` 开头的名字。trailers 再分一档，是因为「请求时就定的属性」与
     *          「收完正文才知道的结果」语义不同，合并就再也分不开。
     * @note isAnyByteReceived / isAnyByteSent / isGuaranteedUnprocessed 三个布尔是重放安全的判据：
     *       连接池据此决定复用连接时能不能把请求重发一次，判错会把非幂等请求做两遍。
     */
    struct ASYN_NET_API Http2ClientResponse
    {
        int                                              statusCode{0}; ///< :status 的值；0 表示没拿到响应
        std::vector<std::pair<std::string, std::string>> headers;       ///< 除伪头之外的响应头部字段，按收到的顺序留着
        /// 正文之后到达的尾部头块字段（RFC 9113 §8.1），按到达顺序留着。与 headers 分开：混在一起
        /// 调用方就分不清「请求时就定的属性」与「收完正文才知道的结果」
        std::vector<std::pair<std::string, std::string>> trailers;
        std::string                                      body;         ///< 正文（DATA 帧拼接，已按本端消耗归还流控窗口）
        std::string                                      errorMessage; ///< 失败时的中文原因；为空表示这条响应是正常收齐的
        /// 这条流上有没有收到过对端的任何帧。复用连接时靠它区分「对端在我们手里把连接收了」（可以重来
        /// 一次）与「响应本身出问题了」（重发会把非幂等请求做两遍）——与 HTTP/1.1 侧同一位判据
        bool isAnyByteReceived{false};
        /// 这条流上有没有把字节写上过通路（只在写成功之后置位，写失败的算「没发出去」）。
        /// 光看 isAnyByteReceived 不够：请求正文已整个交出去、对端还没答完时被时限掐掉，同样是
        /// 「一个字节没收到」，按那条判就会把非幂等请求悄悄做两遍
        bool isAnyByteSent{false};
        /// 对端有没有保证这条请求没被处理过：只有 RFC 9113 §8.7 那两种机制能给出这个保证——
        /// RST_STREAM 带 REFUSED_STREAM（「the stream is being closed prior to any processing having
        /// occurred. Any request that was sent on the reset stream can be safely retried」），以及 GOAWAY
        /// 的 last-stream-id 低于本条流号（「Requests on streams with higher numbers are therefore
        /// guaranteed to be safe to retry」）。为真时重发对非幂等方法也安全（§8.7：「clients MAY
        /// automatically retry them, even those with non-idempotent methods」）；本端只在一个响应字节
        /// 都没收到时才认这个保证——对端已经答过话还说没处理，那是它违反 §8.7 的 MUST NOT，不能拿它的话
        /// 把非幂等请求做两遍
        bool isGuaranteedUnprocessed{false};

        /// 是否成功收齐（拿到状态码且没有被对端中止）
        [[nodiscard]] bool isOk() const noexcept
        {
            return statusCode != 0 && errorMessage.empty();
        }
    };

    /**
     * @brief 一条 h2 响应正文的接收口，按到达批次交出这条流上的正文
     * @details 读法与 HTTP/1.1 那一侧的接收口一致，只是头部落在 `Http2ClientResponse` 里。两处不同：
     *          收口时 RST_STREAM 结掉这一条流就够（h1 没有流可结，只能关整条连接）；且流控窗口按交付
     *          进度归还，一批没交完就不还额度——这既是背压的落点，也是本端内存的上界。
     * @param head 这条流当前的响应记录（状态码与头部可信，`body` 恒为空；只在本次调用内有效）
     * @param batch 本批正文（只在本次调用内有效；`isLastBatch` 为真时可为空，表示零长收尾）
     * @param isLastBatch 是否最后一批：收到带 END_STREAM 的帧，或本端按上限判死
     * @return true 还要下一批；false 就此收口（本端 RST 掉这条流，连接仍可用）
     */
    using Http2ResponseBodyReceiver = std::function<Core::Task<bool>(const Http2ClientResponse &head, std::string_view batch, bool isLastBatch)>;

    /**
     * @brief HTTP/2 的客户端一侧：与自家 Http2Connection（服务端角色）互为对端
     * @details 为什么要另写一层而不是给 Http2Connection 加个角色开关：那个类把「校验对端前奏」「收
     *          请求发响应」「流号必须是奇数」这些服务端方向的规则编进了状态机与 API 形状（
     *          takeRequests()/sendResponseHeaders()），反过来就是一套另一方向的账本，开关式合并只会让
     *          每条分支都要问「现在是谁」。帧层（Http2Frame）与 HPACK（Hpack）是角色中立的，这一层就
     *          建在它们之上。
     * @warning 与所有连接一样，本对象只在自己的事件循环上用；传输通路（HttpOutboundConnection）由调用方
     *          建好并交出所有权，明文 h2c 与 ALPN 协商出 h2 的 TLS 两条都走得通。
     */
    class ASYN_NET_API Http2ClientConnection
    {
    public:
        /// 一条连接最多能开几条流的上界：客户端流号取 1、3、5…，且不得越过 2^31-1（RFC 9113 §5.1.1）
        static constexpr std::uint32_t kMaximumOpenedStreamCount = 1U << 30;

        /**
         * @brief 一条响应正文的默认字节上限：与 HTTP/1.1 那一侧（池与响应解析器）同档
         * @details 不设这道闸，正文长度就由对端说了算——本端每次都把收到的 DATA 全额还窗口，
         *          对端可以一直发，一条流上的 std::string 就一直长。两条通路共用同一个默认值，
         *          且有用例盯着它们不许分叉（协商出哪条协议不该改变本端的胃口）。
         */
        static constexpr std::size_t kDefaultMaximumResponseBodyBytes = 8ull * 1024 * 1024;

        /**
         * @brief 本端的接收能力：窗口、帧上限与头列表上限既写进 SETTINGS 通告给对端，也被本端自己守住
         * @details 前三项是对外承诺，后三项是本端内部的闸门（头块缓冲、正文胃口、开流配额），不对外通告。
         *          同一个数既写进 SETTINGS 又交给解码器，因此必须同源——写成两份就一定会漂移，而漂移的表现是
         *          「通告得比本端能收的多」，对端的合法头块在本地被判错。
         * @note 填 0 在各格上的含义不同：头列表填 0 表示任何字段都不许通过，正文上限填 0 表示不限，
         *       开流额度填 0 则会被构造拒掉（一条流都提不出来）。
         */
        struct Config
        {
            std::uint32_t initialWindowByteCount{64u * 1024}; ///< 本端愿意为一条流缓冲多少未读正文字节
            std::uint32_t maximumFrameByteSize{16u * 1024};   ///< 本端能收的最大帧负载，合法区间 [16384, 16777215]
            /// 单个头块（HEADERS 与其后 CONTINUATION 片段之和）的压缩后字节上限，与服务端侧同档：
            /// CONTINUATION 可以无限续，不设闸门等于让对端用一个头块把本端内存撑掉
            std::size_t maximumHeaderBlockByteCount{16u * 1024};
            /// 单个响应头列表的字节上限（RFC 9113 §6.5.2 的名长 + 值长 + 32 算式）；它同时写进
            /// SETTINGS_MAX_HEADER_LIST_SIZE 与本端 HPACK 解码器，两个数必须同源。填 0 表示任何头字段
            /// 都不许通过——每一条响应都会在头列表解码这一步失败。取值必须装得进 32 位，否则写不进
            /// SETTINGS_MAX_HEADER_LIST_SIZE
            std::size_t maximumHeaderListByteCount{64u * 1024};
            /// 本端愿意收多大的响应正文；越过就把那条流判死并 RST 掉（连接留着给别人用）。
            /// 填 0 表示不限——要收大文件的使用方按这个开关放开
            std::size_t maximumResponseBodyBytes{kDefaultMaximumResponseBodyBytes};
            /// 本端在这条连接上最多开几条流。缺省即 RFC 9113 §5.1.1 给客户端流号的上界：流号取奇数且
            /// 严格递增、不过 2^31-1，故 (2^31-1 + 1) / 2 = 2^30 条到顶。见顶之后本端不再提新流，并在
            /// 最后一条流收齐时交代一条 NO_ERROR 的 GOAWAY 主动退场，由连接池换一条新的——长命连接的
            /// 流号会用完，这不是理论问题：一条待命连接按一万请求每秒约 30 小时就到界
            std::uint32_t maximumOpenedStreamCount{kMaximumOpenedStreamCount};
        };

        /**
         * @brief 用缺省的本端能力建立连接
         * @param loop 所属事件循环：时限看门狗的定时器用它，本对象此后只在这条循环上用
         * @param transport 已连上（TLS 已握手且 ALPN 选到 h2）的通路，所有权交给本对象
         * @throws Base::InvalidArgumentException 帧上限越出合法区间：那等于通告一个非法的
         *         SETTINGS_MAX_FRAME_SIZE，帧解码器当场就拒。开流额度填 0 或填得比 §5.1.1 的上界
         *         （2^30 条）还大也走这条：前者一条流都提不出，后者会让流号越过 2^31-1。头列表上限
         *         大过 2^32-1 同理：那写不进 SETTINGS_MAX_HEADER_LIST_SIZE
         */
        Http2ClientConnection(Core::EventLoop &loop, std::unique_ptr<HttpOutboundConnection> transport) : Http2ClientConnection(loop, std::move(transport), Config{})
        {
        }

        /**
         * @brief 指定本端能力建立连接
         * @param loop 所属事件循环
         * @param transport 已连上（TLS 已握手且 ALPN 选到 h2）的通路，所有权交给本对象
         * @param config 本端通告的接收能力
         * @details 能力取不到参数默认值上：Config 是本类的嵌套聚合，它的成员初值属于本类的
         *          complete-class context，写成默认参数在 GCC 下非法（[class.mem]）而 MSVC 放行——
         *          与 Http3Connection 那处同型，故补一把委托构造，调用方写法一字不变。
         * @throws Base::InvalidArgumentException 同二参那把
         */
        Http2ClientConnection(Core::EventLoop &loop, std::unique_ptr<HttpOutboundConnection> transport, Config config);

        Http2ClientConnection(const Http2ClientConnection &)            = delete;
        Http2ClientConnection &operator=(const Http2ClientConnection &) = delete;

        /**
         * @brief 走完连接前奏：发客户端前奏与本端 SETTINGS，收对端 SETTINGS 并回 ACK
         * @param waitTimeout 等对端 SETTINGS 的上限
         * @return true 连接可用（本端已能提交请求）
         * @return false 通路或协商失败，本对象此后不可再用
         */
        [[nodiscard]] Core::Task<bool> start(std::chrono::milliseconds waitTimeout);

        /**
         * @brief 带停止令牌的连接前奏
         * @param waitTimeout 等对端 SETTINGS 的上限
         * @param cancelToken 调用方的停止令牌：停止时前奏立刻收场
         * @return true 连接可用（本端已能提交请求）
         * @return false 通路或协商失败（含调用方取消），本对象此后不可再用
         */
        [[nodiscard]] Core::Task<bool> start(std::chrono::milliseconds waitTimeout, std::stop_token cancelToken);

        /**
         * @brief 提交一条请求并等它收齐；同一条连接上可以并发提多条（各占一条流）
         * @details 并发的正确性由两件事保证：通路同一时刻只有一个协程在读（驱动租约），而解出来的帧
         *          按流号分发到各自的记录上；驱动者跑完一轮把挂着的人都叫醒，谁发现自己那条流还没收齐
         *          就接手驱动。对端的 MAX_CONCURRENT_STREAMS 本层不代作节流：几条并发请求就占几条流，
         *          越限时由对端回 REFUSED_STREAM，本层既不排队也不重发（把它翻译成「等一等再来」是调用方
         *          的策略，本层不知道调用方愿意排队还是愿意快速失败）。
         * @note 本端自己也有一条额度：客户端流号是奇数、严格递增且不过 2^31-1（§5.1.1），一条连接最多
         *       提 Config::maximumOpenedStreamCount 条流。见顶之后的请求会被直接拒回（一个字节都没发出去，
         *       故调用方按「可以重来一次」那一支处理），并且在最后一条流收齐时本端会交代一条 NO_ERROR 的
         *       GOAWAY 主动退场——不这样下一条请求就会拿着回绕过的小号或偶数号去提流，被对端判 PROTOCOL_ERROR。
         * @param scheme 目标 URI 的协议名，写进 :scheme（只允许 "http" 与 "https"）
         * @param authority 目标主机[:端口]，写进 :authority
         * @param method 请求方法，写进 :method
         * @param path 请求路径（含查询串），写进 :path；必须是 "/" 开头的绝对路径或 "*"
         * @param extraHeaders 附加字段，按给出的顺序排在四个伪头之后
         * @param body 请求正文；为空时头块直接带 END_STREAM。超出对端流控窗口的部分会等 WINDOW_UPDATE
         *        续发，等待期间照常处理对端送来的帧
         * @param waitTimeout 本次请求的整体时限：写出、等响应头、收完正文三段之和
         * @param responseReceiver 响应正文的接收口；留空即整份攒进返回值的 body（挂法见
         *        `Http2ResponseBodyReceiver`：交一批才还一批的额度）
         * @return Http2ClientResponse 响应；失败时 errorMessage 给出断在哪一段
         * @note 本方法是惰性协程：scheme/authority/method/path/body 的视图必须在返回的 Task 完成前
         *       保持有效（传临时 std::string 会在首次 resume 前销毁）；extraHeaders 与
         *       responseReceiver 按值收，传临时量安全
         */
        [[nodiscard]] Core::Task<Http2ClientResponse> request(std::string_view scheme, std::string_view authority, std::string_view method, std::string_view path,
                                                              std::vector<std::pair<std::string, std::string>> extraHeaders, std::string_view body,
                                                              std::chrono::milliseconds waitTimeout, Http2ResponseBodyReceiver responseReceiver = {},
                                                              std::stop_token cancelToken = {});

        /**
         * @brief 提一条流式正文的请求：正文由 bodySource 一段一段交出，交完才收尾流
         * @details 与 request() 的整份正文那一支的差别只在正文从哪来：那一支要一整份在手（长度事先
         *          知道，最后一段 DATA 带 END_STREAM），这一支边生产边发（END_STREAM 落在收尾那条空
         *          DATA 上）。拉一段发一段就是背压：上一段没写上通路（对端的流控窗口还没还）不会叫
         *          下一段，所以传大文件时内存里同时只有一份分段。
         * @details 有意另起一个名字而不是重载：整份那一支的正文形参是 string_view，`{}` 同时配得上
         *          两个重载，重载会让既有写法变成歧义调用。
         * @param scheme 请求伪头 :scheme
         * @param authority 请求伪头 :authority
         * @param method 请求伪头 :method
         * @param path 请求伪头 :path
         * @param extraHeaders 普通请求字段（含 content-type 这类由调用方给的）
         * @param bodySource 正文来源；交 nullopt 表示结束
         * @param waitTimeout 本次请求的整体时限（含生产正文那一段）
         * @param responseReceiver 响应正文的接收口；留空即整份攒进返回值的 body
         * @return Http2ClientResponse 结论；正文写到一半被对端中止时按失败交出
         * @note 与 request() 同一条惰性协程约束：视图必须在 Task 完成前有效；extraHeaders、bodySource
         *       与 responseReceiver 按值收，传临时量安全
         */
        [[nodiscard]] Core::Task<Http2ClientResponse> requestStreamed(std::string_view scheme, std::string_view authority, std::string_view method, std::string_view path,
                                                                      std::vector<std::pair<std::string, std::string>> extraHeaders, HttpBodyChunkSource bodySource,
                                                                      std::chrono::milliseconds waitTimeout, Http2ResponseBodyReceiver responseReceiver = {},
                                                                      std::stop_token cancelToken = {});

        /**
         * @brief 礼貌收尾：先尽力把 GOAWAY 发出去，再关掉通路
         * @details 顺序是有意的——GOAWAY 要让对端看见才有意义，通路一关就什么都发不出去了。发不出也不
         *          值得多等：本端紧接着就关，对端至多把这次收口记成 abrupt。
         */
        Core::Task<void> shutdown();

        /**
         * @brief 直接关掉通路（不发 GOAWAY）
         * @details 时限看门狗叫醒的就是这一条：等不到对端时先把通路断了让所有挂在收发上的协程收口，
         *          此时再发 GOAWAY 已没有意义。礼貌收尾请走 shutdown()。
         * @note 幂等；之后 isHealthy() 为 false
         */
        void close() noexcept;

        /**
         * @brief 通路是否还能用来提新请求：没被对端收掉、没被本端判死或关掉，且对端没通告收尾
         * @details RFC 9113 §6.8：收到 GOAWAY 之后不得再在这条连接上开新流，故这条连接对池而言已经用完。
         *          已开的流不受影响，仍会跑完——「不能再提新请求」不等于「连接死了」。
         * @return true 还能提新流；false 只说明对池不可用，不代表在途流已被打断
         */
        [[nodiscard]] bool isHealthy() const noexcept;

        /// 在途（已提出、还没收齐）的流条数：连接池据此判断这条连接是不是正被人用着
        [[nodiscard]] std::size_t inFlightStreamCount() const noexcept
        {
            return m_pendingStreams.size();
        }

    private:
        /**
         * @brief 驱动权的作用域守卫：离开作用域（含异常展开）时放开租约并叫醒挂着的人
         * @details 少了这一层，一次穿过请求协程的异常就会把租约留在一个已经不跑的协程手上：通路再没人
         *          去读，别人挂着的流也就永远等不到叫醒——表现是整条连接静默卡死，比一次超时长得多。
         */
        class PumpLease
        {
        public:
            /// @param connection 已被 tryTakePumpLease() 取走租约的那条连接
            explicit PumpLease(Http2ClientConnection &connection) noexcept : m_connection(connection)
            {
            }

            /// 放开租约并叫醒等待者
            ~PumpLease() noexcept
            {
                m_connection.releasePumpLease();
                m_connection.wakeWaitingStreams();
            }

            PumpLease(const PumpLease &)            = delete;
            PumpLease &operator=(const PumpLease &) = delete;

        private:
            Http2ClientConnection &m_connection; ///< 归属连接
        };

        /**
         * @brief request() 的等待体：这条流暂时没有我可驱动的份，挂起来等驱动者叫醒
         * @details 一条连接同一时刻只能有一个协程在读通路（通路读是单等待者的），但响应可以落到
         *          任何一条流上——所以「驱动者」顺手替所有人读，读完把挂着的人叫醒。这里的关键是
         *          await_ready 的判断：只要没人驱动这条连接，等待者就必须自己上，否则大家都在等
         *          一个不存在的驱动者，连接就地僵住。
         */
        class StreamAwaiter
        {
        public:
            /**
             * @brief 构造等待体
             * @param connection 所属连接对象（生命周期由本次等待覆盖）
             * @param streamId 等的是哪条流
             */
            StreamAwaiter(Http2ClientConnection &connection, const std::uint32_t streamId) noexcept : m_connection(&connection), m_streamId(streamId)
            {
            }

            /**
             * @brief 这条流已有结论、或此刻没人驱动连接时就地完成（后者由我本人去驱动）
             * @return true 不必挂起
             */
            [[nodiscard]] bool await_ready() const noexcept;

            /**
             * @brief 把本协程登记在这条流上，等驱动者的下一轮叫醒
             * @param waiter 当前协程句柄
             * @return true 已登记、可以挂起；false 没处登记（记录已不在），协程直接继续往下走
             */
            bool await_suspend(std::coroutine_handle<> waiter) noexcept;

            /// 醒来即完成：结论本来就在流记录里，等待体不额外带东西
            void await_resume() const noexcept
            {
            }

        private:
            Http2ClientConnection *m_connection; ///< 所属连接（非拥有）
            std::uint32_t          m_streamId;   ///< 等的那条流
        };

        /**
         * @brief 一条在途请求的收包状态。窗口与头块片段按流记：同一条连接上并发跑几条时，各自的账不能互相顶
         * @details 头块可能跨 HEADERS + CONTINUATION，因此「攒到一半的头块字节」必须按流存——连接级共享
         *          一份时，两条流交错到达就会把两个头块拼成一团。isPendingEndStream 同理：END_STREAM 允许
         *          落在 HEADERS 上而字段块由随后的 CONTINUATION 补齐（§6.10、§8.8.5），这一位要留到收完。
         * @note 格数偏多是状态机在这里摊平的代价：换来的是收包路径上没有分支查询表，每帧只看本流记录。
         */
        struct PendingStream
        {
            std::uint32_t       streamId{0};
            Http2ClientResponse response;
            std::int64_t        sendWindowByteCount{0};        ///< 这条流的发送窗口，建流时取对端通告的初值（§6.9.2）
            std::string         pendingHeaderBlock;            ///< 头块累积字节（CONTINUATION 之前先攒着）
            bool                isAwaitingContinuation{false}; ///< 正在收一段头块（等 CONTINUATION）
            /// 被续的那段头块所在帧上带着 END_STREAM：§6.10、§8.8.5 允许 END_STREAM 落在 HEADERS 上、
            /// 字段块由随后的 CONTINUATION 补齐，所以这一位要留到头块收完那一刻再用
            bool                    isPendingEndStream{false};
            bool                    isResponseComplete{false};              ///< 收到带 END_STREAM 的帧
            bool                    isFinalStatusReceived{false};           ///< 收到过最终（非 1xx）状态码：§6.2 那两条畸形判据按它判
            bool                    lastHeaderBlockWasInformational{false}; ///< 刚解完的那段头块是过渡响应（1xx）：字段与状态码都不落账
            bool                    isReset{false};                         ///< 这条流已判死（对端 RST、本端越限或接收口收口）
            std::coroutine_handle<> waiter{};                               ///< 挂在这条流上的请求协程；空表示没人等
            // 响应正文的接收口；空表示整份攒进 response.body。挂了就多一条规矩：额度按交付进度归还，
            // 本端缓冲因此以一档接收窗口为上界，而不是以正文总长为上界
            Http2ResponseBodyReceiver responseReceiver{};
            std::string               undeliveredBodyBytes{};       ///< 到了货但还没交给接收口的那段正文
            std::size_t               receivedBodyByteCount{0};     ///< 这条流上累计收到的正文字节（上限按它判，不按缓冲）
            bool                      isFinalBatchDelivered{false}; ///< 收尾那一批（含零长收尾）已经交出去了
            /// 响应头声明的正文长度（RFC 9110 §8.6）：收到 END_STREAM 时与实际 DATA 累计比对。
            /// HEAD 的响应允许带 GET 那份长度而无正文（§9.3.2），204/304 按定义没有正文，
            /// 这三种情形不比对
            std::optional<std::size_t> declaredContentLength{};
            bool                       isHeadRequest{false}; ///< 请求方法是 HEAD：响应有 content-length 也可能没有正文
        };

        /// 处理一层已解出的帧；返回 false 表示连接不可再用
        bool handleFrame(Http2Frame &&frame);
        /// 处理一层已解出的帧（按 const 引用收帧，留给既有调用点与用例；内部拷一份再转调右值重载）
        bool handleFrame(const Http2Frame &frame);
        bool handleSettingsFrame(const Http2Frame &frame);
        bool handleHeadersFrame(const Http2Frame &frame);
        bool handleContinuationFrame(const Http2Frame &frame);
        /// 处理 DATA 帧：负载按移动收下，正文不再在「帧 → 解析结果」之间整段拷贝一次
        bool handleDataFrame(Http2Frame &&frame);
        /// 处理 DATA 帧（按 const 引用收帧，留给既有调用点与用例；内部拷一份再转调右值重载）
        bool handleDataFrame(const Http2Frame &frame);
        bool handleWindowUpdateFrame(const Http2Frame &frame);
        bool handleGoAwayFrame(const Http2Frame &frame);
        bool handleRstStreamFrame(const Http2Frame &frame);
        bool handlePingFrame(const Http2Frame &frame);

        /// 把收完的一段头块解进这条流的响应里；解码失败时把连接判死（动态表已错位）。
        /// recordFields 为假表示「这段已被帧级判据判死」：解码照做（HPACK 是连接级状态，跳过就与对端
        /// 错位），但解出的字段一个都不落进响应记录（§8.1.1：Clients MUST NOT accept a malformed response）
        /// @return false 表示这段头块没有被接受：HPACK 解码失败（连接已判死），或最终响应之后又出现带
        ///         :status 的头块（按 §8.1/§8.1.1 判成畸形响应，只结这条流，连接仍可用）。头列表越限
        ///         同样只结这条流；不经 m_pendingStreams 登记的流没有响应记录可交，也不补 RST_STREAM，
        ///         调用方按连接健康位区分要不要停手
        bool finishHeaderBlock(PendingStream &stream, bool recordFields);

        /**
         * @brief 校验一段响应头块里的普通字段，并通过则落进响应头或尾部头块
         * @param stream 这条流：content-length 的声明值记在它上面
         * @param headerFields 解出的字段（伪头跳过，由 :status 那一支处理）
         * @param destination 落账位置；为空表示只校验不落账（过渡响应：字段丢弃，但语法照样要过，
         *        §8.1.1 要求客户端不接受畸形响应）
         * @param isFinalResponse 这一段是不是带最终状态码的响应头：只有它里面的 content-length 才是正文长度声明
         * @return true 全部字段合规并已落账
         * @return false 已按畸形响应结掉这条流（§8.1.1：流错误 PROTOCOL_ERROR，连接留给别的流）
         */
        bool acceptResponseHeaderFields(PendingStream &stream, const std::vector<HpackHeaderField> &headerFields, std::vector<std::pair<std::string, std::string>> *destination,
                                        bool isFinalResponse);

        /**
         * @brief 收到 END_STREAM 时核对声明的 content-length 与实际 DATA 累计
         * @param stream 这条流
         * @return true 长度相符，或这条流不参与比对（没声明、HEAD、204、304）
         * @return false 长度不符，已按流错误 RST 掉这条流
         */
        bool acceptResponseBodyLength(PendingStream &stream);

        /// 把一段头块片段攒进这条流的缓冲；越过本端上限时终止连接——不肯存的片段没法交给 HPACK 解码器，两边的动态表会从此错位
        bool appendHeaderBlockFragment(PendingStream &stream, std::string_view fragment);

        /// 从通路上读一段字节、处理其中完整的帧，并把攒下的回帧一次写出；返回 false 表示通路不可用
        Core::Task<bool> pumpSome();

        /**
         * @brief 带停止令牌的泵：读取等待也能被取消叫醒
         * @param stopToken 取消令牌：TLS 通路卡在半条记录上时同样生效
         * @return false 表示通路不可用，或本次读取因令牌停止而收场（由调用方按令牌分辨）
         */
        Core::Task<bool> pumpSome(std::stop_token stopToken);

        /**
         * @brief 可取消的 pumpSome：等可读直到令牌停止，停止或通路关闭时返回
         * @param stopToken 每请求唤醒令牌；停止表示取消动作已处理完，交回请求循环收尾
         * @return false 通路不可用；true 本轮结束（有没有处理到帧由上层看流记录）
         */
        Core::Task<bool> pumpSomeCancellable(std::stop_token stopToken);

        /**
         * @brief 取消一条在途流：标记复位、排 RST_STREAM(CANCEL)、叫醒等待者并尽力写出
         * @param streamId 目标流
         */
        Core::Task<void> cancelStream(std::uint32_t streamId);

        /// 本端已经开过几条流：流号从 1 起按 2 递增，故「下一条 - 1」除以 2 就是已用条数
        [[nodiscard]] std::uint32_t openedStreamCount() const noexcept
        {
            return (m_nextStreamId - 1U) / 2U;
        }

        /**
         * @brief 取一个客户端流号：按 §5.1.1 取奇数且严格递增的那条，且不许越过 2^31-1
         * @param streamId 输出参数：只在返回 true 时写入
         * @return true 拿到了号
         * @return false 本端在这条连接上开流的额度已用完
         */
        [[nodiscard]] bool tryReserveStreamId(std::uint32_t &streamId) noexcept;

        /**
         * @brief 开流额度用尽且手上没有在途的流时，按 §6.8 交代一条 NO_ERROR 的 GOAWAY 让这条连接退场
         * @details 额度没走完、还有流在途、或已经判过死时本方法什么都不做；真正退场时先把那句 GOAWAY
         *          尽力写出去再返回，因此要在请求协程里 co_await
         */
        Core::Task<void> retireIfStreamBudgetSpent();

        /**
         * @brief 试着当这一轮的连接驱动者：已经有人在读通路时返回 false
         * @return true 租约归我，调用方必须配对调用 releasePumpLease()
         */
        [[nodiscard]] bool tryTakePumpLease() noexcept;

        /// 交出驱动权。只放开租约不叫醒人——叫醒由驱动者在处理完这一轮之后统一做
        void releasePumpLease() noexcept;

        /// 叫醒挂在这条连接上的请求协程：它们会各自再看一眼自己的流，需要驱动的那个来接租约
        void wakeWaitingStreams() noexcept;

        /// 把攒下的待发字节一次写出去（写完清空）；通路出错时为 false
        Core::Task<bool> flushOutgoing();

        /// 按连接级与这条流两层的窗口余量把正文发完，必要时等 WINDOW_UPDATE 续发
        Core::Task<bool> sendBody(PendingStream &stream, std::string_view body, bool isEndOfBody = true);

        /**
         * @brief 把流式正文一段一段发完，最后补一条带 END_STREAM 的空 DATA
         * @param stream 目标流
         * @param bodySource 正文来源；交 nullopt 表示结束
         * @return true 整个正文发完且收尾已写上通路；false 中途通路或流已不可用（原因在流记录里）
         */
        Core::Task<bool> sendStreamedBody(PendingStream &stream, const HttpBodyChunkSource &bodySource);

        /**
         * @brief 带停止令牌的流式正文发送
         * @param stream 目标流
         * @param bodySource 正文来源；交 nullopt 表示结束
         * @param cancelToken 调用方的停止令牌：每段之间检查，停止即复位这条流
         * @return true 整个正文发完且收尾已写上通路；false 中途通路、流已不可用或调用方取消
         */
        Core::Task<bool> sendStreamedBody(PendingStream &stream, const HttpBodyChunkSource &bodySource, std::stop_token cancelToken);

        /**
         * @brief request() 两支共用的实现：bodySource 非空即走流式那一条
         * @param scheme 请求伪头 :scheme
         * @param authority 请求伪头 :authority
         * @param method 请求伪头 :method
         * @param path 请求伪头 :path
         * @param extraHeaders 普通请求字段
         * @param body 整份正文；走流式时为空
         * @param bodySourceOrNull 流式正文的来源，空指针表示用 body
         * @param waitTimeout 本次请求的整体时限
         * @param responseReceiverOrNull 响应正文的接收口，空指针表示整份攒进响应的 body
         * @return Http2ClientResponse 结论
         */
        Core::Task<Http2ClientResponse> requestWithBody(std::string_view scheme, std::string_view authority, std::string_view method, std::string_view path,
                                                        const std::vector<std::pair<std::string, std::string>> &extraHeaders, std::string_view body,
                                                        const HttpBodyChunkSource *bodySourceOrNull, std::chrono::milliseconds waitTimeout,
                                                        const Http2ResponseBodyReceiver *responseReceiverOrNull, std::stop_token cancelToken);

        /**
         * @brief 把这条流上到了货的正文交一批给接收口，交完才归还这一批的流控额度
         * @details 只有提起这条流的那个协程会调它：驱动通路的那位负责读字节，不负责替别人交货，
         *          否则接收口就跑在了别人的栈上。
         * @param stream 要交货的那条流
         * @return true 接收口还要下一批
         * @return false 接收口收口了（本端已 RST 这条流）
         */
        Core::Task<bool> deliverReceivedBody(PendingStream &stream);

        /// 本端 SETTINGS 的编码结果（通告 ENABLE_PUSH=0、INITIAL_WINDOW_SIZE、MAX_FRAME_SIZE 与 MAX_HEADER_LIST_SIZE 四项）
        [[nodiscard]] std::string encodeLocalSettings() const;

        /// 归还本端已消费的接收窗口（连接级 + 流级各一条）
        void creditWindow(std::uint32_t streamId, std::uint32_t increment);

        /// 只归还连接级窗口：流已经 RST 掉了，再替它发一条流级 WINDOW_UPDATE 就是§5.1 禁止的动作
        void creditConnectionWindow(std::uint32_t increment);

        /**
         * @brief 把这条流的正文判到本端胃口之外：流死掉并交代一条 RST(CANCEL)，连接留着
         * @param stream 越过 maximumResponseBodyBytes 的那条流
         * @details 上限是本端设的闸门，不是对端犯了协议错——因此只结这一条流（与自家服务端对
         *          单条流的收法一致），连接级那笔账不动，别的流不受牵连。调用方拿到的
         *          errorMessage 会点名那个数与放开它的开关。
         */
        void rejectStreamForBodyLimit(PendingStream &stream);

        /**
         * @brief 把这条流的响应判成畸形：流死掉并交代一条 RST(PROTOCOL_ERROR)，连接留着
         * @param stream 收到畸形响应的那条流
         * @param reason 写进调用方 errorMessage 的原因（点明违反的是哪一条）
         * @details RFC 9113 §8.1.1：「Malformed requests or responses that are detected MUST be treated as
         *          a stream error of type PROTOCOL_ERROR」，且「Clients MUST NOT accept a malformed
         *          response」——所以是流级而不是连接级：同一条连接上别的流没犯错，不该陪着一起死
         */
        void rejectStreamAsMalformedResponse(PendingStream &stream, std::string reason);

        /**
         * @brief 判一段 DATA 是不是落在「不可能有正文」的响应上：是则该流按畸形响应结掉
         * @param stream 收到这段 DATA 的流
         * @param flowControlByteCount 这段 DATA 帧头声明的负载长度（整段负载计入流控，见 §6.9.1）
         * @return true 这段 DATA 已被拒绝处置，调用方不该再把它当成正文
         * @return false 最终状态码已到且响应允许带正文，调用方照常处理
         * @details §6.4.1 规定 HEAD、1xx、204、304 不带内容；§8.1.1 要求把额外帧当畸形响应，只结这条流。
         *          判据一成立就记下「已收到正文字节」，这条账只在这里记一次。
         */
        bool rejectDataOnResponseWithoutContent(PendingStream &stream, std::uint32_t flowControlByteCount);

        /**
         * @brief 一段头块解完之后按 §6.2/§8.1 判它的身份与合法性，并推进「收齐」那一位
         * @param stream 这条流
         * @param hadFinalStatusBefore 解这段之前是否已收到过最终（非 1xx）状态码：§6.2 的第二条畸形判据按它判
         * @param isEndStream 承载这段头块的那一帧上是否带 END_STREAM（被 CONTINUATION 续过的那一段按
         *        PendingStream::isPendingEndStream 传进来）
         * @return true 这段头块合法（过渡响应算合法，只是不落账）；false 表示已按流错误判死这条流，
         *         连接仍可用，调用方照原样返回 true 即可
         */
        bool applyHeaderBlockRules(PendingStream &stream, bool hadFinalStatusBefore, bool isEndStream);

        /**
         * @brief 按 §6.5.2 与 §6.9.2 过一遍对端 SETTINGS 的取值并落进本端账本
         * @details 取值法排在应用之前：一条越界的参数哪怕排在末尾，也不能先把前面几条吃进账本再判死。
         *          ENABLE_PUSH 与 ENABLE_CONNECT_PROTOCOL 只允许 0/1，INITIAL_WINDOW_SIZE 不得越过
         *          2^31-1（连"改大之后在途流的窗口越界"也算），MAX_FRAME_SIZE 必须落在 [16384, 2^24-1]。
         * @param payload 已解析的对端 SETTINGS
         * @return true 全部取值合法且已生效
         */
        bool applyPeerSettings(const Http2SettingsPayload &payload);

        /// 本端开过的最后一条流号：GOAWAY 的 last-stream-id 用它（没开过任何流时为 0）
        [[nodiscard]] std::uint32_t lastOpenedStreamId() const noexcept;

        /// 连接级失败：先按 §6.8 攒一条带错误码的 GOAWAY，再把连接判死
        void failConnection(Http2ErrorCode errorCode, std::string reason);

        /// 攒进待发缓冲
        void appendOutgoing(std::string frameBytes);

        void fail(std::string reason);

        Core::EventLoop                        &m_loop; ///< 所属事件循环：时限看门狗的定时器用它
        std::unique_ptr<HttpOutboundConnection> m_transport;
        Config                                  m_config;
        Http2FrameDecoder                       m_decoder;
        HpackEncoder                            m_encoder;
        HpackDecoder                            m_headerDecoder;

        std::string                            m_outgoing;                                ///< 待写字节：本端把所有帧先攒在这里再一次写出
        std::uint32_t                          m_nextStreamId{1};                         ///< 客户端流号：奇数且严格递增（RFC 9113 §5.1.1）
        std::int64_t                           m_connectionSendWindowByteCount{65535};    ///< 连接级发送窗口，初值是协议默认（§6.9.2）
        std::int64_t                           m_peerMaximumFrameByteSize{16384};         ///< 对端能收的最大帧负载
        std::uint32_t                          m_peerInitialStreamWindowByteCount{65535}; ///< 对端通告的流初始窗口，用于换算新流窗口
        std::map<std::uint32_t, PendingStream> m_pendingStreams;
        /// 头块拼接期间的连接级门闩（RFC 9113 §6.10）：为真时只接受 `m_pendingHeaderStreamId` 上的
        /// CONTINUATION，任何别的帧一律按连接错误 PROTOCOL_ERROR 收口。按流那一位
        /// （`PendingStream::isAwaitingContinuation`）说不出「整条连接正卡在一段没收完的头块上」，
        /// 而插入的帧会让本端先解了后编的那一段——HPACK 的动态表就此与对端错位，报出来的是别的流的字段
        bool          m_isAssemblingHeaderBlock{false};
        std::uint32_t m_pendingHeaderStreamId{0}; ///< 正在拼头块的那条流；`m_isAssemblingHeaderBlock` 为假时无意义
        bool          m_isPumpLeaseTaken{false};  ///< 这一轮谁在读通路并顺带回帧：同一时刻只许一个
        std::size_t   m_waitingStreamCount{0};    ///< 挂在 StreamAwaiter 上的请求协程数
        /// 写权：两个协程同时 send 会把帧撕成跨两半的字节流，而传输层一个方向只许一个等待者，
        /// 抢槽会当场把连接判死。排队与「一次只交给下一位」由 Core::Mutex 管（按申请先后）
        Core::Mutex m_flushTurn;
        bool        m_isHealthy{true};                  ///< 连接层是否还能用
        bool        m_isPeerGoAway{false};              ///< 对端是否已通告收尾
        bool        m_isPeerSettingsReceived{false};    ///< 是否已收到对端的 SETTINGS（能提请求的前提）
        bool        m_isOwnSettingsAcknowledged{false}; ///< 对端是否已 ACK 过本端那一条 SETTINGS（只许 ACK 一次）
        std::string m_errorMessage;                     ///< 最后一次失败的中文原因

        /// 客户端前奏的字节（RFC 9113 §3.3），本端在 start() 里第一个写出
        static constexpr std::string_view kClientPrefaceBytes = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    };
} // namespace AsynGyanis::Net
