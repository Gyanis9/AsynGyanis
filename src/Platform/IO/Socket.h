/**
 * @file Socket.h
 * @brief Winsock 生命周期管理与 socket 级跨平台原语
 * @author Gyanis
 * @date 2026-09-10
 * @version 1.0.0
 * @copyright Copyright (c) . All rights reserved.
 */

#pragma once

#include "AsynGyanisExport.h"

#include "Platform/Platform.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <system_error>

namespace AsynGyanis::Platform
{
    /**
     * @brief 一对套接字地址：本体与长度
     *
     * @details 长度随地址族变化，因此两者必须一起传递，不能各自单独存。数据报路径尤其需要它：
     *          同一条数据报套接字要面对任意多个对端，收发都得把「这一条是对谁/来自谁」带上。
     * @note 与 Core::InetAddress 的分工：本类型是平台层的裸结构，只负责在系统调用之间搬运；
     *       IP 文本化、端口访问、解析等便利操作在 Core 层做。
     */
    struct ASYN_PLATFORM_API SocketAddress
    {
        sockaddr_storage storage{}; ///< 地址本体（放得下 IPv4/IPv6）
        socklen_t        length{0}; ///< 实际长度；0 表示未设置
    };

    /**
     * @brief socket 层跨平台工具
     *
     * @details Windows 上任何 socket API 调用前必须完成 WSAStartup；Linux 上
     *          无需启动子系统，首次 initialize() 只落一次进程级设置，因此调用方无需平台分支。
     * @note initialize()/finalize() 以引用计数配对：多个持有网络资源的对象可各自成对调用，
     *       Winsock 只在首个 initialize() 时启动、在最后一个 finalize() 时清理。
     */
    class ASYN_PLATFORM_API Socket
    {
    public:
        /**
         * @brief 聚合写的一段数据
         * @details 多段按数组顺序拼起来就是线上字节流；地址与长度都必须由调用方保证有效，
         *          本层不持有也不复制数据。
         */
        struct WriteBuffer
        {
            const void *data;   ///< 段起始地址
            std::size_t length; ///< 段字节数
        };

        /**
         * @brief 单次聚合写的段数上限
         * @details Windows 的 WSASend 上限为 16，Linux 的 writev 为 IOV_MAX（1024），
         *          这里取两个平台的公共安全值。超出上限直接失败并置错误码，不静默拆分：
         *          拆分会让「一次系统调用」这个前提悄悄失效，调用方无从察觉。
         */
        static constexpr std::size_t kMaximumVectorCount = 16;

        /**
         * @brief Winsock 初始化引用的 RAII 守卫
         *
         * @details 构造时申请一次 initialize() 引用，析构时自动释放。适用于存在多条
         *          返回路径、手工配对 finalize() 容易遗漏的调用方（如域名解析）。
         */
        class Initialization
        {
        public:
            /**
             * @brief 申请一次网络子系统初始化引用
             */
            Initialization() noexcept : m_valid(initialize())
            {
            }

            /**
             * @brief 释放本次申请到的网络子系统初始化引用
             *
             * @details 只在确实取得引用时释放：构造失败的实例（m_valid 为 false）仍会被析构，
             *          无条件释放会把引用计数减成负数，此后真正的使用者反而拿不到初始化。
             * @note 不抛异常（noexcept）：析构期间抛会直接终止进程，而这里唯一可能的失败
             *       （平台终化失败）也没有可补偿的动作。
             */
            ~Initialization() noexcept
            {
                // 仅在确实取得引用时释放，避免把引用计数减成负数
                if (m_valid)
                {
                    finalize();
                }
            }

            Initialization(const Initialization &) = delete;

            Initialization &operator=(const Initialization &) = delete;

            /**
             * @brief 查询初始化引用是否申请成功
             * @return true 引用已建立，可继续调用 socket API
             */
            [[nodiscard]] bool isValid() const noexcept
            {
                return m_valid;
            }

        private:
            bool m_valid = false; ///< 是否成功取得 Winsock 初始化引用
        };

        /**
         * @brief 申请网络子系统初始化引用（Windows 下按需执行 WSAStartup）
         * @return true 引用已建立（首次调用会真正启动 Winsock）
         * @return false Windows 下 WSAStartup 失败
         * @note Linux 上首次调用同时忽略 SIGPIPE（sendfile 没有 per-call 标志）
         */
        static bool initialize() noexcept;

