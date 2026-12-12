// IoWatcher 单元测试：注册一次、关注位按需武装、就绪缓存、关闭唤醒与等待者互斥
//
// 本文件直接驱动 IoWatcher，不引入事件循环线程：事件分发就是 EventLoop::run() 里那一步
// （取回事件后交给注册对象的 handleEvents），测试自己做同样的一步，因此时序完全确定。
//
// 钉住的契约：
// 1、描述符在构造时注册一次，等待时按方向武装关注位，等待结束（事件上报）即由内核
//    自动解除——因此空闲的注册对象不会让事件循环反复被唤醒（Windows 侧 wepoll 只有
//    水平触发，长期武装一个「总是就绪」的方向会让 epoll_wait 每次立刻返回）；
// 2、上报时就绪若没有协程在等，会被记下来，下一次等待立即完成且不再武装；
// 3、销毁注册对象会唤醒仍挂着的等待者并以「未就绪」结束它的等待，等待方因此能收尾
//    而不是永久挂起（关闭描述符本身不会唤醒 epoll 的等待者）；
// 4、同一方向的第二个等待者当场抛错，而不是静默让其中一个永远等不到；
// 5、注册对象销毁后会从「存活登记表」里单独摘掉（同批里剩下的事件不得再派发给它，
//    也不得牵连别的注册对象）。
// 6、协程恢复抛出的异常不得穿出 handleEvents 这道 noexcept 边界：兜不住就是 terminate，
//    而一条连接的坏帧也不该带走整条循环。
// 7、带取消令牌的等待在 requestStop() 之后会被取消唤醒、按「被取消」交付（不再只能靠关描述符
//    收尾）；迟到（该次等待已结束）的取消不得扰到下一次等待；令牌在挂起前已停止时不挂起。

#include "Core/EventLoop/IoWatcher.h"

#include "Base/Exception/LogicException.h"
#include "Base/Exception/SystemException.h"
#include "Core/Coroutine/Cancelable.h"
#include "Core/Coroutine/Task.h"
#include "Core/EventLoop/EventLoop.h"
#include "Platform/IO/FileDescriptor.h"

#include "CoreTestSupport.h"
#include "AssertionSupport.h"

#include <gtest/gtest.h>

#include <atomic>
#include <coroutine>
#include <cstddef>
#include <exception>
#include <memory>
#include <new>
#include <stop_token>
#include <stdexcept>
#include <system_error>

namespace AsynGyanis::Core
{
    namespace
    {
        using TestSupport::advanceUntil;
        using TestSupport::dispatchOnce;
        using TestSupport::stepLoopOnce;

        /// 等待结果：true 表示事件就绪，false 表示注册已失效
        using WaitOutcome = bool;

        /**
         * @brief 等待指定注册对象的可读事件
         * @param watcher 目标注册对象
         * @return Task<WaitOutcome> 惰性协程，co_await 后得到等待结果
         */
        Task<WaitOutcome> waitReadableOnce(IoWatcher &watcher)
        {
            co_return co_await watcher.waitReadable();
        }

        /**
         * @brief 一次「带取消令牌」的等待结果
         * @details 就绪与取消分开记：等待器被取消时会交回 false，但「已取消」这件事本身还要能
         *          断言——两者都写进同一个 bool 就分不清「没人发事件」与「令牌救了场」。
         */
        struct CancellableWaitResult
        {
            bool isReady     = false; ///< 事件是否就绪（await_resume 的返回值）
            bool isCancelled = false; ///< 取消是否被请求过（等待器上的原子标记）
        };

        /**
         * @brief 带令牌等待指定注册对象的可读事件
         * @param watcher 目标注册对象
         * @param stopToken 协作取消令牌
         * @return Task<CancellableWaitResult> 就绪位与取消标记
         */
        Task<CancellableWaitResult> waitReadableCancellable(IoWatcher &watcher, std::stop_token stopToken)
        {
            IoWatcher::Awaiter awaiter = watcher.waitReadable(stopToken);
            const bool         isReady = co_await awaiter;
            co_return CancellableWaitResult{isReady, awaiter.isCancellationRequested()};
        }

        /**
         * @brief 带令牌挂起一次可读等待，把结果与完成标记写到调用方的变量里
         * @details 刻意用命名函数而不是「立即调用的捕获式 lambda」：lambda 起协程时帧里存的是
         *          闭包对象的引用，而闭包随那条完整表达式结束就销毁了——协程恢复得晚一步就是
         *          跨栈帧的释放后使用（ASan 的 stack-use-after-scope 实测抓过这个形状）。
         *          这里的引用参数指向调用方的局部量，测试体活着它们就活着
         * @param watcher 目标注册对象
         * @param stopToken 协作取消令牌
         * @param outResult 等待结果写到这里
         * @param outFinished 完成标记写到这里（协程走完才置真）
         * @return Task<void> 惰性协程，首次恢复即挂到等待上
         */
        Task<void> waitReadableCancellableInto(IoWatcher &watcher, std::stop_token stopToken, CancellableWaitResult &outResult, bool &outFinished)
        {
            outResult   = co_await waitReadableCancellable(watcher, stopToken);
            outFinished = true;
        }

        /// 单轮分发的时限（毫秒）：等待唤醒这类判据必须落在有限时间内出结果，
        /// 缺陷表现为「叫不醒」时要让它超时失败，而不是把测试作业挂在那里
        constexpr int kDispatchTimeoutMilliseconds = 2000;

