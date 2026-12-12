/**
 * @file AsyncSocket.h
 * @brief 异步非阻塞 TCP socket — 水平触发 + 按需武装的协程式 I/O
 * @author Gyanis
 * @date 2026-09-11
 * @version 1.0.0
 *
 * 封装了 create/bind/listen/connect/receive/send 等 socket 操作,
 * 所有 I/O 方法返回 Task<> 类型, 通过 co_await 实现异步等待。
 * 内部用常驻的 IoWatcher 处理 EAGAIN/EWOULDBLOCK：注册推迟到第一次等待时才发生
 * （见 ensureWatcher()），关注位在等待期间按需武装（详见 IoWatcher 的说明）。
 *
 * @copyright Copyright (c) 2026
 */

#pragma once

#include "AsynGyanisExport.h"

#include "Core/Coroutine/Task.h"
#include "Core/EventLoop/IoWatcher.h"
#include "Core/Socket/InetAddress.h"
#include "Platform/IO/Socket.h"
#include "Platform/Platform.h"

#include <chrono>
#include <memory>
#include <optional>
#include <stop_token>

namespace AsynGyanis::Core
{
    class EventLoop;

    /**
     * @brief 异步 TCP socket 封装，支持协程式 I/O
     * @details 描述符的所有权在本对象手上：拷贝被禁用，只能移动，析构即收口。收口之所以不是
     *          一句 close，是因为「接收队列非空时直接关」会让栈改发 RST，把对端还没读走的响应
     *          一起丢掉；监听态与连接态的收口语义也不同（前者只放掉自己这一份引用，后者要发 FIN）。
     *          因此本类必须记得自己处于哪一态，见 markAsListening()。
     * @note 构造不碰 epoll：事件注册推迟到第一次真正等待时（ensureWatcher()），只在收发路径上才武装关注位
     * @note close() 会先把内核里没人读的入站字节丢干净再关描述符：接收队列非空时关闭，
     *       栈会改发 RST 而不是 FIN，对端连自己已收到、还没来得及读的响应一起丢掉
     * @note 所有异步操作均通过 EventLoop 中的 epoll 实例等待事件，不会阻塞线程
     */
    class ASYN_CORE_API AsyncSocket
    {
    public:
        /**
         * @brief 从已有文件描述符构造（通常用于 accept 返回的 socket）
         * @param loop           关联的 EventLoop，用于事件注册与等待
         * @param fileDescriptor 已打开且已设置为非阻塞的 socket 文件描述符
         */
        AsyncSocket(EventLoop &loop, int fileDescriptor);

        /**
         * @brief 析构函数，自动调用 close() 关闭 socket
         */
        ~AsyncSocket();

        // 禁止拷贝
        AsyncSocket(const AsyncSocket &) = delete;

        AsyncSocket &operator=(const AsyncSocket &) = delete;

        /**
         * @brief 移动构造函数，转移资源所有权
         * @param other 被移动的 AsyncSocket 对象
         */
        AsyncSocket(AsyncSocket &&other) noexcept;

        /**
         * @brief 移动赋值运算符，转移资源所有权
         * @param other 被移动的 AsyncSocket 对象
         * @return *this
         */
        AsyncSocket &operator=(AsyncSocket &&other) noexcept;

        /**
         * @brief 创建新 socket 的工厂方法
         * @param loop   关联的 EventLoop
         * @param domain 协议族，通常为 AF_INET（IPv4）或 AF_INET6（IPv6）
         * @param type   socket 类型，默认为 SOCK_STREAM（TCP）
         * @return AsyncSocket 接管新描述符的对象；返回值本身就是资源，没有「创建失败但对象还在」这一步
         * @note 内部固定带上 SOCK_NONBLOCK | SOCK_CLOEXEC：socket 必为非阻塞，且子进程不会继承该描述符
         * @throws Base::SystemException socket() 系统调用失败（失败时没有描述符需要收口，异常即全部信息）
         */
        static AsyncSocket create(EventLoop &loop, int domain = AF_INET, int type = SOCK_STREAM);

