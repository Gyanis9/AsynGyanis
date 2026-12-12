/**
 * @file QuicRecovery.h
 * @brief QUIC 恢复层（RFC 9002 §5–§6）：RTT 估算、已发包记账、丢包判定与探测超时
 * @author Gyanis
 * @date 2026-09-19
 * @version 1.0.0
 * @copyright Copyright (c) . All rights reserved.
 *
 * @details 纯计算件：发包时记一笔，收 ACK 时交进来，时刻一律由调用方注入，因此丢包与超时的
 *          判定可以在单测里按微秒精确复现，不需要真实网络或定时器。拥塞窗口与限速不在本文件，
 *          本层只把「在途字节数」算好交给它。
 *
 * @note 当前只服务服务端：§6.2.1 里「客户端不确定对端是否验证过地址」那一分支被简化成恒已验证，
 *       所以收到任何有效确认就把退避倍数归零。
 */

#pragma once

#include "AsynGyanisExport.h"

#include "Net/Quic/Codec/QuicFrame.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <utility>
#include <vector>

namespace AsynGyanis::Net
{
    /// 恢复层的时钟单位，与连接状态机注入的时间戳同一套
    using QuicTime = std::chrono::microseconds;

    /// 包号空间；丢包与探测超时都是按空间各算各的（RFC 9002 §6 开头）
    enum class QuicRecoverySpace
    {
        Initial,
        Handshake,
        Application,
    };

    /**
     * @brief 本端对这条路径的 ECN 验证走到哪一格
     * @details 规范在 RFC 9000 附录 A.4 给了四态（testing / unknown / capable / failed），但明写过
     *          「Endpoints can implement different methods」与 §13.4.2 的「可以只标前十条包，或标三个
     *          PTO」——那一格 unknown 存在的唯一理由是「试探窗用完就先停标，等结论」。本仓不按包数停标：
     *          握手本身就常常吃掉十条，等不到应用数据的包被标过，ECN 对真正要保护的那段流量等于没做。
     *          这里改成「一路标到有结论」，靠两个失败探测器收口：
     *          §13.4.2.1 的计数校验不过（含「标过的包被一帧不带计数的确认收走」），或
     *          §13.4.2 那条「带标的包全被判丢」。两者都判 Failed，从此不标（§13.4.2.2 的 MUST disable）。
     *          Testing：还没出结论，带标发；Capable：校验通过且确有带标的包被确认过，继续带标发；
     *          Failed：任一探测器命中，或外壳在建连接时按平台事实调过 `disableEcn()`（Windows 两侧都
     *          没有按报文读写 ECN 的入口，那时无所谓「验证」，本端从一开始就不标）。
     */
    enum class QuicEcnState
    {
        Testing,
        Capable,
        Failed,
    };

    /**
     * @brief 一个包里握手字节的区间，判丢之后调用方按它重发对应的 CRYPTO 帧
     *
     * @details 只记位置不记字节：握手流本身由握手层持有，恢复层若把字节也存一份，判丢时要同步两份
     *          内容、确认时又要同步删两份，多出来的只是不一致的机会。半开区间 [beginOffset, endOffset)
     *          与 CRYPTO 帧的偏移语义一致，一段可以直接交给重发路径，不必再对齐或拼接。
     *          两个包可以各带一段相邻的区间（一条 CRYPTO 帧被拆进多个包），重发侧按合并后处理
     */
    struct ASYN_NET_API QuicCryptoRange
    {
        std::uint64_t beginOffset{0}; ///< 该级别握手流上的起始偏移
        std::uint64_t endOffset{0};   ///< 结束偏移（不含）
    };