        /**
         * @brief 向文件描述符写一个字节，使其对端变为可读
         * @param fileDescriptor 目标描述符
         */
        void makeReadable(const int fileDescriptor)
        {
            const char            payload = 'x';
            [[maybe_unused]] auto _       = Platform::FileDescriptor::write(fileDescriptor, &payload, 1);
        }

        /**
         * @brief 读走描述符里已到的字节，让它重新回到「无数据可读」
         * @param fileDescriptor 目标描述符
         */
        void consumeReadable(const int fileDescriptor)
        {
            char    payload   = 0;
            ssize_t readCount = 0;
            do
            {
                readCount = Platform::FileDescriptor::read(fileDescriptor, &payload, 1);
            } while (readCount > 0);
        }

        /**
         * @brief 等自己被叫醒，然后关掉对面板那条连接、停住循环
         * @details 复刻「会话收口时顺手关掉另一条连接」的形状：恢复等待者就发生在这一批事件的
         *          派发过程中，同一批里后一条事件此时已指向一个死掉的对象。
         * @param own 本协程等待的注册对象
         * @param peer 要在自己醒来时销毁的注册对象（两条协程互为对方的 peer）
         * @param loop 事件循环（收尾时停住，run() 才会在测试线程上返回）
         * @return Task<WaitOutcome> 惰性协程；交回 true 表示是被事件叫醒的，false 表示对面板
         *         先收口、把自己销毁了
         */
        Task<WaitOutcome> wakeAndClosePeer(IoWatcher &own, std::unique_ptr<IoWatcher> &peer, EventLoop &loop)
        {
            const bool isReady = co_await own.waitReadable();
            peer.reset();
            loop.stop();
            co_return isReady;
        }
    } // namespace

    /**
     * @brief 销毁一个注册对象只会把它自己从存活登记表里摘掉
     * @details 派发前的闸门问的就是这张表。两个方向都各有其害：不摘，同批的后一条事件就被派到
     *          已释放的对象上（往死对象里写成员并 resume 垃圾句柄）；摘成「清空整张表」，剩下的
     *          连接再也收不到事件，表现为读写永久挂起。
     */
    TEST(IoWatcher, DestroyingOneWatcherOnlyRemovesThatOneFromTheAliveRegistry)
    {
        EventLoop loop;

        int firstLocal  = -1;
        int firstPeer   = -1;
        int victimLocal = -1;
        int victimPeer  = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(firstLocal, firstPeer));
        ASSERT_TRUE(Platform::FileDescriptor::createPair(victimLocal, victimPeer));

        const IoWatcher  firstWatcher(loop, firstLocal);
        auto             victimWatcher = std::make_unique<IoWatcher>(loop, victimLocal);
        const IoWatcher *victimAddress = victimWatcher.get();
        ASSERT_TRUE(loop.isWatcherAlive(&firstWatcher)) << "构造时没登记，闸门会把所有事件都当成 stale";
        ASSERT_TRUE(loop.isWatcherAlive(victimAddress));

        victimWatcher.reset();

        EXPECT_FALSE(loop.isWatcherAlive(victimAddress)) << "注册对象析构后还留在存活表里：同批事件会被派发到已释放对象上";
        EXPECT_TRUE(loop.isWatcherAlive(&firstWatcher)) << "注销一个却带走了整张表：剩下的连接再也收不到事件";