        /**
         * @brief 绑定 socket 到指定的 sockaddr 地址
         * @param address       指向 sockaddr 结构的指针（IPv4 或 IPv6）
         * @param addressLength 地址结构的长度
         * @return 成功返回 true，失败返回 false（errno 仍可获取）
         */
        bool bind(const sockaddr *address, socklen_t addressLength) const;

        /**
         * @brief 绑定 socket 到 InetAddress 对象表示的地址
         * @param address InetAddress 地址（内含协议族、IP、端口）
         * @return 成功返回 true，失败返回 false
         */
        bool bind(const InetAddress &address) const;

        /**
         * @brief 监听队列的默认长度
         * @details 不用平台的 SOMAXCONN：它的语义是「内核可自行放大队列」，会让连接洪泛时
         *          失去背压；这里给一个明确的默认值，超出部分由内核按各平台策略丢包。
         *          128 与 Linux 早期 somaxconn 的默认值一致，足够覆盖常规突发
         * @note 本常量是取值的那一处定义：`Net::kDefaultListenBacklog` 是它的别名，改动只需要在这里改
         */
        static constexpr int kDefaultListenBacklog = 128;

        /**
         * @brief 开始监听 socket（用于服务端）
         * @param backlog 连接等待队列的最大长度，一般传 kDefaultListenBacklog
         * @return 成功返回 true，失败返回 false
         * @note 成功即等价于调用过一次 markAsListening()：本对象此后按监听套接字的方式收口
         */
        bool listen(int backlog) const;

        /**
         * @brief 声明「本端已经在监听」，让收口时只关掉自己这一份引用
         * @details 为什么需要单独声明：listen() 之外还有「接手别人交来的监听描述符」那条路
         *          （零停机换代的新一代），描述符到本进程时已经是监听态，本对象不会再调 listen()。
         *          少了这个标记，收口就会走连接的收口流程去 shutdown(SHUT_RDWR)——那打在端点上，
         *          同一端点的其它引用会一起停掉，也就是把新一代正在服务的端口关掉，换代当场变成空窗。
         *          标记是 mutable 且不改任何 I/O 行为，因此 listen() 与本方法都保持 const。
         * @note 只对确实处于监听态的描述符调用：给一条已建立的连接打标记，收口时就不会发出 FIN，
         *       对端要把连接读完才收得到 EOF 的那半轴也一起没了
         * @note 上面那条失效只在 POSIX 上观测得到：实测（同端点第二份引用经移交取回，摘掉标记后收口）
         *       容器侧用例红、Windows 侧不红——本平台对副本句柄做 shutdown 影响不到原句柄的监听。
         *       标记两侧都要打：除少几次系统调用外，它挡住的是那一侧的空窗，而 Windows 的换代还有
         *       两进程端到端那一半在守着（见 WorkerSupervisor 的移交用例）
         */
        void markAsListening() const noexcept;

        /**
         * @brief 异步连接远端服务器（协程式）
         * @param address       远端地址的 sockaddr 指针
         * @param addressLength 地址结构的长度
         * @return Task<> — co_await 等待连接建立完成
         *
         * 使用非阻塞 connect()，如果立即成功则直接返回；如果返回 EINPROGRESS，
         * 则挂起等待 EPOLLOUT 事件，连接完成后恢复。
         * @note 必须在绑定本地地址（可选）之后调用
         */
        Task<> asyncConnect(const sockaddr *address, socklen_t addressLength) const;

