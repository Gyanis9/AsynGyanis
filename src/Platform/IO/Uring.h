/**
 * @file Uring.h
 * @brief Linux io_uring 事件后端：用一次性 POLL_ADD 复刻 epoll 的就绪通知语义
 * @author Gyanis
 * @date 2026-09-14
 * @version 1.0.0
 * @copyright Copyright (c) 2026
 */

#pragma once

#include "AsynGyanisExport.h"

#include "Platform/IO/EventBackendContract.h"
#include "Platform/Platform.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string_view>
#include <system_error>
#include <vector>

struct io_uring_sqe;
struct io_uring_cqe;
struct __kernel_timespec;

namespace AsynGyanis::Platform
{
    /**
     * @brief io_uring 事件后端，成员集合与 Epoll 完全一致
     *
     * @note 仅在 Linux 上可用，且需要内核 5.6+（`IORING_OP_POLL_REMOVE` / 超时操作齐备）；
     *       由构建开关 ASYN_WITH_IO_URING 选用，Windows 与未开启时的 Linux 仍走各自后端。
     * @details 把 `IORING_OP_POLL_ADD` 当作一次性就绪通知：每次武装提交一条 poll 请求，内核在关注
     *          事件满足时投递完成通知，wait() 翻译回 epoll_event 交给上层（上层因此无平台分支）。
     *          两处适配：`EPOLLONESHOT` 与一次性天然对应，完成送达后不自动重投、由上层重新武装；
     *          水平触发（IoWatcher 的注册全是这一类）在上报后要补投，补投只按登记下来的描述符做，
     *          不遍历整张注册表——每轮全表扫描会把单事件循环的开销做成连接数的线性函数。
     * @warning 本后端只在 `ASYN_WITH_IO_URING=ON` 时参与构建；CI 的 `io_uring 的编译档` 会在内核放行时
     *          真跑一遍契约用例（`io_uring_disabled` 非 0 时退化为只编译，并把这件事写进作业摘要）。
     *          本地容器要实跑得放开 seccomp：默认挡掉 `io_uring_setup`（返回 EPERM），
     *          需 `--security-opt seccomp=unconfined`。
     */
    class ASYN_PLATFORM_API Uring
    {
    public:
        /**
         * @brief 创建 io_uring 实例（io_uring_setup + 环形映射）
         * @throws std::system_error 内核不支持 io_uring 或映射失败
         */
        Uring();

        /**
         * @brief 析构：解除映射并关闭 ring 描述符
         */
        ~Uring();

        /**
         * @brief 移动构造：接管 other 的环形映射与 ring 描述符
         * @param other 源对象，交出全部映射与描述符后不再持有任何资源
         * @note 直接复用移动赋值（先 destroy() 再逐成员 exchange），源对象随后处于「未初始化」
         *       状态，析构时 destroy() 面对全空成员是无操作，不会重复释放
         */
        Uring(Uring &&other) noexcept;

        Uring &operator=(Uring &&other) noexcept;

        Uring(const Uring &) = delete;

        Uring &operator=(const Uring &) = delete;

        /**
         * @brief 注册描述符并立即按 events 武装一次轮询
         * @param fileDescriptor 目标描述符
         * @param events         关注的事件位（可带 EPOLLONESHOT）
         * @param userData       完成通知里原样带回的用户数据（通常是 IoWatcher 地址）
         * @return true 注册成功；false 已注册过、描述符非法或提交失败
         */
        bool addFileDescriptor(int fileDescriptor, std::uint32_t events, void *userData = nullptr);

        /**
         * @brief 修改关注的事件位（在途轮询会被取消后按新掩码重投）
         * @param fileDescriptor 目标描述符
         * @param events         新的事件位
         * @param userData       新的用户数据
         * @return true 已更新（含「本来就是这个掩码」与「取消已登记、由维护重试」）；false 未注册，或在没有在途轮询时提交失败
         */
        bool modFileDescriptor(int fileDescriptor, std::uint32_t events, void *userData = nullptr);

        /**
         * @brief 注销描述符（在途轮询先取消，完成通知到齐后释放记录）
         * @param fileDescriptor 目标描述符
         * @return true 已注销；false 未注册
         */
        bool delFileDescriptor(int fileDescriptor);

