/**
 * @file PerIpConnectionLimiter.h
 * @brief 按来源 IP 记账的并发连接限额：挡住「同一个来源开一堆连接」
 * @author Gyanis
 * @date 2026-09-13
 * @version 1.0.0
 * @copyright Copyright (c) . All rights reserved.
 */

#pragma once

#include "AsynGyanisExport.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

namespace AsynGyanis::Net
{
    /**
     * @brief 按来源 IP 记账的并发连接限额。
     *
     * @details 只记「当前有多少条来自该 IP 的连接还活着」，超限就拒；不做速率限制、不做黑白名单、
     *          不解析 IP 归属。它与 TcpServer::setMaxConnections 的全局上限互补：后者挡总量，本类挡单点。
     *
     * @par 为什么要求调用方显式共享同一份，而不是做成进程级单例
     *      内核按 SO_REUSEPORT 把新连接分摊给多个监听器（本框架是每循环一个），若每个服务器各自
     *      持一份计数，单 IP 的实际上限会乘上监听器数量，限额等于失效——所以本类设计成显式传入、
     *      由调用方在所有监听器之间共享同一份。不做进程级单例还有一个原因：本仓库的用例并行执行，
     *      全局可变状态会让互不相干的用例互相污染计数。
     *
     * @note 线程安全：多个循环线程会并发 tryAcquire/Lease 析构，内部一把互斥量保护计数表。
     *       取名额发生在 accept 之后、建连之前，不在每请求路径上，锁竞争与连接建立同量级。
     * @warning 判据是TCP 对端地址，因此同一台 NAT 后面的多个客户端会被算作一个来源——限额按
     *          「一个来源」给，取值要按这个前提定，不要当成「每个用户」。
     * @see TcpServer::setPerIpConnectionLimiter()
     */
    class ASYN_NET_API PerIpConnectionLimiter
    {
    private:
        /**
         * @brief 计数表本体
         *
         * @details 单独拆出来由 shared_ptr 持有，是为了让租约能活得比限额对象更久：收尾期连接协程可能
         *          晚于服务器析构才归还名额，若租约直接指回限额器就会悬空。代价是每次取名额要多走一次
         *          原子引用计数，且释放逻辑必须写在租约里而不是限额器里。拒绝计数也挂在这张表上，
         *          因为它与活跃计数受同一把锁保护，另立一份就得再取一次锁、还得保证两次读数一致。
         */
        struct State
        {
            std::mutex                                   mutex;        ///< 保护下面这张表
            std::unordered_map<std::string, std::size_t> activeCounts; ///< 来源地址 → 当前活跃连接数（计数为 0 的条目即时删除）
            /// 因达到上限而被挡掉的连接条数（累计，归还名额时不减）。放在同一份本体里是为了与计数表
            /// 共享生命周期：多台服务器共用一个限额器时，报出来的就是这道闸门总共挡掉多少
            std::atomic<std::uint64_t> rejectedConnectionCount{0};
        };

    public:
        /**
         * @brief 一次「已占名额」的凭据：析构即归还。
         *
         * @details 用它而不是让调用方自己配对 acquire/release，是为了让归还包括异常路径在内的
         *          每一条出口都成立；限额关闭时它是空壳（isTracking() 为 false），析构什么都不做。
         * @note 只可移动不可拷贝：拷贝会让两份凭据归还同一个名额，计数越还越少。
         */
        class ASYN_NET_API Lease
        {
        public:
            /// 构造空壳凭据（不占任何名额），用于「限额关闭」这条路径
            Lease() = default;

            Lease(const Lease &) = delete;

            Lease &operator=(const Lease &) = delete;

            /**
             * @brief 移动构造：名额随凭据转移，被移走的一方变成空壳
             * @param other 交出名额的凭据
             */
            Lease(Lease &&other) noexcept;

            /**
             * @brief 移动赋值：先归还自己手里的名额，再接管对方的
             * @param other 交出名额的凭据
             * @return Lease& 本对象
             */
            Lease &operator=(Lease &&other) noexcept;

            /// @brief 析构：归还名额（空壳时什么都不做）
            ~Lease();

