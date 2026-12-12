/**
 * @file WebSocketHub.h
 * @brief WebSocket 扇出集线器：按主题登记成员，一条消息（文本或二进制）发给全员，慢成员有界而不打爆内存
 * @author Gyanis
 * @date 2026-09-24
 * @version 1.0.0
 * @copyright Copyright (c) . All rights reserved.
 *
 * @details 会话层只提供「一条连接自己收发」，广播要额外解决三件事，本类把这三件都管住：
 *          1. 成员生存期：订阅是 RAII 句柄，句柄析构（处理器 return、异常展开、或显式 reset）即除名，
 *             不留悬垂指针这一类脚枪。会话用 shared_ptr 持有对端并经 lifetimeOwner() 登记时，
 *             集线器在写协程挂起期间持一份共享所有权替它续命；栈上对端没有这份登记，
 *             仍按「句柄短于连接」的原契约由调用方保证寿命。
 *          2. 每个对端一个写者：同一条连接可以同时属于多个主题（每 subscribe 一次就是一个成员）。
 *             若按成员各自开写，两条发布协程会同时进入同一条连接的发送路径，两帧字节在线上互相穿插。
 *             跨主题共享的写者状态（WebSocketHubPeerWriter）因此是对端级的唯一闩：已有 drain 在替它写时，
 *             后来者只入队；成员上的 isDraining 只表示该成员的队列正在被写。
 *          3. 慢读者的内存：队列有字节上界，越界丢最新的一条并计数——保住已入队的顺序，
 *             也不让一条不消费的连接把整机内存吃光。两本账分开读：队满丢的条数在 droppedMessageCount()，
 *             对端没了指望而整队作废的条数在 abandonedMessageCount()。
 *
 *          跨循环的部署要按「一条事件循环一个集线器」来装：本类的所有方法都只在所属循环上调用，
 *          内部不加锁（与 WebSocketPeer 同一口径）。要把消息送到别的循环上的成员，
 *          由业务侧 `loop.scheduler().postRemote(...)` 投到那条循环再在那边 publish。
 * @see WebSocketPeer
 */

#pragma once

#include "AsynGyanisExport.h"