    /**
     * @brief 一个已发包在恢复层留下的凭据
     * @details `byteCount` 是拥塞控制的口径：算整个 UDP 数据报载荷，不算分帧后的明文长度
     *          （RFC 9002 §6.3 与 §7 把在途字节定义为计入拥塞窗口的数据报大小）。
     */
    struct ASYN_NET_API QuicSentPacketInfo
    {
        std::uint64_t packetNumber{0};       ///< 完整包号，不是线上截断的那个
        QuicTime      timeSent{};            ///< 发出时刻，RTT 样本与时间阈值判定都靠它
        std::size_t   byteCount{0};          ///< 计入在途的字节数；交 0 表示本包不计入（例如服务端在地址验证前的包）
        bool          isAckEliciting{false}; ///< 是否触发确认：只有这种包才武装探测超时
        /**
         * @brief 本包出去时 IP 头里标的 ECN 取值（`Platform::kEcnCodepoint*`），没标就是 NotCapable
         * @details §13.4.2.1 的两条「增加量不得少于本帧新确认的带标包数」要按包查当时标了哪一格，
         *          所以这份凭据必须与发包时交给内核的那个值是同一个
         */
        std::uint8_t                   ecnCodepoint{0}; ///< 当时的标记；0 表示这条没标
        std::optional<QuicCryptoRange> cryptoRange{};   ///< 本包带的握手字节区间；没带就为空
        std::vector<QuicStreamRange>   streamRanges{};  ///< 本包带的流数据区间；确认与判丢都按它回收额度
        /// 本包带出的流收口宣告（RESET_STREAM / STOP_SENDING）：这两类帧要发到被确认为止（RFC 9000 §13.3），
        /// 所以和流数据一样得由发包方标出来，让上层按确认落定、按判丢补发
        std::vector<QuicStreamAnnouncement> streamAnnouncements{};
        /// 本包是否带了 HANDSHAKE_DONE：恢复层不理解帧语义，但这一帧要「重发到被确认为止」，
        /// 所以由发包方标出来，让上层判丢时知道该再补一次（RFC 9000 §19.20）
        bool carriesHandshakeDone{false};
        /// 本包是否带了 NEW_CONNECTION_ID / RETIRE_CONNECTION_ID：§13.3 要求这两类帧判丢后重发，
        /// 恢复层不理解帧语义，由发包方标出来。NEW_CONNECTION_ID 的重发不必知道具体是哪几条——
        /// 这类帧允许重复（§19.15 明写同一条帧收两遍不算错），判丢时把在册标识整批再发一遍即可
        bool carriesConnectionIdFrames{false};
        /// 本包带出的退休通报序列号：RETIRE_CONNECTION_ID 不许每包重带（§13.3 只认判丢重发），
        /// 确认要按序列号销账、判丢要按序列号放回待发，所以得记住「哪条在哪个包里」
        std::vector<std::uint64_t> retiredConnectionIdSequences{};
        /**
         * @brief 本包是不是 PMTU 探针（RFC 9000 §14.4）
         * @details 探针被丢掉不是拥塞证据，也不是「这条路不通」的证据：它本来就是拿去试探一个更大的
         *          尺寸的，路由器按尺寸丢正是预期的结局。所以拥塞层看见它被判丢不降窗，恢复层也不拿它
         *          当 §7.6.2 那一段的两个端点——否则一条 8952 字节的探针就足以把窗口按到最小窗重启
         */
        bool isPathMtuProbe{false};
    };

    /**
     * @brief 一次确认处理的结果
     *
     * @details 一次 ACK 会同时决定好几件事：移出在途、判丢、RTT 采样、持久拥塞、ECN 拥塞事件。
     *          这些判据互相看得到对方的中间状态，只能在一趟里算完；把结论摊在一份结构里交出，
     *          是为了让调用方无法只取其中一项而漏掉另一项（例如只按 lost 重发，却没按
     *          isPersistentCongestionDetected 重启窗口）。
     *          代价是整批 QuicSentPacketInfo 按值带走（每包还含两条向量），确认帧很大时有一次拷贝；
     *          恢复层不知道上层要不要那些区间，只能一并交出
     */
    struct ASYN_NET_API QuicAcknowledgementUpdate
    {
        std::vector<QuicSentPacketInfo> acknowledged{};            ///< 本次新确认的包，按包号递增
        std::vector<QuicSentPacketInfo> lost{};                    ///< 因此次确认而判丢的包
        bool                            isRoundTripSampled{false}; ///< 是否按 §5.1 的条件更新过 RTT 估算
        /**
         * @brief 本次确认是否把这条连接判进了持久拥塞（RFC 9002 §7.6.2）
         * @details 规范的三条并列条件都在这里核：两个触发确认的包被判丢、这两个包发出时刻之间发出的
         *          包一个都没被确认（跨三个空间一起看）、两者发出时刻之差超过持久拥塞时长；另外还要求
         *          这两个包发出时已经有一个先前的 RTT 样本。规范把「建立」这件事明确放在收到确认之后，
         *          所以这条信号只有这一个出口——定时器那条路只把新判丢并进这一段、不下判定（§7.6.1 末段
         *          还专门说了「不拿连续几次探测超时来建立持久拥塞」）。
         *          与普通判丢的差别在处置：普通判丢是窗口减半继续爬，持久拥塞是认定这条路已经不通，
         *          按 §7.6.2 把窗口与慢启动阈值一起落到最小窗重新慢启动。缺了这一格，链路真断了的话
         *          窗口只会一路减半贴着最小窗，重传堆在那里而读数上看不出「这条路径已经不行了」。
         */
        bool isPersistentCongestionDetected{false};
        /**
         * @brief 本帧的对端 ECN 计数上升要在哪一刻触发一次拥塞事件（空表示本帧没有）
         * @details RFC 9002 §B.7：`ack.ce_counter` 比上次看到的高，就按 `OnCongestionEvent(largest_acked
         *          那条的发出时刻)` 处置——拥塞信号到得比丢包早，等到判丢再降窗就把这条路的容量用完了。
         *          只有计数校验通过之后才给这一格：§13.4.2.1 明写「用之前先校验」，
         *          而时刻取的是本帧最大确认值那条包的发出时刻（重复确认没这条记录，那就什么都不给）。
         */
        std::optional<QuicTime> ecnCongestionEventTime{};
    };