        /**
         * @brief 异步连接远端服务器（InetAddress 版本）
         * @param address 远端地址，按值接收：本方法是惰性启动的协程，函数体要到首次
         *        resume 才执行，若按引用接收，调用方传临时对象（如
         *        `co_await socket.asyncConnect(InetAddress("127.0.0.1", 8080))`）就会让引用
         *        指向已销毁的对象，而且不报错、只静默读到垃圾地址
         * @return Task<> — co_await 等待连接完成
         * @throws Base::SystemException 连接失败（对端拒绝、超时、地址不可达等）
         */
        Task<> asyncConnect(InetAddress address) const;

        /**
         * @brief 记下「由可信代理交来的真实客户端地址」，让 remoteAddress() 从此报它
         * @param address PROXY 协议一类的带外通道交来的来源地址
         * @details 服务器坐在负载均衡器后面时，`getpeername` 拿到的是代理的地址：按来源限额、审计与
         *          封禁都会把「一整个 LB 的流量」记成一个人。PROXY 协议把真实来源随连接一起交来，
         *          这一层就把它当作这条套接字的对端身份——所有下游消费者（限额键、请求的
         *          `remoteAddress()`、日志）因此不必各自认得代理协议。
         * @note 只有可信通道才准调用：这个值一旦写上，`remoteAddress()` 就不再反映内核看到的对端，
         *       写错了等于让对端自己挑一个身份来占限额。可信与否由调用方（哪条监听端口开了 PROXY 头、
         *       网段边界）负责，本类不做也无法做判断
         * @note 随套接字一起移动：把连接交给会话、再从会话交出去的那几条路上都不能丢这个身份
         */
        void setAdvertisedPeerAddress(InetAddress address) noexcept;

        /**
         * @brief 异步接收数据（协程式）
         * @param buffer 接收数据的缓冲区指针
         * @param length 缓冲区最大能接收的字节数，不得超过 INT_MAX（超出会被底层 C API 静默窄化，
         *        因此本方法提前报错，请分段调用）
         * @return Task<ssize_t> — co_await 返回实际接收的字节数；0 表示对端正常关闭连接
         * @warning 返回 0 有两种来源：对端关闭，以及本次 length 就是 0（此时不做任何 I/O 直接
         *          返回 0）。因此不要把「缓冲区剩余空间」这类可能算出 0 的值当长度传进来——
         *          0 会被读成一次干净的 EOF，一条健康的连接就此被收口
         *
         * 内部循环调用 recv(MSG_NOSIGNAL)，当没有数据可读（EAGAIN）时，
         * 挂起等待 EPOLLIN 事件。
         * @note 无数据时不产生 SIGPIPE 信号（MSG_NOSIGNAL）
         * @note buffer 必须活到本次 co_await 恢复：协程在挂起期间只持有这个裸指针，
         *       违约（例如把临时缓冲传进来后立刻离开作用域）会让恢复后的 recv 写入已释放内存，
         *       且不报错、表现为随机数据损坏
         * @throws Base::InvalidArgumentException length 超过 INT_MAX：取值非法走 logic_error 分支，
         *         与 TlsSocket 同一条口径
         * @throws Base::SystemException 接收失败（连接重置等运行期故障）；异常文本带平台 socket 错误码
         *         与其可读描述（winsock 失败不写 errno，不要按 errno 判读）
         */
        Task<ssize_t> asyncReceive(void *buffer, size_t length) const;

        /**
         * @brief 异步发送数据（协程式）
         * @param buffer 发送数据的缓冲区指针
         * @param length 待发送的字节数，不得超过 INT_MAX（同 asyncReceive 的理由）
         * @return Task<ssize_t> — co_await 返回实际发送的字节数（可能小于 length）
         *
         * 内部循环调用 send(MSG_NOSIGNAL)，当发送缓冲区满（EAGAIN）时，
         * 挂起等待 EPOLLOUT 事件。
         * @note 返回 -1 表示对端已关闭连接（底层 send 返回 0 的那条路径），
         *       这条路径下 errno 未被设置，判定请以返回值为准，不要去读 errno
         * @note buffer 必须活到本次 co_await 恢复，理由同 asyncReceive
         * @throws Base::InvalidArgumentException length 超过 INT_MAX：这是传进来的取值非法（重试不会变好），
         *         走 logic_error 分支，与 TlsSocket 同一条口径
         * @throws Base::SystemException 发送失败（连接重置、对端关闭等运行期故障）
         */
        Task<ssize_t> asyncSend(const void *buffer, size_t length) const;

