/**
 * @file Http3Connection.h
 * @brief 一条 QUIC 连接上的 HTTP/3 协议状态机：流分类、控制流、帧交错规则、QPACK 接线与待发字节调度
 * @author Gyanis
 * @date 2026-09-19
 * @version 1.0.0
 * @copyright Copyright (c) . All rights reserved.
 *
 * @details 位置与 HTTP/2 侧的 `Http2Connection` 对应：只管协议，不管业务，也不碰 socket 与事件循环。
 *          传输层以「流号 + 字节段」喂入、以同样的形状取走待发字节，因此本类对底下是哪一套 QUIC
 *          实现一无所知。
 *
 * @note 两个角色共用一份状态机（`QuicConnectionRole`），落差只在三处判据：哪些流号算对端发起、
 *       一问一答那条流上本端读的是请求还是响应、以及本端写出去的头段按哪种消息校验。
 *       `Callbacks` 里那组名字是按服务端一侧的读向取的（`onRequestEnded` 等）：作客户端时同一条
 *       回调表示「这条流上的响应收齐了」，出站 façade 会把它翻成响应侧的说法再交给自己的调用方。
 */

#pragma once

#include "AsynGyanisExport.h"

#include "Net/Quic/QuicConnectionRole.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Net/Http3/Http3Error.h"
#include "Net/Http3/Http3Frame.h"
#include "Net/Http3/Http3HeaderValidation.h"
#include "Net/Http3/Qpack.h"

namespace AsynGyanis::Net
{
    /**
     * @brief 一条连接上的 HTTP/3 协议状态机
     *
     * @details 本端负责的四件事：把对端字节按流分类并解帧、按 §7.2 的交错规则与 §4 的头部规则判定
     *          合法性、把响应编成帧与 QPACK 头块、以及把攒下的待发字节按流轮转交出去。
     * @note 所有回调都在调用方所在线程上同步触发；本类不是线程安全的，一条连接一个实例。
     */
    class ASYN_NET_API Http3Connection
    {
    public:
        /// 开一条本端发起的单向流并返回流号；失败返回 -1（控制流与两条 QPACK 流在构造时各开一条）
        using StreamOpener = std::function<std::int64_t()>;

        /// 一条流上待发字节的出口：endStream 为真表示这段之后本端在该流上收尾。
        /// 返回被接收的字节数——传输层的待发队列有上界，收不下的余数留在本类缓冲里下一轮续交
        using StreamWriter = std::function<std::size_t(std::int64_t streamId, std::span<const std::uint8_t> data, bool endStream)>;

        /// 把已消费的字节归还给 QUIC 的接收窗口（本端在这条流上还可以再收多少）
        using StreamCrediter = std::function<void(std::int64_t streamId, std::size_t consumedByteCount)>;

        /**
         * @brief 交给上层的通知集合
         * @details 只传平类型（字符串视图与字节视图），帧结构与 QPACK 类型一律不外泄，
         *          这样上层换实现时不必跟着重编译。视图只在回调期间有效，要留就自己拷。
         */
        struct Callbacks
        {
            /**
             * @brief 一个 HEADERS 帧的帧类型已经可读，即将交给 QPACK 解码
             * @param streamId 承载该头段的流
             * @param isTrailers 这一段是尾段还是头段：两段可以同时挂在解码器里，上层据此分段记账
             * @note 通告时帧可能还没收齐：长度与载荷可能都还没到，上层仍可照常起算时限。
             *       同一个 HEADERS 帧只报一次；下一条头段要等它的帧类型可读时才再报。作客户端时
             *       下一条头段也可能是过渡响应之后的最终响应，不一定是尾段
             * @note QPACK 引用的动态表项尚未到达时，解码返回挂起，onHeaderField 不会触发；
             *       头段总时限的起点因此只能挂在本通知上，不能等第一个字段
             */
            std::function<void(std::int64_t streamId, bool isTrailers)> onHeaderSectionStarted;

            /// 解出一个头字段（含伪头，原样给出）：参数为流号、名、值，以及「它来自尾段还是头段」。
            /// 尾段的字段由会话落进请求的 trailer 一档，不与头部混档（口径同 h1 的 HttpParser 与
            /// h2 的尾部头块）；定界字段（content-length、host）在尾段根本到不了这里，
            /// 判定器按 RFC 9110 §6.5 先把整个尾段判成非法
            std::function<void(std::int64_t streamId, std::string_view name, std::string_view value, bool isTrailers)> onHeaderField;

            /// 一个头块解完并已通过判定：上层此刻可以按方法/路径决定要不要提前派发
            std::function<void(std::int64_t streamId, bool isTrailers)> onHeaderBlockReceived;

            /// 收到请求正文的一段字节：参数为流号与字节视图
            std::function<void(std::int64_t streamId, std::span<const std::uint8_t> bytes)> onBodyBytes;

            /// 对端在该流上 END_STREAM：请求收全
            std::function<void(std::int64_t streamId)> onRequestEnded;

            /// 一条流的两侧都已结束：上层可以丢掉该流的状态
            std::function<void(std::int64_t streamId)> onStreamClosed;