    /**
     * @brief 定时器到期的处理结果
     *
     * @details 定时器只有一条出口，产出的形状也只有一个：要么「按时间阈值判丢了一批包，该重发」，
     *          要么「没有可判的丢包，该发探测包」。两个分支互斥，所以 lost 与 isProbeTimeout 不会同时
     *          有意义，lostSpace 与 probeSpace 也只有一个用得上——同一条连接不会在一趟里既判丢又探测，
     *          那会把 PTO 退避与丢包计数混成一笔糊涂账。
     * @note 这里没有持久拥塞那一格：§7.6.2 明写「A sender establishes persistent congestion after the
     *       receipt of an acknowledgment」，定时器这条出口只负责把新判丢并进那一段（extendLossGap）
     */
    struct ASYN_NET_API QuicRecoveryTimeoutAction
    {
        std::vector<QuicSentPacketInfo> lost{};                                 ///< 按时间阈值新判丢的包
        QuicRecoverySpace               lostSpace{QuicRecoverySpace::Initial};  ///< 这些丢包属于哪个空间
        bool                            isProbeTimeout{false};                  ///< 是否需要发探测包
        QuicRecoverySpace               probeSpace{QuicRecoverySpace::Initial}; ///< 探测包该用哪个空间
    };

    /**
     * @brief RTT 估算的当前值，供用例断言与日志取用
     *
     * @details 五个量是 §5.3 那一组状态量的快照，一次拷出而不是拆成五个 getter：分开取的两次调用之间
     *          可能插进一次 ACK 处理，读到的组合彼此不属于同一时刻（例如 smoothed 已更新而 probeTimeout
     *          还是旧的），用例据此断言就会随机失败。快照的形状也让日志能一行打全。
     *          这些都是派生读数，改它们不影响恢复层——要改估算只有 updateRoundTripTime 一条路
     */
    struct ASYN_NET_API QuicRoundTripTimeEstimate
    {
        QuicTime minimum{};      ///< min_rtt，不含对端报告的延迟
        QuicTime smoothed{};     ///< smoothed_rtt
        QuicTime variation{};    ///< rttvar
        QuicTime latest{};       ///< 最近一个样本
        QuicTime probeTimeout{}; ///< 当前退避倍数下的 PTO 周期
    };

    /**
     * @brief 一条连接的恢复状态：RTT + 已发包 + 丢包判定 + 探测超时
     *
     * @details 用法是三步一轮：发包调 `onPacketSent`，收 ACK 调 `onAcknowledgementReceived`，
     *          外层按 `nextDeadline` 定闹钟、到点调 `onDeadlineReached`。本类不持有任何时间源。
     * @warning 不是线程安全的，且刻意不锁：一个实例属于一条连接，只在所属循环线程上驱动。
     */
    class ASYN_NET_API QuicRecovery
    {
    public:
        /// 初始估算按 §5.3 落到 kInitialRtt，第一个样本到达时才换成真实观测
        QuicRecovery() noexcept;