        /**
         * @brief 等待就绪事件（把完成通知翻译成 epoll_event）
         * @param timeoutMs 超时毫秒数，-1 表示无限等待，0 表示立即返回
         * @return 就绪事件视图；空表示超时/无事件
         * @warning 视图指向本对象的固定容量缓冲，下一次 wait() 会覆盖它的内容：在持有视图期间
         *          不得再进入 wait()，也不得把视图跨线程留着用（Epoll 侧同一约束）
         * @note 一次最多返回 kMaximumEventCount 条。取满不算丢：没处理的完成通知仍留在 CQ 环里
         *       （头指针不越过未处理的那条），下一次 wait() 开头就先把它们收掉
         * @throws std::system_error 提交或等待的系统调用失败
         */
        [[nodiscard]] std::span<epoll_event> wait(int timeoutMs = 0);

        /**
         * @brief 取 ring 描述符（io_uring_setup 返回的 fd）
         */
        [[nodiscard]] Platform::EpollHandle fileDescriptor() const noexcept;

        /**
         * @brief io_uring 没有完成式接受，恒为 false
         * @return false
         */
        [[nodiscard]] bool supportsCompletionAccept() const noexcept
        {
            return false;
        }

        /**
         * @brief io_uring 没有 ConnectEx，恒为 false
         * @return false
         */
        [[nodiscard]] bool supportsCompletionConnect() const noexcept
        {
            return false;
        }

        /**
         * @brief 取最近一次 io_uring 系统调用失败的错误码
         * @return std::error_code errno 空间
         */
        [[nodiscard]] std::error_code lastError() const noexcept;

        /**
         * @brief 完成式接受（io_uring 不支持）
         * @return false
         */
        bool takeAcceptedSocket(int, int *) noexcept
        {
            return false;
        }

        /**
         * @brief 完成式连接（io_uring 不支持）
         * @param sockaddr 对端地址（本后端无 ConnectEx 之类能力，该参数不被读取）
         * @return false
         */
        bool beginConnect(int, const sockaddr *, int, int *) noexcept
        {
            return false;
        }

        /**
         * @brief 取完成式连接结果（io_uring 不支持）
         * @return false
         */
        bool takeConnectResult(int, int *) noexcept
        {
            return false;
        }

        /**
         * @brief 安装诊断回调（io_uring 没有异步探针，保留空实现以统一接口）
         * @param handler 诊断文本的接收者
         */
        void setDiagnosticHandler(std::function<void(std::string_view)> handler) noexcept
        {
            static_cast<void>(handler);
        }

        /**
         * @brief 清空诊断回调（io_uring 的空实现）
         */
        void clearDiagnosticHandler() noexcept
        {
        }

    private:
        /// 单次 wait() 最多交付的就绪事件数，同时是落地缓冲的固定容量。三个后端各拿这一个数定自己的
        /// 每批上限，取同一值是刻意的同档配置（每批处理的预算与延迟感相当），不是一条跨模块必须同解
        /// 的约束：上层（EventLoop::run）只遍历交出的那段视图，并不按某张固定长度的表索引它，所以改
        /// 一档只改这一后端的每批量，不会把另两个后端读坏。取满不丢事件——完成通知仍留在 CQ 环里，
        /// 下一轮立刻再报
        static constexpr int kMaximumEventCount = 1024;

        /**
         * @brief 单个描述符的注册记录
         * @details 一个描述符一条，记两样东西：上层要的关注掩码（events），以及当前武装在
         *          内核里的那次轮询（inFlightTicket 与 inFlightEvents）。三个 pending 标志
         *          描述的是「取消请求已提交、完成通知还没回来」这段中间态：删除与按新掩码重投
         *          都要等那条完成通知到齐，因为内核此刻还持有本记录的地址（见 zombifyRegistration()）。
         *          记录本体从不搬移（存在 unique_ptr 里），票据里的地址才能一直有效。
         */
        struct Registration
        {
            int           fileDescriptor{0};
            void         *userData{nullptr};
            std::uint32_t events{0};            ///< 关注的事件位（不含 EPOLLONESHOT / EPOLLET）
            std::uint32_t inFlightEvents{0};    ///< 在途轮询提交时用的掩码
            bool          isOneShot{false};     ///< 一次上报后不自动重投，由上层重新武装
            std::uint64_t inFlightTicket{0};    ///< 在途 POLL_ADD 的票据；0 表示没有
            bool          pendingRearm{false};  ///< 取消在途轮询后要按新掩码重投
            bool          pendingDelete{false}; ///< 等取消完成通知到齐后销毁记录
            bool          pendingRemove{false}; ///< 取消请求已提交、等待其完成通知
        };

        /**
         * @brief 释放全部映射与 ring 描述符（幂等）
         */
        void destroy();

