// LogThrottle 单元测试：首条即时放行、窗口内只压条数、下一窗口带出被压计数、零间隔退回不压、
// 多线程抢同一拍只放行一条、每个调用点各一份状态；
// 以及 LogThrottleRegistry 的按 key 分档、计数互不串、上界与最久未触碰淘汰

#include "Base/Log/LogThrottle.h"

#include <gtest/gtest.h>

#include <atomic>
#include <barrier>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

namespace AsynGyanis::Base
{
    namespace
    {
        using namespace std::chrono_literals;

        /// 一个「肯定跨不过去」的窗口：用它测压制的稳态，用例本身不必等待
        constexpr auto kHugeInterval = 3600s;

        /// 一个「一次睡眠肯定跨得过去」的窗口：用它测窗口到期，睡眠只保证下界因此不会误判
        constexpr auto kShortInterval = 250ms;

        /// 跨过 kShortInterval 所需的睡眠：只保证下界，故窗口到期一侧的判定是确定的
        constexpr auto kWindowSleep = 400ms;

        /// 抢同一拍的线程数（供「同一瞬到齐」那条用例用）
        constexpr std::size_t kRacingThreadCount = 8U;

        /// 高频压一遍时每个线程按压的次数
        constexpr std::size_t kHammerAttemptsPerThread = 500U;

        /**
         * @brief 连按 n 次 acquire，回报其中放行了几条
         * @param throttle 待探测的闸门
         * @param attemptCount 按压次数
         * @return 放行的条数
         */
        std::size_t pressTimes(LogThrottle &throttle, const std::size_t attemptCount)
        {
            std::size_t passedCount = 0U;
            for (std::size_t attemptIndex = 0; attemptIndex < attemptCount; ++attemptIndex)
            {
                passedCount += throttle.acquire() ? 1U : 0U;
            }
            return passedCount;
        }

        /**
         * @brief 一个只用自身那份闸门、只回报是否放行的调用点
         * @return 本次是否放行
         * @details 宏展开在函数体内，因此那份函数局部 static 只属于本调用点；间隔在这里定死，
         *          为的是让「跨调用点共用状态」这一缺陷只能靠两个调用点各按一次来暴露
         */
        bool pressFirstCallSite()
        {
            return ASYN_LOG_THROTTLED(kHugeInterval).acquire();
        }

        /// 与上一份互不相干的第二个调用点
        /// @return 本次是否放行
        bool pressSecondCallSite()
        {
            return ASYN_LOG_THROTTLED(kHugeInterval).acquire();
        }

        /**
         * @brief 第三个调用点：专测「状态跨调用留存」，不与上面两处共享窗口
         * @return 本次是否放行；状态若被跨调用点共用，这里会错误地读到 false
         */
        bool pressThirdCallSite()
        {
            return ASYN_LOG_THROTTLED(kHugeInterval).acquire();
        }

        /**
         * @brief 一次调用点读到的两样东西：是否放行，以及放行时交出的被压条数
         * @details 由第四个调用点一次性组装：同一个宏展开既给出放行结论、又给出这一档累计压掉的条数。
         *          两者必须来自同一份调用点局部的静态状态，否则计数会串到别的调用点上。
         */
        struct CallSiteOutcome
        {
            bool          passed{false};    ///< 本次是否放行
            std::uint64_t droppedCount{0U}; ///< 上一段被压掉的条数
        };

        /**
         * @brief 第四个调用点：带间隔，专测宏这一侧能不能读出计数
         * @return 是否放行与被压条数；本次不放行时条数按 0 交回
         */
        CallSiteOutcome pressFourthCallSite()
        {
            auto      &throttle = ASYN_LOG_THROTTLED(kShortInterval);
            const bool passed   = throttle.acquire();
            return CallSiteOutcome{passed, passed ? throttle.droppedCount() : 0U};
        }
    } // namespace

