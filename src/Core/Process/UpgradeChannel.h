/**
 * @file UpgradeChannel.h
 * @brief 零停机换代的交接通道：把已在监听的套接字交给新一代进程
 * @author Gyanis
 * @date 2026-09-27
 * @version 1.0.0
 * @copyright Copyright (c) . All rights reserved.
 */

#pragma once

#include "AsynGyanisExport.h"

#include "Platform/IO/Socket.h"

#include <chrono>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace AsynGyanis::Core
{
    /**
     * @brief 交接通道没谈成的类别
     *
     * @details 分档依据是「运维下一步做什么」：调大预算、重跑一次换代、查 errno，还是承认这是本端代码的 bug。
     *
     * 新增类别一律追加在末尾（取值会进日志与指标）。
     */
    enum class UpgradeHandoffErrorKind
    {
        SystemCallFailed,   ///< 底层套接字调用失败：错误码与系统文本带在文案里，要查的是 OS 层（权限、路径长度、描述符已失效）
        ChannelUnavailable, ///< 这条通道已收口或已交给过一次：一次性资源不能复用，要重开一条而不是再等
        DeadlineExpired,    ///< 预算内新一代没连上来或没接下描述符：老进程继续服务即可，换代本身不算坏
        InvalidDescriptor,  ///< 调用方交来的描述符为负：这是用法错误，不是对端也不是超时
    };

    /**
     * @brief 一次交接没谈成：类别供分支，文案供人看
     *
     * @details 把「程序读的类别」与「人看的文案」分开而不是只留一个字符串：监督者要按类别决定重试换代
     *          还是就地放弃，从文案里回解析类别是脆弱的；而排查时又只有文案能说清地址、错误码与预算。
     *          代价是两条信息得同时维护，新增类别时要记得在文案里补齐对应分支。
     */
    struct ASYN_CORE_API UpgradeHandoffError
    {
        UpgradeHandoffErrorKind kind;    ///< 失败类别，监督者据此决定是重试换代还是就地放弃
        std::string             message; ///< 中文可操作文案，含底层错误码、通道地址与预算毫秒数
    };

    /**
     * @brief 交接通道的结果形状：成功带 Value，失败侧固定为 UpgradeHandoffError
     */
    template<typename Value>
    using UpgradeHandoffExpected = std::expected<Value, UpgradeHandoffError>;

    using UpgradeHandoffStatus = std::expected<void, UpgradeHandoffError>; ///< 只问交没交出去的交接结果
    /**
     * @brief 交棒方这一侧的交接通道（一次性：只交给一个新一代）
     *
     * @details 换代的地基是「监听套接字跨进程移交」：新一代拿到同一个端点的监听引用之后，端口从不
     *          关闭，也就没有 ECONNREFUSED 的空窗。本类只管通道——把监听套接字送过去这一步仍由
     *          平台层做（POSIX 走 SCM_RIGHTS，Windows 走 WSADuplicateSocketW，见
     *          Platform::Socket::writeListeningSocketHandoff）。
     * @note 通道不带鉴权：本层不校验「对面就是我要交给的那个进程」。POSIX 上那道门是套接字文件的
     *       权限（开出来就是 0700 那一档），Windows 上通道只绑回环，本机可连的范围就是本机。
     * @warning 入口都会阻塞：waitForPeer() 给出正数预算时最多阻塞到那个上限，其余情况请只在
     *          起事件循环线程之前用（交棒方通常先建通道、派生新一代，再开循环服务）。
     *          把它们放到循环线程上会让那条循环停在那儿等。
     */
    class ASYN_CORE_API UpgradeChannel
    {
    public:
        /**
         * @brief 建一条已在监听的交接通道
         * @return UpgradeHandoffExpected<UpgradeChannel> 成功交出新通道；失败交中文原因（带错误码）
         */
        [[nodiscard]] static UpgradeHandoffExpected<UpgradeChannel> open();

        UpgradeChannel() noexcept = default;

        UpgradeChannel(const UpgradeChannel &)            = delete;
        UpgradeChannel &operator=(const UpgradeChannel &) = delete;

        /**
         * @brief 移交接手通道：句柄与套接字路径一并转给新对象，来源对象退化为空通道
         * @param other 被移走的通道；移动后它不再持有任何一端，析构时不会再去关别人的套接字
         * @note 只移句柄不移语义：已经挂着的那条等待不会跟着转，交接仍在途时移动本对象由调用方负责收拾
         */
        UpgradeChannel(UpgradeChannel &&other) noexcept;

        UpgradeChannel &operator=(UpgradeChannel &&other) noexcept;

        /// 析构即收口：关掉监听端并删掉 POSIX 上留下的套接字文件
        ~UpgradeChannel() noexcept;

        /**
         * @brief 新一代连这条通道要用的地址文本
         * @return const std::string & 直接交给 Platform::Process::spawn 的命令行参数即可
         */
        [[nodiscard]] const std::string &address() const noexcept;

        /**
         * @brief 等新一代连上，交回那条已连通的通道
         * @details 拿到对端之后监听端就没用了，本函数顺手把它收掉（一条通道只交给一个新一代）：
         *          此后再有进程连这个地址只会失败，而不是插进一次已经谈定的交接。
         * @param budget 等待上限；非正数表示无限等（本方法原有的阻塞语义，交棒方还没派生
         *        新一代时就要这种等法）。给出正数时，期限内没人连就收掉通道并报超时——
         *        对端是别的进程，它完全可能起崩后再也不连，无限等会把调用方的编排循环冻住
         * @return UpgradeHandoffExpected<int> 通道描述符；失败交中文原因
         * @note 与 Platform::Socket::waitForAcceptReady() 的 0 含义不同，那边是「只取当前状态」：
         *       本层不暴露那种读法，正数预算之外的取值一律按无限等处理
         */
        [[nodiscard]] UpgradeHandoffExpected<int> waitForPeer(std::chrono::milliseconds budget = std::chrono::milliseconds::zero()) noexcept;

        /**
         * @brief 把已 bind 的套接字交给 waitForPeer() 交回的那条通道
         * @param peerDescriptor 已连通的通道描述符（本函数不关它，交完由调用方收）
         * @param listenDescriptor 要移交的套接字：TCP 侧要已 bind + listen（backlog 与已排队连接跟着走），
         *        UDP 侧要已 bind（机制本身不限类型，交过去的类型由接收侧按头核对）
         * @param targetProcessId 接收方的进程号（Windows 按进程号认目标；POSIX 上内核自己处理，可填 0）
         * @return UpgradeHandoffStatus 已完整写出；失败交中文原因
         */
        [[nodiscard]] UpgradeHandoffStatus handOffListener(int peerDescriptor, int listenDescriptor, std::uint64_t targetProcessId) noexcept;

        /// 主动收口（析构也会做）：交棒完成之后不必等对象出作用域就把监听端与套接字文件带走
        void closeChannel() noexcept;

    private:
        explicit UpgradeChannel(Platform::Socket::HandoffChannelEndpoint endpoint) noexcept;

        Platform::Socket::HandoffChannelEndpoint m_endpoint{}; ///< 平台层那条通道的本体
    };

    /**
     * @brief 新一代这一侧：连上交接通道并取回移交来的套接字
     * @details 取回的描述符带着交出方的状态：TCP 侧已在监听（backlog 与已排队的连接一并跟过来），
     *          UDP 侧已经 bind。Net 侧各服务器都有接手的构造入口——TCP 那几台收裸描述符
     *          （TcpServer/HttpServer/HttpsServer），数据报那两台收 `Platform::DatagramSocket`
     *          （先过 Platform::DatagramSocket::adopt），因此取回之后直接起服务即可。
     * @param address UpgradeChannel::address() 给出的地址文本
     * @param connectBudget 连不上时的重试预算：交棒方可能还在准备通道，一次失败不算问题。
     *        预算用完即失败，不无限期等下去
     * @return UpgradeHandoffExpected<int> 接手方可直接 accept()（TCP）或 recvfrom()（UDP）的描述符；
     *         失败交中文原因
     */
    [[nodiscard]] ASYN_CORE_API UpgradeHandoffExpected<int> adoptHandedOverListener(std::string_view address, std::chrono::milliseconds connectBudget);

    /**
     * @brief systemd socket activation（LISTEN_FDS/LISTEN_PID）交来的监听描述符读数
     * @details 三个字段而不是一个 vector：调用方要能分清「这台压根没走 activation」、「fd 是给别的
     *          进程准备的」与「确实有几枚要接手」这三种形状——第二种必须一枚都不碰并打一行说明
     *          （systemd 的约定是父进程被换掉时这些 fd 属于别人，动了它就是替别人收连接）
     */
    struct ASYN_CORE_API ActivationListeners
    {
        std::uint64_t    announcedCount{0};       ///< LISTEN_FDS 的原始读数；0 = 没有交来的描述符
        bool             isForThisProcess{false}; ///< LISTEN_PID 是否等于本进程 pid
        std::vector<int> descriptors{};           ///< 可直接接手的那些（从 3 起连续 announcedCount 枚）；上面不成立时为空
    };

    /**
     * @brief 按 systemd 的约定解析两个环境值（纯函数）
     * @details 拆成纯函数是为了能测：读环境那条路依赖进程外的东西（谁起的这个进程），而判「给谁的、
     *          几枚、从哪号开始」是可以在用例里逐项钉死的规则。systemd 的口径是 fd 从 3 开始连续排布，
     *          LISTEN_FDS 是枚数；两个值缺失、非数字或枚数大得离谱（超过 4096）都按「没有交来」处理，
     *          而不是让一个坏掉的环境变量把服务拦在启动期
     * @param listenPid LISTEN_PID 的读数（nullopt = 没设）
     * @param listenFds LISTEN_FDS 的读数（nullopt = 没设）
     * @param ownProcessId 本进程 pid（由调用方给，纯函数不去问平台）
     * @return ActivationListeners 三个读数；`isForThisProcess` 为 false 时 `descriptors` 必为空
     */
    [[nodiscard]] ASYN_CORE_API ActivationListeners parseActivationEnvironment(const std::optional<std::string> &listenPid, const std::optional<std::string> &listenFds,
                                                                               long ownProcessId);

    /**
     * @brief 读本进程的 systemd socket activation 环境，拿到交来的监听描述符
     * @details 返回值不做分诊：TCP 监听器与 QUIC 的数据报套接字会一起进来，哪一枚是哪一类只有问内核
     *          知道——用 `Platform::Socket::isListeningStream` 挑流式监听器，数据报交给
     *          `Platform::DatagramSocket::adopt`（它自己验类型）。分诊放在调用方是因为只有部署侧知道
     *          本机启用了哪几条通道
     * @note 只在 POSIX 上有意义：systemd 是 Linux 的东西，Windows 上这两个环境变量不会存在，
     *       读出来就是「没有交来」（不是错误，也不需要平台分支）
     * @return ActivationListeners 见该结构的三个字段
     */
    [[nodiscard]] ASYN_CORE_API ActivationListeners activationListenerDescriptors();
} // namespace AsynGyanis::Core
