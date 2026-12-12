/**
 * @file AsyncExecutor.h
 * @brief 阻塞任务执行器 —— 把不该占住事件循环线程的活挪到工作线程上跑
 * @author Gyanis
 * @date 2026-09-12
 * @version 1.0.0
 * @copyright Copyright (c) . All rights reserved.
 *
 * @details 两类活都要挪出去：阻塞式接口（sqlite3 / libmysqlclient 这类驱动）与 CPU 密集的整块运算
 *          （响应压缩就是一次压完整块正文）。事件循环线程一旦被占住，同一线程上所有连接的可读可写事件、
 *          定时器与已就绪协程都会一起停摆。本类提供「固定线程数的工作线程 + 任务队列」，完成后统一走
 *          Scheduler::scheduleRemote() 把协程恢复投回调用方指定的 EventLoop，因此调用方对线程的假设
 *          不会被工作线程破坏。
 * @note 析构时队列中已接收的任务会先跑完再退出：直接丢弃会让等待结果的协程永远挂起。
 *       本对象必须比所有借用它的协程活得久。
 * @note 完成动作是在工作线程的任务体内投回 `completionLoop` 的，因此按「先析构本执行器、
 *       再析构它要恢复的那些循环」的顺序拆资源就不会碰已释放的循环——析构返回时所有投递都已发生完。
 *       反过来（先拆循环再析构执行器）是在解引用一个已销毁的 EventLoop。
 * @warning 调用方可以在任务完成前销毁 Task（等待体会作废那次恢复），但不能在恢复动作
 *          已经投递给事件循环之后再销毁：那一刻句柄已离开共享状态，作废不再生效，循环会 resume
 *          一块已释放的帧。判据是「投递是否已发生」，而调用方无从得知，因此实践上的约束是
 *          驱动协程帧必须活到恢复被处理完（测试里交给 EventLoopThread::parkDriver 保管）。
 */
#pragma once

#include "AsynGyanisExport.h"