            /**
             * @brief 这条流已被放弃：本端判定它出错，或对端把它复位/叫停了
             * @param streamId 出错的流
             * @param errorCode 线上错误码。本端判错时是那条规则的码；对端打断时一律 H3_REQUEST_CANCELLED
             *                  （它是「本端据此收口这条流」的值，不是对端给的那个——见
             *                  noteStreamCancelledByPeer 的说明）
             * @param reason 中文原因，含命中的规则或对端那一帧的码。过去这一句只进日志：调用方拿到的
             *               是一句自己编的猜测，把本端判定的畸形响应说成「对端发了 RESET_STREAM」，
             *               排查的人于是去查一台没做错事的服务器。视图只在本回调期间有效（它可能指向
             *               调用栈上的一份临时串），要留就自己拷一份
             * @param isDecidedByPeer true 是对端复位/叫停了这条流，false 是本端按规则判死了它。落账要分开：
             *                        「对端取消」与「本端判定报文不合规」在运维读数是两本账，混成一本
             *                        就等于把本端判出的畸形报文记成对端取消（h2 那侧明确不这么记）
             */
            std::function<void(std::int64_t streamId, Http3ErrorCode errorCode, std::string_view reason, bool isDecidedByPeer)> onStreamReset;

            /**
             * @brief 收到的请求头部畸形（RFC 9114 §4.1.2）
             * @details 与 onStreamReset 分开：规范允许服务端在重置之前先回一个错误响应，而回什么状态码
             *          属业务层的事（本类不知道 400/431 的区别）。上层据此作答并结束该流；本类随后
             *          把这条流标记为已答复，不再产生任何事件。
             * @param streamId 出错的流
             * @param reason 中文原因，含命中的规则
             */
            std::function<void(std::int64_t streamId, std::string_view reason)> onMalformedRequest;

            /// 连接级收口：对端 GOAWAY、关键流被关或协议错误。参数为线上错误码与中文原因
            std::function<void(Http3ErrorCode errorCode, std::string_view reason)> onConnectionClosed;
        };

        /**
         * @brief 本端在 SETTINGS 里公布的能力
         *
         * @details 这些值只在本端控制流的 SETTINGS 帧里公布一次，公布后不可改（RFC 9114 §7.2.4 不允许
         *          重发）。因此它们描述的是「本端愿意接受什么」，而不是「本端现在状态如何」——运行时
         *          还剩多少表容量、还能阻塞几条流都不在这里，那些由握手的 1-RTT 参数各自约束。
         *          写成可整体替换的 POD 结构而不是散落在构造函数参数上，是为了让「一套能力」能被测试与
         *          配置一次性给全：调用方只改自己关心的那一项，其余保持默认。
         */
        struct LocalSettings
        {
            std::size_t qpackMaximumTableCapacityByteCount{4096};      ///< 本端解码侧动态表容量上限（RFC 9204 §5.1）
            std::size_t qpackMaximumBlockedStreamCount{100};           ///< 本端允许同时阻塞的头块数（RFC 9204 §5.2）
            std::size_t maximumFieldSectionSizeByteCount{64U * 1024U}; ///< 本端愿收的最大头段字节数（RFC 9114 §4.2.2）
            /// 单个帧能缓冲的上限：按「帧头 + 载荷」的总长算，同时用作该流读取器的内部缓冲封顶。
            /// 它只挡「单帧过大」，不挡「一帧接一帧把流撑爆」——那由持有额度与正文长度声明各自约束；
            /// 放弃一条流时可能残留的缓冲也是这个量级，墓碑上限因此与它一起决定最坏驻留内存
            std::size_t maximumFrameByteCount{8U * 1024U * 1024U};
            bool        isExtendedConnectEnabled{true};                ///< 是否支持 RFC 9220 的扩展 CONNECT
            std::size_t maximumRetainedAbandonedStreamCount{4096};     ///< 本地已放弃入站流的墓碑上限；超过按 H3_EXCESSIVE_LOAD 收口连接，0 表示第一条墓碑就收口（不是不限）
        };

        /**
         * @brief 建立协议状态机并开出三条本端单向流，本端能力取 `LocalSettings` 的默认值
         * @param opener 单向流的开流口；为空即无法建立（isUsable() 为假）
         * @param writer 流数据出口；为空同上
         * @param crediter 接收窗口归还口；可为空（空表示不归还，正文一大就会用光窗口）
         * @param callbacks 通知集合；缺哪一项就不发哪一项通知，不因此失败
         * @note 开流失败不抛异常：一条连接建不起 h3 不该把服务端拖垮，上层按 isUsable() 降级
         */
        Http3Connection(StreamOpener opener, StreamWriter writer, StreamCrediter crediter, Callbacks callbacks) :
            Http3Connection(std::move(opener), std::move(writer), std::move(crediter), std::move(callbacks), LocalSettings{})
        {
        }

        /**
         * @brief 同上，区别是本端能力由调用方给定
         * @param opener 单向流的开流口；为空即无法建立（isUsable() 为假）
         * @param writer 流数据出口；为空同上
         * @param crediter 接收窗口归还口；可为空（空表示不归还，正文一大就会用光窗口）
         * @param callbacks 通知集合；缺哪一项就不发哪一项通知，不因此失败
         * @param settings 本端能力，写进控制流的 SETTINGS 帧。默认值取不到这里来：`LocalSettings` 的
         *        成员初值属于本类的 complete-class context，写成默认参数在 GCC 下非法（[class.mem]）
         * @param role 本端角色。它不进 SETTINGS，改的是三处读向与写向的判据：哪些流号算对端发起、
         *        一问一答那条流上本端读的是请求还是响应、以及本端写出去的头段按哪种消息校验。
         *        缺省为服务端，与既有调用点逐字一致
         */
        Http3Connection(StreamOpener opener, StreamWriter writer, StreamCrediter crediter, Callbacks callbacks, const LocalSettings settings,
                        QuicConnectionRole role = QuicConnectionRole::Server);