    TEST(LogThrottle, PassesTheFirstHitWithoutWaitingForTheWindow)
    {
        LogThrottle throttle(kHugeInterval);

        // 首条必须当场出去：运维要看得见「有人在打这个端口」的第一起，而不是等一整个窗口
        EXPECT_TRUE(throttle.acquire());
        EXPECT_EQ(throttle.droppedCount(), 0U) << "刚建好的闸门还没有压过任何一条";
    }

    TEST(LogThrottle, SuppressesEverythingInsideTheWindow)
    {
        LogThrottle throttle(kHugeInterval);
        ASSERT_TRUE(throttle.acquire());

        // 被压掉的条数只在放行那一刻才交出去，所以窗口内读它是 0
        EXPECT_EQ(pressTimes(throttle, 64U), 0U) << "窗口内还在放行：压制没有生效";
        EXPECT_EQ(throttle.droppedCount(), 0U);
    }

    TEST(LogThrottle, FoldsTheSuppressedCountIntoTheNextWindow)
    {
        LogThrottle throttle(kShortInterval);
        ASSERT_TRUE(throttle.acquire());
        static_cast<void>(pressTimes(throttle, 7U));

        std::this_thread::sleep_for(kWindowSleep);
        EXPECT_TRUE(throttle.acquire()) << "窗口到期后仍不放行：闸门会把这条告警永久吞掉";
        EXPECT_EQ(throttle.droppedCount(), 7U) << "放行那条没有带上被压掉的条数：量级信息丢了";
    }

    TEST(LogThrottle, CountsEachWindowSeparatelyRatherThanAccumulating)
    {
        LogThrottle throttle(kShortInterval);
        ASSERT_TRUE(throttle.acquire());
        static_cast<void>(pressTimes(throttle, 9U));
        std::this_thread::sleep_for(kWindowSleep);
        ASSERT_TRUE(throttle.acquire());
        ASSERT_EQ(throttle.droppedCount(), 9U);

        static_cast<void>(pressTimes(throttle, 2U));
        std::this_thread::sleep_for(kWindowSleep);
        ASSERT_TRUE(throttle.acquire());
        // 报的是「上一段压掉多少」，不是自开闸以来的总数：运维据此判断的是当下这一段的频率
        EXPECT_EQ(throttle.droppedCount(), 2U) << "计数在累加：读出来的频率会越看越大";
    }

    TEST(LogThrottle, KeepsThePreviousCountWhileTheCurrentWindowIsStillSuppressed)
    {
        LogThrottle throttle(kShortInterval);
        ASSERT_TRUE(throttle.acquire());
        static_cast<void>(pressTimes(throttle, 5U));
        std::this_thread::sleep_for(kWindowSleep);
        ASSERT_TRUE(throttle.acquire());
        ASSERT_EQ(throttle.droppedCount(), 5U);

        // 下一次放行之前，被压掉的条数不该改动已经交出去的那个读数
        static_cast<void>(pressTimes(throttle, 4U));
        EXPECT_EQ(throttle.droppedCount(), 5U) << "压制分支改写了已交出的读数：那条正在写的日志会跟着变";
    }

    TEST(LogThrottle, TreatsNonPositiveIntervalAsNoSuppression)
    {
        LogThrottle zeroInterval(std::chrono::milliseconds{0});
        EXPECT_EQ(pressTimes(zeroInterval, 16U), 16U) << "间隔为 0 时仍在压制：这条路径等于被关掉了";
        EXPECT_EQ(zeroInterval.droppedCount(), 0U);

        LogThrottle negativeInterval(std::chrono::milliseconds{-5});
        EXPECT_EQ(pressTimes(negativeInterval, 16U), 16U) << "间隔为负时仍在压制";
    }