            /**
             * @brief 本凭据是否真的占着一个名额
             * @return true 占着（析构时会归还）；false 是限额关闭时拿到的空壳
             */
            [[nodiscard]] bool isTracking() const noexcept;

        private:
            friend class PerIpConnectionLimiter;

            /// 由限额对象构造出真正占名额的凭据
            Lease(std::shared_ptr<State> state, std::string ipKey);

            /// 归还并把自己置空（move 与析构共用的唯一出口，避免两处各写一遍）
            void releaseIfTracking() noexcept;

            std::shared_ptr<State> m_state; ///< 计数表；空表示本凭据没占名额
            std::string            m_ipKey; ///< 归还时用它找回计数条目
        };

        /**
         * @brief 构造限额
         * @param maximumConnectionsPerIp 单个来源允许同时存活的连接条数；0 表示关闭该项保护
         *        （与框架里其它限额字段的 0 语义一致：是「不设这项保护」而不是「一条都不许」）
         */
        explicit PerIpConnectionLimiter(std::size_t maximumConnectionsPerIp);

        PerIpConnectionLimiter(const PerIpConnectionLimiter &) = delete;

        PerIpConnectionLimiter &operator=(const PerIpConnectionLimiter &) = delete;

        /**
         * @brief 为某个来源占用一个名额
         * @param ipKey 来源标识，只含地址、不含端口（调用方传 `InetAddress::ip()`）。带上端口就等于
         *        按连接计数——每条连接的端口都不同，限额永远碰不到。IPv4 映射写法（`::%ffff:a.b.c.d`）会
         *        折成点分十进制本体再记账，使同一来源不管从哪一族监听器进来都落在同一格
         * @return `std::optional<Lease>` 成功时返回持有名额的凭据；该来源已达上限时返回空 optional；
         *         限额为 0 时返回的是不占名额的空壳凭据
         * @note 返回的凭据必须活得与连接一样久：它一析构，名额就还回去了
         */
        [[nodiscard]] std::optional<Lease> tryAcquire(std::string ipKey);

        /**
         * @brief 查某个来源当前的活跃连接数
         * @param ipKey 来源标识，折前缀的规则与 tryAcquire 一致
         * @return std::size_t 活跃条数；没见过的来源为 0
         * @note 供观测与测试使用，不参与判定
         */
        [[nodiscard]] std::size_t activeCountFor(const std::string &ipKey) const;

        /**
         * @brief 这道闸门累计挡掉过多少条连接（因达到上限而拒的那些）
         * @details 为什么要专门报这个数：能工作的限额器与把一切全拒了的限额器，从外部看是同一个样子
         *          ——连接建立失败在对端那边只是一次重试，在服务端这边什么都不留。有了拒绝计数，
         *          「没流量」「闸门在挡人」「配置写错把谁都挡」这三种形态才分得开。它经
         *          TcpServer::perIpRejectedConnectionCount() 进 /metrics 的快照。
         * @return std::uint64_t 累计拒绝条数；归还名额不减，限额关闭（0）时恒为 0
         * @note 读的是原子量，不取计数表的锁：这条路径与 accept 循环并发，为读一个计数去抢锁不值当
         */
        [[nodiscard]] std::uint64_t rejectedConnectionCount() const noexcept;

        /**
         * @brief 这道闸门配的单来源上限是多少（0 表示保护关闭）
         * @details 限额器可以被多台服务器共用一份，而配置里的数是一台一份的：两边不一致时
         *          「配置写了 16、实际跑的是 64」这种事实从外部完全看不出来，装配处需要一个
         *          能读到实际值的口子把它判出来（见 applyHttpServerConfiguration）
         * @return std::size_t 构造时给定的上限
         */
        [[nodiscard]] std::size_t maximumConnectionsPerIp() const noexcept;

    private:
        /**
         * @brief 归还一个名额（只由 Lease 调用）
         * @param state 计数表
         * @param ipKey 来源标识
         */
        static void release(State &state, const std::string &ipKey);

        std::shared_ptr<State> m_state;                   ///< 计数表，与租约共享
        std::size_t            m_maximumConnectionsPerIp; ///< 单个来源的上限，0 表示关闭该项保护
    };

} // namespace AsynGyanis::Net
