// 在途正文全局预算的用例：额度语义、并发下不超发，以及超预算请求被 503 收口 预算类本身是纯原子的账本，前四个用例直接测它；最后一个用例跑真实服务器，验证
// 「正文边收边攒时就判定」这条时机：声明 100 字节正文、只发 64 字节，此刻若预算不够 会话就该收口，而不是等收齐（收齐时内存已经占住了）。
#include "Net/Http/Message/HttpMemoryBudget.h"

#include "Net/Http/Server/HttpServer.h"
#include "Net/Http/Config/HttpServerLimits.h"

#include "HttpTestSupport.h"
#include "MetricsTestSupport.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace AsynGyanis::Net
{
    namespace
    {
        using namespace HttpTestSupport;

        /**
         * @brief 预算用例用的限额：超时都设长，避免清扫协程在断言之前把连接收口掉
         * @details 三个超时统一放宽到 10 秒：本用例量的是内存预算的触发点，超时若保持默认值，
         *          空闲清扫会先一步把连接收口，断言还没跑就已经读不到那条连接了。
         * @return HttpServerLimits 只改了超时三项、其余字段取默认值的限额
         */
        HttpServerLimits makeBudgetTestLimits()
        {
            HttpServerLimits limits;
            limits.idleTimeout  = std::chrono::seconds{10};
            limits.readTimeout  = std::chrono::seconds{10};
            limits.writeTimeout = std::chrono::seconds{10};
            return limits;
        }

        /**
         * @brief 轮询读，直到累计文本里出现指定标记
         * @details 与观测性用例里的同名助手同构：读一次 → 看标记 → 到时限或对端收口就停，
         *          绝不阻塞测试线程等一个可能永远不来的字节
         * @param client 回环客户端
         * @param accumulated 输入输出：累计读到的字节
         * @param expectedText 作为「响应已到达」判据的标记文本
         * @param timeout 等待上限
         * @return true 时限内读到了标记
         */
        bool waitForTextOccurrence(const LoopbackClient &client, std::string &accumulated, const std::string_view expectedText, const std::chrono::milliseconds timeout)
        {
            const auto deadline = std::chrono::steady_clock::now() + timeout;
            while (accumulated.find(expectedText) == std::string::npos)
            {
                const ReadOutcome outcome = client.readOnce(accumulated);
                if (outcome == ReadOutcome::PeerClosed || outcome == ReadOutcome::Broken)
                {
                    break;
                }
                if (std::chrono::steady_clock::now() >= deadline)
                {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds{1});
            }
            return accumulated.find(expectedText) != std::string::npos;
        }

        /**
         * @brief 等到额度归零
         * @details 额度在「应答写完」之后由守卫归还，而客户端读到响应与守卫析构之间没有严格顺序，
         *          因此这里轮询等待而不是断言一次：等待的是「最终会归还」，不是「此刻已归还」。
         * @param budget 预算对象
         * @param timeout 等待上限
         * @return true 时限内额度归零
         */
        bool waitUntilQuotaReturned(const std::shared_ptr<HttpMemoryBudget> &budget, const std::chrono::milliseconds timeout)
        {
            const auto deadline = std::chrono::steady_clock::now() + timeout;
            while (budget->reservedByteCount() != 0)
            {
                if (std::chrono::steady_clock::now() >= deadline)
                {
                    return false;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds{1});
            }
            return true;
        }

        /**
         * @brief 轮询读，直到标记在累计文本里出现够 needed 次
         * @details keep-alive 上连着发两条请求时，「读到过一条响应」不算证据——必须数到第二条，
         *          否则第一条的响应就能让断言假绿
         * @param client 回环客户端
         * @param accumulated 输入输出：累计读到的字节
         * @param marker 数它的出现次数
         * @param needed 期望次数
         * @param timeout 等待上限
         * @return true 时限内数够了
         */
        bool waitForTextOccurrences(const LoopbackClient &client, std::string &accumulated, const std::string_view marker, const std::size_t needed,
                                    const std::chrono::milliseconds timeout)
        {
            const auto countMatches = [&accumulated, marker]
            {
                std::size_t matchCount = 0;
                for (std::size_t offset = accumulated.find(marker); offset != std::string::npos; offset = accumulated.find(marker, offset + marker.size()))
                {
                    ++matchCount;
                }
                return matchCount;
            };

            const auto deadline = std::chrono::steady_clock::now() + timeout;
            while (countMatches() < needed)
            {
                const ReadOutcome outcome = client.readOnce(accumulated);
                if (outcome == ReadOutcome::PeerClosed || outcome == ReadOutcome::Broken)
                {
                    break;
                }
                if (std::chrono::steady_clock::now() >= deadline)
                {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds{1});
            }
            return countMatches() >= needed;
        }

        /// 预算跨连接用例的正文长度：单条不超上限，两条一起就超（100 的预算放不下 90 + 90）
        constexpr std::size_t kBudgetTestBodyBytes = 90;

        /**
         * @brief 造一条带正文的 POST 请求文本
         * @param path 请求目标
         * @return std::string 请求头 + 声明长度 + 正文
         */
        std::string makeBodyRequest(const std::string &path)
        {
            std::string request = "POST " + path + " HTTP/1.1\r\nhost: test\r\ncontent-length: " + std::to_string(kBudgetTestBodyBytes) + "\r\n\r\n";
            request.append(kBudgetTestBodyBytes, 'z');
            return request;
        }
    } // namespace

    /**
     * @brief 预留累加、归还后可复用、超限预留被拒
     */
    TEST(HttpMemoryBudgetTest, ReservesAccumulatesAndReleases)
    {
        HttpMemoryBudget budget(100);

        EXPECT_TRUE(budget.tryReserve(40));
        EXPECT_TRUE(budget.tryReserve(60));
        EXPECT_EQ(budget.reservedByteCount(), 100U);
        EXPECT_EQ(budget.maximumTotalBytes(), 100U);

        // 正好用满后再要一个字节即被拒
        EXPECT_FALSE(budget.tryReserve(1));

        budget.release(60);
        EXPECT_EQ(budget.reservedByteCount(), 40U);
        // 归还出来的额度必须能被再次借出，否则预算会随流量单调收紧
        EXPECT_TRUE(budget.tryReserve(60));
        EXPECT_EQ(budget.reservedByteCount(), 100U);
    }

    /**
     * @brief 失败的预留不能占用任何额度
     */
    TEST(HttpMemoryBudgetTest, FailedReservationConsumesNoQuota)
    {
        HttpMemoryBudget budget(10);
        EXPECT_TRUE(budget.tryReserve(8));

        EXPECT_FALSE(budget.tryReserve(5));
        // 被拒之后账目必须原封不动：否则一次失败会持续吃掉额度，最终连本该放行的也拒掉
        EXPECT_EQ(budget.reservedByteCount(), 8U);
        EXPECT_TRUE(budget.tryReserve(2));
    }

    /**
     * @brief 上限为 0 表示不限流，但仍记账（可观测）
     */
    TEST(HttpMemoryBudgetTest, ZeroLimitMeansUnlimitedButStillCounts)
    {
        HttpMemoryBudget budget(0);

        EXPECT_TRUE(budget.tryReserve(1ull << 40));
        EXPECT_EQ(budget.reservedByteCount(), 1ull << 40);
        budget.release(1ull << 40);
        EXPECT_EQ(budget.reservedByteCount(), 0U);
    }

    /**
     * @brief 多线程同时预留时总量不会超过上限
     */
    TEST(HttpMemoryBudgetTest, ConcurrentReservationsNeverExceedLimit)
    {
        constexpr std::size_t kLimit = 1000;
        HttpMemoryBudget      budget(kLimit);

        std::atomic<int>         successfulReservationCount{0};
        std::vector<std::thread> reservers;
        reservers.reserve(8);
        for (int index = 0; index < 8; ++index)
        {
            reservers.emplace_back(
                    [&budget, &successfulReservationCount]()
                    {
                        // 每次只借 1 字节、借到借不动为止：竞争下若存在「先判断后写入」的裂缝，
                        // 总量就会超过上限，这条断言正是用来钉住那类竞态的
                        while (budget.tryReserve(1))
                        {
                            successfulReservationCount.fetch_add(1, std::memory_order_relaxed);
                        }
                    });
        }
        for (std::thread &reserver: reservers)
        {
            reserver.join();
        }

        EXPECT_EQ(successfulReservationCount.load(), static_cast<int>(kLimit));
        EXPECT_EQ(budget.reservedByteCount(), kLimit);
    }

    /**
     * @brief 归还多于账目时按 0 收住，预算不会被一次错账翻转成「放行一切」
     * @details 旧写法是无符号 fetch_sub：多还一点就把账目绕成天文数字，而 tryReserve 判的是
     *          「上限减当前值」——跟着回绕之后剩余额度变成巨大，限额这道防线当场失效。
     *          这条用例钉的是回绕不再发生，且上限依旧被守住
     */
    TEST(HttpMemoryBudgetTest, OverReleaseIsClampedAndKeepsTheLimit)
    {
        HttpMemoryBudget budget(100);
        ASSERT_TRUE(budget.tryReserve(10));

        budget.release(20);
        EXPECT_EQ(budget.reservedByteCount(), 0U) << "多归还把账目绕成了大数，预算已不再拒绝超限";

        EXPECT_TRUE(budget.tryReserve(100));
        EXPECT_FALSE(budget.tryReserve(1)) << "账目回绕后上限形同虚设：用满了还放行";
    }

    /**
     * @brief Reservation 把自己的额度记在预算上，缩容不动账、超限不占账、二次归还是空操作
     * @details 这一层是「不漏还、不双还」的全部机制，此前只被会话用例间接经过，没有直测
     */
    TEST(HttpMemoryBudgetTest, ReservationTracksGrowShrinkAndReleaseAll)
    {
        HttpMemoryBudget              budget(100);
        HttpMemoryBudget::Reservation reservation(&budget);
        ASSERT_TRUE(reservation.hasBudget());

        EXPECT_TRUE(reservation.growTo(40));
        EXPECT_EQ(budget.reservedByteCount(), 40U);

        // 缩到比已占的还小：空操作，账目必须一分不动（正文被截短不等于额度被归还）
        EXPECT_TRUE(reservation.growTo(10));
        EXPECT_EQ(budget.reservedByteCount(), 40U);

        // 增量超出剩余额度：整次调用不占任何额度，调用方据此收口
        EXPECT_FALSE(reservation.growTo(200));
        EXPECT_EQ(budget.reservedByteCount(), 40U);

        reservation.releaseAll();
        EXPECT_EQ(budget.reservedByteCount(), 0U);
        // 重复归还必须是空操作：守卫析构与手工归还叠加时不能把账目还成负数
        reservation.releaseAll();
        EXPECT_EQ(budget.reservedByteCount(), 0U);

        // 归零之后同一份占用还能继续按新正文长回去
        EXPECT_TRUE(reservation.growTo(100));
        EXPECT_EQ(budget.reservedByteCount(), 100U);
    }

    /**
     * @brief 移交占用时额度恰好跟着走一次
     * @details 待服务记录在容器间移动是常态：移走的一方必须交出归还责任（否则析构时二次归还），
     *          而接收方析构时要能把整份额度还回去。移动赋值还要先还掉自己原来的账
     */
    TEST(HttpMemoryBudgetTest, ReservationMoveTransfersQuotaExactlyOnce)
    {
        HttpMemoryBudget budget(100);

        HttpMemoryBudget::Reservation source(&budget);
        ASSERT_TRUE(source.growTo(30));
        HttpMemoryBudget::Reservation receiver(std::move(source));
        EXPECT_FALSE(source.hasBudget()) << "被移走的一方仍认为自己绑着预算，析构时会二次归还";
        EXPECT_EQ(budget.reservedByteCount(), 30U);

        // 赋值接收方自己先还掉在占的额度，再接管对方的
        HttpMemoryBudget::Reservation assigned(&budget);
        ASSERT_TRUE(assigned.growTo(20));
        assigned = std::move(receiver);
        EXPECT_EQ(budget.reservedByteCount(), 30U) << "移动赋值没先归还自己的账，或把对方的账丢了";

        // 接收方析构只该还一次：还完账目归零，而不是绕成负数或留下尾巴
        assigned.releaseAll();
        EXPECT_EQ(budget.reservedByteCount(), 0U);
    }

    /**
     * @brief 未绑定预算的占用一切为空操作，重新绑定会先结清旧账
     */
    TEST(HttpMemoryBudgetTest, UnboundReservationIsInertAndResetSettlesOldBudget)
    {
        HttpMemoryBudget firstBudget(100);
        HttpMemoryBudget secondBudget(100);

        HttpMemoryBudget::Reservation unbound;
        EXPECT_FALSE(unbound.hasBudget());
        EXPECT_TRUE(unbound.growTo(1000));
        unbound.releaseAll();

        HttpMemoryBudget::Reservation bound(&firstBudget);
        ASSERT_TRUE(bound.growTo(40));
        EXPECT_EQ(firstBudget.reservedByteCount(), 40U);

        // 换绑到另一份预算：旧账当场结清，新预算不会被「继承」上一段的占用
        bound.reset(&secondBudget);
        EXPECT_EQ(firstBudget.reservedByteCount(), 0U);
        EXPECT_EQ(secondBudget.reservedByteCount(), 0U);
        EXPECT_TRUE(bound.growTo(50));
        EXPECT_EQ(secondBudget.reservedByteCount(), 50U);

        // 绑到空指针表示此后不记账，但已占的额度仍要还掉
        bound.reset(nullptr);
        EXPECT_FALSE(bound.hasBudget());
        EXPECT_EQ(secondBudget.reservedByteCount(), 0U);
    }

    /**
     * @brief 正文超出全局预算的请求立即被 503 收口，且收口后额度归还
     */
    TEST(HttpMemoryBudgetTest, RejectsRequestBodyBeyondGlobalBudgetWith503)
    {
        // 预算 32 字节：请求声明 100 字节正文，只发出 64 字节，此刻就该判定超预算
        auto                     budget = std::make_shared<HttpMemoryBudget>(32);
        RunningHttpServerFixture fixture(makeBudgetTestLimits(), std::chrono::milliseconds{100}, {}, {}, HttpParserLimits{},
                                         [budget](TestHttpServer &server) { server.setMemoryBudget(budget); });
        ASSERT_TRUE(fixture.awaitRunning(kWaitTimeout)) << "服务器未在时限内进入接受循环";

        LoopbackClient client(fixture.listeningPort());
        ASSERT_TRUE(client.isValid()) << "回环连接失败";

        std::string request = "POST /hello HTTP/1.1\r\nhost: test\r\ncontent-length: 100\r\n\r\n";
        request.append(64, 'x');
        std::string receivedText;
        ASSERT_TRUE(client.sendText(request, kWaitTimeout)) << "请求未能写入";
        ASSERT_TRUE(waitForTextOccurrence(client, receivedText, "503", kWaitTimeout)) << "超预算的请求未得到 503，实际收到：" << receivedText;
        // 再等到 Retry-After 真的落地才判：状态行先于头部到齐，按「读到的文本里有没有」当场断会随调度翻脸
        ASSERT_TRUE(waitForTextOccurrence(client, receivedText, "retry-after", kWaitTimeout))
                << "超预算的 503 没带 Retry-After——全局预算用尽是本端此刻没余量，对端需要知道该等多久（h2/h3 同一出口都带）"
                << "，实际收到：" << receivedText;

        EXPECT_TRUE(waitUntilQuotaReturned(budget, kWaitTimeout)) << "连接收口后额度仍未归还，当前占用 " << budget->reservedByteCount();
    }

    /**
     * @brief 预算充裕时请求照常完成，且应答写完即归还额度
     */
    TEST(HttpMemoryBudgetTest, ServesRequestWithinBudgetAndReturnsQuota)
    {
        auto                     budget = std::make_shared<HttpMemoryBudget>(1ull << 20);
        RunningHttpServerFixture fixture(makeBudgetTestLimits(), std::chrono::milliseconds{100}, {}, {}, HttpParserLimits{},
                                         [budget](TestHttpServer &server) { server.setMemoryBudget(budget); });
        ASSERT_TRUE(fixture.awaitRunning(kWaitTimeout)) << "服务器未在时限内进入接受循环";

        LoopbackClient client(fixture.listeningPort());
        ASSERT_TRUE(client.isValid()) << "回环连接失败";

        // 带正文的请求走完正常路径（路径不存在，回 404，但正文照样被解析与记账）
        std::string request = "POST /missing HTTP/1.1\r\nhost: test\r\ncontent-length: 40\r\n\r\n";
        request.append(40, 'y');
        std::string receivedText;
        ASSERT_TRUE(client.sendText(request, kWaitTimeout)) << "请求未能写入";
        ASSERT_TRUE(waitForTextOccurrence(client, receivedText, "404", kWaitTimeout)) << "正文在预算内的请求未被正常处理，实际收到：" << receivedText;

        EXPECT_TRUE(waitUntilQuotaReturned(budget, kWaitTimeout)) << "应答写完额度仍未归还，当前占用 " << budget->reservedByteCount();
    }

    /**
     * @brief 同一条 keep-alive 连接上的第二个正文请求，不该被上一个请求的额度挡住
     * @details 这笔预算管的是「同时在途的正文总量」：额度若到应答写完都不归还，一条长连接发第二个
     *          正文就会被 503——上限会被单个连接自己吃满，与「跨连接总量」这个初衷不符
     */
    /**
     * @brief 钉住：预算的两条读数挂在进程指标出口上，并随动作变化
     * @details 此前这道闸只有 503 那一行日志：面板上看不出它是在兜住峰值还是在误杀正常流量，
     *          而它现在能从配置文件里配起来了（`server.memory_budget_bytes`），配了之后看不见
     *          就等于不敢开。取「前后差值」而不是绝对值——同名读数按 Sum 并，进程里若还有别的
     *          预算对象，绝对值就不是本对象那一份。析构后必须回到登记前的值：留下一条谁也不持有
     *          的旧读数，下一轮抓取还在报它
     */
    TEST(HttpMemoryBudgetTest, PublishesReservedBytesAndRejectionsToTheRegistry)
    {
        using AsynGyanis::TestSupport::hasRegistrySample;
        using AsynGyanis::TestSupport::registryValue;

        constexpr std::string_view kReservedName  = "asyn_http_inflight_body_bytes";
        constexpr std::string_view kRejectedName  = "asyn_http_memory_budget_rejections_total";
        const std::uint64_t        reservedBefore = registryValue(kReservedName);
        const std::uint64_t        rejectedBefore = registryValue(kRejectedName);

        {
            HttpMemoryBudget budget(10); // tryReserve 会改账，不能是 const
            ASSERT_TRUE(hasRegistrySample(kReservedName)) << "登记动作没发生：预算建好了却没人导出它";
            ASSERT_TRUE(hasRegistrySample(kRejectedName));

            ASSERT_TRUE(budget.tryReserve(4));
            EXPECT_EQ(registryValue(kReservedName) - reservedBefore, 4U) << "当前占用没跟着预留走";

            ASSERT_FALSE(budget.tryReserve(100));
            EXPECT_EQ(registryValue(kRejectedName) - rejectedBefore, 1U) << "拒了一次而计数没动：这道闸在面板上是哑的";
            ASSERT_FALSE(budget.tryReserve(100));
            EXPECT_EQ(registryValue(kRejectedName) - rejectedBefore, 2U) << "两次拒绝只记了一次";
        }

        EXPECT_EQ(registryValue(kReservedName), reservedBefore) << "预算对象已析构，占用读数却还挂在导出里";
        EXPECT_EQ(registryValue(kRejectedName), rejectedBefore) << "预算对象已析构，拒绝计数却还挂在导出里";
    }

    TEST(HttpMemoryBudgetTest, ReturnsQuotaBetweenKeepAliveRequestsOnOneConnection)
    {
        // 预算 100：装得下一条 90 字节的正文，装不下两条同时在场
        auto budget = std::make_shared<HttpMemoryBudget>(100);

        HttpParserLimits parserLimits;
        parserLimits.maximumBodySize = 1024; // 让全局预算成为唯一的约束，而不是单请求正文上限

        RunningHttpServerFixture fixture(
                makeBudgetTestLimits(), std::chrono::milliseconds{100}, SlowRouteOptions{},
                [](Router &router, Core::EventLoop &loop) { registerBodyHoldingRoute(router, loop, nullptr, std::chrono::milliseconds{1}); }, parserLimits,
                [budget](TestHttpServer &server) { server.setMemoryBudget(budget); });
        ASSERT_TRUE(fixture.awaitRunning(kWaitTimeout)) << "服务器未在时限内进入接受循环";

        LoopbackClient client(fixture.listeningPort());
        ASSERT_TRUE(client.isValid()) << "回环连接失败";

        std::string receivedText;
        ASSERT_TRUE(client.sendText(makeBodyRequest(std::string{kBodyHoldingRoutePath}), kWaitTimeout)) << "第一条请求未能写入";
        ASSERT_TRUE(waitForTextOccurrences(client, receivedText, kBodyHoldingResponseBody, 1, kWaitTimeout)) << "第一条请求没拿到正常响应，实际收到：" << receivedText;
        ASSERT_TRUE(waitUntilQuotaReturned(budget, kWaitTimeout)) << "第一条应答已写完，额度却仍占着 " << budget->reservedByteCount() << " 字节";

        // 同一条连接上再发一条同量正文：额度归还过就该照常通过，而不是被判超预算
        ASSERT_TRUE(client.sendText(makeBodyRequest(std::string{kBodyHoldingRoutePath}), kWaitTimeout)) << "第二条请求未能写入（连接被提前收口？）";
        ASSERT_TRUE(waitForTextOccurrences(client, receivedText, kBodyHoldingResponseBody, 2, kWaitTimeout))
                << "同一条连接上的第二条正文请求没拿到正常响应，实际收到：" << receivedText;
        EXPECT_EQ(receivedText.find("503"), std::string::npos) << "先后进行的两个请求被算成同时在场，第二条被误判超预算：" << receivedText;
    }

    /**
     * @brief 一条连接正占着额度时，另一条连接的正文超出的那部分要按 503 收口
     * @details 这是这笔预算存在的全部理由——多条连接各压一份正文时总占用要有上限。若判定按连接各算一份，
     *          第二条连接照样能塞满自己的正文，全局上限等于没有
     */
    TEST(HttpMemoryBudgetTest, RejectsSecondConnectionBodyWhileFirstIsStillHeld)
    {
        auto              budget = std::make_shared<HttpMemoryBudget>(100);
        std::atomic<bool> isFirstHandlerRunning{false};

        HttpParserLimits parserLimits;
        parserLimits.maximumBodySize = 1024;

        RunningHttpServerFixture fixture(
                makeBudgetTestLimits(), std::chrono::milliseconds{100}, SlowRouteOptions{},
                [&isFirstHandlerRunning](Router &router, Core::EventLoop &loop)
                {
                    // 400 毫秒的按住窗口：足够第二条连接发完正文并拿到判定
                    registerBodyHoldingRoute(router, loop, &isFirstHandlerRunning, std::chrono::milliseconds{400});
                },
                parserLimits, [budget](TestHttpServer &server) { server.setMemoryBudget(budget); });
        ASSERT_TRUE(fixture.awaitRunning(kWaitTimeout)) << "服务器未在时限内进入接受循环";

        LoopbackClient holdingClient(fixture.listeningPort());
        ASSERT_TRUE(holdingClient.isValid()) << "第一条回环连接失败";
        ASSERT_TRUE(holdingClient.sendText(makeBodyRequest(std::string{kBodyHoldingRoutePath}), kWaitTimeout)) << "第一条请求未能写入";

        ASSERT_TRUE(waitForCondition([&isFirstHandlerRunning] { return isFirstHandlerRunning.load(std::memory_order_acquire); }, kWaitTimeout))
                << "第一条请求没进处理器，额度根本没被占住";
        EXPECT_GE(budget->reservedByteCount(), kBudgetTestBodyBytes) << "处理器还在跑时额度就该占着，实际占用 " << budget->reservedByteCount() << " 字节";

        LoopbackClient secondClient(fixture.listeningPort());
        ASSERT_TRUE(secondClient.isValid()) << "第二条回环连接失败";
        ASSERT_TRUE(secondClient.sendText(makeBodyRequest(std::string{kBodyHoldingRoutePath}), kWaitTimeout)) << "第二条请求未能写入";

        std::string secondText;
        ASSERT_TRUE(waitForTextOccurrence(secondClient, secondText, "503", kWaitTimeout))
                << "两条连接各压 90 字节、预算只有 100，第二条却没被按 503 收口，实际收到：" << secondText;

        // 第一条照常做完：它占的额度是先前记下的，不受第二条被拒的影响
        std::string holdingText;
        ASSERT_TRUE(waitForTextOccurrence(holdingClient, holdingText, kBodyHoldingResponseBody, kWaitTimeout)) << "占着额度的那条请求没能做完，实际收到：" << holdingText;
        EXPECT_TRUE(waitUntilQuotaReturned(budget, kWaitTimeout)) << "全部请求收口后额度仍未归还，当前占用 " << budget->reservedByteCount();
    }

    /**
     * @brief 钉住：分块正文按「解码后字节数」占用全局预算，而不是按线上字节数
     * @details 这份预算管的是「同时在途的正文总量」，要防的是内存被占爆，记账对象只能是留在内存里的
     *          解码后字节。按线上字节数记会让「小块多帧」的合法上传被 framing 顶出预算（可用性问题）；
     *          完全不记则解码量可以远超预算（防线失效）。此前这条预算路径只用 content-length 形状走过，
     *          两个方向都没有证据。
     */
    TEST(HttpMemoryBudgetTest, ChargesChunkedBodyByDecodedBytesNotWireBytes)
    {
        // 预算 64 字节：8 个 8 字节块（解码 64、线上 104）要放行，9 个块（解码 72）要按 503 收口
        auto budget = std::make_shared<HttpMemoryBudget>(64);

        HttpParserLimits parserLimits;
        parserLimits.maximumBodySize = 1024; // 让全局预算成为唯一的约束，而不是单请求正文上限

        RunningHttpServerFixture fixture(makeBudgetTestLimits(), std::chrono::milliseconds{100}, {}, {}, parserLimits,
                                         [budget](TestHttpServer &server) { server.setMemoryBudget(budget); });
        ASSERT_TRUE(fixture.awaitRunning(kWaitTimeout)) << "服务器未在时限内进入接受循环";

        // 每一块线上占 13 字节（长度行 + CRLF + 8 字节数据），解码后只留 8 字节
        const auto makeChunkedUpload = [](const std::size_t blockCount)
        {
            std::string request = "POST /missing HTTP/1.1\r\nhost: test\r\ntransfer-encoding: chunked\r\n\r\n";
            for (std::size_t index = 0; index < blockCount; ++index)
            {
                request += "8\r\nzzzzzzzz\r\n";
            }
            request += "0\r\n\r\n";
            return request;
        };

        {
            const LoopbackClient withinBudget(fixture.listeningPort());
            ASSERT_TRUE(withinBudget.isValid()) << "回环连接失败";
            ASSERT_TRUE(withinBudget.sendText(makeChunkedUpload(8), kWaitTimeout)) << "解码 64 字节的分块上传没能写入";
            std::string acceptedText;
            ASSERT_TRUE(waitForTextOccurrence(withinBudget, acceptedText, "404", kWaitTimeout))
                    << "解码后恰好等于预算的分块上传被误拒（按线上 104 字节记账就会这样），实际收到：" << acceptedText;
            EXPECT_TRUE(waitUntilQuotaReturned(budget, kWaitTimeout)) << "请求收口后额度仍未归还，当前占用 " << budget->reservedByteCount();
        }

        const LoopbackClient overBudget(fixture.listeningPort());
        ASSERT_TRUE(overBudget.isValid()) << "回环连接失败";
        ASSERT_TRUE(overBudget.sendText(makeChunkedUpload(9), kWaitTimeout)) << "解码 72 字节的分块上传没能写入";
        std::string rejectedText;
        ASSERT_TRUE(waitForTextOccurrence(overBudget, rejectedText, "503", kWaitTimeout)) << "解码后超出预算的分块上传没被按 503 收口，防线等于没有，实际收到：" << rejectedText;
        EXPECT_TRUE(waitUntilQuotaReturned(budget, kWaitTimeout)) << "被拒请求收口后额度仍未归还，当前占用 " << budget->reservedByteCount();
    }
    /**
     * @brief 钉住：h1 的流式路由照样进「在途正文预算」这本账，与 h2/h3 的流式分支相反
     * @details 同一个 `memory_budget_bytes` 在三条通道上不是同一种强度，这条差别得有读数：
     *          h2/h3 的 `absorb`/`addRequestBody` 在流式那条分支里提前返回，从不碰 `growTo()`
     *          （钉在 `Http2CleartextSession.StreamingRouteKeepsItsBytesOffTheInflightBodyLedger`，
     *          读数为 0）；h1 的预留发生在共享的 keep-alive 循环里，按
     *          `residentBodyBytes = max(解析器暂存, 请求对象正文)` 记，而这一步跑在派发之前——
     *          那时会话还不知道这条请求会不会命中流式路由，所以流式与否对 h1 的账没有影响。
     *          实测数：四块各 8 字节的分块上传（共 32 字节），首批正文握在业务手里时从处理器
     *          内部采样，账上是 32。
     * @note 差别不是漏账而是结构：h2/h3 在派发之后预留就回不出 503 了，h1 必须在派发前预留，
     *       否则内存已经占住。口径写进 `HttpMemoryBudget` 的类注释与 `memoryBudgetBytes` 的键文档。
     */
    TEST(HttpMemoryBudgetTest, ChargesStreamingIntakeOnTheLedgerBeforeDispatch)
    {
        auto                     budget = std::make_shared<HttpMemoryBudget>(64U * 1024U);
        std::atomic<bool>        hasSampled{false};
        std::atomic<std::size_t> reservedAtSample{0U};

        HttpParserLimits parserLimits;
        parserLimits.maximumBodySize = 1024;

        RunningHttpServerFixture fixture(
                makeBudgetTestLimits(), std::chrono::milliseconds{100}, {},
                [&hasSampled, &reservedAtSample, budget](Router &router, Core::EventLoop &)
                {
                    router.postStreaming("/upload",
                                         [&hasSampled, &reservedAtSample, budget](HttpRequest &request, HttpResponse &response) -> Core::Task<>
                                         {
                                             HttpRequestBody *const stream = request.bodyStream();
                                             if (stream == nullptr)
                                             {
                                                 response.setBody("no-stream");
                                                 co_return;
                                             }
                                             std::size_t totalByteCount = 0;
                                             bool        isFirstBatch   = true;
                                             while (co_await stream->readNext())
                                             {
                                                 if (isFirstBatch)
                                                 {
                                                     reservedAtSample.store(budget->reservedByteCount(), std::memory_order_release);
                                                     hasSampled.store(true, std::memory_order_release);
                                                     isFirstBatch = false;
                                                 }
                                                 totalByteCount += stream->chunk().size();
                                             }
                                             response.setBody("got=" + std::to_string(totalByteCount));
                                             co_return;
                                         });
                },
                parserLimits, [budget](TestHttpServer &server) { server.setMemoryBudget(budget); });
        ASSERT_TRUE(fixture.awaitRunning(kWaitTimeout)) << "服务器未在时限内进入接受循环";

        std::string request = "POST /upload HTTP/1.1\r\nhost: test\r\ntransfer-encoding: chunked\r\n\r\n";
        for (std::size_t index = 0; index < 4U; ++index)
        {
            request += "8\r\nzzzzzzzz\r\n";
        }
        request += "0\r\n\r\n";

        const LoopbackClient client(fixture.listeningPort());
        ASSERT_TRUE(client.isValid()) << "回环连接失败";
        ASSERT_TRUE(client.sendText(request, kWaitTimeout)) << "分块上传没能写入";
        std::string responseText;
        ASSERT_TRUE(waitForTextOccurrence(client, responseText, "got=32", kWaitTimeout)) << "流式上传没有收到完整应答：" << responseText;

        ASSERT_TRUE(hasSampled.load(std::memory_order_acquire)) << "处理器没走到采样那一步，这条读数等于没测";
        // 实测数 32 = 四块各 8 字节全部到达；这一格判的是「h1 有没有把流式请求的正文记进账」
        EXPECT_EQ(reservedAtSample.load(std::memory_order_acquire), 32U) << "h1 的账要覆盖流式路由：预留发生在派发之前，那时还判不出流式与否";
        EXPECT_TRUE(waitUntilQuotaReturned(budget, kWaitTimeout)) << "收口后额度未归还，当前占用 " << budget->reservedByteCount();
    }
} // namespace AsynGyanis::Net