        /**
         * @brief 取一条空闲的提交项（队列满时先提交一批腾位）
         * @return io_uring_sqe* 可用提交项；nullptr 表示腾位失败
         */
        io_uring_sqe *acquireSubmission();

        /**
         * @brief 把已排队但未提交的条目交给内核
         * @return true 全部提交；false 提交失败
         */
        bool flushSubmissions();

        /**
         * @brief 把「发布 → 收单」推到不再产生新提交项为止
         * @return true 已推到安静且队列里没有悬着的提交项；false 提交失败
         * @details 收单会就地产生新提交项（取消完成后按新掩码重投），只看一次发布不够：
         *          停在队列里的提交项到不了内核，也就永远不会产出完成通知。
         */
        bool publishUntilQuiet();

        /**
         * @brief 收掉当前所有完成通知并翻译成就绪事件
         */
        void reapCompletions();

        /**
         * @brief 提交一次 POLL_ADD（一次性）
         */
        bool submitPoll(Registration &registration);

        /**
         * @brief 提交一次 POLL_REMOVE 取消指定的在途轮询
         */
        bool submitPollRemove(std::uint64_t targetTicket);

        /**
         * @brief 提交一次超时操作（只能有一个在途，旧的先撤）
         */
        bool submitTimeout(int timeoutMs);

        /**
         * @brief 提交一次超时撤销（撤不掉说明它已触发，忽略即可）
         */
        bool submitTimeoutRemove(std::uint64_t targetTicket);

        /**
         * @brief 处理一条完成通知
         * @param ticket 提交时写入的 user_data
         * @param result 完成结果（轮询掩码或负错误码）
         */
        void handleCompletion(std::uint64_t ticket, std::int32_t result);

        /**
         * @brief 维护需要动作的注册项：水平触发补投、待重投补投、待删除补撤
         * @details 只走 m_attentionDescriptors 记下的那几条，不遍历整张注册表：在途轮询没完成
         *          的描述符本来就无事可做，扫它们要把单轮开销做成 O(在册描述符数)。
         */
        void maintainRegistrations();

        /**
         * @brief 为一条要提交的轮询占一个在途槽位，并返回该填进 user_data 的票据
         * @details 水平触发下每轮都要「摘一条 + 登记一条」，按在册描述符数各来一次，因此这条路
         *          必须零分配：槽位数组长到位之后只靠空闲栈来回取还。
         * @param registration 该轮询所属的注册记录（必须活到完成通知到达，见 zombifyRegistration()）
         * @return std::uint64_t （槽位下标 + 1）<< 32 | 代数；票据 0 因此永不发出，同一槽位每次复用
         *         代数加一，迟到的陈旧票据就对不上当前的归属
         */
        [[nodiscard]] std::uint64_t reserveInFlightPoll(Registration &registration);

        /**
         * @brief 按票据摘回一条在途轮询所占的槽位
         * @param ticket 完成通知带回的 user_data
         * @return Registration * nullptr 表示这张票不对应在途轮询：取消操作自身的完成、已被新掩码
         *         取代的陈旧票据，或超时那一路的票据（带高位标记，落不进槽位编码）
         */
        [[nodiscard]] Registration *takeInFlightPoll(std::uint64_t ticket) noexcept;

        /**
         * @brief 按描述符查注册记录
         */
        [[nodiscard]] Registration *findRegistration(int fileDescriptor) const;

        /**
         * @brief 销毁一条注册记录（仅当它已无在途操作）
         */
        void eraseRegistration(Registration *registration);

        /**
         * @brief 把一条在途轮询的注册记录移入「僵尸表」：描述符键立刻释放，记录留到取消完成
         * @param registration 待删记录（其 inFlightTicket 必须非 0）
         * @note 描述符键必须当场释放：内核虽然还持有记录的地址，但那个 fd 号可能马上被下一条连接
         *       复用——键留着的话新连接注册同一个 fd 号会直接失败（IoWatcher 构造随之抛异常）
         */
        void zombifyRegistration(Registration *registration);

