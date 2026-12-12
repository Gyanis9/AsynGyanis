#include "Net/WebSocket/WebSocketHub.h"

#include "Base/Exception/InvalidArgumentException.h"

#include <algorithm>
#include <ranges>
#include <utility>

namespace AsynGyanis::Net
{
    WebSocketSubscription::WebSocketSubscription(WebSocketHub &hub, std::shared_ptr<Detail::WebSocketHubMember> member, const WebSocketSubscriptionId identifier) :
        m_hub(&hub), m_member(std::move(member)), m_id(identifier)
    {
    }

    WebSocketSubscription::~WebSocketSubscription()
    {
        reset();
    }

    // 禁拷贝在头文件里声明为 delete：一份订阅对应表里一个成员，复制出两份就有两处除名点
    WebSocketSubscription::WebSocketSubscription(WebSocketSubscription &&other) noexcept : m_hub(other.m_hub), m_member(std::move(other.m_member)), m_id(other.m_id)
    {
        other.m_hub = nullptr;
        other.m_id  = 0U;
    }

    WebSocketSubscription &WebSocketSubscription::operator=(WebSocketSubscription &&other) noexcept
    {
        if (this != &other)
        {
            reset(); // 自己原先那份要先除名，否则表里留下一条永远没人摘的成员
            m_hub       = other.m_hub;
            m_member    = std::move(other.m_member);
            m_id        = other.m_id;
            other.m_hub = nullptr;
            other.m_id  = 0U;
        }
        return *this;
    }

    void WebSocketSubscription::reset() noexcept
    {
        if (m_hub == nullptr)
        {
            return;
        }
        WebSocketHub *const           hub        = m_hub;
        const WebSocketSubscriptionId identifier = m_id;
        m_hub                                    = nullptr;
        m_id                                     = 0U;
        m_member.reset();
        // 先把自己清干净再动集线器：unsubscribe 不会回到本对象，栈展开路径上也不会二次除名
        hub->unsubscribe(identifier);
    }

    WebSocketSubscriptionId WebSocketSubscription::id() const noexcept
    {
        return m_id;
    }

    bool WebSocketSubscription::isActive() const noexcept
    {
        return m_hub != nullptr;
    }

    WebSocketHub::WebSocketHub(const std::size_t maximumPendingByteCount) : m_maximumPendingByteCount(maximumPendingByteCount)
    {
        if (maximumPendingByteCount == 0U)
        {
            throw Base::InvalidArgumentException("WebSocketHub: 单成员待发队列的字节上界不能为 0，那样一条消息也进不去");
        }
        // 构造时就挂上读数，不等第一次丢弃：面板上「一条没丢」与「这条读数不存在」长得一模一样，
        // 而后者会让运维以为扇出没人盯着
        m_droppedMetric = Core::ProcessMetricsRegistry::registerMetric(
                "asyn_websocket_hub_dropped_messages_total", "因成员待发队列越界而被丢掉的最新消息累计条数（进程内多个集线器求和）", Core::ProcessMetricKind::Counter,
                Core::ProcessMetricMerge::Sum, [this] { return static_cast<std::uint64_t>(m_droppedMessageCount.load(std::memory_order_relaxed)); });
        // 第二本账：整队作废。它与上面那条必须分开——「队列装不下」要去调上界或修慢读者，
        // 「连接没了」是断连的正常代价，合成一条数就没法判断现场该做哪一个动作
        m_abandonedMetric = Core::ProcessMetricsRegistry::registerMetric("asyn_websocket_hub_abandoned_messages_total",
                                                                         "成员对端收口或写失败时，其待发队列里作废而从未上线的消息累计条数（进程内多个集线器求和）",
                                                                         Core::ProcessMetricKind::Counter, Core::ProcessMetricMerge::Sum,
                                                                         [this] { return static_cast<std::uint64_t>(m_abandonedMessageCount.load(std::memory_order_relaxed)); });
    }