        /**
         * @brief 记下一个刚发出的包
         * @param space 该包所在的包号空间
         * @param packet 发包凭据
         */
        void onPacketSent(QuicRecoverySpace space, QuicSentPacketInfo packet);

        /**
         * @brief 处理一个 ACK 帧：新确认的包移出在途、按 §6.1 判丢、必要时更新 RTT
         * @param space 该 ACK 属于哪个包号空间
         * @param acknowledgement 解好的 ACK 帧
         * @param acknowledgementTime 收到它的时刻
         * @param acknowledgementDelay 对端报告的 ACK 延迟，已由调用方按对端指数换算成时间（§19.3）
         * @return QuicAcknowledgementUpdate 确认与判丢的清单，以及是否采了 RTT 样本
         */
        [[nodiscard]] QuicAcknowledgementUpdate onAcknowledgementReceived(QuicRecoverySpace space, const QuicAcknowledgementFrame &acknowledgement, QuicTime acknowledgementTime,
                                                                          QuicTime acknowledgementDelay);

        /**
         * @brief 握手确认，并交入对端声明的 max_ack_delay
         * @details §5.3 要把报告延迟夹到这个值以内，§6.2.1 要把它加进入用空间的 PTO，
         *          两处的依据都是「握手已确认」，所以一次性给出
         * @param peerMaximumAcknowledgmentDelay 对端的 max_ack_delay
         */
        void onHandshakeConfirmed(QuicTime peerMaximumAcknowledgmentDelay) noexcept;

        /**
         * @brief 本端出包该标哪一格 ECN
         * @details Testing 与 Capable 都发带标（ECT(0)）的包，Failed 不标（§13.4.2.2 的 MUST disable）。
         *          发包侧拿这一格填数据报的 ECN 字段，并原样记进 `QuicSentPacketInfo::ecnCodepoint`——
         *          §13.4.2.1 的校验要按「这条当时标了什么」算，标与记必须是同一个值，否则校验会拿错的
         *          那一份去比。
         * @return std::uint8_t 要标的 ECN 取值；不标时是 `Platform::kEcnCodepointNotCapable`
         */
        [[nodiscard]] std::uint8_t outgoingEcnCodepoint() const noexcept;

        /**
         * @brief 本端 ECN 验证走到哪一格了
         * @details 比「有没有在标」更准：Testing 与 Capable 都在标，区别是计数校验有没有通过；
         *          Failed 不标，原因可能是验证失败，也可能是外壳调过 `disableEcn()`（平台不支持）
         * @return QuicEcnState 当前格位；Failed 只说明「不再标」，不区分失败原因，那要看日志
         */
        [[nodiscard]] QuicEcnState ecnState() const noexcept;

        /**
         * @brief 本端从此不用 ECN：状态直接落到 Failed
         * @details 给外壳用的，原因是「本平台没法按报文读写 IP 的 ECN 字段」（Windows，见
         *          `Platform::DatagramSocket::supportsPerDatagramEcnField()`）。不许由恢复层自己在构造时
         *          决定：本层是纯计算件，平台差异进了构造函数就会让用例里的行为跟着编译它的机器变。
         *          为什么不能让「照标不误、由对端的计数去揭穿」：本端账上记着带标而线上没带，
         *          §13.4.2.1 那条增量校验会因为本端自己这份错账判成验证失败，读数上就说不出
         *          「是平台不支持」而不是「这条路不传标记」
         */
        void disableEcn() noexcept;

        /**
         * @brief 下一次该醒的时刻
         * @return 不需要定时器时返回空；否则返回「时间阈值丢包」与「探测超时」中更早的那个
         */
        [[nodiscard]] std::optional<QuicTime> nextDeadline() const noexcept;

        /**
         * @brief 定时器到期
         * @details 先按 §6.1.2 的时间阈值判丢；没有可判的才当作探测超时，并按 §6.2.1 把退避倍数翻倍
         * @param now 当前时刻
         * @return QuicRecoveryTimeoutAction 该重发什么、该往哪个空间探测
         */
        [[nodiscard]] QuicRecoveryTimeoutAction onDeadlineReached(QuicTime now);

        /**
         * @brief 丢弃一个空间的记账（Initial/Handshake 密钥退休时调）
         * @param space 要丢弃的空间；本方法不校验它是不是 Application
         */
        void discardSpace(QuicRecoverySpace space);