        /**
         * @brief 带停止令牌的发送：令牌停止时从「等可写」直接返回
         * @param buffer 发送缓冲区
         * @param length 缓冲区长度
         * @param stopToken 取消令牌；空令牌等同不带令牌的 asyncSend
         * @return 实际发送的字节数；-1 表示对端已关闭
         * @throws Base::SystemException 等待可写期间套接字被关闭或令牌停止
         */
        Task<ssize_t> asyncSend(const void *buffer, size_t length, std::stop_token stopToken) const;

        /**
         * @brief 聚合发送：一次系统调用提交多段数据，全部发完才返回
         * @param buffers 段数组，按序拼接即为要发送的字节流
         * @param bufferCount 段数，必须落在 [1, Platform::Socket::kMaximumVectorCount] 内
         * @return 全部发送完成时返回总字节数；返回 -1 表示对端已关闭（同 asyncSend）
         * @note 多段合成一次提交（scatter/gather），省掉「头部块 + 正文」拼进同一块缓冲的整体拷贝；
         *       部分写由内部游标推进，调用方不必关心
         * @note 每段的地址必须活到本次 co_await 恢复，理由同 asyncSend
         * @throws Base::InvalidArgumentException 段数为 0 或超过平台上限（当场拒绝而不是静默拆分）：
         *         取值非法走 logic_error 分支
         * @throws Base::SystemException 发送失败（连接重置、对端关闭等运行期故障）
         */
        Task<ssize_t> asyncSendVectored(const Platform::Socket::WriteBuffer *buffers, size_t bufferCount) const;

        /**
         * @brief 当前后端是否支持完成式接受（IOCP）
         * @return true 表示 takeAcceptedConnection 有意义；epoll/io_uring 为 false
         */
        [[nodiscard]] bool supportsCompletionAccept() const noexcept;

        /**
         * @brief 取走监听描述符上由完成端口后端接入的连接
         * @details IOCP 的 AcceptEx 在完成时已经把连接摘下并接入后端的接受套接字，
         *          `::accept()` 看不到它；其他后端没有这条路径，恒返回 std::nullopt。
         * @return 已接入连接的描述符（所有权归调用方）；std::nullopt 表示当前没有待取的连接
         * @note 只对监听描述符有意义；非监听描述符或未注册的描述符一律返回 std::nullopt
         */
        [[nodiscard]] std::optional<int> takeAcceptedConnection();

        /**
         * @brief 异步零拷贝发送：把文件的一段直接推给套接字（Linux sendfile）
         * @param fileDescriptor 源文件描述符（须为普通文件，如 MemoryMappedFile::nativeFileDescriptor()）
         * @param offset 从文件的第几个字节开始发送（不动描述符自身的读写偏移）
         * @param length 待发送的字节数
         * @return 全部发送完成时返回总字节数；不会返回部分长度或 -1，失败一律抛异常
         * @note 正文不经过用户态缓冲：内核把文件页缓存直接推给协议栈，省掉整份文件的拷贝与首触缺页
         * @note 调用前用 Platform::Socket::supportsZeroCopySend() 判定平台能力；没有该能力时
         *       本方法仍可调用并抛出 SystemException，因此调用方不必按平台条件编译
         * @note 只有普通 TCP 套接字具备该能力：TLS 记录层没有零拷贝发送，本方法也不在
         *       TlsSocket 上（调用方用 requires 探测该能力）
         * @throws Base::InvalidArgumentException 源文件描述符非法、待发字节数为 0（取值非法走 logic_error
         *         分支，与 TlsSocket 同一条口径）
         * @throws Base::SystemException 发送失败（连接重置、对端在发送期间关闭、请求的偏移/长度越过
         *         源文件末尾等运行期故障），或本平台不提供零拷贝发送。越界一律按失败收口，但两种越界
         *         报法不同：起点越界时一个字节都没上线，长度越界时前缀已经上线且不可整块重发
         */
        Task<ssize_t> asyncSendFile(int fileDescriptor, std::uint64_t offset, size_t length) const;