        /**
         * @brief 析构函数：流状态与待发缓冲都是按值的标准容器，无额外资源需要回收
         * @note 不会替本类向传输层收尾：流该不该 RESET 由上层决定，销毁时残留的待发字节直接丢弃
         */
        ~Http3Connection() = default;

        // 禁拷贝：本对象持有三条本端单向流的流号与 QPACK 两侧动态表，复制一份会让两份表各自演进，
        // 之后同一个索引在两边指向不同条目
        Http3Connection(const Http3Connection &)            = delete;
        Http3Connection &operator=(const Http3Connection &) = delete;

        /// 三条本端单向流是否都开出来并绑好了
        /// @return true 三条流都已开出且流号绑定完毕；false 表示连接建不起来，此后不应再用本对象
        [[nodiscard]] bool isUsable() const noexcept;

        /// 连接是否已作废：作废之后除了取走最后的待发字节与销毁，没有别的合法动作
        /// @return true 连接已因协议错误、对端 GOAWAY 或关键流被关而收口
        [[nodiscard]] bool isBroken() const noexcept;

        /// 作废原因对应的线上错误码；未作废时为 H3_NO_ERROR
        /// @return Http3ErrorCode 要写进 QUIC 关闭帧的码；未作废时恒为 H3_NO_ERROR，故不能拿它当存活判据
        [[nodiscard]] Http3ErrorCode connectionErrorCode() const noexcept;

        /**
         * @brief 取仍保留读取器或判定器的已放弃流数
         * @details 放弃流时只有当前派发流会延迟到安全点释放；这个读数用来区分「墓碑还在」与
         *          「读取器还挂着」。
         * @return std::size_t 仍持有读取器或判定器的已放弃流数
         */
        [[nodiscard]] std::size_t retainedAbandonedStreamCount() const noexcept;

        /// 作废原因的中文文本，供日志与 QUIC 关闭帧使用
        [[nodiscard]] const std::string &connectionErrorReason() const noexcept;

        /**
         * @brief 把对端在某条流上送来的字节交给协议层
         * @param streamId 流号（含对端发起的双向流与单向流）
         * @param data 本段字节
         * @param isEndStream 对端在这段之后收尾
         * @note 除 DATA 载荷之外的字节在这里就地归还接收额度：那部分是帧头或被丢弃的帧，
         *       本端确实消费掉了。DATA 载荷由 onBodyBytes 的接收方决定何时归还
         * @note 回调里不得重入 consumeStreamData：派发守卫只记一条流号，重入会覆盖它，
         *       延迟回收所依赖的「当前派发流仍是这条」假设随之失效
         */
        void consumeStreamData(std::int64_t streamId, std::span<const std::uint8_t> data, bool isEndStream);

        /**
         * @brief 承载层报来「对端重置或停止了这条流」
         * @param streamId 被取消的流
         * @param applicationErrorCode 对端那一帧里的应用层错误码，照实写进交上去的原因文案
         * @param isResetByPeer true 是 RESET_STREAM（对端不再发），false 是 STOP_SENDING（对端不再收）
         * @note 本类看不到 QUIC 层的 RESET_STREAM/STOP_SENDING，不告知就会留下流状态与挂起的头块。
         *       错误码只进文案不改交上去的 `Http3ErrorCode`：那个码是「本端据此收口这条流」的值，
         *       服务端会把它回声进自己那一帧，而对端可以给任何 62 位整数（含 h3 码空间之外的 0），
         *       回声出去就是本端写了一个规范没定义过的码（RFC 9114 §8.1）
         */
        void noteStreamCancelledByPeer(std::int64_t streamId, std::uint64_t applicationErrorCode, bool isResetByPeer);

        /**
         * @brief 本端放弃一条入站流：标记状态、取消该流挂起的头段，并清掉待发与编码器侧记账
         * @param streamId 被本端收口的流
         * @details 与 noteStreamCancelledByPeer 分开：那条路合成的是「对端取消」的读数，而这里由本端
         *          按自己的时限或错误处置发起，不能把本地停止伪装成对端 RESET。传输层的
         *          RESET_STREAM/STOP_SENDING 由调用方另发，本入口只收协议层自己的账。
         *          幂等：重复调用不再发第二条取消指令，也不改变已经放弃的状态。
         * @note 流状态保留为轻量墓碑并只置放弃标记：本地 STOP_SENDING 之后到达的数据仍会交付到连接层，
         *       摘掉状态会让随后的 HEADERS 按新流重建，处理器与副作用会再跑一遍。被放弃的流正是当前
         *       派发的那条时，读取器与两份判定器留到 pruneAbandonedStream 在当前安全点回收，回调因此
         *       可以在任意一帧处理到一半时安全地放弃自己这条流；放弃别的流时这些成员当场释放。墓碑超过
         *       `LocalSettings::maximumRetainedAbandonedStreamCount` 条时按 H3_EXCESSIVE_LOAD 收口整条连接
         */
        void abandonInboundStream(std::int64_t streamId);