        /**
         * @brief 当前 RTT 估算
         * @return QuicRoundTripTimeEstimate 各统计量与当前 PTO 周期
         */
        [[nodiscard]] QuicRoundTripTimeEstimate roundTripTimeEstimate() const noexcept;

        /**
         * @brief 按 kInitialRtt 算出来的 PTO：一条还没有任何样本的新路径该等多久（RFC 9000 §8.2.4）
         * @details 路径验证的放弃时限取「当前 PTO 与它谁大」——新路径的往返时间可能比旧路径长得多，
         *          只按旧路径的估算去等，会把一条只是慢一点的好路判死
         * @return QuicTime 用初始 RTT 与对端声明的 max_ack_delay 算出的 PTO，不含退避倍数
         */
        [[nodiscard]] QuicTime initialProbeTimeout() const noexcept;

        /**
         * @brief 确认对端的新地址之后把 RTT 估算重置回初值（RFC 9000 §9.4 的 MUST）
         * @details 只动估算器与退避倍数：在途记账与 §7.6.2 的判丢锚点不动——那些包还挂在网上，
         *          该销的账仍要按原样销。重置之后 PTO 重新从 kInitialRtt 那一档长起来
         */
        void resetForPathChange() noexcept;

        /**
         * @brief 在途字节总数
         * @return std::size_t 三个空间里尚未确认、且计入拥塞窗口的包之和
         */
        [[nodiscard]] std::size_t inFlightByteCount() const noexcept;

        /**
         * @brief 某空间里仍未被确认的包
         * @details 重发时要靠这些记录的 `cryptoRange` 决定该重出哪几段握手字节：判丢与探测超时都走这条路
         * @param space 包号空间
         * @return std::vector<QuicSentPacketInfo> 按包号递增
         */
        [[nodiscard]] std::vector<QuicSentPacketInfo> unacknowledgedPackets(QuicRecoverySpace space) const;

    private:
        static constexpr std::size_t kSpaceCount = 3; ///< 包号空间个数

        /**
         * @brief 「带标的包全被判丢」这条失败判据要求的样本数（§13.4.2 建议的十条）
         * @details 一条带标的包丢了不代表路不通（本来就会丢包），要的是「全丢且够多条」这个形状：
         *          它正是中间节点直接丢掉带 ECN 标记的包的表现。取规范自己给的那个十，不再自造数。
         */
        static constexpr std::size_t kEcnMinimumMarkedPacketCount = 10;

        /**
         * @brief 一个空间的记账
         *
         * @details 三个包号空间各记一本，而不合用一张按包号索引的大表：判据与计数本来就以空间为单位
         *          （§19.3.2 的 ECN 计数、§6.1 的判丢阈值都各算各的），混在一起后每条判据都要先按空间
         *          过滤一遍，写错的代价是跨空间误判丢包。
         *          unacknowledged 用有序 map 而不是哈希表：判丢要按包号顺序扫、要取最小未确认包号，
         *          有序性本身就是判据的一部分；lossTime 留着最早可按时间阈值判丢的时刻，它同时是
         *          nextDeadline 的输入，没有这一格就只能每趟重扫整张表；largestAcknowledged 是
         *          §13.4.2.1 判断「本帧是否抬高最大确认值」的唯一依据
         */
        struct SpaceState
        {
            std::map<std::uint64_t, QuicSentPacketInfo> unacknowledged{};      ///< 未确认的已发包，按包号有序
            std::optional<QuicTime>                     lossTime{};            ///< 最早可以按时间阈值判丢的时刻
            std::optional<std::uint64_t>                largestAcknowledged{}; ///< 本空间见过的最大确认值
        };