        /**
         * @brief 释放一次网络子系统初始化引用（引用归零时执行 WSACleanup）
         * @details 与 initialize() 成对调用；仍有其他引用存活时不会真正清理，
         *          以免提前拆掉存活 socket 依赖的 Winsock 状态。
         */
        static void finalize() noexcept;

        /**
         * @brief 接受一条传入连接
         * @details Linux 使用 accept4 一次性置入非阻塞与 close-on-exec 标志；Windows 无 accept4，
         *          接受成功后单独设置非阻塞并取消句柄继承位——两侧交出的连接都不得随进程创建传下去。
         * @param listenDescriptor 监听描述符
         * @param address 输出参数，对端地址，可为 nullptr
         * @param addressLength 输入输出参数，address 缓冲区容量与实际写入长度
         * @return int 新连接描述符，失败返回 FileDescriptor::kInvalid
         */
        static int accept(int listenDescriptor, sockaddr *address, socklen_t *addressLength) noexcept;

        /**
         * @brief 创建一个非阻塞、close-on-exec 的套接字
         * @details POSIX 用 SOCK_NONBLOCK|SOCK_CLOEXEC 在创建时一次置好；Windows 没有等价标志，
         *          建完再设非阻塞与不可继承。
         * @param domain 地址族（AF_INET/AF_INET6）
         * @param type 套接字类型（SOCK_STREAM/SOCK_DGRAM）
         * @return int 新描述符；失败返回 FileDescriptor::kInvalid，原因见 PlatformError::lastSocketErrorCode()
         */
        static int create(int domain, int type) noexcept;

        /**
         * @brief 绑定本地地址
         * @param descriptor 目标套接字
         * @param address 地址本体
         * @param addressLength 地址长度
         * @return true 绑定成功；false 描述符无效或系统拒绝
         */
        static bool bind(int descriptor, const sockaddr *address, socklen_t addressLength) noexcept;

        /**
         * @brief 开始监听流式套接字
         * @param descriptor 目标套接字
         * @param backlog 等待接受队列长度
         * @return true 监听已开始；false 描述符无效或系统拒绝
         */
        static bool listen(int descriptor, int backlog) noexcept;

        /**
         * @brief 发起连接
         * @details 非阻塞套接字的「进行中」以失败返回并置 kInProgress；调用方据此转去等可写。
         * @param descriptor 目标套接字
         * @param address 对端地址
         * @param addressLength 地址长度
         * @return true 已连接；false 失败或进行中
         */
        static bool connect(int descriptor, const sockaddr *address, socklen_t addressLength) noexcept;

        /**
         * @brief 发送一段字节
         * @param descriptor 目标套接字
         * @param buffer 段起始地址
         * @param length 段字节数
         * @param flags 系统调用标志（MSG_NOSIGNAL 等）
         * @return ssize_t 实际发送字节数；失败返回 -1 并保留系统错误码
         */
        static ssize_t send(int descriptor, const void *buffer, std::size_t length, int flags) noexcept;

        /**
         * @brief 接收一段字节
         * @param descriptor 目标套接字
         * @param buffer 接收缓冲
         * @param length 缓冲容量
         * @param flags 系统调用标志
         * @return ssize_t 实际接收字节数；0 表示对端关闭；失败返回 -1
         */
        static ssize_t receive(int descriptor, void *buffer, std::size_t length, int flags) noexcept;

        /**
         * @brief 取对端地址
         * @param descriptor 目标套接字
         * @param address 输出缓冲
         * @param addressLength 输入输出参数：缓冲容量与实际写入长度
         * @return true 取到；false 描述符无效或系统拒绝
         */
        static bool peerAddress(int descriptor, sockaddr *address, socklen_t *addressLength) noexcept;

        /**
         * @brief 取本地地址
         * @param descriptor 目标套接字
         * @param address 输出缓冲
         * @param addressLength 输入输出参数：缓冲容量与实际写入长度
         * @return true 取到；false 描述符无效或系统拒绝
         */
        static bool localAddress(int descriptor, sockaddr *address, socklen_t *addressLength) noexcept;

        /**
         * @brief 关闭一个方向的传输
         * @param descriptor 目标套接字
         * @param how SHUT_RD/SHUT_WR/SHUT_RDWR
         * @return true 已下发；false 描述符无效或系统拒绝
         */
        static bool shutdown(int descriptor, int how) noexcept;

