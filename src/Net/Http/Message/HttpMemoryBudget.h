/**
 * @file HttpMemoryBudget.h
 * @brief 服务进程级的在途正文字节预算：把「单条报文的上限」补成「全局的上限」
 * @author Gyanis
 * @date 2026-09-13
 * @version 1.0.0
 * @copyright Copyright (c) . All rights reserved.
 */

#pragma once

#include "AsynGyanisExport.h"

#include "Core/Metrics/ProcessMetricsRegistry.h"

#include <atomic>
#include <cstddef>
#include <vector>

namespace AsynGyanis::Net
{
    /**
     * @brief 在途正文字节的全局预算，多线程共享一份
     *
     * @details 解决的是「单条报文的上限挡不住很多条连接」：`HttpParserLimits::maximumBodySize` 限的是
     *          一条请求的正文，N 条连接各压着一条大正文时总占用是它的 N 倍且与连接数同增。
     *          本类给出一条跨连接的账：会话在正文边收边攒的过程中按增量预留，请求结束后归还，
     *          预留失败即表示「此刻收下这条正文就会超预算」，由会话回 503 收口。
     * @note 预算按服务器实例的共享指针持有：同一条服务器上的所有连接共用一份账，因此
     *       （与按 IP 限额同理）不要给每个监听器各建一份，否则上限会乘以监听器数量。
     * @note 上限为 0 表示不限制（仍会记账，`reservedByteCount()` 可观测）。预留与归还都是原子操作，
     *       不阻塞、不加锁，可在事件循环线程上直接用。
     * @note 只约束请求正文这一类可预期增长的内存：每连接的接收窗口是固定的 8 KiB，响应正文由
     *       业务自己决定，头部（默认上限 64 KiB/请求）也不在本预算之内。h2/h3 的流式路由同样不在
     *       账上——那条路上正文不在服务端留存，未消费的字节由每流接收窗口兜住；h1 的预留跑在派发之前
     *       （那时判不出会不会走流式），流式路由照样进账。因此 `reservedByteCount()` 与
     *       `asyn_http_inflight_body_bytes` 报的是「服务端替业务攒着的那部分」，三条通道口径不同
     * @warning 本预算与 `TcpServer::setMaxConnections` 都是可选开关、默认不启用：默认配置下
     *          「头部 + 接收窗口 × N 条连接」没有总量上限，暴露在公网前应当显式配置两者
     *          （见 HttpServer::setMemoryBudget() 与 setMaxConnections()）。
     * @see HttpServer::setMemoryBudget()
     */
    class ASYN_NET_API HttpMemoryBudget
    {
    public:
        /**
         * @brief 构造预算
         * @param maximumTotalBytes 允许同时占用的字节上限，0 表示不限制（仍记账）
         */
        explicit HttpMemoryBudget(std::size_t maximumTotalBytes) noexcept;

        /**
         * @brief 不可拷贝也不可移动：构造时登记的进程指标回调捕获的是 `this`
         * @details 本对象按 shared_ptr 在服务器与会话之间共享（类注释的口径），值语义从来不是它的用法；
         *          允许拷贝会让副本带着指向原件的读回调，面板上就会多出一条永远不再变化的账
         */
        HttpMemoryBudget(const HttpMemoryBudget &)            = delete;
        HttpMemoryBudget &operator=(const HttpMemoryBudget &) = delete;
        HttpMemoryBudget(HttpMemoryBudget &&)                 = delete;
        HttpMemoryBudget &operator=(HttpMemoryBudget &&)      = delete;

        /**
         * @brief 尝试预留一段字节
         * @details 采用「读取当前值 → 比较 → CAS」的循环：竞争失败只重试而不阻塞，
         *          因此多个事件循环线程可以同时预留。
         * @param byteCount 本次要预留的字节数
         * @return true 预留成功，调用方随后必须原数归还
         * @return false 预留后超过上限，本次未占用任何额度
         */
        [[nodiscard]] bool tryReserve(std::size_t byteCount) noexcept;

        /**
         * @brief 归还先前预留的字节
         * @param byteCount 要归还的字节数，必须与成功预留的总量对应
         * @note 归还多于当前账目时按 0 收住并记一条警告，不返回错误也不抛：调用方按自己预留的总量归还即可。
         *       不回绕是硬要求——账目一旦无符号绕成天文数字，tryReserve 的「上限减当前值」跟着回绕，
         *       这道防线会当场翻转成「放行一切」，一个记账错误换来的是完全失效的限额
         */
        void release(std::size_t byteCount) noexcept;

        /**
         * @brief 取当前已预留的字节数
         * @return std::size_t 已预留总量
         */
        [[nodiscard]] std::size_t reservedByteCount() const noexcept;

        /**
         * @brief 取上限字节数
         * @return std::size_t 上限，0 表示不限制
         */
        [[nodiscard]] std::size_t maximumTotalBytes() const noexcept;

