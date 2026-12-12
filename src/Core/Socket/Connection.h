/**
 * @file Connection.h
 * @brief TCP连接基类，支持协作取消
 * @author Gyanis
 * @date 2026-09-13
 * @version 1.0.0
 * @copyright Copyright (c) 2026
 */
#pragma once

#include "AsynGyanisExport.h"

#include "Core/Coroutine/Cancelable.h"
#include "Core/Coroutine/Task.h"
#include "Core/Socket/AsyncSocket.h"
#include "Core/Tls/TlsPeerIdentity.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace AsynGyanis::Core
{
    class EventLoop;

    /**
     * @brief TCP 连接基类，支持协作取消
     *
     * @details 本类只提供协议层共用的那部分外壳：一条 AsyncSocket、一份取消支持、一条连接级的
     *          存活/忙碌/空闲截止位，外加若干「派生类必须一起改」的虚点。它不是一条可独立工作的
     *          连接——start() 默认立即返回，真正的读写循环在派生类里。
     *          有意把「自有传输层」的接缝留成虚函数而不是让基类感知 TLS：TLS 会话把描述符交给了
     *          TlsSocket，基类手里那条套接字因此只是个占位，地址、加密判定、存活判据都得由派生类
     *          覆写。代价是漏覆写不会报错而是答错（明文、取不到对端），所以每条虚点的注释都写明
     *          「持有自有传输层时必须重写」。
     *          计数与存活位是原子量（聚合端跨线程读），而忙碌位、空闲截止与地址缓存不是——它们只
     *          属于事件循环线程，加锁只会把整条派发路径拖慢
     */
    class ASYN_CORE_API Connection
    {
    public:
        /**
         * @brief 构造一个连接对象。
         * @param socket 已建立的异步socket
         */
        explicit Connection(AsyncSocket socket);

        /**
         * @brief 虚析构函数，默认实现。
         */
        virtual ~Connection() = default;

        Connection(const Connection &) = delete;

        Connection &operator=(const Connection &) = delete;

        /**
         * @brief 移动构造函数。
         * @param other 要移动的连接对象
         */
        Connection(Connection &&other) noexcept;

        /**
         * @brief 移动赋值运算符。
         * @param other 要移动的连接对象
         * @return 当前对象的引用
         */
        Connection &operator=(Connection &&other) noexcept;

        /**
         * @brief 启动连接的主逻辑协程
         * @return Task<> 协程任务
         * @note 默认实现返回一个立即完成的协程；派生类应重写它，实现具体的读写与处理流程
         */
        virtual Task<> start();

        /**
         * @brief 主动关闭连接
         * @note 派生类若在套接字之外还持有自有传输层（例如 TLS），必须重写本函数先收掉
         *       自己那一层再调用基类实现；否则经基类指针（ConnectionManager::shutdown()）
         *       关闭时，自有传输层收不到任何通知
         */
        virtual void close();

        /**
         * @brief 这条连接承载的协议名（运维聚合用）
         * @details 默认 "tcp"；HTTP 层按会话类型覆写为 "http/1.1" 或 "h2"。只用于
         *          `/debug/connections` 的分组计数，不参与任何协议判定。
         * @return std::string_view 协议名（静态文本，生命周期覆盖进程）
         */
        [[nodiscard]] virtual std::string_view protocolName() const noexcept
        {
            return "tcp";
        }

        /**
         * @brief 连接建立时刻（steady 时钟）
         * @return std::chrono::steady_clock::time_point 构造本对象时取的时刻
         */
        [[nodiscard]] std::chrono::steady_clock::time_point createdAt() const noexcept
        {
            return m_createdAt;
        }

        /**
         * @brief 检查连接是否存活。
         * @return true 表示连接有效，false 表示已关闭或无效
         * @note 派生类可重写以叠加自有传输层的判据（例如 TLS 通道是否仍然打开）。
         */
        [[nodiscard]] virtual bool isAlive() const noexcept;

        /**
         * @brief 只读基类的存活原子位（线程安全，不调用派生类的传输探测）
         * @details 给 `/debug/connections` 这类跨线程聚合用：派生类的 `isAlive()` 会碰
         *          TlsSocket 一类只属于循环线程的状态，跨线程读就是数据竞争；聚合只要一个
         *          粗粒度分组，原子位足够。
         * @return true 基类存活位仍为真
         */
        [[nodiscard]] bool isAliveFlag() const noexcept
        {
            return m_alive.load(std::memory_order_acquire);
        }

        /**
         * @brief 记一笔从对端收到的字节（协议层在每次读成功后调用）
         * @details 只做原子累加，可从会话协程所在线程调用；聚合端在别的线程上读也只看到整数值
         * @param byteCount 本次收到的字节数；非正值由调用方过滤，这里不做判断
         */
        void noteBytesReceived(const std::size_t byteCount) noexcept
        {
            m_receivedBytes.fetch_add(byteCount, std::memory_order_relaxed);
        }

        /**
         * @brief 记一笔交给传输层的字节（协议层在每次写成功后调用）
         * @param byteCount 本次写出的字节数
         * @note 口径是「本层交出去的明文/帧字节」，不是 TLS 记录层加密后的线上字节
         */
        void noteBytesSent(const std::size_t byteCount) noexcept
        {
            m_sentBytes.fetch_add(byteCount, std::memory_order_relaxed);
        }

        /// @brief 本连接累计收到的字节数（跨线程可读）
        [[nodiscard]] std::uint64_t receivedBytes() const noexcept
        {
            return m_receivedBytes.load(std::memory_order_acquire);
        }

        /// @brief 本连接累计交给传输层的字节数（跨线程可读）
        [[nodiscard]] std::uint64_t sentBytes() const noexcept
        {
            return m_sentBytes.load(std::memory_order_acquire);
        }

        /**
         * @brief 获取底层异步socket的引用。
         * @return AsyncSocket&
         */
        [[nodiscard]] AsyncSocket &socket() noexcept;

        /**
         * @brief 获取底层异步 socket 的常量引用（只读查询用，例如取描述符判通道是否还开着）
         * @return const AsyncSocket&
         */
        [[nodiscard]] const AsyncSocket &socket() const noexcept;

        /**
         * @brief 获取取消支持对象的引用。
         * @return Cancelable&
         */
        [[nodiscard]] Cancelable &cancelable() noexcept;

        /**
         * @brief 获取对端的IP地址和端口字符串。
         * @return 字符串格式 "ip:port"
         * @throws Base::SystemException 底层套接字无法提供地址（描述符无效或已关闭）
         * @note 取得的是底层套接字上的地址；派生类若把描述符交给自有传输层（例如 TLS），
         *       必须重写本函数，否则取到的是那条不持有描述符的占位套接字的值
         */
        [[nodiscard]] virtual std::string remoteAddress() const;

        /**
         * @brief 获取本地的IP地址和端口字符串。
         * @return 字符串格式 "ip:port"
         * @throws Base::SystemException 底层套接字无法提供地址（描述符无效或已关闭）
         * @note 同 remoteAddress()：持有自有传输层的派生类必须重写
         */
        [[nodiscard]] virtual std::string localAddress() const;

        /**
         * @brief 这条连接承载请求的传输通道是否加密（TLS）
         * @details 默认 false——基类持有的是普通 TCP 套接字，本来就跑在明文上。把描述符交给自有
         *          传输层的派生类（TLS 会话是这一类）必须像重写 remoteAddress() 那样重写本函数，
         *          否则「这条请求走没走 HTTPS」会被答成 false。
         * @note 报的是本端这一跳的事实，不看 X-Forwarded-Proto：头里那一句谁都能写，代理侧的
         *       声明只有 PROXY 协议这类可信通路才采纳（见 Net::TcpServer::setProxyProtocolRequired()）
         * @note 用途是 HSTS（RFC 6797 §7.2 要求非安全传输上收到的该头被忽略，所以明文发出去就是撒谎）、
         *       业务侧构造 https 跳转与 Cookie 的 Secure 判定
         * @return true 表示经过 TLS，false 表示明文
         */
        [[nodiscard]] virtual bool isSecureTransport() const noexcept;

        /**
         * @brief 本连接 TLS 对端证书的身份快照
         * @details 明文连接恒为空；TLS 会话在握手完成后重写本函数，交出会话抓取的那一份。
         *          值语义快照，业务可在处理请求时安全复制。
         * @return 对端身份；没有证书或非 TLS 时为空
         */
        [[nodiscard]] virtual TlsPeerIdentityPtr tlsPeerIdentity() const noexcept;

        /**
         * @brief 与 remoteAddress() 同一个值，但按连接只取一次且不抛
         * @return 对端地址文本的视图，形如 "IP:Port"；取不到地址时为空视图
         * @details 给「每条请求都要带上来源」这一路用（HttpRequest::setRemoteAddress()）：那条路上
         *          既不能每条请求付一次 getpeername 与一次格式化，也不能让一次取址失败打断业务派发。
         *          首次调用时问一次 remoteAddress()（含派生类重写的那份，TLS 自有传输层因此也对），
         *          成功与失败都就地缓存下来，此后整条连接复用同一份文本
         * @note 失败被缓存成「空」而不是重试：一条取不到地址的连接不会因为多问一次就取得到
         * @note 视图指向本对象持有的缓冲，因此它的有效期就是这条连接
         * @note 线程约束同 refreshIdleDeadline()：只在所属事件循环线程上调用。缓存是一份普通
         *       `std::optional<std::string>`，没有原子量——派发路径上的调用方本来就该在那条线程上
         */
        [[nodiscard]] std::string_view cachedRemoteAddress() noexcept;

        /**
         * @brief 刷新空闲截止时间，把「多久没动静算超期」重新计时
         * @param timeout 容忍时长；非正数表示清除截止时间，即关闭本项超时保护
         * @note 到点之后由服务器上的清扫协程负责关闭连接，连接自身不做任何定时等待：
         *       协程挂起期间帧可能已被销毁，定时等待会指向已释放内存
         * @note 只有所属事件循环线程读写本状态（清扫协程也在该线程上），因此没有原子量
         */
        void refreshIdleDeadline(std::chrono::milliseconds timeout) noexcept;

        /**
         * @brief 清除空闲截止时间：此后 isIdleExpired() 一律返回 false
         * @note 线程约束同 refreshIdleDeadline()：只在所属事件循环线程上调用
         */
        void clearIdleDeadline() noexcept;

        /**
         * @brief 判断连接是否已超过空闲截止时间
         * @param now 判定用的当前时刻，由调用方取一次时钟后对同批连接复用，避免逐条取时产生偏差
         * @return true 已设置截止时间且 now 不早于它
         * @return false 没有截止时间（不受超时约束），或尚未到点
         */
        [[nodiscard]] bool isIdleExpired(std::chrono::steady_clock::time_point now) const noexcept;

        /**
         * @brief 标记本连接当前是否有在途工作
         * @details 由协议层维护：HTTP 会话在「已收到完整请求、开始处理」到「响应发完」之间置 true，
         *          让 TcpServer::drain() 能区分「正在服务请求」与「空闲等下一个请求」的连接，
         *          只等待前者做完。默认 false，即视为没有在途工作。
         * @param busy true 表示有在途请求正在处理
         * @note 非原子量：只有所属事件循环线程读写（drain 协程同样跑在该线程上）
         */
        void setBusy(bool busy) noexcept;

        /**
         * @brief 查询本连接当前是否有在途工作
         * @return true 有在途请求正在处理，优雅关闭必须等它做完
         * @return false 没有在途工作（空闲 keep-alive、只收到半条请求）
         * @note 线程约束同 setBusy()：只在所属事件循环线程上调用
         */
        [[nodiscard]] bool isBusy() const noexcept;

        /**
         * @brief 本连接被服务器的空闲清扫协程按超时关闭时的上报钩子
         *
         * @details 清扫协程扫出超过空闲截止时间的连接后调用它，默认空实现：不关心超时统计的
         *          连接子类无需理会，需要上报的协议层（如 HTTP 会话）重写它即可。上报点做成虚函数
         *          是为了让基础设施不必反过来认识具体协议——服务器一侧因此没有 dynamic_cast。
         * @note 由清扫协程在所属事件循环线程上、close() 之后调用：连接此刻已收口，
         *       实现里不得再发起任何收发，且必须无异常（异常会穿透清扫协程）。
         */
        virtual void onIdleTimeoutClosed() noexcept
        {
        }

        /**
         * @brief 服务器要优雅收口本连接时的钩子（在 close() 之前调用）
         * @note 与 onIdleTimeoutClosed() 的关键差别是调用时机：本钩子在通道仍然可用时调用，
         *       实现能借最后一次机会把收口原因告诉对端（例如 HTTP/2 发收尾 GOAWAY）；
         *       那个钩子在 close() 之后调用，那时一个字节也写不出去
         * @note 由服务器在所属事件循环线程上调用，必须无异常（异常会穿透收尾路径被记成「关闭连接失败」）；
         *       实现里的写出只能是尽力而为：这条路径不为等可写而挂起，写不出去就放弃
         */
        virtual void onGracefulShutdownRequested()
        {
        }

    private:
        AsyncSocket                           m_socket;           ///< 底层异步socket
        Cancelable                            m_cancelable;       ///< 取消支持（stop_token）
        std::chrono::steady_clock::time_point m_createdAt{};      ///< 构造时刻（运维聚合的「最老连接」用）
        std::atomic<bool>                     m_alive{true};      ///< 连接存活标志，原子操作保证线程安全
        bool                                  m_busy{false};      ///< 是否有在途工作，由协议层维护（见 setBusy()）
        std::atomic<std::uint64_t>            m_receivedBytes{0}; ///< 累计收到的字节数（协议层写、聚合端跨线程读）
        std::atomic<std::uint64_t>            m_sentBytes{0};     ///< 累计交给传输层的字节数

        /// 空闲截止时间；未设置表示这条连接不参与超时清扫。只由所属事件循环线程访问（见 refreshIdleDeadline()）
        std::optional<std::chrono::steady_clock::time_point> m_idleDeadline;

        /// 对端地址文本的那一份缓存（见 cachedRemoteAddress()）。线程约束同 m_idleDeadline：只在循环线程读写
        std::optional<std::string> m_cachedRemoteAddress;
    };

} // namespace AsynGyanis::Core