        /**
         * @brief 把最近一次套接字失败包成 error_code
         * @return std::error_code 套接字错误码；没有失败时为 0
         */
        [[nodiscard]] static std::error_code lastError() noexcept;

        /**
         * @brief 开启地址复用（SO_REUSEADDR）
         * @details 允许绑定到仍处于 TIME_WAIT 的地址，服务重启时不再偶发「地址已被占用」；
         *          两个平台的语义一致，故监听套接字默认都该打开它。
         * @param descriptor 目标套接字描述符
         * @return true 设置成功；false 失败，可用 PlatformError::lastSocketErrorCode() 取原因
         */
        static bool setReuseAddress(int descriptor) noexcept;

        /**
         * @brief 开启端口复用（SO_REUSEPORT）
         * @details Linux 3.9+ 支持，可让多个监听套接字分摊 accept 队列并各自独立绑定同端口；
         *          Windows 没有该选项，此时返回 false，调用方按「不支持」降级而不必视为错误。
         * @param descriptor 目标套接字描述符
         * @return true 设置成功；false 平台不提供该选项或设置失败
         */
        static bool setReusePort(int descriptor) noexcept;

        /**
         * @brief 多进程共享同一监听端口时，是否必须由 master 移交监听套接字
         * @details SO_REUSEPORT 存在时（Linux）各 worker 可自行 bind 同一端口并分摊连接；
         *          没有等价物时（Windows）多个进程各自 bind 会让内核把连接全交给最后一个，
         *          必须先 bind 一次再把监听引用逐个交给 worker。
         * @return true 需要移交（Windows）
         * @return false 可由各 worker 自行 bind（Linux）
         */
        [[nodiscard]] static bool requiresListenerHandoff() noexcept;

        /**
         * @brief 本平台是否提供「文件到套接字」的零拷贝发送
         * @details 只有 Linux 的 sendfile 可用：Windows 的 TransmitFile 在非阻塞套接字上仍会
         *          阻塞线程，且单次调用停在中途仍返回成功、进度无法按返回值推进，本引擎不用它。
         *          调用方据此在运行期在「映射 + sendFileChunk」与「读入堆缓冲再聚合写」之间选，
         *          自己的代码不必按平台切开。
         * @return true 可以调用 sendFileChunk；false 该能力不可用，请走普通发送路径
         */
        [[nodiscard]] static bool supportsZeroCopySend() noexcept;

        /**
         * @brief 关闭 Nagle 算法（TCP_NODELAY）
         * @details 低延迟协议（HTTP 小响应、RPC）必须关闭合批，否则小包会被攒到 ACK 才发出。
         * @param descriptor 目标套接字描述符
         * @return true 设置成功
         */
        static bool setNoDelay(int descriptor) noexcept;

        /**
         * @brief 开启 TCP 保活（SO_KEEPALIVE），并按给定取值覆盖内核的探测时刻表
         * @details 半开会话（对端断电、拔线、中间 NAT 提前回收映射）不会发来 FIN，本端于是一直
         *          占着描述符与每连接状态；开启保活后内核在连接空闲若干秒起自行发探测包，
         *          连续失败到达探测上限即以 ETIMEDOUT 报错，连接这才被回收。
         *          idleSeconds 是本函数唯一的开关：非正直接拒绝，因为「开了保活但时刻表全按系统
         *          默认」等于空闲两小时才探第一次，服务器要的兜底并没有发生。
         * @param descriptor 目标套接字描述符
         * @param idleSeconds 连接空闲多少秒之后开始探测，必须为正
         * @param intervalSeconds 两次探测之间的间隔秒数；非正表示保持系统默认
         * @param probeCount 连续失败多少次判定连接已死；非正表示保持系统默认
         * @return true 保活已开启，且「本平台有此入口」的参数都下发成功
         * @note 探测时刻表两侧走的不是同一个接口：POSIX 是 TCP_KEEPIDLE / TCP_KEEPINTVL /
         *       TCP_KEEPCNT 三个选项，Windows 只有 SIO_KEEPALIVE_VALS 一次调用、且没有探测次数的
         *       入口（次数由系统固定）。因此 Windows 上 intervalSeconds 非正时只开启保活而不改时刻表，
         *       probeCount 一律忽略，且新时刻表读不回来（getsockopt 只反映 SO_KEEPALIVE 的开关）。
         *       跨平台的判据因此只能押「保活开没开」，探测次数与时刻表取值各按平台单独断言
         */
        static bool setKeepAlive(int descriptor, int idleSeconds, int intervalSeconds, int probeCount) noexcept;