        Platform::FileDescriptor::close(firstLocal);
        Platform::FileDescriptor::close(firstPeer);
        Platform::FileDescriptor::close(victimLocal);
        Platform::FileDescriptor::close(victimPeer);
    }

    /**
     * @brief 同一批里的后一条事件不得派发给已被前一条销毁的注册对象
     * @details 事件是从内核一批批取回来的：派发循环拿的是取回那一刻的快照，而先处理的那条完全
     *          可能销毁后一条所属的对象。这里刻意走 EventLoop::run() 而不是测试自己的分发步骤
     *          ——本用例要的是一批事件里先后派发的真实时序，只有真循环给得出；自己分发等于把
     *          被测时序换掉。两条连接各挂一个等待者、醒来后互为对方去销毁：于是无论内核把哪条
     *          排在前面，后一条一定是「已经死了的那个」，本用例的前提不依赖批内顺序。
     * @note 判据是「两个结果必然一真一假」：被事件叫醒的那个交回 true，另一个只能是被对面板
     *       销毁时叫醒的（交回 false）。若哪天两条事件不再同批，两个都会是 true，本用例就会红——
     *       它不会静默地退化成一个不测任何东西的用例。
     * @note 摘掉派发前的 isWatcherAlive 判定后，本用例在 ASan 下报 heap-use-after-free
     */
    TEST(IoWatcher, StaleEventInSameBatchIsNotDispatchedToADestroyedWatcher)
    {
        EventLoop loop;

        int leftLocal  = -1;
        int leftPeer   = -1;
        int rightLocal = -1;
        int rightPeer  = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(leftLocal, leftPeer));
        ASSERT_TRUE(Platform::FileDescriptor::createPair(rightLocal, rightPeer));

        auto leftWatcher  = std::make_unique<IoWatcher>(loop, leftLocal);
        auto rightWatcher = std::make_unique<IoWatcher>(loop, rightLocal);
        ASSERT_TRUE(leftWatcher->isValid());
        ASSERT_TRUE(rightWatcher->isValid());

        // 先把构造时的一次性探测取走，再让两条都可读：两条等待一定都挂得住，
        // 而两次可读会在 run() 第一次取事件时一起回来
        static_cast<void>(dispatchOnce(loop, 0));
        makeReadable(leftPeer);
        makeReadable(rightPeer);

        Task<WaitOutcome> left  = wakeAndClosePeer(*leftWatcher, rightWatcher, loop);
        Task<WaitOutcome> right = wakeAndClosePeer(*rightWatcher, leftWatcher, loop);
        left.handle().resume();
        right.handle().resume();
        ASSERT_FALSE(left.isReady() || right.isReady()) << "两条等待都没挂住：本用例没测到派发途中恢复的形状";

        const IoWatcher *leftAddress  = leftWatcher.get();
        const IoWatcher *rightAddress = rightWatcher.get();

        // 由测试线程自己跑 run()：取事件、恢复、互相销毁全在一个线程上，时序完全确定
        loop.run();

        ASSERT_TRUE(left.isReady()) << "run() 返回了，左边的等待却没收尾";
        ASSERT_TRUE(right.isReady()) << "run() 返回了，右边的等待却没收尾";
        const bool leftWokenByEvent  = left.handle().promise().result();
        const bool rightWokenByEvent = right.handle().promise().result();
        EXPECT_NE(leftWokenByEvent, rightWokenByEvent) << "两条都拿到事件或都没拿到：说明两次销毁没落在同一次派发里，闸门那条路径没被走到";

        EXPECT_FALSE(loop.isWatcherAlive(leftAddress)) << "注册对象销毁后仍留在存活表里";
        EXPECT_FALSE(loop.isWatcherAlive(rightAddress)) << "注册对象销毁后仍留在存活表里";

        Platform::FileDescriptor::close(leftLocal);
        Platform::FileDescriptor::close(leftPeer);
        Platform::FileDescriptor::close(rightLocal);
        Platform::FileDescriptor::close(rightPeer);
    }

#if ASYN_PLATFORM_WIN32
    /**
     * @brief 已经挂在别的完成端口上的描述符换一条循环注册不上，而且报错要带得出原因
     * @details 句柄与完成端口的关联是内核对象级且不可解除的：这正是「把监听套接字交给另一个进程」
     *          在 Windows 上走不通的那条硬限制——新一代的事件循环接不上那份句柄（POSIX 上同一个描述符
     *          能挂在两个 epoll 实例下，因此这条只在 Windows 侧断言）。
     *          断言落在错误码与它的空间上：这一句拒绝来自 kernel32，码在 GetLastError 空间里；抛出方
     *          若按默认的 errno 通道取码，日志上就是「[0] success」——看着像根本没失败过，白查一轮。
     */
    TEST(IoWatcher, DescriptorOnAnotherCompletionPortThrowsWithWin32Reason)
    {
        EventLoop firstLoop;
        EventLoop secondLoop;
        int       local = -1;
        int       peer  = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(local, peer));

        bool            isThrown = false;
        std::error_code captured;
        {
            const IoWatcher firstWatcher(firstLoop, local);
            try
            {
                const IoWatcher secondWatcher(secondLoop, local);
            } catch (const Base::SystemException &error)
            {
                isThrown = true;
                captured = error.errorCode();
            }
        }
        Platform::FileDescriptor::close(local);
        Platform::FileDescriptor::close(peer);

        EXPECT_TRUE(isThrown) << "换一条循环居然注册上了：完成端口的关联不是句柄级的，示例与文档的结论都要改";
        EXPECT_NE(captured.value(), 0) << "注册被拒却没有带出原因码";
        EXPECT_TRUE(captured.category() == std::system_category()) << "码取自 GetLastError 却按 errno 空间解释：报出来的描述与本次失败无关";
    }