        [[nodiscard]] static std::size_t spaceIndex(QuicRecoverySpace space) noexcept;
        /**
         * @brief 按 §13.4.2.1 校验本帧报告的 ECN 计数，通过则按 §B.7 决定要不要触发拥塞事件
         * @details 五条判据一次走完：新确认里有本端标过的包而这帧不带计数即失败；本帧没抬高最大确认值时
         *          不据它判失败也不据它反应（乱序到达的 ACK 没法校验，§13.4.2.1 的 MUST NOT）；
         *          两格增量之和盖不住新确认的对应带标包数即失败（能抓到中间节点把 ECT 抹成 CE 或倒过来）；
         *          报告总量超过本端发出去带过这一格的包总数即失败（抓到中间节点凭空加标）。
         * @param space 本帧所属的包号空间：计数按空间各记一份（§19.3.2）
         * @param acknowledgement 解好的 ACK 帧
         * @param acknowledged 本帧新确认的包
         * @param largestAcknowledgedSentTime 本帧最大确认值那条包的发出时刻；没有确认可查的包时为空
         * @param increasesLargestAcknowledged 本帧是否抬高了该空间的最大确认值
         * @param update  inout：命中拥塞反应时写 `ecnCongestionEventTime`
         */
        void processEcnFeedback(QuicRecoverySpace space, const QuicAcknowledgementFrame &acknowledgement, const std::vector<QuicSentPacketInfo> &acknowledged,
                                const std::optional<QuicTime> &largestAcknowledgedSentTime, bool increasesLargestAcknowledged, QuicAcknowledgementUpdate &update) noexcept;
        /**
         * @brief 记一笔「这条带标的包已经有了定论」，并顺手走 §13.4.2 那条全丢判据
         * @details 定论有三条形态：被确认、被判丢、随所在空间的密钥一起退休。只有第二条算失败证据，
         *          但三条都要计入分母——退休掉的那些既没被确认也没被判丢，不计进去的话分母永远追不上
         *          分子，「带标的包全被判丢」这条在握手之后再也点不着。
         *          反过来，一旦有条带标的包活着被确认，这条判据就永久不再命中：那条包已经证明这条路
         *          能把带标的数据报送到目的地，之后再丢几包只是普通丢包。
         * @param packet 离开未确认表的那条包；没带标（ecnCodepoint 为 NotCapable 或 CE）的直接忽略
         * @param isLost 定论是否为「判丢」
         */
        void noteEcnMarkedResolution(const QuicSentPacketInfo &packet, bool isLost) noexcept;
        void updateRoundTripTime(QuicTime latestRoundTripTime, QuicTime acknowledgementDelay);
        /// 按 §6.1 的判据扫描一个空间：包号阈值或时间阈值命中即判丢，否则记下待判的时刻
        [[nodiscard]] std::vector<QuicSentPacketInfo>                       detectLostPackets(QuicRecoverySpace space, QuicTime now);
        [[nodiscard]] std::pair<std::optional<QuicTime>, QuicRecoverySpace> earliestLossTime() const noexcept;
        /// 该空间里还在途的、最后一个触发确认的包的发出时刻；没有就表示无需武装 PTO
        [[nodiscard]] std::optional<QuicTime>                               lastAckElicitingSentTime(const SpaceState &state) const noexcept;
        [[nodiscard]] std::pair<std::optional<QuicTime>, QuicRecoverySpace> probeTimeoutDeadline() const noexcept;
        /**
         * @brief 把这一趟新判丢的包并进 §7.6.2 那一段「没有确认打断的判丢」里
         * @details 只收触发确认的包：规范那句「These two packets MUST be ack-eliciting」的理由是
         *          对端只承诺在 max_ack_delay 内确认触发确认的包，只含 ACK 的包本来就可能没人答，
         *          把它算进「这条路死了」的那一段会误判。锚点跨三个包号空间共用（规范同样要求
         *          「across all packet number spaces」一起看）。
         * @param lost 这一趟新判丢的包（可为空）
         */
        void extendLossGap(const std::vector<QuicSentPacketInfo> &lost) noexcept;
        /**
         * @brief 按 §7.6.2 回答「这一帧确认是否建立了持久拥塞」
         * @details 先把本趟的判丢并进锚点，再把本帧新确认的包记进「晚于锚点起点的最早一次确认」，
         *          最后才比时长。这个顺序是有讲究的：段里的终点会随后续判丢继续往后长，此刻落在段外
         *          （本帧那条最新确认的包必然晚于本趟所有判丢）的确认，之后可能落进段内 ⇒ 那段不再
         *          「一个都没被确认」，必须扣掉。所以只留一个水位（晚于起点的最早一次确认），
         *          不必存下全部确认时刻。
         * @param acknowledged 本帧新确认的包：发出时刻落在锚点两段之间就打断这一段
         * @param lost 本趟新判丢的包
         * @return true 建立持久拥塞（调用方据此按 §7.6.2 重启窗口）
         */
        bool notePersistentCongestionSpan(const std::vector<QuicSentPacketInfo> &acknowledged, const std::vector<QuicSentPacketInfo> &lost) noexcept;
        /// 持久拥塞时长：(smoothed_rtt + max(4×rttvar, kGranularity) + 对端的 max_ack_delay) × 3。
        /// §7.6.1 明写这里的报告延迟不论丢包在哪个空间都要算进去（与 §6.2 的 PTO 相反），
        /// 所以没有「握手空间按 0 算」那一格；倍率取 §7.2 推荐的 3
        [[nodiscard]] QuicTime persistentCongestionDuration() const noexcept;