        /**
         * @brief 设置发送缓冲上限（SO_SNDBUF）
         * @details 上限偏小会限制单连接的带宽时延积（高延迟链路上吞吐下降），偏大则在高并发下
         *          按连接放大内存占用。取值只是上限提示：内核会按自身策略取整（Linux 的实际值
         *          约为请求值的两倍，以 getsockopt 读数为准）。
         * @param descriptor 目标套接字描述符
         * @param byteCount 期望的字节数，必须为正
         * @return true 设置成功；false 取值非正或系统拒绝
         */
        static bool setSendBufferSize(int descriptor, int byteCount) noexcept;

        /**
         * @brief 设置接收缓冲上限（SO_RCVBUF），语义同 setSendBufferSize()
         * @param descriptor 目标套接字描述符
         * @param byteCount 期望的字节数，必须为正
         * @return true 设置成功；false 取值非正或系统拒绝
         */
        static bool setReceiveBufferSize(int descriptor, int byteCount) noexcept;

        /**
         * @brief 开启延迟接受（TCP_DEFER_ACCEPT，仅 Linux）
         * @details 内核等到连接上出现数据（或超过给定秒数）才把连接放进 accept 队列，
         *          用于过滤「连上就静默」的空连接并减少事件循环唤醒；Windows 没有该选项，
         *          返回 false，调用方按「不支持」降级而不是当作失败（与 setReusePort() 同惯例）。
         * @param descriptor 目标监听套接字描述符
         * @param seconds 最长等待秒数；0 表示关闭
         * @return true 设置成功；false 平台不提供该选项或设置失败
         */
        static bool setDeferAccept(int descriptor, int seconds) noexcept;

        /**
         * @brief 在监听套接字上开启 TCP Fast Open（TFO）
         * @details TFO 允许客户端在三次握手完成之前就携带数据（RFC 7413）：客户端把首个数据段
         *          放进 SYN，服务端验证 cookie 后即可连同握手应答一起交付给应用层，省掉一个 RTT。
         *          内核在服务端只接受携带有效 TFO cookie 的连接，普通连接不受影响，因此开启本项
         *          对既有客户端是透明的。
         * @param descriptor 目标监听套接字描述符
         * @param queueLength 允许同时处于「TFO 未完成握手」状态的连接数上限；0 表示关闭 TFO。
         *        负值没有对应语义，直接拒绝
         * @return true 设置成功；false 取值非法、平台不提供该选项（内核或 SDK 头里没有
         *         TCP_FASTOPEN）或设置失败
         * @note Windows 与 Linux 都提供该套接字选项，但两侧对「读回值」的约定不同：
         *       Linux 原样回读入参，Windows 只回读 1/0（是否开启），因此读回校验不能按入参比对
         * @note 开启只是「允许」：服务端是否真正接受 TFO 由系统开关（Linux 的
         *       net.ipv4.tcp_fastopen 服务端位）决定，两处都就位时才生效
         */
        static bool setFastOpen(int descriptor, int queueLength) noexcept;

        /**
         * @brief 设置「已送出但未被确认的数据最多在途多久」（TCP_USER_TIMEOUT，仅 Linux）
         *
         * @details 半开治理里比保活更直接的一格：保活要等连接空闲够久才开始探测，而对端断电、
         *          拔线、中间设备黑掉时，本端往往还在反复重传。本选项让内核在「已送出的数据连续
         *          这么多毫秒收不到确认」时直接判死连接（ETIMEDOUT），把重传预算从内核默认的
         *          十几分钟压到业务能接受的数量级。对端正常收数据时它不产生任何影响——判据是
         *          「有在途未确认的数据」，不是「连接空闲」。
         *
         * @param descriptor 目标套接字描述符
         * @param milliseconds 允许的在途时长上限，单位毫秒（这是本选项的原生单位，与保活那族
         *        选项的秒不同），必须为正
         * @return true 设置成功；false 取值非正，或本平台没有这一格（见 `hasUserTimeout()`）
         * @note Windows 没有该选项。它的 `TCP_MAXRT` 语义不同（管的是重传超时上限、以秒计），
         *       且同属「重传参数」而不是「未被确认的数据在途多久」，因此本层不把它当等价物下发。
         *       读法：`hasUserTimeout()` 为假即「这台机器上不存在这一格」，不要把它当成「设置失败」
         *       记进错误路径（`sendfile`/`TransmitFile` 那一族吃过这个亏：静默跳过被当成了已生效）
         */
        static bool setUserTimeout(int descriptor, int milliseconds) noexcept;