    /**
     * @brief 多条线程抢同一拍时只放行一条，且高频并发下窗口照旧推进
     * @details 这条钉的是「窗口会推进」与「至少放行一条」两端——把窗口起点写成常量（永不推进）会放行
     *          4000 条，把判定反过来会一条都不放。它钉不住 CAS 本身：把
     *          `compare_exchange_strong` 换成「先 load 判断、再 store 立窗口」，本机 10 次 × 20 轮 ×
     *          8 线程一次都没撞上过（load→store 之间只有几纳秒，而线程放开彼此的间隔是它的百倍量级）。
     *          那条改动留在实现里是为了语义精确，不当作可测判据写在这里——写一条测不出来的断言，比不写更容易骗人。
     */
    TEST(LogThrottle, HandsTheWindowToExactlyOneThreadWhenTheyRace)
    {
        // 起跑线用 std::barrier：八条线程在栅栏上转够圈才一起放开，去 acquire 的那一瞬彼此只差几十纳秒。
        // 各线程自己跑、由主线程 notify 放开的写法测不出并发（唤醒本身被内核串行化），实测过
        constexpr std::size_t kRoundCount = 20U;
        for (std::size_t roundIndex = 0; roundIndex < kRoundCount; ++roundIndex)
        {
            LogThrottle              throttle(kHugeInterval);
            std::atomic<std::size_t> passedCount{0U};
            std::barrier             goLine{static_cast<int>(kRacingThreadCount)};
            std::vector<std::thread> threads;
            threads.reserve(kRacingThreadCount);
            for (std::size_t threadIndex = 0; threadIndex < kRacingThreadCount; ++threadIndex)
            {
                threads.emplace_back(
                        [&throttle, &passedCount, &goLine]
                        {
                            goLine.arrive_and_wait();
                            passedCount.fetch_add(throttle.acquire() ? 1U : 0U, std::memory_order_relaxed);
                        });
            }
            for (std::thread &thread: threads)
            {
                thread.join();
            }

            // 一轮里只可能放行一条：首条必过，其余七条撞在同一个窗口里
            EXPECT_EQ(passedCount.load(), 1U) << "第 " << roundIndex << " 轮同一拍放行/吞掉了多条";
        }

        // 再压一遍多线程高频调用：这一段的目的是让窗口推进与计数在并发下不丢、不死锁
        // （也是这份实现在 Linux TSan 作业上会被看着跑的一段）
        LogThrottle              hammeredThrottle(kHugeInterval);
        std::atomic<std::size_t> hammeredPassedCount{0U};
        std::vector<std::thread> hammerThreads;
        hammerThreads.reserve(kRacingThreadCount);
        for (std::size_t threadIndex = 0; threadIndex < kRacingThreadCount; ++threadIndex)
        {
            hammerThreads.emplace_back([&hammeredThrottle, &hammeredPassedCount]
                                       { hammeredPassedCount.fetch_add(pressTimes(hammeredThrottle, kHammerAttemptsPerThread), std::memory_order_relaxed); });
        }
        for (std::thread &thread: hammerThreads)
        {
            thread.join();
        }
        EXPECT_EQ(hammeredPassedCount.load(), 1U) << "多线程高频调用下窗口没有推进，或者一条都没放行";
    }

    TEST(LogThrottle, GivesEachCallSiteItsOwnWindow)
    {
        // 两处都在压制的稳态里：第二个调用点若与第一个共用状态，就会被误压掉
        EXPECT_TRUE(pressFirstCallSite());
        EXPECT_TRUE(pressSecondCallSite()) << "两个调用点共用了一份窗口：A 点的洪水把 B 点也压掉了";
        EXPECT_FALSE(pressFirstCallSite());
        EXPECT_FALSE(pressSecondCallSite());
    }

    TEST(LogThrottle, KeepsItsWindowStateAcrossCalls)
    {
        EXPECT_TRUE(pressThirdCallSite());
        EXPECT_FALSE(pressThirdCallSite()) << "宏每次展开都新建闸门：那等于一条都不压";
    }