        /**
         * @brief 提交响应头
         * @param streamId 承载该响应的流（对端发起的双向流）
         * @param fieldLines 头字段，含 :status；伪头必须在最前（判定在 QPACK 编码之前做）
         * @param isEndOfStream true 表示这条响应没有正文，交完头就收尾
         * @return 成功返回空；失败返回错误，其类别即要写回 QUIC 的线上错误码
         * @note 头段大小越过对端通告的 SETTINGS_MAX_FIELD_SECTION_SIZE 时按 InvalidLocalState 拒绝：
         *       本端不判就把处置权交给对端，而它常见做法是收掉整条连接（RFC 9114 §4.2.2、§7.2.4.1）
         */
        [[nodiscard]] QpackStatus submitResponseHead(std::int64_t streamId, const std::vector<QpackHeaderField> &fieldLines, bool isEndOfStream);

        /**
         * @brief 在某条流上提交响应尾段（正文之后的第二个字段段），并以此收尾这条流
         *
         * @details RFC 9114 §4.3 规定尾段就是一个普通的 HEADERS 帧，只是排在最后一个 DATA 之后，
         *          且其中的字段受 §7.2.4 与 RFC 9110 §6.5 的额外限制：不得含伪头，也不得含
         *          content-length 与 host（那两项在头段里已经定过界，尾段再来一份就是两个解释位置）。
         *          这些判据与收侧共用同一个 Http3HeaderValidator，只是 beginHeaderBlock 传 isTrailers，
         *          因此不会出现「本端发得出、对端解不开」的尾段。FIN 只能跟着尾段，本方法不提供开关。
         * @param streamId 承载该响应的流
         * @param fieldLines 尾部字段，不含任何伪头
         * @return 成功返回空；失败返回错误（流已收尾、字段不合规、越过对端通告的尾段大小上限等），
         *         此时一个字节也没排进待发队列，也不收尾
         * @note 调用之前那条响应的正文必须以 `isEndStream=false` 交出：本端方向由这次收尾，
         *       先收尾就没有放尾段的位置了（见 appendResponseBody）
         */
        [[nodiscard]] QpackStatus submitResponseTrailers(std::int64_t streamId, const std::vector<QpackHeaderField> &fieldLines);

        /**
         * @brief 追加一段响应正文（编成 DATA 帧排进该流的待发队列）
         * @param streamId 流号
         * @param bytes 正文字节；空字节段只在 isEndStream 为真时有意义
         * @param isEndStream true 表示正文到此为止
         * @return 成功返回已收下的字节数；失败返回错误
         */
        [[nodiscard]] QpackExpected<std::size_t> appendResponseBody(std::int64_t streamId, std::span<const std::uint8_t> bytes, bool isEndStream);

        /**
         * @brief 作客户端时提交请求头：与 `submitResponseHead` 同一实现，只是按 Request 种类校验
         * @param streamId 本端发起的双向流（RFC 9000 §2.1 的客户端那一档）
         * @param fieldLines 头字段，含 :method/:path/:scheme；伪头必须在最前
         * @param isEndOfStream true 表示这条请求没有正文，交完头就收尾
         * @return 成功返回空；失败返回错误，此时一个字节也没排进待发队列
         */
        [[nodiscard]] QpackStatus submitRequestHead(std::int64_t streamId, const std::vector<QpackHeaderField> &fieldLines, bool isEndOfStream);

        /**
         * @brief 作客户端时追加请求正文：与 `appendResponseBody` 同一实现（DATA 帧不分方向）
         * @param streamId 流号
         * @param bytes 正文字节
         * @param isEndStream true 表示正文到此为止
         * @return 成功返回已收下的字节数；失败返回错误
         */
        [[nodiscard]] QpackExpected<std::size_t> appendRequestBody(std::int64_t streamId, std::span<const std::uint8_t> bytes, bool isEndStream);

        /**
         * @brief 该流上还有多少字节没交给传输层
         * @param streamId 流号
         * @return 待发字节数；流不存在时为 0
         * @note 上层的有界缓冲闸门口径就用它：本端交完给传输层即视为已排空，重传由传输层负责
         */
        [[nodiscard]] std::size_t pendingOutputByteCount(std::int64_t streamId) const noexcept;

        /// 本端在某条流上是否已经收尾（尾字节的 endStream 已交出）
        [[nodiscard]] bool isLocalStreamFinished(std::int64_t streamId) const noexcept;

        /**
         * @brief 把各流攒下的待发字节按轮转交出去
         * @note 一次最多搬 kMaximumFlushRounds 轮，避免一条连接上转太久饿死别的连接
         */
        void flush();

        /**
         * @brief 发出 GOAWAY 排空通告：本端从此不再受理通告标识及以上的请求流
         * @details RFC 9114 §5.2 的语义是「等于或高于该标识的请求都被拒绝」，因此通告值取
         *          「最后一条已受理流之后的下一条客户端双向流号」（客户端双向流恒 ≡ 0 mod 4），
         *          一条请求都没收过时按规范取 0。已受理的流照常处理完，本方法不影响它们。
         * @return 成功返回空；失败返回原因（会话不可用时控制流还不存在，作废后不再写任何字节）
         * @note 幂等：重复调用不再补发通告，也不改变已经通告出去的标识
         */
        [[nodiscard]] QpackStatus beginGracefulDrain();

        /// 是否已发出排空通告（通告之后到达的新请求流一律拒绝）
        /// @return true 本端已发出排空通告；此后仍可收完已受理的流，但不再接新请求
        [[nodiscard]] bool isDraining() const noexcept;