        /**
         * @brief 本平台是否提供 TCP_USER_TIMEOUT
         * @details 判据是编译期特性宏（不是运行期试探）：Linux 内核 2.6.37+ 与 glibc 头都在，宏在即可用。
         *          给调用方一个能读出来的能力格：设置失败与「本平台没有这一格」是两回事，
         *          前者要记错误、后者要在运维面上如实说明
         * @return true 本平台提供该选项
         */
        [[nodiscard]] static constexpr bool hasUserTimeout() noexcept
        {
#ifdef TCP_USER_TIMEOUT
            return true;
#else
            return false;
#endif
        }

        /**
         * @brief 设置关闭时的逗留行为（SO_LINGER）
         *
         * @details 两种有意义的形状，各对应一个场景：
         *          - `{ true, 0 }`：立即复位收口——close() 直接发 RST 并丢弃未送出的数据，
         *            不等对端确认、不经过 TIME_WAIT 的优雅收尾。用于「这条连接本就不该被善待」的
         *            场合（协议违规的收口、拒绝一条刚完成握手的滥用连接）。
         *          - `{ true, n }`（n > 0）：close() 最多阻塞 n 秒等数据送出。非阻塞套接字上这一档
         *            形同虚设：close() 会立刻返回 EWOULDBLOCK 而不是等，因此本仓的事件循环套接字
         *            基本用不到它，保留它是为了把语义写全（阻塞套接字的调用方会用到）。
         *          - `{ false, ... }`：关闭逗留，close() 回到「后台把数据送完」的默认行为。
         *
         * @param descriptor 目标套接字描述符
         * @param isEnabled 是否开启逗留
         * @param seconds 逗留秒数；仅 isEnabled 为真时有意义，负值按 0 处理（都是「不等待」）
         * @return true 设置成功；false 系统拒绝（描述符失效等）
         */
        static bool setLinger(int descriptor, bool isEnabled, int seconds) noexcept;

        /**
         * @brief 设置 IPv6 套接字是否只接受 IPv6 连接（IPV6_V6ONLY）
         * @details 双栈监听（isOnlyV6=false）才能同时接住 IPv4 映射地址；
         *          非 IPv6 套接字调用本函数会失败，调用方应先判 family。
         * @param descriptor 目标套接字描述符
         * @param isOnlyV6 true 表示仅接受 IPv6，false 表示双栈
         * @return true 设置成功
         */
        static bool setIpv6Only(int descriptor, bool isOnlyV6) noexcept;

        /**
         * @brief 取出并清除套接字上挂起的错误码（SO_ERROR）
         * @details 非阻塞 connect 返回「进行中」之后，成败只能靠该选项判定；
         *          读取动作本身会清除挂起的错误状态，因此一次连接只应调用一次。
         * @param descriptor 目标套接字描述符
         * @return int 挂起的错误码，0 表示没有错误（连接已建立）
         */
        static int takePendingError(int descriptor) noexcept;

        /**
         * @brief 这枚描述符是不是「已经在本端监听中的流套接字」
         * @details 接手别的进程交来的监听器时要能回答这一问：systemd 的 socket activation 按
         *          LISTEN_FDS 给一串 fd，哪一枚是监听器、哪一枚是数据报（QUIC 那一类走
         *          `DatagramSocket::adopt`，它自己会验类型），只有问内核才知道——按参数位置或调用方
         *          记忆去猜，猜错的症状是「服务起来了但一条连接都收不到」。
         * @details 两档都要满足：`SO_TYPE` 是 SOCK_STREAM（普通文件、管道、数据报都排掉），且
         *          `SO_ACCEPTCONN` 非零（已 connect 的端点也是流套接字，但它不该被 accept）。
         * @param descriptor 待判的描述符
         * @return true 是可以直接 accept 的监听套接字；false 是别的任何东西（含读不出选项的失效描述符——
         *         这里不区分「不是套接字」与「没在监听」，调用方要的判据是同一个：不能接手）
         */
        static bool isListeningStream(int descriptor) noexcept;

