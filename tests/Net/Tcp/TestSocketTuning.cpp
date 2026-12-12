// 套接字调参面：缓冲区上限（SO_SNDBUF/SO_RCVBUF）的读写、监听器下发与连接继承、延迟接受
// （TCP_DEFER_ACCEPT）与 TFO（TCP_FASTOPEN）的平台支持约定、TCP 保活（SO_KEEPALIVE 与探测时刻表）
// 覆盖场景：
//   一. Platform::Socket 的缓冲区 setter：正值下发成功且 getsockopt 可读回不小于请求值；
//       非正值被拒绝（不把含糊取值交给内核）
//   二. 延迟接受的平台约定：Windows 无该选项（返回 false，按不支持降级），Linux 应成功
//   三. TcpAcceptor 调参下发：监听套接字与每条接受到的连接都带上配置的缓冲区上限
//   四. TFO 的平台约定与监听器下发
//   五. 保活的时刻表读回、非正 idle 被拒，以及「只对接受到的连接下发、不配置就不开」

#include "Net/Tcp/TcpAcceptor.h"

#include "Core/EventLoop/EventLoop.h"
#include "Core/Socket/AsyncSocket.h"
#include "Core/Socket/InetAddress.h"
#include "Platform/IO/FileDescriptor.h"
#include "Platform/IO/Socket.h"
#include "Platform/Platform.h"