    WebSocketSubscription WebSocketHub::subscribe(const std::string_view topic, WebSocketPeer &peer)
    {
        auto member = std::make_shared<Detail::WebSocketHubMember>();
        // 先取共享所有权再记裸指针：会话用 shared_ptr 持有时，drain 靠这份所有权在挂起期间续命；
        // 栈上对端取不到，返回空，仍按「句柄短于连接」的原契约
        member->peerOwner = peer.lifetimeOwner();
        member->peer      = &peer;
        // 同一个对端的全部主题共用一份写者状态：每 subscribe 一次只多一条队列，写出仍由那一位串行。
        // 弱引用过期（上一份已随最后一位成员消失）就地补一份新的
        std::weak_ptr<Detail::WebSocketHubPeerWriter>  &writerSlot = m_peerWriters[&peer];
        std::shared_ptr<Detail::WebSocketHubPeerWriter> writer     = writerSlot.lock();
        if (writer == nullptr)
        {
            writer     = std::make_shared<Detail::WebSocketHubPeerWriter>();
            writerSlot = writer;
        }
        writer->members.push_back(member);
        member->peerWriter                       = writer;
        const WebSocketSubscriptionId identifier = m_nextIdentifier++;
        m_registrations.push_back(Registration{std::string(topic), member, identifier});
        return WebSocketSubscription(*this, std::move(member), identifier);
    }

    Core::Task<void> WebSocketHub::publish(const std::string_view topic, const std::string_view text)
    {
        co_return co_await publishFrame(topic, text, WebSocketOpCode::Text);
    }

    Core::Task<void> WebSocketHub::publishBinary(const std::string_view topic, const std::string_view payload)
    {
        co_return co_await publishFrame(topic, payload, WebSocketOpCode::Binary);
    }

    Core::Task<void> WebSocketHub::publishFrame(const std::string_view topic, const std::string_view payload, const WebSocketOpCode opCode)
    {
        // 先取一份成员快照再逐个处理：入队与写出都会挂起，这期间表会被别的连接订阅/除名改写，
        // 拿着迭代器遍历就是未定义行为。shared_ptr 保证快照里的成员即使被摘掉也还活着
        std::vector<std::shared_ptr<Detail::WebSocketHubMember>> targets;
        for (const Registration &registration: m_registrations)
        {
            if (registration.topic == topic && registration.member->peer != nullptr)
            {
                targets.push_back(registration.member);
            }
        }

        for (const std::shared_ptr<Detail::WebSocketHubMember> &member: targets)
        {
            if (member->peer == nullptr)
            {
                continue; // 快照之后才被除名（句柄析构或连接收口）：不再往它身上写
            }
            // 一条比整个上界还大的消息永远也放不下：分开判，避免「上界减去长度」在 size_t 上回绕成巨值
            //
            // 每条消息按「负载 + 每帧固定开销」计入上界，与入站那侧用的是同一把尺（kWebSocketFrameOverheadByteCount）：
            // 只按负载记账时，对慢成员连发零负载或一两字节的消息就能把队列撑成上界的许多倍而计数始终不越界——
            // 每个结点的串与 deque 块是真金白银的堆内存，不入账就等于这道闸只管得住大消息
            const std::size_t queuedByteCharge = payload.size() + kWebSocketFrameOverheadByteCount;
            if (queuedByteCharge > m_maximumPendingByteCount || member->pendingByteCount + queuedByteCharge > m_maximumPendingByteCount)
            {
                m_droppedMessageCount.fetch_add(1, std::memory_order_relaxed); // 丢最新的一条并计数：已入队的顺序不被插队打乱
                continue;
            }
            member->pendingMessages.push_back(Detail::WebSocketHubPendingMessage{.opCode = opCode, .payload = std::string(payload)});
            member->pendingByteCount += queuedByteCharge;

            if (member->peerWriter == nullptr)
            {
                // 理论上不会发生（subscribe 总会装一份写者状态）：退回按成员开写，至少不丢这条
                co_await drainMember(member);
                continue;
            }
            if (member->peerWriter->isDraining)
            {
                continue; // 已有 drain 在替这个 peer 写：入队即完成，那一条写路径会把这段一起带走
            }
            co_await drainPeer(member->peerWriter); // 对端级闩由 drainPeer 自己的作用域卫兵上下，异常展开也照样复位
        }
    }

    std::size_t WebSocketHub::memberCount(const std::string_view topic) const
    {
        return static_cast<std::size_t>(
                std::ranges::count_if(m_registrations, [topic](const Registration &registration) { return registration.topic == topic && registration.member->peer != nullptr; }));
    }

    std::size_t WebSocketHub::subscriptionCount() const noexcept
    {
        return m_registrations.size();
    }