        // ---- 环形映射（内核共享内存；跨线程可见性由 __atomic 内建保证） ----
        unsigned     *m_submissionHead{nullptr};           ///< SQ 头
        unsigned     *m_submissionTail{nullptr};           ///< SQ 尾
        unsigned     *m_submissionRingMask{nullptr};       ///< SQ 下标掩码
        unsigned     *m_submissionEntriesCount{nullptr};   ///< SQ 条目数（只读）
        unsigned     *m_submissionArray{nullptr};          ///< SQ 下标数组
        unsigned     *m_completionHead{nullptr};           ///< CQ 头
        unsigned     *m_completionTail{nullptr};           ///< CQ 尾
        unsigned     *m_completionRingMask{nullptr};       ///< CQ 下标掩码
        io_uring_sqe *m_submissionEntries{nullptr};        ///< 提交项数组
        io_uring_cqe *m_completionEntries{nullptr};        ///< 完成项数组
        void         *m_submissionRingMapping{nullptr};    ///< SQ 环那段映射的基址（munmap 与算偏移都用它）
        std::size_t   m_submissionRingMappingSize{0};      ///< 上面那段映射的长度
        void         *m_completionRingMapping{nullptr};    ///< CQ 环映射基址；内核把两段并成一份时与 SQ 相同
        std::size_t   m_completionRingMappingSize{0};      ///< 上面那段映射的长度
        void         *m_submissionEntriesMapping{nullptr}; ///< SQ 条目数组的映射基址（内核侧那块）
        std::size_t   m_submissionEntriesMappingSize{0};   ///< 上面那段映射的长度
        unsigned      m_submissionCapacity{0};             ///< SQ 条目数（本地副本）
        /// 下一个尾指针值（累计已取走的提交项数）：取槽只推进它，尾指针等 flush 时才发布——
        /// 内核因此不会读到半写的 SQE（「先填内容、再发布尾指针」这条顺序由它保证）
        unsigned m_reservedSubmissionCount{0};

        int  m_ringFileDescriptor{-1}; ///< ring 描述符
        bool m_isValid{false};         ///< 是否已完成初始化

        /// 超时操作的时值：内核持有它的地址直到完成，因此必须是成员、不能是局部
        __kernel_timespec *m_timeoutValue{nullptr};

        std::map<int, std::unique_ptr<Registration>> m_registrations; ///< 按描述符的注册表
        /// 僵尸登记项（键是在途票据）：描述符键已释放、但内核还持有记录地址的那些。取消完成通知
        /// 到达时在这里释放；在那之前同一个 fd 号必须能被新连接重新注册
        std::map<std::uint64_t, std::unique_ptr<Registration>> m_zombiePolls;
        /**
         * @brief 一条在途轮询的槽位
         * @details 票据编码成（（槽位下标 + 1）<< 32）| 代数，完成通知拆开就能直接算出本格，
         *          不必为「哪张票属于哪条记录」另建查找表。代数每次复用加一：槽位还给空闲栈
         *          之后，迟到的陈旧票据代数对不上，takeInFlightPoll() 因此可以安全地把它判成
         *          「不认识这张票」而不是错摘别人的轮询。水平触发下每轮都要摘一条、登记一条，
         *          容量长到同时在途的条数之后就不再分配（见 reserveInFlightPoll()）。
         */
        struct InFlightSlot
        {
            std::uint32_t generation{0};   ///< 每次复用加一；0 表示这格从没用过
            Registration *record{nullptr}; ///< 这轮轮询属于哪条注册记录，空表示本格空闲
        };

        /// 在途轮询的槽位数组：容量长到「同时在途的条数」后保持不变，摘除只把下标还给空闲栈
        std::vector<InFlightSlot>  m_inFlightSlots;     ///< 槽位本体
        std::vector<std::uint32_t> m_freeInFlightSlots; ///< 空闲槽位下标栈（后进先出）

        /// 需要维护动作的描述符（按号存，不存指针：记录可能在这之前就被销毁）
        /// 投递一次电平事件、或某次提交没成功时登记，维护只走这几条。
        /// 残留的号被新连接复用也无害：那条登记最多让新注册提前补投一次它本来就要补的轮询，
        /// 而不会把动作错派给别的对象——维护读的是注册记录此刻的状态，不是登记时的状态
        std::vector<int> m_attentionDescriptors;
        std::uint64_t    m_nextTicket{1};    ///< 超时票据的计数（带高位标记，与轮询槽位编码不重叠）
        std::uint64_t    m_timeoutTicket{0}; ///< 在途超时操作的票据

        std::vector<epoll_event> m_readyEvents; ///< wait() 的落地缓冲：构造时一次定容，改容量会让已交出去的视图悬垂
    };

    // 契约复检：io_uring 后端必须与 epoll / IOCP 同构（EventLoop 与 IoWatcher 因此无平台分支）
    static_assert(EventBackend<Uring>);
} // namespace AsynGyanis::Platform