        /**
         * @brief 对端是否已经发来 GOAWAY
         * @details RFC 9114 §5.2 的硬要求：「Endpoints MUST NOT initiate new requests or promise new pushes
         *          on the connection after receipt of a GOAWAY frame from the peer.」出站一侧据此把这条
         *          连接判成「不能再提请求」，让连接池改走新连接（§7：「Clients can safely retry unprocessed
         *          requests on a different HTTP connection」），而不是让每条新请求都去撞一次拒绝
         * @return true 对端的 GOAWAY 已经收到
         */
        [[nodiscard]] bool isPeerGoAwayReceived() const noexcept;

        /// 对端在 SETTINGS 里公布的动态表容量，本端编码器据此决定能插多少
        [[nodiscard]] std::size_t peerTableCapacityByteCount() const noexcept;

    private:
        /// 对端发起的单向流按类型前缀落到哪种角色上
        enum class PeerStreamKind
        {
            Unknown,      ///< 还没见到类型字节
            Control,      ///< 对端控制流
            QpackEncoder, ///< 对端编码器流：喂给本端解码器
            QpackDecoder, ///< 对端解码器流：喂给本端编码器
            Ignored,      ///< 未知类型：按 RFC 9114 §6.2.1 丢弃后续字节
        };

        /// 请求流帧循环的收口方式
        enum class RequestFrameDrainResult
        {
            Continue,         ///< 帧循环正常收手：缓冲里没有完整帧，或流已被放弃/头段已被拒；state 仍有效，由调用方还额度并收尾
            ConnectionBroken, ///< 帧层或回调判死了连接
            StreamAbandoned   ///< 回调在处理某一帧时放弃了当前流，状态已由本函数回收
        };

        /**
         * @brief 一条对端流的帧交错状态（控制流与请求流共用同一形状）
         *
         * @details 控制流与请求流的差别全在「怎么解释字节」上，而「攒到了哪些字节、读到哪一步、还有
         *          多少额度没还」是同一套账，所以只留一份状态结构、按流号索引。三个指针各管一段判据：
         *          reader 切帧，validator 判入站头段，responseValidator 判本端写出去的头段——入站与出站
         *          的规则不同（Request 种类与 Response 种类），且两者都要跨头段与尾段累积状态，
         *          因此不能共用一份判定器。
         *          记账分两本：fedByteCount 是交给读取器的字节总量（含帧头与被丢弃的帧），creditedByteCount
         *          是已经还给对端的量，两者之差就是本端压在手里的额度；DATA 载荷要等上层真正消费掉才还，
         *          所以它单独由 receivedBodyByteCount 与接收方决定何时归还。
         *          各种 is* 标志记录的是「这条流走到哪一步」：它们合起来把「什么都没收到」「只收到 1xx」
         *          「头段被拒」「对端已收尾但本端未收尾」这些收尾文案区分开，少一个就分不清排查方向。
         *          本结构按值随流一起建、随流一起毁：流被放弃时整份状态留到安全点再释放，见 isAbandoned
         */
        struct StreamState
        {
            std::optional<Http3FrameReader>       reader;    ///< 该流的帧读取器，上限按本端配置建
            std::unique_ptr<Http3HeaderValidator> validator; ///< 该流的消息头判定器：跨头段与尾段共用一份，才认得出「尾段必须在头段之后」
            /// 本端写出侧的判定器：与上面那份分开，因为一条流上两个方向各有一套判据
            /// （请求侧是 Request 种类、响应侧是 Response 种类），而且同样要跨头段与尾段累积状态
            std::unique_ptr<Http3HeaderValidator> responseValidator;
            std::uint64_t                         fedByteCount{0};                    ///< 交给该流读取器的字节总数
            std::uint64_t                         creditedByteCount{0};               ///< 已记账的已消费字节数，含留给上层归还窗口的 DATA 载荷
            std::uint64_t                         receivedBodyByteCount{0};           ///< 已交出的 DATA 总长，与 content-length 比对
            std::uint64_t                         declaredContentLengthByteCount{0};  ///< 头段声明的正文长度
            bool                                  hasContentLengthDeclaration{false}; ///< 头段是否声明了 content-length
            bool                                  isHeaderSectionSeen{false};         ///< 是否已收到过头段（DATA 必须排在它之后）
            bool                                  isHeaderFrameAnnounced{false};      ///< 当前 HEADERS 帧是否已经报过 onHeaderSectionStarted
            /// 是否只收到过过渡响应（1xx）：它占不掉头段位，收尾时要据此把「一个段都没收到」与
            /// 「只收到招呼」分开说——两句文案指向的排查方向完全不同
            bool isInformationalSectionSeen{false};
            /**
             * @brief 这条流上还压着未交付的头段（可能不止一段：头段加随后的尾段）
             * @details 引用动态表的头段可能先到、它要用的插入指令后到（两条流之间传输层不保证先后，
             *          RFC 9204 §2.2.1 就是让解码器等）。等期间这条流不算收完：按 END_STREAM 就地
             *          收尾会把整条消息判成空——头段一个字节都没交出去，正文却已经计过数了。
             *          身份（头段还是尾段）不在这里记，按那一段自己的内容判，见 deliverResumedFieldSection()
             */
            bool isFieldSectionBlocked{false};
            bool isHeadRejected{false};  ///< 头段已被判畸形并交回会话作答，后续字节只看不再解释
            bool isTrailersSeen{false};  ///< 尾段只允许一个
            bool isBodyStarted{false};   ///< 是否已收到 DATA：再来的头段就是尾段
            bool isPeerFinished{false};  ///< 对端已 END_STREAM
            bool isLocalFinished{false}; ///< 本端已收尾
            bool isAbandoned{false};     ///< 已因错误重置，不再产生任何事件
        };