    std::size_t WebSocketHub::droppedMessageCount() const noexcept
    {
        return m_droppedMessageCount.load(std::memory_order_relaxed);
    }

    std::size_t WebSocketHub::abandonedMessageCount() const noexcept
    {
        return m_abandonedMessageCount.load(std::memory_order_relaxed);
    }

    std::size_t WebSocketHub::maximumPendingByteCount() const noexcept
    {
        return m_maximumPendingByteCount;
    }

    void WebSocketHub::unsubscribe(const WebSocketSubscriptionId identifier)
    {
        const auto found = std::ranges::find_if(m_registrations, [identifier](const Registration &registration) { return registration.identifier == identifier; });
        if (found == m_registrations.end())
        {
            return; // 已经被摘过：除名必须幂等，异常展开与显式 reset 可能都走到这里
        }
        // 只清对端指针、不重置 peerOwner：正在替它写的 drain 每轮手里还握着一份共享所有权，
        // 那份要一直续到本轮写出结束；成员析构时自然释放。空指针只表示「不再写」，
        // 而不是「对象已经没了」——会话此刻可能正处在栈展开中，绝不能再去碰它的成员
        WebSocketPeer *const                                  peer   = found->member->peer; // 写者状态按它归档，清空之前先存下来
        const std::shared_ptr<Detail::WebSocketHubMember>     member = found->member;
        const std::shared_ptr<Detail::WebSocketHubPeerWriter> writer = member->peerWriter;
        member->peer                                                 = nullptr;
        m_registrations.erase(found);

        if (writer == nullptr)
        {
            return;
        }
        std::erase_if(writer->members,
                      [&member](const std::weak_ptr<Detail::WebSocketHubMember> &weak)
                      {
                          const std::shared_ptr<Detail::WebSocketHubMember> alive = weak.lock();
                          return alive == nullptr || alive == member;
                      });
        if (writer->members.empty() && peer != nullptr)
        {
            // 这个对端已经没有订阅：表里不必再留它的写者状态。在途 drain 自己持着那份收尾，
            // 之后若再订阅同一个对端，subscribe 会补一份新的
            m_peerWriters.erase(peer);
        }
    }

    Core::Task<void> WebSocketHub::drainMember(std::shared_ptr<Detail::WebSocketHubMember> member)
    {
        /**
         * @brief 成员级「队列正在被写」标记的作用域卫兵
         * @details 写路径是业务给的回调，契约允许它抛（WebSocketPeer 的 FrameSender 就是这么交回
         *          失败的），所以复位必须落在析构里、覆盖栈展开这一条路。这一位只描述队列状态，
         *          跨主题的互斥由 drainPeer 的对端级闩负责；若在抛出路径上漏复位，它会把「已无人
         *          写出」误报成「仍在写」，读现场的人会看错。
         */
        struct DrainScope
        {
            explicit DrainScope(Detail::WebSocketHubMember &target) : m_member(target)
            {
                m_member.isDraining = true;
            }

            ~DrainScope()
            {
                m_member.isDraining = false;
            }

            DrainScope(const DrainScope &)            = delete;
            DrainScope &operator=(const DrainScope &) = delete;

            Detail::WebSocketHubMember &m_member; ///< 被看管的成员
        };
        const DrainScope drainScope(*member);

        while (!member->pendingMessages.empty())
        {
            // 这一轮手里握一份对端的共享所有权：会话可能在本轮 co_await 挂起期间收口并释放它那份，
            // 有这一份在手，恢复后 peer 仍指着一个活对象。栈上对端取得的是空 shared_ptr，
            // 寿命仍按「句柄短于连接」的原契约由调用方保证
            std::shared_ptr<WebSocketPeer> peerOwner = member->peerOwner;
            WebSocketPeer *const           peer      = member->peer;
            static_cast<void>(peerOwner); // 只为活到本轮 co_await 结束：显式引用一次，避免未使用变量告警

            if (peer == nullptr || !peer->isOpen())
            {
                // 对端已收口或已被除名：剩下的没有接收者，整队丢掉而不是留在原地长内存
                m_abandonedMessageCount.fetch_add(member->pendingMessages.size(), std::memory_order_relaxed);
                member->pendingMessages.clear();
                member->pendingByteCount = 0U;
                break;
            }

            Detail::WebSocketHubPendingMessage message = std::move(member->pendingMessages.front());
            member->pendingMessages.pop_front();
            member->pendingByteCount -= message.payload.size() + kWebSocketFrameOverheadByteCount; // 与入队那一步同一口径，否则占用只涨不落

            // 负载是本地串且在 co_await 期间存活：send* 收的是视图，
            // 而协程要到首次 resume 之后才读入参，交出去之前不能让它失效。
            // 帧类型取自这一条本身：同一条队列里文本与二进制可以交错，取发布者的类型就会发错帧
            bool isSent = false;
            try
            {
                if (message.opCode == WebSocketOpCode::Binary)
                {
                    isSent = co_await peer->sendBinary(message.payload);
                } else
                {
                    isSent = co_await peer->sendText(message.payload);
                }
            } catch (...)
            {
                // 抛出来自业务给的写回调：这一条已经出队且随展开销毁，而队列里剩下的那些还活着、
                // 下一位写者照样能带走，所以只记这一条，再把异常原样交回正在发布的那一位
                m_abandonedMessageCount.fetch_add(1U, std::memory_order_relaxed);
                throw;
            }
            if (!isSent)
            {
                // 这一条交了出去却没写成功，队列里剩下的也没有了对端：一起计进作废，publish 的「已达」不能是假话
                m_abandonedMessageCount.fetch_add(1U + member->pendingMessages.size(), std::memory_order_relaxed);
                member->pendingMessages.clear();
                member->pendingByteCount = 0U;
                break;
            }
        }
    }