#include "Core/Coroutine/Task.h"
#include "Core/Metrics/ProcessMetricsRegistry.h"
#include "Net/WebSocket/WebSocketPeer.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace AsynGyanis::Net
{
    /**
     * @brief 一次订阅的标识：0 保留给「空句柄」，其余由集线器从 1 起递增发号
     * @details 用标识而不是迭代器定位成员：扇出过程中表会被并发改写（别的连接订阅/除名），
     *          迭代器会失效，而标识只是把「找不到」当成「已被别人先摘掉」。
     */
    using WebSocketSubscriptionId = std::uint64_t;

    namespace Detail
    {
        /**
         * @brief 队列里的一条待发消息：负载 + 它该以哪种帧上线
         * @details 类型必须跟到队列里而不是记在成员或集线器上：一个成员的同一条队列可以
         *          同时排着文本与二进制（两路发布者交错），按成员记类型会把后到的那种发错帧。
         */
        struct WebSocketHubPendingMessage
        {
            WebSocketOpCode opCode{WebSocketOpCode::Text}; ///< 帧类型：文本扇出为 Text，二进制扇出为 Binary
            std::string     payload;                       ///< 负载字节，原样写出
        };

        struct WebSocketHubMember;

        /**
         * @brief 一个对端的跨主题写者状态：同一连接的全部订阅成员共用一份
         * @details 同一个 peer 订阅多个主题会得到多个成员、各自一条队列；写出则必须串行，
         *          否则两帧字节会在同一条连接上互相穿插。drain 持本结构，按 members 逐条取活着的成员、
         *          逐个清空它们的队列；members 只存 weak_ptr，不替成员续命。
         */
        struct ASYN_NET_API WebSocketHubPeerWriter
        {
            bool                                           isDraining{false}; ///< 是否有一个 drain 正在替这个 peer 写（跨主题的唯一写者）
            std::vector<std::weak_ptr<WebSocketHubMember>> members{};         ///< 这个 peer 的全部订阅成员；drain 逐条取活着的
        };

        /**
         * @brief 集线器的一个成员：对端指针、待发队列、与同一对端其它成员共享的写者状态
         * @details 生存期由集线器与订阅句柄共持 shared_ptr：这样即使成员在某个 publish 协程
         *          挂起期间被除名，那份队列与闩也还活着， drain 能干净收尾而不是踩在被删对象上。
         *          对端一侧分两份：peer 是订阅时交来的访问点，除名时清空；peerOwner 是 subscribe()
         *          从 peer.lifetimeOwner() 取来的共享所有权，非空时保证 drain 期间对端对象不会先析构。
         *          栈上构造的对端没有登记共享所有权，peerOwner 为空，仍按「句柄短于连接」的原契约。
         */
        struct ASYN_NET_API WebSocketHubMember
        {
            WebSocketPeer                          *peer{nullptr};       ///< 空表示已除名或已收口：此后不再碰这条连接
            std::shared_ptr<WebSocketPeer>          peerOwner{};         ///< 由 subscribe 从 peer.lifetimeOwner() 取得；非空时保证 drain 期间对端对象不会先析构
            std::shared_ptr<WebSocketHubPeerWriter> peerWriter{};        ///< 同一对端的全部订阅成员共享：跨主题串行写出的唯一门闩
            std::deque<WebSocketHubPendingMessage>  pendingMessages;     ///< 已入队、尚未写出的消息，按到达顺序
            std::size_t                             pendingByteCount{0}; ///< pendingMessages 的占用字节数（每条按「负载 + 每帧固定开销」记，入队上界据此判定）
            bool                                    isDraining{false};   ///< 该成员的队列是否正由一个 drain 写出；跨主题的互斥由 peerWriter->isDraining 负责
        };
    } // namespace Detail

    class WebSocketHub;

    /**
     * @brief 一次主题订阅的 RAII 句柄：析构即除名
     *
     * @details 只能移动、不能拷贝：一份订阅对应集线器里的一个成员，复制出两份就会有两处除名点。
     * @warning 栈上构造的对端必须比返回的句柄活得久：会话侧的构造顺序本就满足这件事（对端对象在业务
     *          协程帧之外构造、之内销毁），把句柄放在处理器自己的栈上即可，不要把它存到别处。
     *          会话用 shared_ptr 持有对端并登记过 lifetimeOwner() 时，集线器在写协程挂起期间持一份
     *          共享所有权，该对端因此可以晚于句柄销毁。
     */
    class ASYN_NET_API WebSocketSubscription
    {
    public:
        /**
         * @brief 造一个空句柄（未订阅）：reset() 与析构对它是无操作
         */
        WebSocketSubscription() noexcept = default;

        /**
         * @brief 析构：仍持有时向集线器除名
         */
        ~WebSocketSubscription();

        WebSocketSubscription(const WebSocketSubscription &) = delete;

        WebSocketSubscription &operator=(const WebSocketSubscription &) = delete;

        /**
         * @brief 移动构造：把订阅从 other 接过来，other 变回空句柄
         * @param other 源句柄；其 m_hub 被置空、m_id 被置 0，因此之后析构不会重复除名
         * @details 移动后 two 个句柄不会同时指向同一条登记——除名是「按标识摘掉一条」，两个持有人
         *          各除名一次会让后一次打到别人的登记上，故源侧必须被清干净
         */
        WebSocketSubscription(WebSocketSubscription &&other) noexcept;

        /**
         * @brief 移动赋值：先给自己除名，再接过 other 的订阅
         * @param other 源句柄；移交后置空
         * @details 自我赋值安全（两边都是同一对象时先除名再接手同一份，结果仍是有效或不有效的一边）
         */
        WebSocketSubscription &operator=(WebSocketSubscription &&other) noexcept;

        /**
         * @brief 主动除名（等价于提前析构）：连接要收口、或业务要离开主题时调用
         * @note 幂等：空句柄上再调一次什么都不做
         */
        void reset() noexcept;

        /**
         * @brief 本次订阅的标识；空句柄为 0
         * @details 标识由集线器在订阅成功时分配，除名与按标识查成员都以它定位；它不保证进程内唯一，
         *          只保证在「同一集线器、同一存活期内」不重复，故不要拿它跨集线器比较
         * @return WebSocketSubscriptionId 订阅标识；未订阅或已被移走时为 0
         */
        [[nodiscard]] WebSocketSubscriptionId id() const noexcept;

        /**
         * @brief 是否仍在集线器里（除名后为 false）
         * @details 判据是「还有没有指向集线器与成员的指针」，而不是去集线器的表里查一遍：查表要拿锁、
         *          要跨对象，而句柄本身的存亡已经足以回答这个问题
         * @return true 仍持有一条有效订阅；false 空句柄、已 reset()、或已被移动走
         */
        [[nodiscard]] bool isActive() const noexcept;

    private:
        friend class WebSocketHub;

        /**
         * @brief 由集线器在订阅成功时装配
         * @param hub 所属集线器（不拥有，但句柄析构时一定还活着：见类说明的生存期约束）
         * @param member 集线器里的成员
         * @param identifier 本次订阅的标识
         */
        WebSocketSubscription(WebSocketHub &hub, std::shared_ptr<Detail::WebSocketHubMember> member, WebSocketSubscriptionId identifier);

        WebSocketHub                               *m_hub{nullptr}; ///< 所属集线器；空句柄为 nullptr
        std::shared_ptr<Detail::WebSocketHubMember> m_member{};     ///< 成员（与集线器共持）
        WebSocketSubscriptionId                     m_id{0};        ///< 订阅标识，除名按它定位
    };

    /**
     * @brief 按主题扇出的集线器（单条事件循环内使用，见文件说明的线程口径）
     *
     * @details 主题到成员是一对多：一条消息进 Hub，登记在该主题上的每个成员各得一份拷贝进自己的
     *          待发队列。扇出在调用线程同步做完，真正的写走各成员自己的写协程，所以一个慢连接
     *          只堵住它自己那条队列，不拖住其余订阅者。
     * @note 队列上界按成员计（kDefaultMaximumPendingByteCount），不是按主题或全局计：慢连接的代价
     *       要落在慢连接自己身上，否则一条连接就能让别人也被丢弃消息。超限时整条连接被放弃，
     *       丢弃条数记在 abandonedMessageCount() 上。
     * @warning 订阅句柄按地址记住本对象，故本类禁拷贝禁移动；生命周期须覆盖全部句柄。
     */
    class ASYN_NET_API WebSocketHub
    {
    public:
        /// 单个成员待发队列的默认字节上界：1 MiB 足够盖住一次突发，又远小于可疑慢连接的无界增长
        inline static constexpr std::size_t kDefaultMaximumPendingByteCount = 1U << 20U;

        /**
         * @brief 构造集线器
         * @param maximumPendingByteCount 单成员待发队列的字节上界；必须为正数
         * @throws Base::InvalidArgumentException 用法错误：上界为 0，那样一条消息也进不去
         */
        explicit WebSocketHub(std::size_t maximumPendingByteCount = kDefaultMaximumPendingByteCount);

        // 禁拷贝与移动：订阅句柄按地址记住本对象，复制一份会让除名打到另一份表上
        WebSocketHub(const WebSocketHub &) = delete;

        WebSocketHub &operator=(const WebSocketHub &) = delete;

        WebSocketHub(WebSocketHub &&) = delete;

        WebSocketHub &operator=(WebSocketHub &&) = delete;

        /**
         * @brief 让一条已升级的连接加入主题
         * @details 同一个对端可以多次订阅不同主题（一次一份句柄），加入自己已加入的主题则视为
         *          两个独立成员——本类不做「按对端去重」，那是业务的语义而不是扇出的语义；
         *          各自的队列独立，但写出由同一个 peer writer 串行，同一条连接上不会有两帧同时上线。
         * @param topic 主题名，原样保存（区分大小写，不做归一化）
         * @param peer 本条循环上已升级的对端；栈上对象其生存期必须覆盖返回句柄的析构与在途写，
         *        用 shared_ptr 持有并经 setLifetimeOwner() 登记过的对端则由集线器自行续命
         * @return WebSocketSubscription 订阅句柄；析构即除名
         */
        [[nodiscard]] WebSocketSubscription subscribe(std::string_view topic, WebSocketPeer &peer);

        /**
         * @brief 把一条消息发给该主题的全体成员
         *
         * @details 语义是「尽力达」而不是「已达」：每个成员各自排进自己的队列，这个对端当前没有
         *          在跑的写路径时，本次调用顺带替它写出去（会挂起）；已有 drain 正在替这个对端写，
         *          就只入队立刻返回。
         *          因此 publish 返回时不保证字节已上线——那条连接随后被关掉，队列里的东西就随它去，
         *          作废的条数从 abandonedMessageCount() 读得到。
         *          写路径抛出的那一条（业务给对端的 FrameSender 允许抛）原样交回本次发布，队列里剩下的
         *          不留 orphan：下一次发布照样把它们带走。
         *          需要逐成员送达确认的场合，请业务自己点对点 sendText，不要用扇出。
         * @param topic 主题名
         * @param text 消息文本，按文本帧发出（UTF-8 由发送路径当场把关：非法负载抛回发布者，见
         *             `WebSocketPeer::sendText()`）
         * @return Core::Task<void> 排完本次扇出即返回
         */
        Core::Task<void> publish(std::string_view topic, std::string_view text);

        /**
         * @brief 把一条二进制消息发给该主题的全体成员
         *
         * @details 送达语义与 `publish()` 完全一致（尽力达、队列越界丢最新的一条并计数），区别只在帧类型：
         *          负载按二进制帧（RFC 6455 §5.6）写出，不做任何字符集解释。这条通道存在的原因是
         *          文本帧的负载必须是一段合法 UTF-8——把 protobuf、图片这类字节塞进 `publish()`，
         *          现在会在发送路径被当场拒（非法 UTF-8 抛回发布者），而在没有这道闸之前是这样一帧
         *          发给对端、由它的接收校验按协议违规关掉连接（1007），一条误用拖死整个主题的连接。
         *          要发任意字节就是这条通道的用途，它不受字符集约束。
         * @param topic 主题名
         * @param payload 负载字节，原样写出（长度不受文本帧的 UTF-8 约束）
         * @return Core::Task<void> 排完本次扇出即返回
         */
        Core::Task<void> publishBinary(std::string_view topic, std::string_view payload);

        /**
         * @brief 该主题当前的成员数
         * @param topic 主题名
         * @return std::size_t 成员条数
         */
        [[nodiscard]] std::size_t memberCount(std::string_view topic) const;

        /// @brief 全部主题的成员总数
        [[nodiscard]] std::size_t subscriptionCount() const noexcept;

        /// @brief 因队列越界而被丢掉的新消息累计条数（慢读者的可见证据，不做静默丢弃）
        /// @details 同一份计数也挂在 `/metrics` 的 `asyn_websocket_hub_dropped_messages_total` 上（进程内多个集线器求和）：
        ///          只留在实例里的读数等于只有拿得到那个对象的人才知道在丢消息，而扇出被慢读者拖累正是需要报警的那一类
        [[nodiscard]] std::size_t droppedMessageCount() const noexcept;

        /**
         * @brief 已交给集线器、却因为成员这一侧没有接收者而整队作废的消息累计条数
         * @details 与 `droppedMessageCount()` 是两本账，各自才回答得了各自的问题：那一条数的是
         *          「队列装不下」（容量压力，该调上界或修慢读者），这一条数的是「连接没了/写失败了，
         *          队列里剩下的没有人收」。合成一条会让两种现场在同一个数上分不开——而它们的处置动作不同。
         *          同一份计数挂在 `/metrics` 的 `asyn_websocket_hub_abandoned_messages_total` 上（进程内
         *          多个集线器求和）。写失败那一条本身也计入：它交了出去却没写成功。
         */
        [[nodiscard]] std::size_t abandonedMessageCount() const noexcept;

        /// @brief 单成员待发队列的字节上界
        [[nodiscard]] std::size_t maximumPendingByteCount() const noexcept;

    private:
        friend class WebSocketSubscription;

        /**
         * @brief 一条订阅登记：成员按主题归属，除名按标识定位
         *
         * @details 三样都在一张表里而不是拆成两张（主题→成员、标识→成员）：除名要同时用到标识与
         *          成员，拆表就得两次查找加一次一致性维护，而这张表的规模本来就小。
         * @note member 与句柄共持同一份成员（shared_ptr），所以句柄先死也不会让在途 drain 失去目标。
         */
        struct Registration
        {
            std::string                                 topic;         ///< 主题名
            std::shared_ptr<Detail::WebSocketHubMember> member{};      ///< 成员
            WebSocketSubscriptionId                     identifier{0}; ///< 订阅标识
        };

        /**
         * @brief 除名：清掉对端指针、把这条登记从表里摘掉，并从该对端的写者状态里除名
         * @details peerOwner 有意不重置：成员被在途 drain 持有时，那份共享所有权要一直续到
         *          本轮写出结束；成员析构时自然释放。写者状态的成员表空了就按对端指针摘掉对应项，
         *          在途 drain 自己持着那份收尾。
         * @param identifier 订阅标识
         */
        void unsubscribe(WebSocketSubscriptionId identifier);

        /**
         * @brief 两种扇出的共用实现：按主题排队并尽量当场写出
         * @param topic 主题名
         * @param payload 负载字节
         * @param opCode 该负载要以哪种帧上线（Text 或 Binary）
         * @return Core::Task<void> 排完本次扇出即返回
         */
        Core::Task<void> publishFrame(std::string_view topic, std::string_view payload, WebSocketOpCode opCode);

        /**
         * @brief 替一个成员把队列里的消息写完：调用方保证同一对端同一时刻只有这一条写路径
         * @details 本协程只置成员自己的「队列正在被写」标记；跨主题的互斥由 drainPeer() 的对端级闩负责。
         *          标记由本协程的作用域卫兵上下，因此写回调抛出时也照样复位——否则这个成员会一直
         *          显示成「队列正在被写」，与它实际的空队列不符。
         *          抛出那一帧记进作废账（它已出队且随展开销毁），队列里剩下的留给下一位写者。
         * @param member 目标成员（按值持 shared_ptr：挂起期间表可能已经把它摘掉）
         * @return Core::Task<void> 队列空、或对端不可再用时返回；写回调的异常原样交回发布者
         */
        Core::Task<void> drainMember(std::shared_ptr<Detail::WebSocketHubMember> member);

        /**
         * @brief 替一个对端把它的全部成员队列写完：同一个 peer 跨主题只有一个写者
         * @details 对端级闩由本协程的作用域卫兵上下，因此成员写回调抛出时也照样复位——否则这个对端
         *          此后永远没人替它写，后来的发布只会排进队列、涨到上界后整队被记成队满。
         *          每一轮扫过全部活着的成员，扫完仍有队列非空就再扫一轮（写出挂起期间又入队的那部分）。
         *          异常从 drainMember 抛出时先复位门闩、再原样上抛，队列里剩下的留给下一次发布。
         * @param writer 目标对端的写者状态（按值持 shared_ptr：挂起期间可能已经没有成员持有它）
         * @return Core::Task<void> 所有成员队列空、或对端不可再用时返回
         */
        [[nodiscard]] Core::Task<void> drainPeer(std::shared_ptr<Detail::WebSocketHubPeerWriter> writer);

        std::vector<Registration> m_registrations; ///< 全部成员，按订阅顺序
        /// 每条连接一份写者状态：键是订阅时交来的对端地址，值弱引用到成员手里的那一份
        std::unordered_map<WebSocketPeer *, std::weak_ptr<Detail::WebSocketHubPeerWriter>> m_peerWriters{};
        std::size_t                                                                        m_maximumPendingByteCount; ///< 单成员待发队列字节上界
        WebSocketSubscriptionId                                                            m_nextIdentifier{1U};      ///< 下一个订阅标识：从 1 起，0 留给「空句柄」
        /// 队满丢弃的累计条数：原子量只为让 `/metrics` 的抓取读得到，递增仍在本对象的循环线程上
        std::atomic<std::size_t>  m_droppedMessageCount{0};
        Core::ProcessMetricHandle m_droppedMetric{}; ///< 挂到进程读数表上的那条丢弃计数，析构即注销
        /// 没有接收者而整队作废的条数（与上面那条分开记，理由见 abandonedMessageCount()）
        std::atomic<std::size_t>  m_abandonedMessageCount{0};
        Core::ProcessMetricHandle m_abandonedMetric{}; ///< 同上：进程读数表上的那条作废计数
    };
} // namespace AsynGyanis::Net