        std::array<SpaceState, kSpaceCount> m_spaces{};                    ///< 三个包号空间
        QuicRoundTripTimeEstimate           m_estimate{};                  ///< RTT 统计量
        bool                                m_hasRoundTripSample{false};   ///< 第一个样本走重置路径，之后才走加权
        std::size_t                         m_probeBackoffExponent{0};     ///< 退避倍数是 2 的几次方
        std::size_t                         m_inFlightByteCount{0};        ///< 在途字节总数，拥塞层与用例都要看
        bool                                m_isHandshakeConfirmed{false}; ///< §4.1.2 意义上的握手确认，决定延迟夹取与 PTO 空间
        /// 对端声明的 max_ack_delay：没拿到对端参数之前按 RFC 9000 §18.2 的默认 25ms 取。
        /// 这里宁可把时长算大：§7.6.1 明写「太小会让本端不必要地判成持久拥塞」，而误判的代价是把窗口按回最小窗
        QuicTime m_peerMaximumAcknowledgmentDelay{std::chrono::duration_cast<QuicTime>(std::chrono::milliseconds{25})};
        /// §7.6.2 的那两个判丢包：这一段没有确认的区间里最早 / 最近一个被判丢的触发确认包的发出时刻。
        /// 用 `std::optional` 而不是「0 表示没有」：0 在这里是合法的发出时刻（用例从 0 起算）
        std::optional<QuicTime> m_lossGapEarliestSentTime{}; ///< 这一段里最早被判丢的触发确认包的发出时刻
        std::optional<QuicTime> m_lossGapLatestSentTime{};   ///< 这一段里最近被判丢的触发确认包的发出时刻
        /// 这一段开着之后、发出时刻晚于锚点起点的被确认包里最早的那个：段里的终点会随后续判丢往后长，
        /// 所以留一个「最早的一次晚于起点的确认」就够判「这两个包之间有没有包被确认过」
        std::optional<QuicTime> m_lossGapAckedAfterStart{};
        /// 第一个 RTT 样本被收到的时刻：§7.6.2 要那两个包发出时就已有先前的样本，
        /// 只判「手上有没有样本」会把这一帧刚采到的样本算成先前的
        std::optional<QuicTime> m_firstRoundTripSampleTime{};
        /// 本端 ECN 验证走到哪一格；开局就是 Testing，所以第一条包就带 ECT(0)，一路标到出结论为止
        QuicEcnState m_ecnState{QuicEcnState::Testing};
        /// 本端发出去时标了 ECT(0) / ECT(1) 的包总数，按包号空间各记一份（§13.4.2.1 的「总量」判据用）
        std::array<std::array<std::uint64_t, 2>, kSpaceCount> m_ecnMarkedSentTotals{};
        /// 已定论（被确认、被判丢或随空间退休消失）的带标包总数：下面那条失败判据的分母
        std::size_t m_ecnMarkedResolvedCount{0};
        /// 定论为「判丢」的带标包数：与分母相等且分母不少于 `kEcnMinimumMarkedPacketCount` 即命中
        /// §13.4.2 那条「标过的包全被判丢」（中间节点直接丢掉带标的包就是这个形状）
        std::size_t m_ecnMarkedLostCount{0};
        /// 上一份校验通过的 ACK 报的三个计数（ECT0、ECT1、CE），按空间各一份：增量都跟它比
        std::array<std::array<std::uint64_t, 3>, kSpaceCount> m_ecnReportedCounts{};
        /// 有没有至少一条本端标过的包被确认过：附录 A.4 要求「一条都没确认过」时不许转入 Capable
        bool m_isAnyMarkedPacketAcknowledged{false};
    };
} // namespace AsynGyanis::Net
