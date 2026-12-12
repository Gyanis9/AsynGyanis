// 事件循环自观测：观测表的登记与摘除、隔着线程读到的相位与计数、被处理器占住一轮时的高水位与告警

#include "Core/EventLoop/EventLoop.h"
#include "Core/Coroutine/Scheduler.h"

#include "Base/Log/LogEvent.h"
#include "Base/Log/LoggerRegistry.h"
#include "Base/Log/Sinks/LogSink.h"
#include "CoreTestSupport.h"
#include "ExpectedAssertions.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace AsynGyanis::Core
{
    namespace
    {
        using TestSupport::EventLoopThread;
        using TestSupport::kWaitTimeout;
        using TestSupport::waitForCondition;

        /// 用例里制造的那条「被占住的工作段」时长：阈值 100 ms 的三倍，慢机器上只会更长不会更短
        constexpr std::chrono::milliseconds kBlockedWorkingSegment{300};

        /// 慢段归因用例的作业名：长命文本（探针只存指针，不拷贝）
        constexpr const char *kSlowWorkloadName = "/reports/:id/aggregate";

        /**
         * @brief 与 Sink 共享的消息表
         * @details 表与锁放在一起：用例侧要轮询「告警报了没有」，而写侧是循环线程，
         *          取副本必须在锁内——直接把 vector 交给用例读就是与 push_back 撞同一个对象
         */
        struct MessageTable
        {
            mutable std::mutex       mutex;    ///< 保护下面那张表
            std::vector<std::string> messages; ///< 已收到的日志原文
        };

        /**
         * @brief 把 root 日志器收到的消息原文收进共享表，用于断言「这条告警到底报了没有」
         * @details 只把 event.message 收进共享表，级别、时间戳与线程号一律不记：本用例要证的是「那条警报报了没有」，多存字段只会在比对时引入噪声。
         */
        class RecordingSink final : public Base::LogSink
        {
        public:
            /**
             * @brief 绑定共享表
             * @param table 用例创建并持有的表，Sink 只借它写字
             */
            explicit RecordingSink(std::shared_ptr<MessageTable> table) : m_table(std::move(table))
            {
            }

            /// @brief 记下一条消息的原文（本用例只关心 message 字段）
            void write(const Base::LogEvent &event) override
            {
                const std::lock_guard lock(m_table->mutex);
                m_table->messages.push_back(event.message);
            }

            /// 不落盘，没有缓冲需要刷新
            void flush() override
            {
            }

        private:
            std::shared_ptr<MessageTable> m_table; ///< 与用例共享的消息表
        };

        /// 锁内取一份消息副本
        [[nodiscard]] std::vector<std::string> messagesOf(const MessageTable &table)
        {
            const std::lock_guard lock(table.mutex);
            return table.messages;
        }

        /**
         * @brief 作用域结束时换掉整棵 root 日志器，摘掉本用例挂上去的 Sink
         * @details Logger 只有 clearSinks() 而没有「摘掉单个 Sink」的口，沿用仓库既有的「整份换掉 root」做法
         */
        class RootSinkScope
        {
        public:
            RootSinkScope()                                 = default;
            RootSinkScope(const RootSinkScope &)            = delete;
            RootSinkScope &operator=(const RootSinkScope &) = delete;

            /**
             * @brief 析构把整棵 root 日志器换掉，摘掉本用例挂上去的 Sink
             */
            ~RootSinkScope()
            {
                Base::LoggerRegistry::instance().clear();
            }
        };

        /**
         * @brief 在整表里找那条由给定线程跑的循环
         * @param ownerThread 线程标识
         * @return std::optional<EventLoopSnapshot> 找到则返回其快照；表里没有这条线程则为空
         */
        [[nodiscard]] std::optional<EventLoopSnapshot> snapshotOwnedBy(const std::thread::id ownerThread)
        {
            for (const auto &entry: eventLoopSnapshots())
            {
                if (entry.snapshot.ownerThread == ownerThread)
                {
                    return entry.snapshot;
                }
            }
            return std::nullopt;
        }

        /**
         * @brief 把一条空可调用体投给循环，并等这一轮真的跑完（工作段计数落下）
         * @param driver 承载这一轮的事件循环线程
         */
        void runOneRound(EventLoopThread &driver)
        {
            const auto        segmentsBefore = driver.loop().snapshot().completedWorkingSegments;
            std::atomic<bool> ran{false};
            driver.loop().scheduler().postRemote([&ran] { ran.store(true); });
            // 完成点先取「这一笔活儿跑了」，再取「工作段计数加一」。反过来的话判据是错的：
            // 计数加一并不证明是这一笔活儿造成的——唤醒哨兵、定时器、以及上一段之后才排进来的别的活儿
            // 同样会让它加一，那时读到的 `ran` 还是假的（本文件 BlockedWorkingSegmentRaisesHighWaterAndLogsAnAlert
            // 那条记着同一条教训，只是当时没把这条辅助函数一起改）。
            // 顺序必须是 ran → 计数：计数写在同一个工作段的收尾，等到 ran 再等计数，等的就是同一段
            ASSERT_TRUE(waitForCondition([&ran] { return ran.load(); })) << "投递的活儿没有在这一轮被执行";
            ASSERT_TRUE(waitForCondition([&driver, segmentsBefore] { return driver.loop().snapshot().completedWorkingSegments > segmentsBefore; }))
                    << "活儿被执行了却没落下工作段计数";
        }
    } // namespace

    /**
     * @brief 钉住：循环活着就占一个观测槽位，销毁即归还；未登记的差额恒为零
     * @note 断的是「登记表与循环的生死同步」。只增不减的话，跑久了的进程会报出一堆早就不存在的循环
     */
    TEST(EventLoopObservability, TableRegistersEachLoopAndDropsItOnDestruction)
    {
        const std::size_t baselineCount = eventLoopSnapshots().size();
        {
            EventLoop loop;
            EXPECT_EQ(eventLoopSnapshots().size(), baselineCount + 1);
        }
        EXPECT_EQ(eventLoopSnapshots().size(), baselineCount);
        EXPECT_EQ(unregisteredEventLoopCount(), 0);
    }

    /**
     * @brief 钉住：没跑起来的循环也认账——门口堆了几件外来投递要能隔着线程读到
     * @details 这条用例刻意不起线程：真停住的循环没法应答，读数因此必须来自原子量而不是「投进去问一句」
     */
    TEST(EventLoopObservability, NotRunningLoopStillCountsWorkThrownAtIt)
    {
        EventLoop loop;
        loop.scheduler().postRemote([] {});
        loop.scheduler().postRemote([] {});

        const EventLoopSnapshot snapshot = loop.snapshot();
        EXPECT_FALSE(snapshot.isRunning);
        EXPECT_EQ(snapshot.phase, LoopPhase::NotStarted);
        EXPECT_EQ(snapshot.remotePendingCount, 2U);
        EXPECT_EQ(snapshot.completedWorkingSegments, 0U);
    }

    /**
     * @brief 钉住：跑起来的循环报出自己那条线程，投给它一件活儿就多一条工作段
     */
    TEST(EventLoopObservability, RunningLoopRecordsItsThreadAndCountsWorkingSegments)
    {
        EventLoopThread driver;
        ASSERT_TRUE(driver.waitUntilRunning());

        const auto snapshotBefore = snapshotOwnedBy(driver.threadId());
        ASSERT_HAS_VALUE(snapshotBefore) << "整表里没有后台线程跑着的那条循环";
        EXPECT_TRUE(snapshotBefore->isRunning);
        // 线程标识是 run() 进来时写的，未启动过的循环读到的是默认值，因此这一条能分出「有没有落戳」
        EXPECT_EQ(snapshotBefore->ownerThread, driver.threadId());

        const auto segmentsBefore = snapshotBefore->completedWorkingSegments;
        runOneRound(driver);

        const auto snapshotAfter = snapshotOwnedBy(driver.threadId());
        ASSERT_HAS_VALUE(snapshotAfter);
        EXPECT_GT(snapshotAfter->completedWorkingSegments, segmentsBefore);
        EXPECT_NE(snapshotAfter->phase, LoopPhase::NotStarted);
    }

    /**
     * @brief 钉住：等事件的空闲不算工作段，相位要落在 WaitingForEvents
     * @details 「停顿」与「空闲」的分别是这一层最要紧的口径：把等待也算进工作段，空闲服务就会一路告警
     */
    TEST(EventLoopObservability, IdleLoopSitsInTheWaitingPhase)
    {
        EventLoopThread driver;
        ASSERT_TRUE(driver.waitUntilRunning());
        runOneRound(driver);

        // 有界轮询等它进等待相：这条循环此后没活儿，进相之后就一直停在那儿
        ASSERT_TRUE(waitForCondition([&driver] { return driver.loop().snapshot().phase == LoopPhase::WaitingForEvents; })) << "跑完一轮的循环没有回到等待相";
        EXPECT_TRUE(driver.loop().snapshot().isRunning);
    }

    /**
     * @brief 钉住：一条工作段被占住三百毫秒，高水位要记下这段时长，并落一条超阈值的 ERROR
     * @note 两条断言各钉一头：只钉日志会放过「记了日志但高水位恒为 0」，只钉高水位会放过「数算了但从不告状」
     */
    TEST(EventLoopObservability, BlockedWorkingSegmentRaisesHighWaterAndLogsAnAlert)
    {
        RootSinkScope sinkScope;
        // 表由用例持有：Sink 交给日志器之后就再也拿不到它的指针，而收尾换掉 root 之后表仍要在
        const auto messages = std::make_shared<MessageTable>();
        Base::LoggerRegistry::instance().getRootLogger().addSink(std::make_unique<RecordingSink>(messages));

        EventLoopThread driver;
        ASSERT_TRUE(driver.waitUntilRunning());

        const auto segmentsBefore = driver.loop().snapshot().completedWorkingSegments;
        driver.loop().scheduler().postRemote([] { std::this_thread::sleep_for(kBlockedWorkingSegment); });

        // 完成点取「告警落地」而不是「工作段计数加一」：唤醒哨兵、定时器这类活儿同样会让计数加一，
        // 按旧判据往下读高水位量到的可能不是被睡住的那一段。高水位与告警在同一段测量里写出，
        // 且写在前、报在后（EventLoop::run 的收尾），因此等到告警即等到高水位
        const auto alertArrived = waitForCondition(
                [messages]
                {
                    const std::vector<std::string> snapshotOfMessages = messagesOf(*messages);
                    return std::ranges::any_of(snapshotOfMessages, [](const std::string &message) { return message.find("工作段耗时") != std::string::npos; });
                });
        ASSERT_TRUE(alertArrived) << "超阈值的工作段没有落 ERROR";
        EXPECT_GT(driver.loop().snapshot().completedWorkingSegments, segmentsBefore) << "睡了一觉的活儿没能让工作段计数加一";

        const EventLoopSnapshot snapshot = driver.loop().snapshot();
        EXPECT_GE(snapshot.slowestWorkingSegment, kBlockedWorkingSegment) << "最慢工作段的高水位没记下这一段";
    }

    /**
     * @brief 钉住：currentEventLoop() 只在循环自己的线程上非空
     */
    TEST(EventLoopObservability, CurrentEventLoopIsAnswerableOnlyOnItsOwnThread)
    {
        EventLoopThread driver;
        ASSERT_TRUE(driver.waitUntilRunning());

        // 主线程不是任何循环的线程：空
        EXPECT_EQ(EventLoop::currentEventLoop(), nullptr) << "不在循环线程上不该问出一条循环";

        // 循环线程上：指向那条循环本体（先等读数落地，不赌调度）
        std::atomic<EventLoop *> observed{nullptr};
        driver.loop().scheduler().postRemote([&observed] { observed.store(EventLoop::currentEventLoop(), std::memory_order_release); });
        ASSERT_TRUE(waitForCondition([&observed] { return observed.load(std::memory_order_acquire) != nullptr; })) << "投递的活儿没有在循环线程上执行";
        EXPECT_EQ(observed.load(std::memory_order_acquire), &driver.loop());
    }

    /**
     * @brief 钉住：WorkloadScope 在作用域内标注、退出即清；不在循环线程上构造是空操作
     */
    TEST(EventLoopObservability, WorkloadScopeLabelsWithinItsScopeOnly)
    {
        EventLoopThread driver;
        ASSERT_TRUE(driver.waitUntilRunning());

        // 非循环线程上构造：不崩、也不假装标到某条循环上
        {
            const WorkloadScope offLoopScope("/should/not/stick");
            EXPECT_TRUE(driver.loop().snapshot().activeWorkload.empty()) << "不在循环线程上构造的作用域不该标到任何循环";
        }

        std::atomic<bool> inScopeObserved{false};
        std::atomic<bool> scopeExited{false};
        driver.loop().scheduler().postRemote(
                [&driver, &inScopeObserved, &scopeExited]
                {
                    {
                        const WorkloadScope scope(kSlowWorkloadName);
                        inScopeObserved.store(driver.loop().snapshot().activeWorkload == kSlowWorkloadName);
                    }
                    scopeExited.store(true);
                });
        ASSERT_TRUE(waitForCondition([&scopeExited] { return scopeExited.load(); }));
        EXPECT_TRUE(inScopeObserved.load()) << "作用域内循环上应标注着作业名";
        EXPECT_TRUE(waitForCondition([&driver] { return driver.loop().snapshot().activeWorkload.empty(); })) << "作用域退出后标注没有清掉";
    }

    /**
     * @brief 钉住：慢段告警点名「被谁占住」——标注过的作业名进告警文案，也进快照的最近作业字段
     * @note 两头各钉一头：只钉文案会放过「字段恒空」，只钉字段会放过「告警还是不问是谁」
     */
    TEST(EventLoopObservability, SlowSegmentAlertNamesTheWorkload)
    {
        RootSinkScope sinkScope;
        const auto    messages = std::make_shared<MessageTable>();
        Base::LoggerRegistry::instance().getRootLogger().addSink(std::make_unique<RecordingSink>(messages));

        EventLoopThread driver;
        ASSERT_TRUE(driver.waitUntilRunning());

        driver.loop().scheduler().postRemote(
                []
                {
                    const WorkloadScope scope(kSlowWorkloadName);
                    std::this_thread::sleep_for(kBlockedWorkingSegment);
                });

        const auto alertNamedTheWorkload = waitForCondition(
                [messages]
                {
                    const std::vector<std::string> snapshotOfMessages = messagesOf(*messages);
                    return std::ranges::any_of(snapshotOfMessages, [](const std::string &message) { return message.find(kSlowWorkloadName) != std::string::npos; });
                });
        ASSERT_TRUE(alertNamedTheWorkload) << "慢段告警没有点名被占住的作业";
        // 告警在慢段被检测到那一刻发出，而 lastCompletedWorkload 要等这一段真正收尾才写：
        // 两者之间有一个窗口（TSan 下实测告警先到、字段还是空的）。有界地等字段落地，
        // 不赌「告警与收段谁先」这条调度顺序
        EXPECT_TRUE(waitForCondition([&driver] { return driver.loop().snapshot().lastCompletedWorkload == std::string_view{kSlowWorkloadName}; })) << "快照里的最近作业字段没跟上";
    }
} // namespace AsynGyanis::Core