#endif

    TEST(IoWatcher, InvalidDescriptorYieldsUnusableWatcher)
    {
        EventLoop loop;

        // 负数描述符（占位、已关闭）不注册，也不抛异常：持有空描述符的对象因此可以统一处理
        const IoWatcher watcher(loop, -1);
        EXPECT_FALSE(watcher.isValid());

        // 在这种对象上等待会立刻以「未就绪」结束，而不是挂起或抛异常
        Task<WaitOutcome> waiting = waitReadableOnce(const_cast<IoWatcher &>(watcher));
        waiting.handle().resume();
        ASSERT_TRUE(waiting.isReady());
        EXPECT_FALSE(waiting.handle().promise().result());
    }

    /**
     * @brief 没有任何等待者时，注册对象不得让事件反复上报（水平触发下的空转防线）
     *
     * @details Windows 侧的 wepoll 没有边沿触发，关注位一旦长期武装，只要那个方向「为真」
     *          （这里是「对端已写入数据」这种持续可读状态），每次 epoll_wait 都会立刻返回它。
     *          本用例先造出这个持续为真的状态，再确认空闲的注册对象不产生任何事件——
     *          若谁把关注位改回常驻武装，这里会立刻失败。
     */
    TEST(IoWatcher, IdleRegistrationKeepsProducingNoEvents)
    {
        EventLoop loop;

        int localDescriptor = -1;
        int peerDescriptor  = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(localDescriptor, peerDescriptor));

        IoWatcher watcher(loop, localDescriptor);
        ASSERT_TRUE(watcher.isValid());

        // 对端写入后，localDescriptor 进入「持续可读」状态；构造时的一次性探测最多被消耗一次
        makeReadable(peerDescriptor);
        [[maybe_unused]] const std::size_t probeEventCount = dispatchOnce(loop, 0);

        // 之后没有等待者，就一次事件都不该再有——有的话就是空转
        EXPECT_EQ(dispatchOnce(loop, 0), 0U) << "空闲的注册对象仍在产生事件：事件循环会被反复空唤醒";
        EXPECT_EQ(dispatchOnce(loop, 0), 0U) << "空闲的注册对象仍在产生事件：事件循环会被反复空唤醒";

        Platform::FileDescriptor::close(localDescriptor);
        Platform::FileDescriptor::close(peerDescriptor);
    }

    TEST(IoWatcher, WaitCompletesWhenEventIsDispatched)
    {
        EventLoop loop;

        int localDescriptor = -1;
        int peerDescriptor  = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(localDescriptor, peerDescriptor));

        IoWatcher watcher(loop, localDescriptor);
        ASSERT_TRUE(watcher.isValid());

        Task<WaitOutcome> waiting = waitReadableOnce(watcher);
        waiting.handle().resume();
        ASSERT_FALSE(waiting.isReady()) << "尚无数据时应当挂起等待";

        // 等待期间关注位已武装：让事件到达并分发，等待就完成了
        makeReadable(peerDescriptor);
        ASSERT_GT(dispatchOnce(loop), 0U);

        ASSERT_TRUE(waiting.isReady());
        EXPECT_TRUE(waiting.handle().promise().result());

        Platform::FileDescriptor::close(localDescriptor);
        Platform::FileDescriptor::close(peerDescriptor);
    }

    /**
     * @brief 钉住 isWaitingFor 的口径：挂起期间为真，完成后为假
     * @details TLS 侧靠它判断「本方向需要反方向先推进时能不能去等对方方向」——一个方向只允许
     *          一个等待者，抢槽会抛异常，所以先问一句再决定走哪条让出路径
     */
    TEST(IoWatcher, ReportsWhetherADirectionHasAWaiter)
    {
        EventLoop loop;

        int localDescriptor = -1;
        int peerDescriptor  = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(localDescriptor, peerDescriptor));

        IoWatcher watcher(loop, localDescriptor);
        ASSERT_TRUE(watcher.isValid());

        EXPECT_FALSE(watcher.isWaitingFor(EPOLLIN)) << "还没人等待时应当为假";
        EXPECT_FALSE(watcher.isWaitingFor(EPOLLOUT));

        Task<WaitOutcome> waiting = waitReadableOnce(watcher);
        waiting.handle().resume();
        ASSERT_FALSE(waiting.isReady());
        EXPECT_TRUE(watcher.isWaitingFor(EPOLLIN)) << "读方向已有等待者";
        EXPECT_FALSE(watcher.isWaitingFor(EPOLLOUT)) << "写方向不受影响";

        makeReadable(peerDescriptor);
        ASSERT_GT(dispatchOnce(loop), 0U);
        ASSERT_TRUE(waiting.isReady());
        EXPECT_FALSE(watcher.isWaitingFor(EPOLLIN)) << "等待完成后不该再报有等待者";

        Platform::FileDescriptor::close(localDescriptor);
        Platform::FileDescriptor::close(peerDescriptor);
    }

    TEST(IoWatcher, ReadinessIsCachedWhenNobodyIsWaiting)
    {
        EventLoop loop;

        int localDescriptor = -1;
        int peerDescriptor  = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(localDescriptor, peerDescriptor));

        IoWatcher watcher(loop, localDescriptor);
        ASSERT_TRUE(watcher.isValid());

        // 第一轮等待把关注位武装起来，随后在等待者已消失（协程帧被销毁）的情况下让事件到达：
        // 这一份上报没人领，必须被记下来，否则等待方会一直睡下去
        {
            Task<WaitOutcome> abandoned = waitReadableOnce(watcher);
            abandoned.handle().resume();
            ASSERT_FALSE(abandoned.isReady());
        }
        ASSERT_TRUE(watcher.isValid());

        makeReadable(peerDescriptor);
        ASSERT_GT(dispatchOnce(loop), 0U);

        // 之后才发起的等待应当立即完成（不再需要任何新事件，也不必重新武装）
        Task<WaitOutcome> waiting = waitReadableOnce(watcher);
        waiting.handle().resume();
        ASSERT_TRUE(waiting.isReady()) << "上报时就绪没有被下一次等待取走";
        EXPECT_TRUE(waiting.handle().promise().result());

        // 取走之后标记不再残留：再等一次会重新挂起（否则就绪标记会让等待空转）
        Task<WaitOutcome> secondWaiting = waitReadableOnce(watcher);
        secondWaiting.handle().resume();
        EXPECT_FALSE(secondWaiting.isReady()) << "就绪标记被取走后不应当再次立即完成";

        Platform::FileDescriptor::close(localDescriptor);
        Platform::FileDescriptor::close(peerDescriptor);
    }

    TEST(IoWatcher, DestroyingWatcherWakesPendingWaiter)
    {
        EventLoop loop;

        int localDescriptor = -1;
        int peerDescriptor  = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(localDescriptor, peerDescriptor));

        auto watcher = std::make_unique<IoWatcher>(loop, localDescriptor);
        ASSERT_TRUE(watcher->isValid());

        Task<WaitOutcome> waiting = waitReadableOnce(*watcher);
        waiting.handle().resume();
        ASSERT_FALSE(waiting.isReady());

        // 销毁注册对象（等价于关闭描述符那条路径）：仍挂着的等待者必须被唤醒并得知注册已失效，
        // 否则它会永远等一个不可能再到来的事件
        watcher.reset();

        // 唤醒是投递到调度队列的（本对象正在析构，不能就地恢复）。
        // 队列里通常还压着循环自带的常驻协程（定时器队列的驱动），因此推进到清空为止
        loop.scheduler().runAll();
        ASSERT_TRUE(waiting.isReady());
        EXPECT_FALSE(waiting.handle().promise().result());

        Platform::FileDescriptor::close(localDescriptor);
        Platform::FileDescriptor::close(peerDescriptor);
    }

    /**
     * @brief 钉住：跨线程在途队列打满时，析构仍必须叫醒挂起的等待者
     * @details 悬停帧的最后一条唤醒路径只有析构这一条（存活表已摘、epoll 已删、迟到取消打不进）：
     *          它若走有上限的跨线程队列，队列满时那记唤醒被当场拒收且调用点无感，这一帧永久滞留。
     *          本用例先把跨线程队列灌到上限，再析构挂着等待者的 watcher，排空后断言等待者被恢复。
     */
    TEST(IoWatcher, WakesPendingWaiterEvenWhenRemoteQueueIsSaturated)
    {
        EventLoop loop;

        int localDescriptor = -1;
        int peerDescriptor  = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(localDescriptor, peerDescriptor));

        // 灌满跨线程在途队列（合计上限 kMaximumRemoteBacklog）：多投的那些被当场拒收，
        // 拒绝计数非零就是「已达到上限」的判据
        constexpr std::size_t kOverflowCount = 8;
        for (std::size_t index = 0; index < Scheduler::kMaximumRemoteBacklog + kOverflowCount; ++index)
        {
            loop.scheduler().postRemote([] {});
        }
        ASSERT_EQ(loop.scheduler().saturatedRemoteRejectionCount(), kOverflowCount) << "没造出满队列：本用例的前置不成立";

        auto watcher = std::make_unique<IoWatcher>(loop, localDescriptor);
        ASSERT_TRUE(watcher->isValid());

        Task<WaitOutcome> waiting = waitReadableOnce(*watcher);
        waiting.handle().resume();
        ASSERT_FALSE(waiting.isReady());

        watcher.reset();

        // 本地队列无上限且排在跨线程队列之前：一两次推进就够
        loop.scheduler().runAll();
        ASSERT_TRUE(waiting.isReady()) << "满队列时析构的唤醒被拒了：这一帧再没有别的唤醒路径";
        EXPECT_FALSE(waiting.handle().promise().result()) << "注册已失效，等待应当以「未就绪」收尾";

        Platform::FileDescriptor::close(localDescriptor);
        Platform::FileDescriptor::close(peerDescriptor);
    }

    TEST(IoWatcher, SecondWaiterOnSameDirectionThrows)
    {
        EventLoop loop;

        int localDescriptor = -1;
        int peerDescriptor  = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(localDescriptor, peerDescriptor));

        IoWatcher watcher(loop, localDescriptor);
        ASSERT_TRUE(watcher.isValid());

        Task<WaitOutcome> first = waitReadableOnce(watcher);
        first.handle().resume();
        ASSERT_FALSE(first.isReady());

        // 同一方向的第二个等待者：当场抛错而不是让其中一个永远等不到
        Task<WaitOutcome> second = waitReadableOnce(watcher);
        second.handle().resume();
        ASSERT_TRUE(second.isReady()) << "第二个等待者应当以异常结束";
        AsynGyanis::TestSupport::expectFailure<Base::LogicException>([&] { static_cast<void>(second.handle().promise().result()); }, "已有协程在等待", "同方向第二个等待者");

        Platform::FileDescriptor::close(localDescriptor);
        Platform::FileDescriptor::close(peerDescriptor);
    }

    /**
     * @brief 钉住头文件的自述「注册一次即可反复等待」：第二轮等待必须由新到的事件唤醒
     * @details IOCP 后端的一条读探针只上报一次，第二轮能否被唤醒取决于「上报之后在下一轮 wait()
     *          前重新投探针」这条水平触发等价路径是否真走到。用例先把上一轮的字节取干净，
     *          使第二轮只能靠新事件醒来；超时落在有限值上，叫不醒就判失败。
     */
    TEST(IoWatcher, SecondWaitIsAwokenByTheNextEvent)
    {
        EventLoop loop;

        int localDescriptor = -1;
        int peerDescriptor  = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(localDescriptor, peerDescriptor));

        IoWatcher watcher(loop, localDescriptor);
        ASSERT_TRUE(watcher.isValid());

        // ---- 第一轮：数据先到，分发一次即唤醒 ----
        makeReadable(peerDescriptor);
        Task<WaitOutcome> firstWait = waitReadableOnce(watcher);
        firstWait.handle().resume();
        ASSERT_FALSE(firstWait.isReady()) << "尚未分发时第一轮应当挂起";
        ASSERT_GT(dispatchOnce(loop, kDispatchTimeoutMilliseconds), 0U) << "第一轮等待没被唤醒";
        ASSERT_TRUE(firstWait.isReady());
        EXPECT_TRUE(firstWait.handle().promise().result());

        // 取走字节：第二轮不得靠残留的可读状态立即完成
        consumeReadable(localDescriptor);

        // ---- 第二轮：同一个常驻注册对象上再等一次 ----
        Task<WaitOutcome> secondWait = waitReadableOnce(watcher);
        secondWait.handle().resume();
        ASSERT_FALSE(secondWait.isReady()) << "描述符已空时第二轮应当挂起";

        makeReadable(peerDescriptor);
        EXPECT_GT(dispatchOnce(loop, kDispatchTimeoutMilliseconds), 0U) << "第二轮等待没被新事件唤醒：常驻注册的关注位没有重新武装，「注册一次即可反复等待」不成立";
        EXPECT_TRUE(secondWait.isReady()) << "第二轮等待没被新事件唤醒";

        Platform::FileDescriptor::close(localDescriptor);
        Platform::FileDescriptor::close(peerDescriptor);
    }

    namespace
    {
        /**
         * @brief 恢复后必然抛出、且不把异常收进 promise 的协程替身
         *
         * @details Task 的 promise 会把协程体内的异常存进 m_exception，异常因此穿不出 resume()，
         *          用它测不到 handleEvents 那圈兜底。真实会穿出的窗口是帧分配失败与非 Task 的
         *          协程类型，本替身取后一形：unhandled_exception 就地重抛，异常遂从 resume() 逃出。
         */
        struct ThrowOnResume
        {
            /**
             * @brief 协程机制要求的成员名固定为 promise_type，实现体仍按仓库命名规范取名
             * @details 与仓库里的 Task 不同，这里的 unhandled_exception 不把异常存进成员，而是
             *          就地重抛。正因如此异常会从 resume() 穿出，handleEvents 的兜底圈才有东西可抓。
             */
            struct Promise
            {
                std::suspend_always initial_suspend() noexcept
                {
                    return {};
                }

                std::suspend_always final_suspend() noexcept
                {
                    return {};
                }

                void return_void() const noexcept
                {
                }

                /// 关键一处：不 current_exception() 存下来，而是就地重抛，异常因此穿出 resume()
                void unhandled_exception()
                {
                    std::rethrow_exception(std::current_exception());
                }

                ThrowOnResume get_return_object() noexcept
                {
                    return ThrowOnResume{std::coroutine_handle<Promise>::from_promise(*this)};
                }
            };

            using promise_type = Promise; ///< 供 std::coroutine_traits 查找

            std::coroutine_handle<Promise> handle; ///< 协程帧句柄

            /**
             * @brief 销毁帧：抛穿之后帧仍停在挂起点，不收就是用例自己造的泄漏（LSan 会报）
             */
            ~ThrowOnResume()
            {
                if (handle)
                {
                    handle.destroy();
                }
            }
        };

        /**
         * @brief 等一次可读，醒来后当场抛出
         * @param watcher 目标注册对象
         * @param resumedFlag 进入等待之后的代码时置真，用来证明兜底接到的是真实抛出而非空转
         */
        ThrowOnResume waitThenThrow(IoWatcher &watcher, std::atomic_flag &resumedFlag)
        {
            static_cast<void>(co_await watcher.waitReadable());
            resumedFlag.test_and_set(std::memory_order_release);
            throw std::runtime_error("用例造的异常：恢复即抛，模拟会穿到 handleEvents 的那一类");
        }
    } // namespace

    TEST(IoWatcher, ThrowingResumptionIsContainedByNoexceptBoundary)
    {
        EventLoop loop;

        int localDescriptor = -1;
        int peerDescriptor  = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(localDescriptor, peerDescriptor));

        IoWatcher watcher(loop, localDescriptor);
        ASSERT_TRUE(watcher.isValid());

        std::atomic_flag resumedFlag = ATOMIC_FLAG_INIT;
        ThrowOnResume    throwing    = waitThenThrow(watcher, resumedFlag);
        throwing.handle.resume();

        // 前置自检：协程必须已挂起在等待里、且尚未执行抛出那一步
        ASSERT_FALSE(resumedFlag.test()) << "协程在首次恢复时就跑到了等待之后：等待没生效，本用例判据是假的";

        // 事件到达并分发：恢复会走进协程体并抛出。handleEvents 是 noexcept，
        // 兜底缺失时异常会当场变成 std::terminate（进程没了，用例以崩溃记红）
        makeReadable(peerDescriptor);
        EXPECT_GT(dispatchOnce(loop, kDispatchTimeoutMilliseconds), 0U) << "事件没被分发，抛出根本没发生";
        EXPECT_TRUE(resumedFlag.test()) << "分发没有恢复等待中的协程：抛出没发生，兜底也就没被验到";

        // 取走字节，第二轮不得靠残留的可读状态立即完成
        consumeReadable(localDescriptor);

        // 一条连接的坏帧不该带走整条循环：换一条正常的等待，仍要被下一次事件唤醒
        Task<WaitOutcome> nextWait = waitReadableOnce(watcher);
        nextWait.handle().resume();
        ASSERT_FALSE(nextWait.isReady()) << "描述符已空时第二轮应当挂起";

        makeReadable(peerDescriptor);
        EXPECT_GT(dispatchOnce(loop, kDispatchTimeoutMilliseconds), 0U) << "一次抛出带走了整条循环：后续等待再也收不到事件";
        ASSERT_TRUE(nextWait.isReady());
        EXPECT_TRUE(nextWait.handle().promise().result());

        Platform::FileDescriptor::close(localDescriptor);
        Platform::FileDescriptor::close(peerDescriptor);
    }

    /**
     * @brief requestStop() 必须把挂在等待器上的协程叫醒，而不是只能靠关描述符收尾
     * @details 审计点出的缺口：取消此前是纯标志，挂起中的等待要解除只能把描述符关掉
     *          （让等待以「注册失效」失败收场）。本用例钉住新契约——令牌停止后，取消投递
     *          在下一轮事件处理时把等待唤醒，结果按「被取消」而不是「就绪」交付。
     */
    TEST(IoWatcher, RequestStopWakesSuspendedWaiter)
    {
        EventLoop loop;

        int localDescriptor = -1;
        int peerDescriptor  = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(localDescriptor, peerDescriptor));

        IoWatcher watcher(loop, localDescriptor);
        ASSERT_TRUE(watcher.isValid());
        Cancelable cancelable;

        CancellableWaitResult waitResult;
        bool                  isFinished = false;
        Task<void>            waiter     = waitReadableCancellableInto(watcher, cancelable.stopToken(), waitResult, isFinished);
        waiter.handle().resume();
        ASSERT_FALSE(isFinished) << "没有数据也没有取消时应当挂起";

        // 同线程 requestStop：停止回调就地开火，把「核一核这一代等待还在不在」投回调度器队列——
        // 等待的解除发生在下一轮 runAll，而不是靠描述符事件
        cancelable.requestStop();

        EXPECT_TRUE(advanceUntil(loop, [&] { return isFinished; })) << "requestStop 之后等待没有在时限内被唤醒";
        EXPECT_FALSE(waitResult.isReady) << "取消唤醒不该被报成「就绪」";
        EXPECT_TRUE(waitResult.isCancelled) << "醒了却没标出取消来源：消费方分不出「被取消」与「描述符没了」";

        Platform::FileDescriptor::close(localDescriptor);
        Platform::FileDescriptor::close(peerDescriptor);
    }

    /**
     * @brief 令牌在挂起前已停止：不挂起、不占等待槽，直接以「被取消」收尾
     */
    TEST(IoWatcher, AlreadyStoppedTokenEndsWaitWithoutSuspending)
    {
        EventLoop loop;

        int localDescriptor = -1;
        int peerDescriptor  = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(localDescriptor, peerDescriptor));

        IoWatcher watcher(loop, localDescriptor);
        ASSERT_TRUE(watcher.isValid());
        Cancelable cancelable;
        cancelable.requestStop();

        CancellableWaitResult waitResult;
        bool                  isFinished = false;
        Task<void>            waiter     = waitReadableCancellableInto(watcher, cancelable.stopToken(), waitResult, isFinished);
        waiter.handle().resume();
        EXPECT_TRUE(isFinished) << "令牌已停止时不该挂起";
        EXPECT_FALSE(waitResult.isReady);
        EXPECT_TRUE(waitResult.isCancelled);
        EXPECT_FALSE(watcher.isWaitingFor(EPOLLIN)) << "已取消的等待占了等待槽：下一次等待会被抢槽判错拦下";

        Platform::FileDescriptor::close(localDescriptor);
        Platform::FileDescriptor::close(peerDescriptor);
    }

    /**
     * @brief 迟到的取消不得扰到下一次等待
     * @details 现场形状：第一次等待被事件正常唤醒（就绪），而 requestStop 的投递此时还躺在
     *          调度器队列里——它要等第二条等待挂上之后才被执行，那一刻槽里已经换了人。没有
     *          代次号核验时，这记迟到的取消会打在新等待者身上（协程帧地址被复用，指针相等
     *          分不开两代）。
     */
    TEST(IoWatcher, LateCancellationDoesNotDisturbTheNextWait)
    {
        EventLoop loop;

        int localDescriptor = -1;
        int peerDescriptor  = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(localDescriptor, peerDescriptor));

        IoWatcher watcher(loop, localDescriptor);
        ASSERT_TRUE(watcher.isValid());
        Cancelable cancelable;

        // 第一条等待：挂上（带令牌），但让事件先到、按「就绪」交付
        CancellableWaitResult firstResult;
        bool                  isFirstFinished = false;
        Task<void>            first           = waitReadableCancellableInto(watcher, cancelable.stopToken(), firstResult, isFirstFinished);
        first.handle().resume();
        ASSERT_FALSE(isFirstFinished);

        cancelable.requestStop();
        makeReadable(peerDescriptor);
        ASSERT_GT(dispatchOnce(loop, kDispatchTimeoutMilliseconds), 0U) << "事件没被分发，第一条等待的结局没发生";
        ASSERT_TRUE(isFirstFinished);
        EXPECT_TRUE(firstResult.isReady) << "事件先到就该按就绪交付";
        EXPECT_TRUE(firstResult.isCancelled) << "取消确实被请求过（只是输给了事件）；标记的口径是「请求过」";

        // 取走字节让描述符回到不可读；先挂上第二条等待——迟到的那记取消还躺在队列里，
        // 它稍后执行时槽里已经换了人，必须被代次号核验打空（若先把队列排空，取消会落在空槽上，
        // 代次号判据就一点都不承重）
        consumeReadable(localDescriptor);

        Task<WaitOutcome> nextWait = waitReadableOnce(watcher);
        nextWait.handle().resume();
        ASSERT_FALSE(nextWait.isReady()) << "第二次等待应当正常挂起——说明槽位与就绪缓存都干净";

        // 此刻才放行那记迟到的取消：它必须打空，不许把新等待者带走
        stepLoopOnce(loop);
        EXPECT_FALSE(nextWait.isReady()) << "迟到的取消打在了新的等待者身上";

        makeReadable(peerDescriptor);
        ASSERT_GT(dispatchOnce(loop, kDispatchTimeoutMilliseconds), 0U) << "第二次等待没等到自己的事件";
        ASSERT_TRUE(nextWait.isReady());
        EXPECT_TRUE(nextWait.handle().promise().result()) << "迟到的取消把下一次等待带走了";

        Platform::FileDescriptor::close(localDescriptor);
        Platform::FileDescriptor::close(peerDescriptor);
    }