        /**
         * @brief 聚合写：一次系统调用提交多段数据（scatter/gather）
         * @details 典型用途是「头部块 + 正文」这类本来要拼进同一块缓冲再发的数据，分段提交
         *          可以省掉正文那次整体拷贝（大正文/文件响应最明显）。Linux 走 sendmsg
         *          （带 MSG_NOSIGNAL，避免对端已关闭时触发 SIGPIPE），Windows 走 WSASend。
         * @param descriptor 目标套接字描述符
         * @param buffers 段数组，按序拼接即为要发送的字节流
         * @param bufferCount 段数，必须落在 [1, kMaximumVectorCount] 内
         * @return ssize_t 实际写入的字节数；非阻塞套接字在缓冲区满时返回 -1 并置
         *         kWouldBlock（调用方应等可写后重试），对端已关闭按平台语义返回 0 或 -1；
         *         参数非法时返回 -1 并置 kInvalidArgument
         * @note 返回值为正但小于总长度是正常情形（部分写），调用方必须按游标推进剩余部分
         */
        static ssize_t writeVectored(int descriptor, const WriteBuffer *buffers, std::size_t bufferCount) noexcept;

#if !ASYN_PLATFORM_WIN32
        /**
         * @brief 单次零拷贝发送的长度上限
         * @details Linux 内核单次 sendfile 最多搬运 MAX_RW_COUNT（约 2 GiB 减一页），超限直接
         *          EINVAL 而不是部分写入，因此本层在调用前先钳制到这个安全值；调用方按返回的
         *          字节数推进偏移即可，不必关心这个平台上限。
         */
        static constexpr std::size_t kMaximumSendFileChunk = 0x7ffff000;
#endif

        /**
         * @brief 零拷贝发送：把文件的一段直接写进套接字（Linux sendfile）
         * @details 正文不经过用户态缓冲：内核把文件页缓存直接推给协议栈，省掉整份文件的
         *          用户态拷贝与映射首触缺页，静态文件响应走这条路径最划算。前提是正文能给出
         *          一个打开的文件描述符（如 MemoryMappedFile::nativeFileDescriptor()）。
         * @param socketDescriptor 目标套接字描述符（须为非阻塞）
         * @param fileDescriptor 源文件描述符（须为普通文件）
         * @param offset 从文件的第几个字节开始发送
         * @param length 期望发送的字节数，内部按 kMaximumSendFileChunk 钳制
         * @return ssize_t 实际写入的字节数；非阻塞套接字在缓冲区满时返回 -1 并置 kWouldBlock
         *         （调用方应等可写后按新偏移重试）；参数非法时返回 -1 并置 kInvalidArgument；
         *         该文件系统不支持零拷贝发送时返回 -1 并置系统错误码；本平台没有该能力时
         *         返回 -1 并置 kNotSupported
         * @note 只发起一次系统调用，部分写由调用方按「offset 加上返回值」推进。源文件的读写
         *       偏移不受影响（本层显式传偏移指针，不动描述符自身的偏移），同一个文件可被多条
         *       响应并发发送
         * @note 返回 0 表示源侧已到文件末尾（调用方传的 length 恒大于 0），即文件在发送期间被
         *       截断：与返回 -1 的「可重试」语义完全不同，调用方必须分开处理，否则续发循环会
         *       按 kWouldBlock 原地空转成死循环
         * @note SIGPIPE 由 Socket::initialize() 在初始化时忽略，本函数不必带 MSG_NOSIGNAL
         *       这类标志（sendfile 也没有对应标志）
         * @note 先用 supportsZeroCopySend() 判定平台是否提供该能力；不支持的平台上本函数
         *       仍可链接（返回 kNotSupported），调用方因此不需要平台条件编译
         */
        static ssize_t sendFileChunk(int socketDescriptor, int fileDescriptor, std::uint64_t offset, std::size_t length) noexcept;

        // ============================================================================
        // 跨进程移交监听套接字：零停机换代的地基
        // ============================================================================

        /**
         * @brief 一条已开好的换代交接通道：交棒方持有的监听端 + 新一代连它要用的地址文本
         * @details 交给 Core 层的编排器持有与收尾；本层只负责按平台把这条通道开出来。
         */
        struct HandoffChannelEndpoint
        {
            int         listener{-1};     ///< 已在监听的通道描述符；负值表示没开出来
            std::string address{};        ///< 新一代连这条通道要用的地址文本（POSIX 是文件路径，Windows 是 127.0.0.1:端口）
            std::string socketFilePath{}; ///< POSIX 上那个套接字文件的路径，收尾要删掉；Windows 上为空
        };