        /**
         * @brief 关闭 socket：注销等待者 → shutdown(SHUT_WR) 发出 FIN → 丢弃未读的入站字节 →
         *        shutdown(SHUT_RDWR) → 关闭描述符
         * @note 丢弃入站字节是收口形态的关键一步：队列里还留着没人读的字节时关闭，栈会改发 RST，
         *       对端由此丢掉它已收到但还没读的响应。丢弃有轮数上限，不会因对端洪泛而拖住循环线程
         * @note 幂等：已关闭（描述符为 -1）时再次调用不做任何事
         */
        void close();

        /**
         * @brief 获取原始文件描述符
         * @return socket 文件描述符，若已关闭则返回 -1
         */
        [[nodiscard]] int fileDescriptor() const noexcept;

        /**
         * @brief 取本套接字所属的事件循环
         * @details 套接字的所有异步操作都登记在这条循环上；需要在该循环上挂定时器或投递任务的上层
         *          （例如 WebSocketPeer 的超时接收）必须拿到同一份引用，不能另建循环。
         * @return EventLoop& 构造本套接字时给出的循环，引用在套接字生命周期内恒定有效
         */
        [[nodiscard]] EventLoop &eventLoop() const noexcept
        {
            return m_loop;
        }

        /**
         * @brief 交出描述符所有权（不搬事件注册）
         *
         * @details 用于把一条刚接受的连接转交给别的循环：调用方拿走描述符后必须立即接管，
         *          本对象此后不再关闭它，也不再认为自己持有连接。
         * @note 只允许在描述符尚未注册事件时调用（刚 accept、还没读过写过的套接字正是这种状态）：
         *       事件注册只存在于本对象的等待器里，跨循环搬不走，已注册的连接不能用这个方法移交。
         * @return int 交出的描述符；本对象随即变为无效（fileDescriptor() 返回 -1），析构不再关闭它
         */
        [[nodiscard]] int releaseFileDescriptor() noexcept;

        /**
         * @brief 设置 O_NONBLOCK 标志（通常创建时已设置，此处保留以备重新设置）
         */
        void setNonBlocking() const;

        /**
         * @brief 设置 socket 选项（如 SO_REUSEADDR、TCP_NODELAY 等）
         * @param level  协议层（如 SOL_SOCKET、IPPROTO_TCP）
         * @param opt    选项名
         * @param value  选项值的指针
         * @param length 选项值的长度
         * @return 成功返回 true，失败返回 false
         */
        bool setSockOpt(int level, int opt, const void *value, socklen_t length) const;

        /**
         * @brief 获取对端地址（已连接的 socket）
         * @return InetAddress 对象，包含对端的 IP 和端口
         * @throws Base::SystemException 如果获取失败（如未连接或 socket 无效）
         */
        InetAddress remoteAddress() const;

        /**
         * @brief 获取本地地址（绑定的地址）
         * @return InetAddress 对象，包含本地的 IP 和端口
         * @throws Base::SystemException 如果获取失败
         */
        InetAddress localAddress() const;