#if !ASYN_PLATFORM_WIN32
    /**
     * @brief 钉住：注册对象在同一地址上重建后，旧对象的迟到取消打不到新等待者
     * @details 取消核验按「地址 + 代次号」认代：地址会被复用，代次号是两代之间唯一的区分。
     *          代次号若取自对象内计数器，重建对象的「首次登记」与旧等待者都从 1 开始——核验
     *          按地址判存活会命中重建后的对象，代次号又刚好相等，迟到取消便打在新等待者上
     *          （ABA）。本用例把两代对象放在同一块对齐存储上强制地址复用，先让旧对象的取消
     *          投递留在队列里，再重建、挂新等待，最后放行投递——它必须被代次号打空。
     * @note 该场景只在 epoll 语义下成立：IOCP 的句柄-完成端口关联是内核对象级且不可解除的
     *       （同一个 fd 二次注册在 Windows 上必然失败，见同文件 DescriptorOnAnotherCompletionPortThrows
     *       WithWin32Reason 那条 Windows 专属用例），「同一描述符重建后重新注册」因此不可达，
     *       整块按平台门控。代次号判据在 Windows 上仍由同批的
     *       LateCancellationDoesNotDisturbTheNextWait（同一对象两次等待）继续承重
     */
    TEST(IoWatcher, LateCancellationCannotHitARecreatedWatcherAtTheSameAddress)
    {
        EventLoop loop;

        int localDescriptor = -1;
        int peerDescriptor  = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(localDescriptor, peerDescriptor));

        // 同一块对齐存储：两次构造落在同一地址，强制造出「地址复用」这一场景（堆分配复不复用是运气）
        alignas(IoWatcher) std::byte storage[sizeof(IoWatcher)];

        Cancelable cancelable;

        // 旧对象：挂一个带令牌的等待，随即按下 requestStop——取消核验被投回循环队列，先不泵，
        // 让它成为「迟到的那记」
        CancellableWaitResult firstResult;
        bool                  isFirstFinished = false;
        IoWatcher            *firstWatcher    = new (storage) IoWatcher(loop, localDescriptor);
        ASSERT_TRUE(firstWatcher->isValid());
        Task<void> first = waitReadableCancellableInto(*firstWatcher, cancelable.stopToken(), firstResult, isFirstFinished);
        first.handle().resume();
        ASSERT_FALSE(isFirstFinished);
        cancelable.requestStop();
        firstWatcher->~IoWatcher(); // 手动析构：把挂起帧交回调度队列，同时腾出地址

        // 新对象落在同一地址并挂上普通等待：取消核验按地址判存活时会把它认成「还活着」
        IoWatcher *const secondWatcher = new (storage) IoWatcher(loop, localDescriptor);
        ASSERT_TRUE(secondWatcher->isValid());
        EXPECT_EQ(static_cast<const void *>(firstWatcher), static_cast<const void *>(secondWatcher)) << "两次构造没落在同一地址：用例的 ABA 前提不成立";
        Task<WaitOutcome> nextWait = waitReadableOnce(*secondWatcher);
        nextWait.handle().resume();
        ASSERT_FALSE(nextWait.isReady());

        // 放行迟到的那记取消：它不许把重建后的新等待者带走
        stepLoopOnce(loop);
        EXPECT_TRUE(isFirstFinished) << "旧对象退场应当把挂起的帧收尾";
        EXPECT_FALSE(nextWait.isReady()) << "迟到的取消打在了重建后的新等待者上：代次号没有跨对象唯一";

        makeReadable(peerDescriptor);
        ASSERT_GT(dispatchOnce(loop, kDispatchTimeoutMilliseconds), 0U) << "重建后的等待没等到自己的事件";
        ASSERT_TRUE(nextWait.isReady());
        EXPECT_TRUE(nextWait.handle().promise().result());

        secondWatcher->~IoWatcher();

        Platform::FileDescriptor::close(localDescriptor);
        Platform::FileDescriptor::close(peerDescriptor);
    }
#endif // !ASYN_PLATFORM_WIN32

} // namespace AsynGyanis::Core