#include "CoreTestSupport.h"
#include "ExpectedAssertions.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace AsynGyanis::Net
{
    namespace
    {
        /// 等待上限：回环上的接受动作远快于此
        constexpr std::chrono::milliseconds kWaitTimeout{5000};

        /// 本用例使用的缓冲区上限（64 KiB：明显高于系统默认，且各平台都允许）
        constexpr int kBufferSizeBytes = 64 * 1024;

        /**
         * @brief 轮询等待条件成立
         * @param predicate 条件
         * @param timeout 等待上限
         * @return true 在时限内成立
         */
        template<typename Predicate>
        bool waitUntil(Predicate predicate, const std::chrono::milliseconds timeout)
        {
            const auto deadline = std::chrono::steady_clock::now() + timeout;
            while (std::chrono::steady_clock::now() < deadline)
            {
                if (predicate())
                {
                    return true;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds{1});
            }
            return predicate();
        }

        /**
         * @brief 读取套接字整数选项
         * @param descriptor 目标描述符
         * @param level 选项层级
         * @param optionName 选项名
         * @return int 选项值；读取失败返回 -1
         */
        int queryIntegerOption(const int descriptor, const int level, const int optionName)
        {
            int       optionValue  = -1;
            socklen_t optionLength = static_cast<socklen_t>(sizeof(optionValue));
            if (::getsockopt(descriptor, level, optionName, reinterpret_cast<char *>(&optionValue), &optionLength) != 0)
            {
                return -1;
            }
            return optionValue;
        }

        /**
         * @brief 查询 TFO 开关的读回值
         * @details 不能复用 queryIntegerOption()：它把缓冲区初始化成 -1 以便识别读取失败，
         *          而 Windows 的 getsockopt(TCP_FASTOPEN) 只写回 1 字节布尔值（0x01），
         *          落在预置的 0xFFFFFFFF 上就成了 0xFFFFFF01（-255）这种看似失败的假象。
         *          这里零初始化缓冲区，读回值只按「是否为正」判定。
         * @param descriptor 目标套接字描述符
         * @return int 选项值（Windows 为 0/1，Linux 为队列长度）；读取失败返回 -1
         */
        int queryFastOpenValue(const int descriptor)
        {
            int       optionValue  = 0;
            socklen_t optionLength = static_cast<socklen_t>(sizeof(optionValue));
            if (::getsockopt(descriptor, IPPROTO_TCP, TCP_FASTOPEN, reinterpret_cast<char *>(&optionValue), &optionLength) != 0)
            {
                return -1;
            }
            return optionValue;
        }

        /**
         * @brief 查询 SO_KEEPALIVE 开关的读回值
         * @details 不能复用 queryIntegerOption()：它把缓冲区预置成 -1 以便识别读取失败，而 Windows 的
         *          getsockopt(SO_KEEPALIVE) 只写回 1 字节布尔值，落在预置的 0xFFFFFFFF 上会读成
         *          -256（关）/-255（开）这种「看着有值却是负的」假象（与 queryFastOpenValue() 同一坑）。
         *          这里零初始化缓冲区，读回值按 0/非 0 判定；读取失败交回 -1，因此「已开启」一侧
         *          要按 EXPECT_GT 而不是 EXPECT_NE 断，否则失败也会读成非 0 而假绿
         * @param descriptor 目标套接字描述符
         * @return int 0 = 未开启，正数 = 已开启，-1 = 读取失败
         */
        int queryKeepAliveSwitch(const int descriptor)
        {
            int       optionValue  = 0;
            socklen_t optionLength = static_cast<socklen_t>(sizeof(optionValue));
            if (::getsockopt(descriptor, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<char *>(&optionValue), &optionLength) != 0)
            {
                return -1;
            }
            return optionValue;
        }

        /**
         * @brief 查询监听描述符上由内核实际分配的本地地址（端口 0 场景拿真实端口）
         * @param descriptor 监听描述符
         * @return Core::InetAddress 成功时为实际地址，失败时为空地址
         */
        Core::InetAddress queryBoundAddress(const int descriptor)
        {
            sockaddr_storage storage{};
            socklen_t        storageLength = static_cast<socklen_t>(sizeof(storage));
            if (::getsockname(descriptor, reinterpret_cast<sockaddr *>(&storage), &storageLength) != 0)
            {
                return Core::InetAddress{};
            }
            return Core::InetAddress(storage, storageLength);
        }

        /**
         * @brief 读回 SO_LINGER 的当前取值
         * @param descriptor 目标描述符
         * @param isEnabled 出参：逗留是否开启
         * @return int 逗留秒数；读取失败返回 -1（此时 isEnabled 也置假）
         */
        int queryLingerSeconds(const int descriptor, bool &isEnabled)
        {
            linger    option{};
            socklen_t optionLength = static_cast<socklen_t>(sizeof(option));
            if (::getsockopt(descriptor, SOL_SOCKET, SO_LINGER, reinterpret_cast<char *>(&option), &optionLength) != 0)
            {
                isEnabled = false;
                return -1;
            }
            isEnabled = option.l_onoff != 0;
            return static_cast<int>(option.l_linger);
        }

#if !ASYN_PLATFORM_WIN32
        /**
         * @brief 读回 TCP_USER_TIMEOUT 的当前取值（仅 Linux：Windows 没有该选项，本函数不参与编译）
         * @param descriptor 目标描述符
         * @return int 毫秒数；读取失败返回 -1
         */
        int queryUserTimeoutMilliseconds(const int descriptor)
        {
            int       optionValue  = -1;
            socklen_t optionLength = static_cast<socklen_t>(sizeof(optionValue));
            if (::getsockopt(descriptor, IPPROTO_TCP, TCP_USER_TIMEOUT, reinterpret_cast<char *>(&optionValue), &optionLength) != 0)
            {
                return -1;
            }
            return optionValue;
        }
#endif

        /**
         * @brief 在独立线程上驱动事件循环的夹具（定义见 CoreTestSupport.h，借用模式）
         * @note 必须声明在协程任务与结果槽之后：析构顺序保证「先 join 循环线程，
         *       再销毁协程帧与已接受的套接字」，否则循环线程可能恢复已销毁的句柄
         */
        using AsynGyanis::Core::TestSupport::EventLoopThread;

        /**
         * @brief 一次接受尝试的结果槽
         * @details completed 用 release 发布、读侧 acquire 配对：驱动协程先写完 acceptedSockets 再置位，
         *          因此看到 completed 就等于列表已可见；这个顺序是本槽唯一的约定
         */
        struct AcceptOutcome
        {
            std::vector<Core::AsyncSocket> acceptedSockets;  ///< 已接受的连接
            std::atomic<bool>              completed{false}; ///< 驱动协程是否已结束
        };

        /**
         * @brief 驱动一次 accept()，把结果写回结果槽
         * @param acceptor 被测监听器
         * @param outcome 结果槽
         * @return Core::Task<> 协程，结束时 completed 已置位
         */
        Core::Task<> driveAcceptOnce(TcpAcceptor &acceptor, AcceptOutcome &outcome)
        {
            std::optional<Core::AsyncSocket> acceptedSocket = co_await acceptor.accept();
            if (acceptedSocket.has_value())
            {
                outcome.acceptedSockets.push_back(std::move(acceptedSocket.value()));
            }
            outcome.completed.store(true, std::memory_order_release);
            co_return;
        }

        /**
         * @brief 起一次循环线程、驱动一次 accept()，把接受到的连接交回调用方
         * @details 声明顺序保证 EventLoopThread 先于协程帧与结果槽销毁（析构即停循环并 join），
         *          因此超时路径也不会让驱动协程写到已销毁的结果槽上；返回之后调用方只碰描述符
         * @param acceptor 已 bind()/listen() 的监听器
         * @param loop 与 acceptor 关联的事件循环，须比本函数的返回活得久
         * @return std::optional<Core::AsyncSocket> 时限内接受到的连接；超时或没接受到为空
         */
        std::optional<Core::AsyncSocket> acceptOneConnection(TcpAcceptor &acceptor, Core::EventLoop &loop)
        {
            AcceptOutcome   outcome;
            Core::Task<>    acceptTask = driveAcceptOnce(acceptor, outcome);
            EventLoopThread loopThread(loop);
            loopThread.schedule(acceptTask);
            if (!waitUntil([&outcome] { return outcome.completed.load(std::memory_order_acquire); }, kWaitTimeout) || outcome.acceptedSockets.empty())
            {
                return std::nullopt;
            }
            return std::move(outcome.acceptedSockets.front());
        }

        /**
         * @brief 回环客户端：连上监听端口即可（不发送数据）
         * @details 构造即连，失败把描述符置为 kInvalid 而不抛——用例只关心连没连上；析构兜底关闭，
         *          因此禁止拷贝，避免两个对象关同一个号
         */
        class LoopbackClient
        {
        public:
            explicit LoopbackClient(const std::uint16_t port)
            {
                m_descriptor = static_cast<int>(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
                if (!Platform::FileDescriptor::isValid(m_descriptor))
                {
                    m_descriptor = Platform::FileDescriptor::kInvalid;
                    return;
                }

                sockaddr_in address{};
                address.sin_family      = AF_INET;
                address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                address.sin_port        = htons(port);
                if (::connect(m_descriptor, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0)
                {
                    Platform::FileDescriptor::close(m_descriptor);
                    m_descriptor = Platform::FileDescriptor::kInvalid;
                }
            }

            /**
             * @brief 关掉连接描述符；已是 kInvalid 时为空操作
             */
            ~LoopbackClient()
            {
                if (Platform::FileDescriptor::isValid(m_descriptor))
                {
                    Platform::FileDescriptor::close(m_descriptor);
                }
            }

            LoopbackClient(const LoopbackClient &) = delete;

            LoopbackClient &operator=(const LoopbackClient &) = delete;

            /**
             * @brief 连接是否在本对象里建立成功
             * @return bool 描述符有效即为 true
             */
            [[nodiscard]] bool isValid() const noexcept
            {
                return Platform::FileDescriptor::isValid(m_descriptor);
            }

        private:
            int m_descriptor{Platform::FileDescriptor::kInvalid}; ///< 客户端描述符
        };
    } // namespace

    /**
     * @brief 钉住：缓冲区上限的正值被下发且可读回，非正值一律拒绝
     */
    TEST(SocketTuning, BufferSettersAcceptPositiveSizesAndRejectNonPositive)
    {
        int localDescriptor  = Platform::FileDescriptor::kInvalid;
        int remoteDescriptor = Platform::FileDescriptor::kInvalid;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(localDescriptor, remoteDescriptor));

        EXPECT_TRUE(Platform::Socket::setReceiveBufferSize(localDescriptor, kBufferSizeBytes));
        EXPECT_TRUE(Platform::Socket::setSendBufferSize(localDescriptor, kBufferSizeBytes));

        // 内核会按自身策略取整（Linux 约为请求值的两倍），断言方向只保证「不小于请求值」
        EXPECT_GE(queryIntegerOption(localDescriptor, SOL_SOCKET, SO_RCVBUF), kBufferSizeBytes);
        EXPECT_GE(queryIntegerOption(localDescriptor, SOL_SOCKET, SO_SNDBUF), kBufferSizeBytes);

        // 非正值没有「按上限扩容」的语义：直接拒绝，不把含糊取值交给内核
        EXPECT_FALSE(Platform::Socket::setReceiveBufferSize(localDescriptor, 0));
        EXPECT_FALSE(Platform::Socket::setReceiveBufferSize(localDescriptor, -1));
        EXPECT_FALSE(Platform::Socket::setSendBufferSize(localDescriptor, 0));
        EXPECT_FALSE(Platform::Socket::setSendBufferSize(localDescriptor, -1));

        Platform::FileDescriptor::close(localDescriptor);
        Platform::FileDescriptor::close(remoteDescriptor);
    }

    /**
     * @brief 钉住：延迟接受的平台约定——Windows 无该选项（返回 false），Linux 支持
     * @note 探针必须是真实的 TCP 套接字：createPair() 在 Linux 上给的是 AF_UNIX 的 socketpair，
     *       它没有 TCP 层选项，用它探测会得到「平台不支持」的假阴性
     */
    TEST(SocketTuning, DeferAcceptFollowsPlatformSupport)
    {
        Core::EventLoop   loop;
        Core::AsyncSocket probeSocket     = Core::AsyncSocket::create(loop);
        const int         probeDescriptor = probeSocket.fileDescriptor();
        ASSERT_GE(probeDescriptor, 0) << "TCP 探针套接字没有创建成功";

#if ASYN_PLATFORM_WIN32
        // Windows 没有 TCP_DEFER_ACCEPT：按「平台不支持」返回 false，调用方据此处降级
        EXPECT_FALSE(Platform::Socket::setDeferAccept(probeDescriptor, 1));
#else
        EXPECT_TRUE(Platform::Socket::setDeferAccept(probeDescriptor, 1));
#endif
    }

    /**
     * @brief 钉住：监听器把缓冲区上限下发到监听套接字，并作用到每条接受到的连接
     */
    TEST(SocketTuning, AcceptorAppliesBufferSizesToListeningAndAcceptedSockets)
    {
        Core::EventLoop           loop;
        TcpAcceptor               acceptor(loop, Core::InetAddress::localhost(0));
        TcpAcceptor::SocketTuning tuning;
        tuning.receiveBufferBytes = kBufferSizeBytes;
        tuning.sendBufferBytes    = kBufferSizeBytes;
        // 延迟接受一并配置：Windows 上被降级、Linux 上生效，都不应影响监听与接受
        tuning.deferAcceptSeconds = 1;
        acceptor.setSocketTuning(tuning);
        EXPECT_EQ(acceptor.socketTuning().receiveBufferBytes, kBufferSizeBytes);

        ASSERT_TRUE(acceptor.bind());
        ASSERT_TRUE(acceptor.listen(kDefaultListenBacklog));

        // 监听套接字：调参在 listen() 时已下发
        EXPECT_GE(queryIntegerOption(acceptor.fileDescriptor(), SOL_SOCKET, SO_RCVBUF), kBufferSizeBytes);
        EXPECT_GE(queryIntegerOption(acceptor.fileDescriptor(), SOL_SOCKET, SO_SNDBUF), kBufferSizeBytes);

        const Core::InetAddress boundAddress = queryBoundAddress(acceptor.fileDescriptor());
        ASSERT_NE(boundAddress.port(), 0);

        LoopbackClient client(boundAddress.port());
        ASSERT_TRUE(client.isValid());

        AcceptOutcome   outcome;
        Core::Task<>    acceptTask = driveAcceptOnce(acceptor, outcome);
        EventLoopThread loopThread(loop);
        loopThread.schedule(acceptTask);

        ASSERT_TRUE(waitUntil([&outcome] { return outcome.completed.load(std::memory_order_acquire); }, kWaitTimeout)) << "accept() 未在时限内完成";
        ASSERT_EQ(outcome.acceptedSockets.size(), 1U);

        // 接受到的连接：显式下发过同一组取值（不依赖「监听套接字继承」这一平台差异）
        const int acceptedDescriptor = outcome.acceptedSockets.front().fileDescriptor();
        EXPECT_GE(queryIntegerOption(acceptedDescriptor, SOL_SOCKET, SO_RCVBUF), kBufferSizeBytes);
        EXPECT_GE(queryIntegerOption(acceptedDescriptor, SOL_SOCKET, SO_SNDBUF), kBufferSizeBytes);
    }

    /**
     * @brief 钉住：TFO 的平台约定——Windows 与 Linux 都提供 TCP_FASTOPEN 套接字选项，负值被拒
     * @note 探针必须是真实的 TCP 监听套接字：socketpair 在 Linux 上是 AF_UNIX，没有 TCP 层选项；
     *       两侧对读回值的约定不同（Linux 回读入参、Windows 只回读 1/0），因此只断言读回为正
     */
    TEST(SocketTuning, FastOpenIsAcceptedOnListeningSocket)
    {
        Core::EventLoop   loop;
        Core::AsyncSocket probeSocket     = Core::AsyncSocket::create(loop);
        const int         probeDescriptor = probeSocket.fileDescriptor();
        ASSERT_GE(probeDescriptor, 0) << "TCP 探针套接字没有创建成功";

        const Core::InetAddress loopbackAddress = Core::InetAddress::localhost(0);
        ASSERT_TRUE(probeSocket.bind(loopbackAddress.nativeAddress(), loopbackAddress.nativeAddressLength()));
        ASSERT_TRUE(probeSocket.listen(kDefaultListenBacklog));

        // 负值没有「TFO 队列长度」这一语义：直接拒绝，不交给内核
        EXPECT_FALSE(Platform::Socket::setFastOpen(probeDescriptor, -1));

        // 两侧都提供该选项；读回值按平台各自的约定（Linux 为入参、Windows 为 1/0）
        ASSERT_TRUE(Platform::Socket::setFastOpen(probeDescriptor, 32)) << "两个平台都提供 TCP_FASTOPEN 套接字选项";
        EXPECT_GT(queryFastOpenValue(probeDescriptor), 0);
    }

    /**
     * @brief 钉住：监听器把 TFO 队列长度下发到监听套接字
     */
    TEST(SocketTuning, AcceptorAppliesFastOpenToListeningSocket)
    {
        Core::EventLoop           loop;
        TcpAcceptor               acceptor(loop, Core::InetAddress::localhost(0));
        TcpAcceptor::SocketTuning tuning;
        tuning.fastOpenQueueLength = 32;
        acceptor.setSocketTuning(tuning);
        EXPECT_EQ(acceptor.socketTuning().fastOpenQueueLength, 32);

        ASSERT_TRUE(acceptor.bind());
        ASSERT_TRUE(acceptor.listen(kDefaultListenBacklog));

        EXPECT_GT(queryFastOpenValue(acceptor.fileDescriptor()), 0) << "TFO 队列长度没有下发到监听套接字";
    }

    /**
     * @brief 钉住：保活的时刻表按平台各自的入口落地，而 idle 是唯一的开关
     * @details 判据取 getsockopt 读回而不是 setter 返回值（同 NoDelay 那条的理由）。POSIX 把
     *          idle／间隔／次数拆成三个选项，Windows 只有一次 SIO_KEEPALIVE_VALS 且事后读不回时刻表，
     *          所以那一侧只断言开关；系统默认的探测次数两侧取值不同，本用例不把它钉成某个数
     */
    TEST(SocketTuning, KeepAliveIdleIsTheSwitchAndScheduleIsReadableBackWhereThePlatformExposesIt)
    {
        Core::EventLoop   loop;
        Core::AsyncSocket probeSocket     = Core::AsyncSocket::create(loop);
        const int         probeDescriptor = probeSocket.fileDescriptor();
        ASSERT_GE(probeDescriptor, 0) << "TCP 探针套接字没有创建成功";

        // 新建的 TCP 套接字默认不开保活：后半段「开了之后读回非 0」要有这条对照才不是恒真
        EXPECT_EQ(queryKeepAliveSwitch(probeDescriptor), 0);

        // idle 非正即拒，且拒绝发生在动套接字之前
        EXPECT_FALSE(Platform::Socket::setKeepAlive(probeDescriptor, 0, 10, 3));
        EXPECT_FALSE(Platform::Socket::setKeepAlive(probeDescriptor, -1, 10, 3));
        EXPECT_EQ(queryKeepAliveSwitch(probeDescriptor), 0) << "被拒的调用不该已经把保活置上";

        ASSERT_TRUE(Platform::Socket::setKeepAlive(probeDescriptor, 30, 10, 4));
        EXPECT_GT(queryKeepAliveSwitch(probeDescriptor), 0) << "setKeepAlive 报成功却没开启保活";
#if !ASYN_PLATFORM_WIN32
        EXPECT_EQ(queryIntegerOption(probeDescriptor, IPPROTO_TCP, TCP_KEEPIDLE), 30);
        EXPECT_EQ(queryIntegerOption(probeDescriptor, IPPROTO_TCP, TCP_KEEPINTVL), 10);
        EXPECT_EQ(queryIntegerOption(probeDescriptor, IPPROTO_TCP, TCP_KEEPCNT), 4);
#endif

        // 只给 idle 时其余两格保持系统默认：把 0 下发出去，Linux 上内核直接 EINVAL（三个时刻表选项
        // 都如此，另用独立探针验过），Windows 上则是一条读不回的路——实测把 0 递进 SIO_KEEPALIVE_VALS
        // 照样回成功，所以这一格只能靠「非正不下发」来守，不能靠返回值发现问题
        Core::AsyncSocket idleOnlySocket     = Core::AsyncSocket::create(loop);
        const int         idleOnlyDescriptor = idleOnlySocket.fileDescriptor();
        ASSERT_GE(idleOnlyDescriptor, 0) << "TCP 探针套接字没有创建成功";
        ASSERT_TRUE(Platform::Socket::setKeepAlive(idleOnlyDescriptor, 45, 0, 0));
        EXPECT_GT(queryKeepAliveSwitch(idleOnlyDescriptor), 0);
#if !ASYN_PLATFORM_WIN32
        EXPECT_EQ(queryIntegerOption(idleOnlyDescriptor, IPPROTO_TCP, TCP_KEEPIDLE), 45);
        EXPECT_GT(queryIntegerOption(idleOnlyDescriptor, IPPROTO_TCP, TCP_KEEPINTVL), 0) << "调用方没给间隔时不该把 0 下发给内核";
        EXPECT_GT(queryIntegerOption(idleOnlyDescriptor, IPPROTO_TCP, TCP_KEEPCNT), 0) << "调用方没给次数时不该把 0 下发给内核";
#endif
    }

    /**
     * @brief 钉住：监听器把保活下发到每条接受到的连接，监听套接字与未配置时都不开
     * @details 半开会话的兜底落在连接上——监听套接字上还没有连接可探。对照那一段（不配置保活的
     *          监听器，其接受到的连接读回必须是 0）是这条判据的另一半：没有它，「无条件给每条连接
     *          开保活」这种实现同样测不出来
     */
    TEST(SocketTuning, AcceptorAppliesKeepAliveToAcceptedConnectionsOnly)
    {
        Core::EventLoop           loop;
        TcpAcceptor               acceptor(loop, Core::InetAddress::localhost(0));
        TcpAcceptor::SocketTuning tuning;
        tuning.keepAliveIdleSeconds     = 30;
        tuning.keepAliveIntervalSeconds = 10;
        tuning.keepAliveProbeCount      = 4;
        acceptor.setSocketTuning(tuning);
        EXPECT_EQ(acceptor.socketTuning().keepAliveIdleSeconds, 30);

        ASSERT_TRUE(acceptor.bind());
        ASSERT_TRUE(acceptor.listen(kDefaultListenBacklog));
        EXPECT_EQ(queryKeepAliveSwitch(acceptor.fileDescriptor()), 0) << "监听套接字上没有连接，不该下发保活";

        const Core::InetAddress boundAddress = queryBoundAddress(acceptor.fileDescriptor());
        ASSERT_NE(boundAddress.port(), 0);
        LoopbackClient client(boundAddress.port());
        ASSERT_TRUE(client.isValid());

        const std::optional<Core::AsyncSocket> accepted = acceptOneConnection(acceptor, loop);
        ASSERT_HAS_VALUE(accepted) << "accept() 未在时限内交回连接";
        const int acceptedDescriptor = accepted->fileDescriptor();
        EXPECT_GT(queryKeepAliveSwitch(acceptedDescriptor), 0) << "配置的保活没有下发到接受到的连接";
#if !ASYN_PLATFORM_WIN32
        EXPECT_EQ(queryIntegerOption(acceptedDescriptor, IPPROTO_TCP, TCP_KEEPIDLE), 30);
        EXPECT_EQ(queryIntegerOption(acceptedDescriptor, IPPROTO_TCP, TCP_KEEPCNT), 4);
#endif

        // 对照：同形状但不配置保活，接受到的连接必须仍是系统默认（不开）
        Core::EventLoop plainLoop;
        TcpAcceptor     plainAcceptor(plainLoop, Core::InetAddress::localhost(0));
        ASSERT_TRUE(plainAcceptor.bind());
        ASSERT_TRUE(plainAcceptor.listen(kDefaultListenBacklog));
        const Core::InetAddress plainAddress = queryBoundAddress(plainAcceptor.fileDescriptor());
        ASSERT_NE(plainAddress.port(), 0);
        LoopbackClient plainClient(plainAddress.port());
        ASSERT_TRUE(plainClient.isValid());

        const std::optional<Core::AsyncSocket> plainAccepted = acceptOneConnection(plainAcceptor, plainLoop);
        ASSERT_HAS_VALUE(plainAccepted) << "accept() 未在时限内交回连接";
        EXPECT_EQ(queryKeepAliveSwitch(plainAccepted->fileDescriptor()), 0) << "没配置的监听器不该替连接开启保活";
    }
    /**
     * @brief 钉住 SO_LINGER 的三种形状：开启并等待、开启且超时 0（立即复位）、关闭
     * @details 读回值按结构体两格分别断言：只看「设置成功」无法区分「开启逗留 5 秒」与
     *          「开启逗留 0 秒（close() 发 RST）」——这两档在收口行为上完全不同
     * @note 负的秒数按 0 处理（同样是「不等待」）：这一格是形状归一，不是错误
     */
    TEST(SocketTuning, LingerCanBeEnabledReadBackAndResetToZero)
    {
        Core::EventLoop   loop;
        Core::AsyncSocket probeSocket     = Core::AsyncSocket::create(loop);
        const int         probeDescriptor = probeSocket.fileDescriptor();
        ASSERT_GE(probeDescriptor, 0) << "TCP 探针套接字没有创建成功";

        // 新套接字默认不逗留：后半段「开了之后读回开启」要有这条对照才不是恒真
        bool isEnabled = true;
        EXPECT_EQ(queryLingerSeconds(probeDescriptor, isEnabled), 0);
        EXPECT_FALSE(isEnabled);

        ASSERT_TRUE(Platform::Socket::setLinger(probeDescriptor, true, 5));
        EXPECT_EQ(queryLingerSeconds(probeDescriptor, isEnabled), 5) << "逗留秒数没有原样下发";
        EXPECT_TRUE(isEnabled);

        // 立即复位收口那一档：开启逗留、超时 0
        ASSERT_TRUE(Platform::Socket::setLinger(probeDescriptor, true, 0));
        EXPECT_EQ(queryLingerSeconds(probeDescriptor, isEnabled), 0);
        EXPECT_TRUE(isEnabled) << "超时 0 与「关闭逗留」是两回事：前者仍要开启";

        // 负值按 0（不等待），不当作错误
        ASSERT_TRUE(Platform::Socket::setLinger(probeDescriptor, true, -3));
        EXPECT_EQ(queryLingerSeconds(probeDescriptor, isEnabled), 0);
        EXPECT_TRUE(isEnabled);

        ASSERT_TRUE(Platform::Socket::setLinger(probeDescriptor, false, 0));
        EXPECT_FALSE(queryLingerSeconds(probeDescriptor, isEnabled) != 0 || isEnabled) << "关闭逗留没生效";
    }

    /**
     * @brief 钉住 TCP_USER_TIMEOUT 的平台约定：Linux 下发且能读回，Windows 没有这一格（明确读数而非静默跳过）
     * @details 这一格在 Windows 上不存在（TCP_MAXRT 语义不同，本层不当等价物），判据因此分平台：
     *          Linux 侧断言「设了、读回等于设的值」；Windows 侧断言「能力查询为假、下发被如实拒掉」——
     *          后者就是那条「明确读数」，不是把它当作设置失败记进错误路径
     * @note 证伪：Linux 侧把 setUserTimeout 的检查整段删掉（直接返回 true 而不下发），读回那一条立刻红；
     *       把 hasUserTimeout() 写成恒真，Windows 侧第一条断言红
     */
    TEST(SocketTuning, UserTimeoutIsLinuxOnlyAndReadsBackWhereAvailable)
    {
        Core::EventLoop   loop;
        Core::AsyncSocket probeSocket     = Core::AsyncSocket::create(loop);
        const int         probeDescriptor = probeSocket.fileDescriptor();
        ASSERT_GE(probeDescriptor, 0) << "TCP 探针套接字没有创建成功";

#if ASYN_PLATFORM_WIN32
        // 本平台没有这一格：能力查询为假，下发返回假（调用方据此报「这台机器上不存在」）
        EXPECT_FALSE(Platform::Socket::hasUserTimeout()) << "Windows 上不该报出这个能力";
        EXPECT_FALSE(Platform::Socket::setUserTimeout(probeDescriptor, 30000)) << "Windows 上下发应当被如实拒掉";
#else
        EXPECT_TRUE(Platform::Socket::hasUserTimeout()) << "POSIX 侧应当报出这个能力";
        ASSERT_TRUE(Platform::Socket::setUserTimeout(probeDescriptor, 30000));
        EXPECT_EQ(queryUserTimeoutMilliseconds(probeDescriptor), 30000) << "在途时限没有原样下发（单位是毫秒）";
#endif
    }

    /**
     * @brief 钉住：非正的毫秒数不下发（0 在内核里是关掉这一项、负值无定义），且拒绝发生在动套接字之前
     * @note Windows 上所有调用都回假，这条在那侧不构成判据；Linux 侧它才是真判据（没有它，
     *       「把 0 也当合法值下发」这种实现测不出来）
     */
    TEST(SocketTuning, UserTimeoutRejectsNonPositiveValues)
    {
        Core::EventLoop   loop;
        Core::AsyncSocket probeSocket     = Core::AsyncSocket::create(loop);
        const int         probeDescriptor = probeSocket.fileDescriptor();
        ASSERT_GE(probeDescriptor, 0) << "TCP 探针套接字没有创建成功";

        EXPECT_FALSE(Platform::Socket::setUserTimeout(probeDescriptor, 0));
        EXPECT_FALSE(Platform::Socket::setUserTimeout(probeDescriptor, -1));
    }

    /**
     * @brief 钉住：监听器把「在途时限 + 立即复位收口」下发到每条接受到的连接，未配置时不碰这两项
     * @details 两条判据各自的对照都在场：配置侧读回生效、未配置侧的连接必须是系统默认（逗留关闭）。
     *          在途时限那一格仅 Linux 能读回，Windows 只断逗留（它没有该选项，见上一条用例）
     */
    TEST(SocketTuning, AcceptorAppliesUserTimeoutAndLingerToAcceptedConnections)
    {
        Core::EventLoop           loop;
        TcpAcceptor               acceptor(loop, Core::InetAddress::localhost(0));
        TcpAcceptor::SocketTuning tuning;
        tuning.userTimeoutMilliseconds = 30000;
        tuning.lingerSeconds           = -1; // 立即复位收口档
        acceptor.setSocketTuning(tuning);
        EXPECT_EQ(acceptor.socketTuning().lingerSeconds, -1);

        ASSERT_TRUE(acceptor.bind());
        ASSERT_TRUE(acceptor.listen(kDefaultListenBacklog));
        const Core::InetAddress boundAddress = queryBoundAddress(acceptor.fileDescriptor());
        ASSERT_NE(boundAddress.port(), 0);
        LoopbackClient client(boundAddress.port());
        ASSERT_TRUE(client.isValid());

        const std::optional<Core::AsyncSocket> accepted = acceptOneConnection(acceptor, loop);
        ASSERT_HAS_VALUE(accepted) << "accept() 未在时限内交回连接";
        const int acceptedDescriptor = accepted->fileDescriptor();

        bool isEnabled = false;
        EXPECT_EQ(queryLingerSeconds(acceptedDescriptor, isEnabled), 0) << "立即复位收口档应当落成「开启逗留、超时 0」";
        EXPECT_TRUE(isEnabled) << "配置的逗留没有下发到接受到的连接";
#if !ASYN_PLATFORM_WIN32
        EXPECT_EQ(queryUserTimeoutMilliseconds(acceptedDescriptor), 30000) << "配置的在途时限没有下发到接受到的连接";
#endif

        // 对照：同形状但不配置这两项，接受到的连接必须仍是系统默认（逗留关闭）
        Core::EventLoop plainLoop;
        TcpAcceptor     plainAcceptor(plainLoop, Core::InetAddress::localhost(0));
        ASSERT_TRUE(plainAcceptor.bind());
        ASSERT_TRUE(plainAcceptor.listen(kDefaultListenBacklog));
        const Core::InetAddress plainAddress = queryBoundAddress(plainAcceptor.fileDescriptor());
        ASSERT_NE(plainAddress.port(), 0);
        LoopbackClient plainClient(plainAddress.port());
        ASSERT_TRUE(plainClient.isValid());

        const std::optional<Core::AsyncSocket> plainAccepted = acceptOneConnection(plainAcceptor, plainLoop);
        ASSERT_HAS_VALUE(plainAccepted) << "accept() 未在时限内交回连接";
        EXPECT_FALSE(queryLingerSeconds(plainAccepted->fileDescriptor(), isEnabled) != 0 || isEnabled) << "没配置的监听器不该替连接开启逗留";
    }

} // namespace AsynGyanis::Net