        /**
         * @brief 一条流的待发字节
         *
         * @details 缓冲按值留在这里，而不是交给传输层的待发队列：传输层的队列有上界，对端长期不授
         *          窗口时会拒收（见 retainUnsentOutboundBytes），而被拒的那段字节既不能丢（丢就是截断
         *          响应）也不该在本类之外另存一份。sentByteCount 是「已交出去多少」的游标：续交从它起手，
         *          不必把余量再拷一份，所以一趟没交完也只是一次指针推进。
         *          代价是这段缓冲在本流收尾前一直驻留，长度由本类按业务侧写入量控制
         */
        struct OutboundStream
        {
            std::string bytes{};            ///< 待发缓冲；`sentByteCount` 之前的那段已经交给传输层（它自己留重传副本）
            std::size_t sentByteCount{0};   ///< 已经交出去的字节数：续交从它起手，不必把余量再拷一份
            bool        isEndStream{false}; ///< 交完这些字节本端就在该流上收尾
        };

        /**
         * @brief 把传输层没收下的那段缓冲放回本流占位，并重新排进轮转序
         * @details 传输层的待发队列有上界（`QuicStreamLayer::kMaximumPendingSendByteCount`），
         *          对端长期不授窗口时会拒收；这段字节既不能丢（丢就是截断响应）也不该在本类之外另存一份。
         *          放回去的仍是原来那份缓冲（游标已随本次交出去的量前移），不重拷——见 `sentByteCount`
         * @param streamId 目标流号
         * @param outbound 本次没能全交出去的那份缓冲（连同已推进的游标）
         */
        void retainUnsentOutboundBytes(std::int64_t streamId, OutboundStream outbound);

        /// 归类一条对端单向流：类型前缀可能跨多次交付，凑齐一个变长整数之后才分派
        void consumePeerUnidirectionalTypePrefix(std::int64_t streamId, std::span<const std::uint8_t> data, bool isEndStream);

        /// 处理对端控制流上的字节
        void consumeControlStreamBytes(std::int64_t streamId, std::span<const std::uint8_t> data, bool isEndStream);

        /// 处理请求流上的字节
        void consumeRequestStream(std::int64_t streamId, std::span<const std::uint8_t> data, bool isEndStream);

        /**
         * @brief 把读取器缓冲里的完整请求帧逐帧处理掉
         * @details 只有回调在处理某一帧时放弃当前流这一路会在此还清本趟已消费的非载荷字节并回收状态；
         *          返回 StreamAbandoned 后 state 已失效，调用方不得再碰。帧层或回调判死连接时一律返回
         *          ConnectionBroken，额度与流表都不再管；其余情况返回 Continue，state 仍有效，由调用方
         *          还额度并继续判定收尾
         * @param streamId 流号
         * @param state 该流的帧交错状态
         * @param dataPayloadByteCount 本趟累计的 DATA 载荷字节数，跨帧累加给额度归还用
         * @return 帧循环的收口方式
         */
        RequestFrameDrainResult drainRequestFrames(std::int64_t streamId, StreamState &state, std::size_t &dataPayloadByteCount);

        /**
         * @brief 未消费前缀是 HEADERS 且本帧还没通告时，先报头段开始
         * @param streamId 流号
         * @param state 该流的帧交错状态
         */
        void announcePendingHeaderFrame(std::int64_t streamId, StreamState &state);

        /// 处理对端 QPACK 编码器流上的字节
        void consumeQpackEncoderStreamBytes(std::span<const std::uint8_t> data);

        /// 解出一个完整帧之后按流类型与交错规则处置；失败时已被处置，调用方只需停手
        QpackStatus handleRequestFrame(std::int64_t streamId, StreamState &state, const Http3Frame &frame);

        /// 处置请求流上的一个 HEADERS 帧：判身份、解码，必要时当场交付
        QpackStatus handleInboundHeadersFrame(std::int64_t streamId, StreamState &state, const Http3HeadersFrame &headersFrame);

        /// 处置对端控制流上的一个帧
        QpackStatus handleControlFrame(const Http3Frame &frame);

        /// 把一个解完的头段先整体判定、再逐字段交给上层
        [[nodiscard]] bool deliverFieldSection(std::int64_t streamId, StreamState &state, const std::vector<QpackHeaderField> &fields, bool isTrailers);

        /// 编码器流补齐了内容之后续解该流上压着的头段：按发送序一段接一段解到队首还不够或队列空为止
        void deliverResumedFieldSection(std::int64_t streamId);

        /// 对端收尾之后按 content-length 与实际正文字数对账，并给出「请求收全」的通知
        void finishRequestStreamIfEnded(std::int64_t streamId, StreamState &state);

        /// 按读取器的进度归还接收额度；dataPayloadByteCount 是本次交出的 DATA 载荷，不在归还之列
        void creditConsumedBytes(std::int64_t streamId, StreamState &state, std::size_t dataPayloadByteCount);

        /**
         * @brief 丢弃读取器之前，把它缓冲里还没解出的字节归还接收窗口
         * @details 这些字节已经从传输层收下，读取器随放弃一起销毁后就再也没人量得到它们；不还额度
         *          就等于让对端的流窗口一路漏。DATA 载荷的额度仍归上层决定，这里只补连接层还没记账的部分
         * @param streamId 流号
         * @param state 该流的帧交错状态
         */
        void creditDroppedReaderBytes(std::int64_t streamId, StreamState &state);