        /**
         * @brief 等待套接字可读（EPOLLIN）
         * @details 低层就绪等待，供 I/O 循环与封装层（如 TlsSocket）使用：它复用本套接字
         *          已经常驻注册的 epoll 注册对象，因此不额外产生 epoll_ctl，也不额外分配协程帧。
         *          一般业务代码直接用 asyncReceive()/asyncSend() 即可。
         * @return IoWatcher::Awaiter 等待器，可直接 co_await
         * @throws Base::SystemException 套接字无效或已关闭
         */
        [[nodiscard]] IoWatcher::Awaiter waitReadable() const;

        /**
         * @brief 等待套接字可写（EPOLLOUT）
         * @details 语义同 waitReadable()，方向为可写。
         * @return IoWatcher::Awaiter 等待器，可直接 co_await
         * @throws Base::SystemException 套接字无效或已关闭
         */
        [[nodiscard]] IoWatcher::Awaiter waitWritable() const;

        /**
         * @brief 等可写直到令牌停止
         * @param stopToken 取消令牌；停止时等待器交回 false
         * @return IoWatcher::Awaiter 等待器，可直接 co_await
         */
        [[nodiscard]] IoWatcher::Awaiter waitWritable(std::stop_token stopToken) const;

        /**
         * @brief 等可读直到令牌停止：停止时交回 false，不消费任何字节
         * @param stopToken 取消令牌；空令牌等同一直等可读
         * @return true 可读；false 令牌被停止或套接字已关闭
         */
        [[nodiscard]] Core::Task<bool> waitReadable(std::stop_token stopToken);

        /**
         * @brief 读方向上是否已有协程在等待
         * @details 注册对象可能还没创建（从未等待过）：那自然没有等待者。
         *          供「不能抢等待槽、只能换一种让出方式」的调用方判断（见 TlsSocket 的
         *          SSL_ERROR_WANT_READ 处置）
         * @return true 已有等待者
         */
        [[nodiscard]] bool isWaitingReadable() const noexcept;

        /**
         * @brief 写方向上是否已有协程在等待
         * @return true 已有等待者
         */
        [[nodiscard]] bool isWaitingWritable() const noexcept;

    private:
        EventLoop &m_loop;           ///< 关联的事件循环，用于异步等待和事件注册
        int        m_fileDescriptor; ///< 底层 socket 文件描述符，-1 表示无效

        /**
         * @brief 按需创建常驻注册对象（第一次等待时调用）
         * @note 注册推迟到第一次等待才做：Windows 完成端口绑过一次就换不了端口，在监听循环上
         *       提前注册的描述符移交到工作循环后就再也注册不上；同时让只靠收发系统调用完成的
         *       短连接不必为「可能永远用不到的注册」付一次系统调用
         * @return IoWatcher* 注册对象；描述符无效或已关闭时为空指针
         * @throws Base::SystemException 注册失败（同一描述符已被另一个注册对象占用、描述符非法）
         */
        [[nodiscard]] IoWatcher *ensureWatcher() const;

        /**
         * @brief 常驻 epoll 注册（等待时按方向武装），第一次等待时创建
         * @details 堆分配而非直接持有：epoll 里记的是注册对象的地址，而本类可移动——堆对象随
         *          指针转移，地址始终不变。可读与可写共用一个注册对象（方向由各等待器指定，同步只
         *          允许一个方向有等待者）；`mutable` 是因为等待方法本身是 const 而首次等待要建对象。
         */
        mutable std::unique_ptr<IoWatcher> m_watcher;

        /// 本描述符是否处于监听态（见 markAsListening()）：它决定收口时能不能对端点做 shutdown，
        /// 因此必须跟着对象移动。mutable 是因为标记由 const 的 listen()/markAsListening() 写入
        mutable bool m_isListening{false};

        /// 由可信代理交来的真实来源（见 setAdvertisedPeerAddress()）：为空时 remoteAddress() 直接问内核。
        /// 它必须随对象移动一起搬走——套接字会被交给会话、再从会话交出去，身份丢了限额就退回按代理记账
        std::optional<InetAddress> m_advertisedPeer{};
    };
} // namespace AsynGyanis::Core