        /**
         * @brief 开一条一次性的换代交接通道（交棒方）
         * @details POSIX 用 AF_UNIX 流套接字——内核只在 unix 域里随 SCM_RIGHTS 送描述符（见
         *          writeListeningSocketHandoff 的那条 @note）。套接字文件建在一个刚 mkdtemp 出来的
         *          私有目录里（0700）：这条通道交出去的是监听套接字的一份引用，任何本机进程都能
         *          连上来取的话，那道门就由目录权限把守。放在新目录里而不是直接写进临时目录，是因为
         *          「先建出来再收紧」的窗口关不掉，而 umask 会在同一时刻把别的线程新建的文件
         *          权限一并改掉。
         *          Windows 上没有描述符随字节流走的机制，改走 loopback TCP：交出去的载荷是
         *          WSADuplicateSocketW 换出来的协议信息，那是普通字节，任何字节流通道都行，
         *          而本机可连的范围就是回环。
         * @return std::expected<HandoffChannelEndpoint, std::error_code> 开好的通道；失败给出错误码
         * @note 路径长度受 sun_path 上限约束（POSIX），临时目录本身太长就当场报 filename_too_long
         */
        [[nodiscard]] static std::expected<HandoffChannelEndpoint, std::error_code> openHandoffChannel() noexcept;

        /**
         * @brief 收掉交接通道的监听端，并删掉 POSIX 上留下的套接字文件与它所在的私有目录
         * @param endpoint 要收尾的通道；返回后 listener 置为无效、路径清空
         * @note 幂等；删除失败不报（文件不在就是已达目的，也恢复不了什么结论）
         */
        static void closeHandoffChannel(HandoffChannelEndpoint &endpoint) noexcept;

        /**
         * @brief 有界地等一次「监听端上有连接 pending」，不取走它
         * @details 存在的理由是 acceptHandoffPeer() 只会无限等：交接通道的对端是另一个进程，
         *          它可能压根没连上来（起崩了、参数给错了、还没走到连的那一步）。把无限阻塞放进
         *          编排循环，一个连不上通道的子进程就会冻住整池的补位与收尾。
         * @param listenerDescriptor openHandoffChannel 交出的监听端
         * @param budget 等待上限；0 表示只取一次当前状态（立刻返回有没有），不是「无限等」；
         *        负数是参数错误，当场报 invalid_argument 而不是当成前两种读法
         * @return std::expected<bool, std::error_code> true 有连接 pending，紧接着 accept 拿得到；
         *         false 期限内没有；unexpected 是等待本身失败（描述符无效、预算为负、select 报错）
         * @note 被信号中断（EINTR/WSAEINTR）时按剩余预算接着等，不算失败也不算没等到：编排线程
         *       自己就挂着 SIGTERM/SIGINT 的处理函数，一次停止请求不该被读成「对端没来」
         */
        [[nodiscard]] static std::expected<bool, std::error_code> waitForAcceptReady(int listenerDescriptor, std::chrono::milliseconds budget) noexcept;

        /**
         * @brief 阻塞等新一代连上这条通道
         * @param listenerDescriptor openHandoffChannel 交出的监听端
         * @return int 已连通的通道描述符；负值表示没等到（失败原因见 PlatformError::lastSocketErrorCode()）
         * @warning 无限阻塞：对端是另一个进程时，先用 waitForAcceptReady() 判有没有，别直接把这条
         *          放进任何需要按期返回的循环里
         */
        [[nodiscard]] static int acceptHandoffPeer(int listenerDescriptor) noexcept;

        /**
         * @brief 连上交接通道（接棒方），只试一次
         * @param address openHandoffChannel 给出的地址文本
         * @return int 已连通的通道描述符；负值表示这次没连上
         * @note 一次失败不说明问题：交棒方可能还在准备通道。重试由调用方按预算决定，
         *       且每次重试都要换新描述符——connect 失败后的套接字不再保证可用，
         *       同一个 fd 上重连不算重试
         */
        [[nodiscard]] static int connectHandoffChannel(std::string_view address) noexcept;