        /// 把 QPACK 两侧产出的指令字节排进对应单向流的待发队列
        void queueQpackInstructions(std::string_view encoderBytes, std::string_view decoderBytes);

        /// 把「本端已处理但还没告知」的插入数以 Insert Count Increment 排进解码器流（RFC 9204 §4.4.3）
        void emitDecoderStreamIncrements();

        /// 把字节排进某条流的待发队列
        void queueOutboundBytes(std::int64_t streamId, std::string_view bytes, bool isEndStream);

        /**
         * @brief 提交一个响应侧字段段：判定、量上限、QPACK 编码、排帧，头段与尾段共用这一条路径
         * @details 两条公开入口的差别只有 isTrailers（判定规则）与 isEndOfStream（谁收尾）。分成两份实现
         *          的话，SETTINGS_MAX_FIELD_SECTION_SIZE 那道闸迟早只有一边有——那正是本端发得出去、
         *          对端把整条连接收掉的那类偏差。
         * @param streamId 目标流
         * @param fieldLines 该段包含的字段
         * @param isTrailers true 表示这是正文之后的尾段（禁伪头、禁 content-length 与 host）
         * @param isEndOfStream true 表示交完这段本端在该流上收尾
         * @return 成功返回空；失败返回错误，此时一个字节也没排进待发队列
         */
        [[nodiscard]] QpackStatus submitResponseFieldSection(std::int64_t streamId, const std::vector<QpackHeaderField> &fieldLines, bool isTrailers, bool isEndOfStream);

        /**
         * @brief 把一帧「帧头 + 载荷」直接排进该流的待发缓冲，不为载荷另起临时串
         * @param streamId 目标流标识
         * @param frameType 帧类型
         * @param payload 帧载荷视图，只在本调用期间被读
         * @param isEndStream true 表示交完这些字节本端在该流上收尾
         */
        void queueOutboundFrame(std::int64_t streamId, Http3FrameType frameType, std::span<const std::uint8_t> payload, bool isEndStream);

        /**
         * @brief 取（必要时新建）某条流的待发缓冲
         * @param streamId 目标流标识
         * @return OutboundStream& 引用只在未再插入其它流条目前有效（std::map 不搬已存在节点）
         */
        OutboundStream &outboundFor(std::int64_t streamId);

        /// 应用对端 SETTINGS 里与 QPACK 有关的能力
        void applyPeerSettings(const Http3SettingsFrame &settingsFrame);

        /// 记下一条流的状态；不存在则建
        StreamState &streamStateFor(std::int64_t streamId);

        /// 头段畸形：交给上层决定回什么错误响应（RFC 9114 §4.1.2 允许先答再重置）
        void rejectRequestHead(std::int64_t streamId, StreamState &state, std::string_view reason);

        /**
         * @brief 本端不再解这条流的头块：在解码器流上取消它，并清掉本端替它留的账
         * @details 判畸形与重置两条出口都要走这一句，否则该流「已解出待确认」与「挂起中的原始字节」
         *          都没人清（RFC 9204 §4.4.2、§2.1.3）。没账可取消时不发指令，见 QpackDecoder::hasFieldSectionBookkeeping()
         */
        void abandonInboundFieldSections(std::int64_t streamId);

        /// 本端刚把某条流的收尾字节交出去：记状态并在两侧都完时发关闭通知
        void noteLocallyFinishedStream(std::int64_t streamId);

        /// 两侧都完或已放弃时发关闭通知并摘状态
        void closeStreamIfDone(std::int64_t streamId);

        /// 作废连接：只记第一次的原因
        void breakConnection(Http3ErrorCode errorCode, std::string_view reason);

        /// 以流错误处置一条流：丢掉待发字节、标记放弃并通知上层（状态本身留到安全点回收）
        void failStream(std::int64_t streamId, Http3ErrorCode errorCode, std::string_view reason);

        /// 在不再持有该流引用的位置回收已放弃的流状态
        void pruneAbandonedStream(std::int64_t streamId);

        /// 排空通告之后才见到的新请求流：不处理也不回应，只把这条流标记为放弃并归还额度
        void rejectStreamAfterDrain(std::int64_t streamId, std::span<const std::uint8_t> data);

        /**
         * @brief 本批字节若来自排空通告之后的新流，就地拒绝或只还额度
         * @param streamId 对端请求流号
         * @param data 本批字节（只用它量额度）
         * @return true 表示本批已收口，调用方应直接返回
         * @return false 表示这条流该照常处理
         */
        [[nodiscard]] bool rejectNewStreamAfterDrain(std::int64_t streamId, std::span<const std::uint8_t> data);

        /// 这条流是不是本端发起的（低位随角色翻转，RFC 9000 §2.1）：服务端认低位 1，客户端认低位 0
        [[nodiscard]] bool isLocallyInitiatedStream(std::int64_t streamId) const noexcept;

        /// 这条单向流是否由对端发起（本端的控制流与两条 QPACK 流都不该带回字节）
        [[nodiscard]] static bool isUnidirectionalStream(std::int64_t streamId) noexcept;

        /// 本端读的那种消息（服务端读请求、客户端读响应）该用哪种头段判定器
        [[nodiscard]] Http3MessageKind inboundMessageKind() const noexcept;

        /// 本端写的那种消息（服务端写响应、客户端写请求）该用哪种头段判定器
        [[nodiscard]] Http3MessageKind outboundMessageKind() const noexcept;