        /**
         * @brief 取被这道预算拒掉的次数（预留失败即计，一次请求内的多次增量预留各计一次）
         * @return std::size_t 累计次数
         * @note 口径要说清：这是拒绝次数而不是「被回 503 的请求条数」——一条请求边收边攒时
         *       可能补几次预留，都被拒才回一条 503。要「拒了多少条请求」看会话侧的 503 计数
         */
        [[nodiscard]] std::size_t rejectionCount() const noexcept;

        /**
         * @brief 一次占用会话：构造时绑定预算，补预留用 growTo()，析构时自动归还
         *
         * @details 正文在内存里的存在期就是额度的计费区间，因此把「持有」与「归还」绑在一个对象上：
         *          请求结束、连接收口、异常展开都只需要让这个对象析构，不必在每个出口上手工释放。
         *          HTTP/1.1 上与会话一一对应；HTTP/2 上每条流一个（挂在待服务记录上），
         *          记录被摘掉即归还，多路复用下的总量自然等于各流之和。
         * @note 默认构造出一个「未绑定预算」的空会话，一切操作都是空操作；绑定用 reset()
         */
        class Reservation
        {
        public:
            /// 构造一个未绑定预算的空会话
            Reservation() noexcept = default;

            /**
             * @brief 构造并绑定一份预算
             * @param budget 共享预算，空指针表示不做限制
             */
            explicit Reservation(HttpMemoryBudget *budget) noexcept : m_budget(budget)
            {
            }

            /// 析构时归还全部已占额度
            ~Reservation()
            {
                releaseAll();
            }

            Reservation(const Reservation &) = delete;

            Reservation &operator=(const Reservation &) = delete;

            /**
             * @brief 移交占用（源对象交出额度，不再负责归还）
             * @details 待服务记录随容器移动时必须能跟着走：额度属于「哪条流的正文」，
             *          移动后由新的持有者归还；被移动走的对象变成空会话，析构时无事可做
             * @param other 源占用对象；移动后其预算指针与已占字节都被清零，再析构也不会归还任何额度
             */
            Reservation(Reservation &&other) noexcept : m_budget(other.m_budget), m_reservedBytes(other.m_reservedBytes)
            {
                other.m_budget        = nullptr;
                other.m_reservedBytes = 0;
            }

            /// 移交占用：先归还本对象已占的额度，再接管源对象的
            Reservation &operator=(Reservation &&other) noexcept
            {
                if (this != &other)
                {
                    releaseAll();
                    m_budget              = other.m_budget;
                    m_reservedBytes       = other.m_reservedBytes;
                    other.m_budget        = nullptr;
                    other.m_reservedBytes = 0;
                }
                return *this;
            }

            /**
             * @brief 重新绑定预算（先归还旧账）
             * @param budget 新的共享预算，空指针表示此后不做限制
             */
            void reset(HttpMemoryBudget *budget) noexcept
            {
                releaseAll();
                m_budget = budget;
            }

            /**
             * @brief 是否已经绑定了预算
             * @return true 已绑定（含绑定到「不限制」的预算对象）；false 还是未绑定的空会话
             * @note 给「按记录懒绑定」的用法：记录是容器默认构造出来的，绑定时机由会话决定
             */
            [[nodiscard]] bool hasBudget() const noexcept
            {
                return m_budget != nullptr;
            }

            /**
             * @brief 把已占额度补到指定字节数
             * @param totalBytes 需要占用的总字节数（已含此前预留的部分）
             * @return true 已满足（含未绑定预算、无需增加两种情况）
             * @return false 增量超出全局剩余额度，本次调用未占用任何额度，调用方应当收口
             */
            [[nodiscard]] bool growTo(const std::size_t totalBytes) noexcept
            {
                if (m_budget == nullptr || totalBytes <= m_reservedBytes)
                {
                    return true;
                }
                if (!m_budget->tryReserve(totalBytes - m_reservedBytes))
                {
                    return false;
                }
                m_reservedBytes = totalBytes;
                return true;
            }

            /// 归还全部已占额度
            void releaseAll() noexcept
            {
                if (m_budget != nullptr && m_reservedBytes != 0)
                {
                    m_budget->release(m_reservedBytes);
                }
                m_reservedBytes = 0;
            }

        private:
            HttpMemoryBudget *m_budget{nullptr};  ///< 共享预算（非拥有），空指针表示未绑定
            std::size_t       m_reservedBytes{0}; ///< 当前已占的字节数
        };

    private:
        const std::size_t        m_maximumTotalBytes; ///< 上限字节数，0 表示不限制
        std::atomic<std::size_t> m_reservedBytes{0};  ///< 已预留总量，跨线程原子累加
        std::atomic<std::size_t> m_rejectionCount{0}; ///< 因超出上限而被拒的预留次数，见 rejectionCount()
        /// 进程指标登记动作（两条读数：当前占用与被拒次数）；析构时把手自动注销，
        /// 免得留下一条谁也不持有的读数被下一轮抓取继续报出去
        std::vector<Core::ProcessMetricHandle> m_metricHandles;
    };
} // namespace AsynGyanis::Net