        /**
         * @brief 通过一条已连通的字节通道，把一个已 bind 的套接字交给另一个进程
         *
         * @details 两个平台走各自的系统机制，线路格式统一成「定长头 + 平台特定的载体」，
         *          因此两侧的收发必须配对本层的这一对函数：
         *          @li Windows 用 WSADuplicateSocketW 向目标进程换一份 WSAPROTOCOL_INFO，把这张
         *              协议信息作为载荷写出——套接字句柄本身不会随 spawn 继承，这是本机上唯一
         *              能把监听态交给别的进程的路子；
         *          @li POSIX 用 sendmsg 的 SCM_RIGHTS 控制消息直接把描述符送过去，头里只带地址族
         *              与类型（内核会在目标进程里重装这个描述符）。
         *          头一份都收不全（通道被关）与平台不支持都按失败报告，不返回「半个套接字」。
         * @param channelDescriptor 已连通的通道套接字（本函数按阻塞语义收发完整一条消息）
         * @param listenDescriptor 要移交的套接字：TCP 侧必须已经 bind + listen（backlog 与已排队
         *        连接跟着走），UDP 侧必须已经 bind——机制本身不限套接字类型，头里带的地址族与类型
         *        由接收侧核对。还没 bind 的套接字交过去没有意义：那个端口上没人，报文到不了
         * @param targetProcessId 接收方进程号（Windows 按进程号认目标；POSIX 上内核自己处理）
         * @return true 已完整写出
         * @return false 平台不支持、参数非法或通道写坏，原因见 PlatformError::lastErrorCode()
         * @note POSIX 上通道必须是 AF_UNIX 流套接字。内核只在 unix 域里随 SCM_RIGHTS 送描述符：
         *       同一段代码走 loopback TCP 时 sendmsg 与 recvmsg 都返回成功、8 字节数据一字不差，
         *       只有控制消息被静默丢掉（实测 recvmsg 后 msg_controllen 归 0），接收侧于是只拿得到
         *       「一个描述符也没有」。实测对照：AF_UNIX 通道 recvmsg 后 controllen=24 且能拿到可用
         *       描述符，TCP 通道 controllen=0。Windows 侧载荷是普通字节，任何字节流通道都行。
         * @note 通道本身不带鉴权：本层不校验「对面就是我要交给的那个进程」，那是调用方建通道时的
         *       责任（POSIX 上 unix 域套接字的文件权限就是那道门，Windows 上 loopback 即本机）
         */
        static bool writeListeningSocketHandoff(int channelDescriptor, int listenDescriptor, std::uint64_t targetProcessId) noexcept;

        /**
         * @brief 从通道里收下对端移交来的套接字（TCP 监听口或已 bind 的数据报口）
         * @details 与 writeListeningSocketHandoff 成对：读出头与载体，在本进程里重建一个可直接
         *          accept()（TCP）或 recvfrom()（UDP）的套接字。Windows 走 WSASocketW(FROM_PROTOCOL_INFO)，
         *          POSIX 直接取 SCM_RIGHTS 里重装好的描述符。
         * @param channelDescriptor 已连通的通道套接字（按阻塞语义收完整一条消息；POSIX 上必须是
         *        AF_UNIX 流套接字，见 writeListeningSocketHandoff 的那条 @note）
         * @return int 新描述符（TCP 的监听态与 backlog、UDP 的绑定都跟着过来，已排队连接也一并继承）；
         *         失败返回 -1 并置错误码——不会返回「半个套接字」
         * @note 错误码的读法：POSIX 上流通道可能把头拆成几片送达，本层先把头补满再判定格式，
         *       因此「头没收全」不再算进格式错误。EINVAL 表示「收到的不像本平台的移交消息」：
         *       控制消息被截断、载荷长度与本平台载体不符，或重建出来的套接字与头里写的类型/地址族
         *       对不上——头里的两项是交出方从同一个套接字问出来的，对不上就只能说明消息不可信，
         *       本层当场把它作废并关掉重建出来的句柄；
         *       不论走哪条拒绝出口，本进程都不留活描述符——POSIX 上描述符是随消息先被内核装进来的，
         *       所以「格式不对」「控制消息被截断」这些出口也得先把它关掉（换代每补一次 worker 就移交
         *       一次，漏一枚就是长跑进程里一个永不回收的描述符）；
         *       POSIX 上通道在头收满之前就关掉报 kConnectionReset；EBADF 仍表示「字节收齐了但里面
         *       没有描述符」——这一条几乎都是通道用错了类型
         * @note 换代的关键性质在这里：本端 accept 到的是上一代进程还在服务时就已排队的连接，
         *       因此新进程接手期间监听端口不曾关闭，也就没有 ECONNREFUSED 的空窗
         */
        static int readListeningSocketHandoff(int channelDescriptor) noexcept;
    };
} // namespace AsynGyanis::Platform