    Core::Task<void> WebSocketHub::drainPeer(std::shared_ptr<Detail::WebSocketHubPeerWriter> writer)
    {
        if (writer == nullptr || writer->isDraining)
        {
            co_return;
        }

        /**
         * @brief 对端级「正在写」闩的作用域卫兵
         * @details 与成员级卫兵同一个理由：写路径可抛，复位必须走析构。少了这道卫兵，
         *          isDraining 会永远留在 true——这个对端的所有主题此后都没人替它们写，后来的
         *          发布只排队、涨到字节上界后整队被记成「队满丢弃」，监控面板给出的成因是错的。
         */
        struct PeerDrainScope
        {
            explicit PeerDrainScope(Detail::WebSocketHubPeerWriter &target) : m_writer(target)
            {
                m_writer.isDraining = true;
            }

            ~PeerDrainScope()
            {
                m_writer.isDraining = false;
            }

            PeerDrainScope(const PeerDrainScope &)            = delete;
            PeerDrainScope &operator=(const PeerDrainScope &) = delete;

            Detail::WebSocketHubPeerWriter &m_writer; ///< 被看管的对端写者状态
        };
        const PeerDrainScope peerDrainScope(*writer);

        for (;;)
        {
            // 每一轮先取一份活着的成员快照：drainMember 会挂起，这期间表里可能除名、也可能有新成员加入
            std::vector<std::shared_ptr<Detail::WebSocketHubMember>> live;
            std::erase_if(writer->members,
                          [&live](const std::weak_ptr<Detail::WebSocketHubMember> &weak)
                          {
                              std::shared_ptr<Detail::WebSocketHubMember> member = weak.lock();
                              if (member == nullptr)
                              {
                                  return true; // 成员已经析构：这条弱引用不再有用
                              }
                              live.push_back(std::move(member));
                              return false;
                          });
            for (const std::shared_ptr<Detail::WebSocketHubMember> &member: live)
            {
                co_await drainMember(member);
            }
            // 写出会挂起，挂起期间同一个对端的其它主题可能又排进队列；也可能刚订阅并入了队。
            // 判据重新扫 writer->members 而不是上面那份快照：快照之后加入的成员同样要被带走，
            // 否则它的 publish 看到 isDraining 就返回，消息会一直留到下一次发布
            bool hasPending = false;
            for (const std::weak_ptr<Detail::WebSocketHubMember> &weak: writer->members)
            {
                const std::shared_ptr<Detail::WebSocketHubMember> member = weak.lock();
                if (member != nullptr && !member->pendingMessages.empty())
                {
                    hasPending = true;
                    break;
                }
            }
            if (!hasPending)
            {
                break;
            }
        }
    }
} // namespace AsynGyanis::Net