        /**
         * @brief 这一段是不是本端作客户端收到的过渡响应（1xx）
         * @details 过渡响应是一份独立的消息（RFC 9114 §4.1、§5.1）：不占「这条流唯一的头段」那一位，
         *          字段也不交给业务，只在收齐之后回一个 Section Ack。帧层与交付点共用这一句判据
         * @param fields 该段解出来的字段行（还没解出来时传空即可判为「不是」）
         * @param isTrailers 这一段按帧序是不是尾段
         * @return true 表示这一份是过渡响应，按「收下但不交付」处理
         */
        [[nodiscard]] bool isInboundInformationalSection(const std::vector<QpackHeaderField> &fields, bool isTrailers) const noexcept;

        static constexpr std::size_t kMaximumFlushRounds = 64; ///< 一次 flush 最多搬多少段

        StreamOpener   m_streamOpener;        ///< 开本端单向流的口
        StreamWriter   m_streamWriter;        ///< 一条流上待发字节的出口
        StreamCrediter m_streamCrediter;      ///< 已消费字节归还接收窗口的口
        Callbacks      m_callbacks;           ///< 交给上层的通知集合，缺哪一项就不发哪一项
        LocalSettings  m_localSettings;       ///< 本端公布的能力，构造时写进 SETTINGS 帧
        bool           m_isLocalServer{true}; ///< 本端是不是服务端：只用来翻那三处角色判据

        std::optional<QpackEncoder> m_qpackEncoder; ///< 本端编码器：写自己的动态表，受对端公布容量约束
        std::optional<QpackDecoder> m_qpackDecoder; ///< 本端解码器：受本端公布的容量约束
        // 解码的落点与待发的解码器流字节都按连接复用：请求头块的字段行是逐条 owning 串，
        // 每段新建一份就等于每条请求都付一遍「解出→交给请求存储→整份作废」。两处解码（当场解
        // 与解除挂起后续解）都在事件循环线程上串行推进，且字段行在返回前就已交给请求存储，不跨用。
        std::vector<QpackHeaderField> m_inboundFieldLines{};    ///< 请求字段行的复用落点
        std::string                   m_decoderStreamScratch{}; ///< 本次解码该发的解码器流字节的复用缓冲

        std::int64_t                           m_localControlStreamId{-1};         ///< 本端控制流号
        std::int64_t                           m_localEncoderStreamId{-1};         ///< 本端 QPACK 编码器流号
        std::int64_t                           m_localDecoderStreamId{-1};         ///< 本端 QPACK 解码器流号
        std::int64_t                           m_peerControlStreamId{-1};          ///< 对端控制流号
        std::int64_t                           m_peerEncoderStreamId{-1};          ///< 对端编码器流号
        std::int64_t                           m_peerDecoderStreamId{-1};          ///< 对端解码器流号
        std::map<std::int64_t, PeerStreamKind> m_peerStreamKinds;                  ///< 已归类的对端单向流
        std::map<std::int64_t, std::string>    m_peerStreamTypeBuffers;            ///< 类型前缀还没收全的对端单向流的残留字节
        std::uint64_t                          m_peerMaximumBlockedStreamCount{0}; ///< 对端允许阻塞的头块数，编码器据此决定
        std::size_t m_peerMaximumFieldSectionSizeByteCount{0};                     ///< 对端通告的 SETTINGS_MAX_FIELD_SECTION_SIZE，0 是「不约束」（RFC 9114 §7.2.4.1 默认不限）

        std::map<std::int64_t, StreamState>    m_streams;       ///< 对端流（请求流与控制流）的状态
        std::map<std::int64_t, OutboundStream> m_outbound;      ///< 各流的待发字节
        std::deque<std::int64_t>               m_outboundOrder; ///< 待发字节的轮转顺序，防止单条流独占一次 flush

        bool          m_isPeerSettingsReceived{false}; ///< 对端控制流上是否已出现过 SETTINGS 帧
        bool          m_isPeerGoAwayReceived{false};   ///< 对端是否已发来 GOAWAY：此后本端不得再开新请求（§5.2）
        std::uint64_t m_maximumPushId{0};              ///< 对端允许的最大推送标识；本服务端不推送，只记录
        bool          m_isDraining{false};             ///< 是否已发出 GOAWAY 排空通告
        /// 排空通告里的标识：等于或高于它的请求流一律拒绝（RFC 9114 §5.2）。0 表示一条都没受理过
        std::int64_t m_rejectedFromStreamId{0};
        /// 排空期已拒绝过的最大请求流号；用于避免同一流被重复建状态。-1 表示还没拒绝过任何流
        std::int64_t m_lastRejectedDrainedStreamId{-1};
        /// 已受理的最大对端请求流号；-1 表示还没受理过任何请求流，决定 GOAWAY 该报哪个标识
        std::int64_t m_lastProcessedRequestStreamId{-1};
        bool         m_isUsable{false}; ///< 三条本端单向流是否都开出来了
        bool         m_isBroken{false}; ///< 是否已作废：作废后除取走待发字节与销毁外没有合法动作
        /// 正在派发回调的流号：等于该号的流被放弃时，入站读取器与判定器要留到安全点再释放。-1 表示不在派发中
        std::int64_t   m_dispatchStreamId{-1};
        Http3ErrorCode m_connectionErrorCode{Http3ErrorCode::NoError}; ///< 作废原因对应的线上错误码
        std::string    m_connectionErrorReason;                        ///< 作废原因的中文文本，供日志与关闭帧取用
    };
} // namespace AsynGyanis::Net