    TEST(LogThrottle, ReportsTheSuppressedCountThroughTheMacroCallSite)
    {
        ASSERT_TRUE(pressFourthCallSite().passed);
        for (std::size_t attemptIndex = 0; attemptIndex < 3U; ++attemptIndex)
        {
            EXPECT_FALSE(pressFourthCallSite().passed);
        }
        std::this_thread::sleep_for(kWindowSleep);
        const CallSiteOutcome outcome = pressFourthCallSite();
        EXPECT_TRUE(outcome.passed);
        EXPECT_EQ(outcome.droppedCount, 3U) << "宏这一侧读不到被压掉的条数：放行的那条日志带不出量级";
    }

    // ============================================================================
    // 按 key 分档的那份表
    // ============================================================================

    TEST(LogThrottleRegistry, GivesEachKeyItsOwnWindowAtOneCallSite)
    {
        // 同一个调用点、两个 key：第二个 key 若与第一个共用窗口，就被误压掉——那正是调用点闸门给不了的形状
        EXPECT_TRUE(LogThrottleRegistry::instance().acquire("per-key-first", kHugeInterval).isPassed);
        EXPECT_FALSE(LogThrottleRegistry::instance().acquire("per-key-first", kHugeInterval).isPassed);
        EXPECT_TRUE(LogThrottleRegistry::instance().acquire("per-key-second", kHugeInterval).isPassed) << "按 key 分档没分：另一个 key 的洪水把这个 key 也压掉了";
    }

    TEST(LogThrottleRegistry, ReportsTheSuppressedCountPerKeyThroughTheMacro)
    {
        ASSERT_TRUE(ASYN_LOG_THROTTLED_KEYED("macro-counted", kShortInterval).isPassed);
        for (std::size_t attemptIndex = 0; attemptIndex < 3U; ++attemptIndex)
        {
            EXPECT_FALSE(ASYN_LOG_THROTTLED_KEYED("macro-counted", kShortInterval).isPassed);
        }
        std::this_thread::sleep_for(kWindowSleep);
        const LogThrottleDecision decision = ASYN_LOG_THROTTLED_KEYED("macro-counted", kShortInterval);
        EXPECT_TRUE(decision.isPassed);
        // 计数只归这个 key：另一条被压掉的「别家」条数不该混进来
        EXPECT_EQ(decision.droppedCount, 3U) << "按 key 放行时带不出这一段的量级";
    }

    TEST(LogThrottleRegistry, KeepsDifferentKeysCountsApart)
    {
        ASSERT_TRUE(LogThrottleRegistry::instance().acquire("counted-a", kShortInterval).isPassed);
        static_cast<void>(LogThrottleRegistry::instance().acquire("counted-a", kShortInterval));
        // b 的首条放行时，a 已经压掉一条：那份计数不能跟着过来
        const LogThrottleDecision firstB = LogThrottleRegistry::instance().acquire("counted-b", kShortInterval);
        EXPECT_TRUE(firstB.isPassed);
        EXPECT_EQ(firstB.droppedCount, 0U) << "新 key 的放行条带上了别的 key 被压掉的条数";
    }

    TEST(LogThrottleRegistry, TreatsNonPositiveIntervalAsNoSuppressionPerKey)
    {
        for (std::size_t attemptIndex = 0; attemptIndex < 4U; ++attemptIndex)
        {
            EXPECT_TRUE(LogThrottleRegistry::instance().acquire("zero-interval", std::chrono::milliseconds{0}).isPassed) << "该 key 被压掉了：非正间隔应按「不压」处理";
        }

        // 非正间隔不建目：否则这些 key 会挤占上界，把真正需要压的键淘汰掉
        const std::size_t keysBeforeZeroInterval = LogThrottleRegistry::instance().trackedKeyCount();
        EXPECT_TRUE(LogThrottleRegistry::instance().acquire("zero-interval-fast-path", std::chrono::milliseconds{0}).isPassed);
        EXPECT_EQ(LogThrottleRegistry::instance().trackedKeyCount(), keysBeforeZeroInterval) << "非正间隔不该在表里留条目";
    }