#include "Base/Exception/LogicException.h"
#include "Core/Coroutine/Task.h"
#include "Core/EventLoop/EventLoop.h"
#include "Core/Metrics/ProcessMetricsRegistry.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <coroutine>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <source_location>
#include <stop_token>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace AsynGyanis::Core
{
    /**
     * @brief 执行器排队已满（过载）——与「调用方把生命周期用错了」那一类分开
     * @details 为什么要单列一种：若与「执行器已停止」共用 Base::LogicException，调用方的
     *          处置会混在一起（过载该降并发或退避，停机该查生命周期）。HTTP 侧要靠它把过载回成
     *          503 + Retry-After 而不是 500——「客户端看到的现象」与「服务端的原因」得对上，
     *          而原因必须写在异常类型上，只写在文案里就没人能程序化地认出来。
     * @note 基类保持 Base::LogicException 是刻意的：既有 catch 侧（含本层用例）靠它接住，换基类会
     *       静默改掉所有 catching 的形状。它也不属于任何重试逻辑捕获的那一族（Database 侧的重试族
     *       是 QueryExecutionException 一线），因此不会有人拿它去重试一条注定被拒的任务——
     *       与 TransactionTimeoutException 刻意不做查询执行异常子类是同一条判据
     */
    class ASYN_CORE_API ExecutorSaturatedException : public Base::LogicException
    {
    public:
        /**
         * @brief 构造过载异常
         * @param message 中文原因，要点名「排队已满」与那道上限（运维据此决定是降并发还是改非阻塞路径）
         * @param sourceLocation 异常抛出位置，默认取调用点
         */
        explicit ExecutorSaturatedException(const std::string &message, const std::source_location &sourceLocation = std::source_location::current());
    };

    /**
     * @brief 这条异常指针指的是不是「执行器排队已满」
     * @details 三条 HTTP 通道手上只有 `std::exception_ptr`（业务链抛出的原样暂存在协程帧里），
     *          要认类型只能就地重抛一次；这条路只在失败分支上走，不在每请求热路径上
     * @param exception 待判的异常指针；空指针按「不是过载」处理
     * @return true 是 @c ExecutorSaturatedException；false 是别的异常或没有异常
     */
    [[nodiscard]] ASYN_CORE_API bool isExecutorSaturation(const std::exception_ptr &exception) noexcept;

    /**
     * @brief 阻塞任务执行器
     *
     * @details 固定数量的工作线程 + 一个任务队列，用于承载「不能在被调用处立刻完成」的活：
     *          阻塞式驱动的调用，或一次要占住线程数毫秒的整块 CPU 运算（响应压缩即此类）。
     *          线程数在构造时确定，运行期不再增减：数据库连接的并行度受池上限约束，
     *          工作线程数多于池容量只会让多出来的线程排队等连接，反而增加上下文切换。
     *
     * @note 本类的线程安全由互斥锁与原子计数保证，submit() 可从任意线程调用；
     *       工作线程之间互不共享状态（每个任务自带它的全部输入与输出）。
     */
    class ASYN_CORE_API AsyncExecutor
    {
    public:
        /**
         * @brief 构造执行器并立刻启动全部工作线程
         *
         * @param workerCount 工作线程数；0 表示自动取「本进程实际可用的核数」（容器 CPU 配额与
         *        cpuset 会把它收窄），且无论如何至少 1 个——否则提交的任务永远不会被执行
         * @note 构造期间工作线程进入等待队列的循环，不会执行任何用户代码
         */
        explicit AsyncExecutor(std::size_t workerCount = 0);

        /**
         * @brief 析构：请求停止全部工作线程，跑完队列中已接收的任务，然后等待线程退出
         *
         * @details 停止时不丢弃队列中的任务（丢弃会让等待它们的协程永远挂起）。
         *          析构返回后本对象的所有线程都已结束，因此不再允许提交新任务。
         */
        ~AsyncExecutor();

        // 工作线程与队列都是独占资源，拷贝与移动会让「谁负责停止线程」变得含糊
        AsyncExecutor(const AsyncExecutor &) = delete;

        AsyncExecutor &operator=(const AsyncExecutor &) = delete;

        AsyncExecutor(AsyncExecutor &&) = delete;

        AsyncExecutor &operator=(AsyncExecutor &&) = delete;

        /**
         * @brief 获取实际启动的工作线程数
         * @return std::size_t 工作线程个数，恒大于 0
         */
        [[nodiscard]] std::size_t workerCount() const noexcept
        {
            return m_workers.size();
        }

        /**
         * @brief 每个工作线程允许积压的待执行任务数上限
         * @details 队列无界时，「提交方比消费方快」会把它变成一条内存放大路径：磁盘变慢或
         *          某个下游超时打满时，每个在途请求都往队列里塞一份闭包加一份堆上的共享状态，
         *          进程在请求被处理完之前就先被自己的排队撑死。按线程数定容，因此它与
         *          「这台机器能并行做多少件阻塞活」同阶，而不是一个与规模脱钩的魔数。
         *          越过上限的提交如实失败（await_resume 抛出），调用方据此降级或回压，
         *          而不是排一个永远排不到的队
         */
        static constexpr std::size_t kMaximumPendingTasksPerWorker = 256;

        /**
         * @brief 获取当前排队等待执行的任务数（不含正在执行的那个）
         * @return std::size_t 队列长度；主要用于监控与测试
         */
        [[nodiscard]] std::size_t pendingTaskCount() const noexcept
        {
            return m_pendingCount.load(std::memory_order_relaxed);
        }

        /**
         * @brief 获取「工作线程已经跑完、恢复动作也已投回事件循环」的累计条数
         * @details 这条计数补的是 `pendingTaskCount()` 看不到的那一段：队列长度在任务出队的那一刻
         *          就减了，而任务体跑完之后还要把协程恢复投回 completionLoop（那一步会解引用循环）。
         *          调用方拿「队列已空」当「没有任务会再碰我的循环」是错的——本计数才是那个判据。
         *          主要用于停机次序与测试：先等它对齐提交数，再拆循环。
         * @return std::size_t 累计条数；只算真正进过工作线程的那些，被拒的提交不计入
         */
        [[nodiscard]] std::size_t completedTaskCount() const noexcept
        {
            return m_completedCount.load(std::memory_order_relaxed);
        }

        /**
         * @brief 获取因排队已满而被拒的累计条数
         * @details 拒绝当场就会给提交方抛异常，因此这条计数不是「功能正确性」的判据，而是运维看趋势用的：
         *          它在涨说明并发已经超出现有的工作线程能消化的量。停机期的拒绝不计入（见成员注释）。
         * @return std::size_t 累计条数
         */
        [[nodiscard]] std::size_t saturatedRejectionCount() const noexcept
        {
            return m_saturatedRejectionCount.load(std::memory_order_relaxed);
        }

        /**
         * @brief 取得进程级共享的执行器
         *
         * @details 函数内静态对象，首次调用时创建（线程安全），随进程退出销毁并 join 全部线程。
         *          适合「不想自己管线程池」的场景；需要控制线程数或生命周期时请自行构造实例。
         * @return AsyncExecutor& 进程级共享实例的引用
         */
        [[nodiscard]] static AsyncExecutor &shared();

        /**
         * @brief 提交一个阻塞任务，并在完成后回到指定事件循环
         *
         * @details 语义：把 work 交给某个工作线程执行，当前协程立即挂起；
         *          work 返回或抛出异常后，协程在 completionLoop 所在的线程上恢复。
         *          work 抛出的异常会在恢复处以原样重新抛出（穿过本层，不吞不包装）。
         *
         * @tparam ResultType 任务的返回值类型，不允许为 void（调用方总需要一个结果或异常）
         * @param completionLoop 恢复协程用的事件循环；调用方必须保证它在本任务完成前一直存活，
         *        且其 run() 正在（或即将）被执行——否则协程不会被恢复
         * @param work 在工作线程上执行的阻塞任务，其返回值必须可移动构造
         * @return Core::Task<ResultType> 惰性启动的协程；co_await 它即完成「提交 + 等待结果」
         * @throws 由 work 抛出的任意异常（在恢复处重新抛出）
         * @note work 里不要访问协程帧上的对象：它会在工作线程上执行，而协程帧属于调用方；
         *       需要的数据请在提交前拷贝进捕获列表
         */
        template<typename ResultType>
        [[nodiscard]] Core::Task<ResultType> submit(Core::EventLoop &completionLoop, std::function<ResultType()> work)
        {
            // void 返回值无法区分「完成」与「未完成」，本执行器只服务「需要一个结果」的场景
            static_assert(!std::is_void_v<ResultType>, "AsyncExecutor::submit：ResultType 不能是 void，"
                                                       "需要无返回值的场景请让任务返回一个状态值或改用自定义 awaitable");

            // 协程体只有一句：把接续点交给 awaitable，挂起与恢复逻辑全部收敛在那里
            co_return co_await SubmissionAwaiter<ResultType>(*this, completionLoop, std::move(work));
        }

    private:
        /**
         * @brief 一次提交的共享状态
         *
         * @details 放在堆上由提交方与工作线程各持一份 shared_ptr：协程挂起期间工作线程
         *          只读写本结构，不触碰协程帧，因此调用方在恢复投递之前销毁 Task 也不会让
         *          工作线程访问到已释放的帧（投递之后的约束见类注释 @warning）。
         *
         * @tparam ResultType 任务返回值类型
         */
        template<typename ResultType>
        struct SubmissionState
        {
            std::function<ResultType()> work;  ///< 待执行的阻塞任务
            std::optional<ResultType>   value; ///< 任务返回值（成功后才有值）
            std::exception_ptr          error; ///< 任务抛出的异常（失败时非空）
            /// 待恢复的协程句柄，取走一次即作废（空即「等待体已析构」或「已被恢复」）。
            /// 必须是原子的：清空发生在等待体（任意线程）的析构里，读取发生在工作线程的队列闭包里，
            /// 两者之间没有任何 happens-before（shared_ptr 的引用计数不建立它）
            std::atomic<std::coroutine_handle<>> continuation{nullptr};
            Core::EventLoop                     *completionLoop{nullptr}; ///< 恢复该协程的事件循环
        };

        /**
         * @brief submit() 的等待体：挂起协程 → 入队 → 恢复时取结果
         * @details 任务与恢复用的循环都搬进堆上的共享状态，而不是留在等待体里：工作线程要用的东西
         *          若挂在协程帧上，调用方提前销毁 Task 就成悬空；搬走之后帧先死也只是把堆状态里的
         *          接续点清空，工作线程取不到东西便不再恢复。代价是每次提交一次堆分配，换来的是
         *          「提交方与执行器谁先死都安全」这条性质
         * @tparam ResultType 任务返回值类型
         */
        template<typename ResultType>
        class SubmissionAwaiter
        {
        public:
            /**
             * @brief 构造等待体并把任务搬到堆上的共享状态
             * @param executor 目标执行器
             * @param completionLoop 恢复协程用的事件循环
             * @param work 待执行的阻塞任务
             */
            SubmissionAwaiter(AsyncExecutor &executor, Core::EventLoop &completionLoop, std::function<ResultType()> work) :
                m_executor(&executor), m_state(std::make_shared<SubmissionState<ResultType>>())
            {
                // 任务与事件循环都放进堆状态：工作线程只会用到它们，不依赖协程帧的存活
                m_state->work           = std::move(work);
                m_state->completionLoop = &completionLoop;
            }

            /**
             * @brief 析构：作废尚未取走的恢复，让投递回来的动作变成空操作
             * @details 调用方在任务完成前销毁 Task 时，帧连同本等待体一起析构；此刻句柄还留在
             *          堆状态里，清空它工作线程就取不到东西，也就不会 resume 一块已释放的帧。
             *          句柄已被取走（恢复已投递）时这里是空操作，那一窗口由帧的生存期兜住，
             *          见类注释的 @warning
             */
            ~SubmissionAwaiter()
            {
                m_state->continuation.store(nullptr, std::memory_order_release);
            }

            SubmissionAwaiter(const SubmissionAwaiter &) = delete;

            SubmissionAwaiter &operator=(const SubmissionAwaiter &) = delete;

            /**
             * @brief 恒不就地完成：阻塞任务绝不能在调用线程上执行，否则本类就失去了意义
             * @return false
             */
            [[nodiscard]] bool await_ready() const noexcept
            {
                return false;
            }

            /**
             * @brief 把任务投进队列并挂起当前协程
             *
             * @details 这里只做「入队」这一件不阻塞的事：真正耗时的 work 由工作线程执行。
             *          入队后立即返回，控制权交回调用方，因此 await_suspend 的耗时与 work
             *          的耗时无关——「提交后控制权立刻返回」正是由这一点保证的。
             * @param continuation 当前协程的句柄，任务完成后由工作线程投递回来恢复它
             * @return true 已挂起，等工作线程恢复；false 执行器已停止，就地以失败恢复
             */
            bool await_suspend(std::coroutine_handle<> continuation)
            {
                // 复制一份 shared_ptr 进入队列：只要任务还在队列里或正在执行，堆状态就不会被销毁
                std::shared_ptr<SubmissionState<ResultType>> state = m_state;
                state->continuation.store(continuation, std::memory_order_release);

                const SubmissionResult submission = m_executor->enqueue(
                        [state]()
                        {
                            try
                            {
                                state->value = state->work();
                            } catch (...)
                            {
                                // 异常在此暂存，恢复到事件循环线程后再原样抛出：
                                // 工作线程上抛异常没有接收者，只会 terminate
                                state->error = std::current_exception();
                            }

                            // exchange 取走即作废：取到空说明等待体已析构（调用方丢了 Task），
                            // 投出去等于踩已释放的帧，因此当场什么都不做；同一个句柄也因此只可能被恢复一次
                            const std::coroutine_handle<> waitingCoroutine = state->continuation.exchange(nullptr, std::memory_order_acq_rel);
                            if (waitingCoroutine == nullptr)
                            {
                                return;
                            }

                            // 恢复动作投回事件循环线程（scheduleRemote 线程安全且自带唤醒），
                            // 因此协程的后续代码与调用方对线程的假设保持一致
                            state->completionLoop->scheduler().scheduleRemote(waitingCoroutine);
                        });
                if (submission != SubmissionResult::Accepted)
                {
                    // 两种拒绝都不挂起：此刻还跑在调用方线程上，就地备好异常、让 await_resume
                    // 抛出，比让调用方等一个永远不会来的恢复好得多。文案要分得开——
                    // 「已停止」指向本层生命周期用错了，「队列已满」指向上游并发该降下来
                    std::string rejectionReason = submission == SubmissionResult::RejectedByShutdown
                                                          ? std::string("阻塞任务执行器已停止：本任务未被执行，请检查执行器的生命周期是否覆盖到本次提交")
                                                          : std::string("阻塞任务执行器排队已满（每线程上限 ") + std::to_string(kMaximumPendingTasksPerWorker) +
                                                                    " 条）：下游明显慢于提交，请降低并发或改走非阻塞路径，不要继续向本执行器提交";
                    // 类型也要分得开，不只是文案：停机那一条确实是调用方把生命周期用错了（LogicException），
                    // 而「排队已满」是过载——上层要靠这个形状把它回成 503 + Retry-After（该退避），
                    // 而不是和「代码有 bug」共用一个 500。文案是给运维读的，类型是给代码读的，缺一个都不算说清
                    state->error = submission == SubmissionResult::RejectedByShutdown ? std::make_exception_ptr(Base::LogicException(std::move(rejectionReason)))
                                                                                      : std::make_exception_ptr(ExecutorSaturatedException(std::move(rejectionReason)));
                    return false;
                }
                return true;
            }

            /**
             * @brief 在事件循环线程上取出结果
             * @return ResultType 任务的返回值
             * @throws 任务执行期间抛出的原始异常（std::exception_ptr 原样重抛，不丢失类型）
             */
            [[nodiscard]] ResultType await_resume()
            {
                if (m_state->error != nullptr)
                {
                    std::rethrow_exception(m_state->error);
                }

                // 走到这里说明任务成功返回；value 必然有值（ResultType 不允许为 void），
                // 若为空只能是本类内部状态错乱，交给 optional 抛 bad_optional_access 而不是静默返回默认值
                return std::move(m_state->value.value());
            }

            // 允许外围类访问本等待体的私有成员（与其他嵌套 RAII 类的写法一致）
            friend class AsyncExecutor;

        private:
            AsyncExecutor                               *m_executor; ///< 目标执行器，生命周期由调用方保证
            std::shared_ptr<SubmissionState<ResultType>> m_state;    ///< 与工作线程共享的任务状态
        };

        /**
         * @brief 一次入队的三种结局，供 await_suspend 给出指得准的失败原因
         * @details 用枚举而不是 bool：原先「执行器已停止」与「队列已满」都得报成同一句话，
         *          而调用方的处置完全不同——前者要查生命周期，后者要降并发或退避
         */
        enum class SubmissionResult
        {
            Accepted,                 ///< 已入队并唤醒了一个工作线程
            RejectedByShutdown,       ///< 执行器已进入停止流程，没人会再取队列
            RejectedBySaturatedQueue, ///< 待执行任务已达本执行器的积压上限
        };

        /**
         * @brief 把任务放进队列并唤醒一个工作线程
         * @param task 待执行的闭包（已捕获好全部输入与输出位置）
         * @return Accepted 表示已入队；两种 Rejected 都表示任务不会被执行，调用方应显式失败而不是挂起
         * @note 本方法只做入队，不执行任务：调用方（await_suspend）因此不会被阻塞
         * @note 队列长度与上限的判定在持锁的临界区里完成，因此同一次调用里既不会超卖名额，
         *       也不会把已收下却没排上的任务丢掉
         */
        [[nodiscard]] SubmissionResult enqueue(std::function<void()> task);

        /**
         * @brief 工作线程主循环
         * @param stopToken 停止令牌，由 std::jthread 在析构时请求停止
         */
        void workerLoop(const std::stop_token &stopToken);

        std::mutex                        m_mutex;           ///< 保护任务队列
        std::condition_variable           m_condition;       ///< 通知工作线程有新任务或收到停止请求
        std::deque<std::function<void()>> m_tasks;           ///< 待执行的阻塞任务（FIFO，先到先服务）
        std::atomic<std::size_t>          m_pendingCount{0}; ///< 队列长度（原子，供监控快速读取）

        /// 已跑完并把恢复投回事件循环的任务累计条数（与下面两本账同为松读，只用于收敛与观测）
        std::atomic<std::size_t> m_completedCount{0};
        /// 因排队已满被拒的累计条数（只算这一种拒绝：停机期的拒绝发生在进程收尾，报出来只会让告警自己响一次）
        std::atomic<std::size_t> m_saturatedRejectionCount{0};

        /**
         * @brief 本台执行器的两条读数挂在进程级指标注册表上的把手
         * @details 每台执行器各登记一份、按 Sum 合并，所以 `Queryable::useAsyncExecutor()` 注入的自建实例
         *          也在进程总量里——那正是 `/metrics` 上 `asyn_http_blocking_task_*` 两格看不见的部分
         *          （它们只读进程级共享那一台）。收集器只读上面两个原子量，抓取时不碰 m_mutex
         * @see pendingTaskCount(), saturatedRejectionCount()
         */
        std::array<ProcessMetricHandle, 2> m_metricHandles{};

        std::atomic<bool> m_isStopping{false}; ///< 是否已进入停止流程：析构一开始置真，此后 enqueue 一律拒绝——工作线程退出后没人再取队列，收下任务等于让提交方永久挂起

        // m_workers 必须声明在最后：成员按声明逆序销毁，最后声明的先销毁，
        // jthread 析构会 join，从而保证线程都结束了才会轮到上面的互斥锁与条件变量被销毁
        std::vector<std::jthread> m_workers; ///< 固定数量的工作线程，析构时自动 join
    };

} // namespace AsynGyanis::Core