    TEST(LogThrottleRegistry, KeepsTheIntervalFromTheFirstEntryForAKey)
    {
        // 类注释写着「同一 key 的窗口以第一次建目时传入的 interval 为准」，此前没有任何一条判据读它。
        // 形状取「先宽后窄」：窗口按窄的那个走的话第二次就会放行，用例立刻红
        LogThrottleRegistry &registry = LogThrottleRegistry::instance();
        const std::string    key      = "first-interval-wins";
        EXPECT_TRUE(registry.acquire(key, kHugeInterval).isPassed) << "建目那一次应当放行";
        EXPECT_FALSE(registry.acquire(key, std::chrono::milliseconds{1}).isPassed) << "窗口被第二次传入的窄间隔改写了：同 key 应以建目时的 interval 为准";
    }

    TEST(LogThrottleRegistry, BoundsTheTableAndEvictsTheLeastRecentlyTouchedKey)
    {
        LogThrottleRegistry  &registry = LogThrottleRegistry::instance();
        constexpr std::size_t kBound   = LogThrottleRegistry::kMaximumTrackedKeys;
        ASSERT_GT(kBound, 2U) << "上界太小则淘汰次序测不出来";

        for (std::size_t keyIndex = 0; keyIndex < kBound; ++keyIndex)
        {
            EXPECT_TRUE(registry.acquire("evict-" + std::to_string(keyIndex), kHugeInterval).isPassed);
        }
        EXPECT_EQ(registry.trackedKeyCount(), kBound) << "表里的条数没有停在上界：key 由对端驱动时这就是一个内存增长点";

        // 把最老的那条（evict-0）重新碰一下，它就不该再是淘汰候选；候选落到 evict-1
        EXPECT_FALSE(registry.acquire("evict-0", kHugeInterval).isPassed);
        EXPECT_TRUE(registry.acquire("evict-overbook", kHugeInterval).isPassed);
        EXPECT_EQ(registry.trackedKeyCount(), kBound) << "到界之后还在长";

        // 被淘掉的那条窗口随之作废：它回来时以「新 key」身份放行一次
        EXPECT_TRUE(registry.acquire("evict-1", kHugeInterval).isPassed) << "淘汰没有把窗口一起丢掉：内存封了顶却仍然压着";
        // 活下来的那条仍在压制稳态里，说明淘汰挑的是最久未触碰的那头
        EXPECT_FALSE(registry.acquire("evict-0", kHugeInterval).isPassed) << "淘汰挑错了方向：刚碰过的 key 被踢，没人碰的留下了";
    }

    TEST(LogThrottleRegistry, HandsTheWindowToOneThreadPerKeyWhenTheyRace)
    {
        constexpr std::size_t    kRacerCount = 8U;
        std::barrier             releaseAll{kRacerCount};
        std::vector<std::thread> racers;
        racers.reserve(kRacerCount);
        std::atomic<std::size_t> passedCount{0U};
        for (std::size_t racerIndex = 0; racerIndex < kRacerCount; ++racerIndex)
        {
            racers.emplace_back(
                    [&registry = LogThrottleRegistry::instance(), &releaseAll, &passedCount]
                    {
                        static_cast<void>(releaseAll.arrive_and_wait());
                        passedCount.fetch_add(registry.acquire("raced-key", kHugeInterval).isPassed ? 1U : 0U, std::memory_order_relaxed);
                    });
        }
        for (std::thread &racer: racers)
        {
            racer.join();
        }
        // 一个 key 的第一条必然放行，其余七条都落在压制窗口里
        EXPECT_EQ(passedCount.load(std::memory_order_relaxed), 1U) << "同一个 key 被多份窗口放行，或者表里的状态被写坏了";
    }

} // namespace AsynGyanis::Base
