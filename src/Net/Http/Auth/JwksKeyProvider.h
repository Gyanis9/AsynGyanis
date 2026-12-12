/**
 * @file JwksKeyProvider.h
 * @brief JWKS 密钥供给器 —— 拉取/缓存/后台轮换，给 `bearerAuthMiddleware` 的 verify 口直接用
 * @author Gyanis
 * @date 2026-10-12
 * @version 1.0.0
 * @copyright Copyright (c) . All rights reserved.
 *
 * @details `verify` 是同步口（每条请求调一次），而 JWKS 拉取是网络操作——在 verify 里发网络
 *          请求等于把事件循环线程钉在 IO 上（本库的硬纪律：循环线程不阻塞）。因此本件把两件事
 *          分开：后台协程按周期（以及被未知 kid 请求时提前）刷新一份不可变键集，verify 只读
 *          当前缓存（无锁、无 IO、同步返回）。这正是 JWT 校验的通行做法——缓存 + 轮换，而不是
 *          每请求现拉。
 *
 * @note 键集是「按 kid 查表」的冻结快照：刷新成功时整份原子换入，读侧永远看到某一次完整结果，
 *       不会读到拉取到一半的半份键集。拉取失败保留旧快照（宁可用略旧的键继续服务，也不在
 *       签发方短暂抖动时把全部请求打回）——失败原因进 lastError()。
 *       快照超过 maximumKeySetAge 后不再参与验签（fail-closed），并由 verify 侧请求后台提前刷新；
 *       该字段为 0 时保留旧行为（不设陈旧上限）。
 * @warning 本件在 `loop` 上挂一条长期协程，帧由本对象持有；`loop` 必须比本对象活得久。
 *          析构发生在协程挂起期间是安全的（挂起的帧可销毁，等待器随帧一起撤销）；
 *          但在「首次投递已排进循环队列、尚未被消费」的窗口里析构是禁止用法——投出去的句柄
 *          收不回来，帧先销毁而队列里还留着它，下一次驱动循环取到就是悬垂句柄（实测 ASan 当场
 *          报 UAF）。正常用法是与循环同生命周期（start 之后先让循环跑起来，再在循环停止前后析构）。
 */
#pragma once

#include "AsynGyanisExport.h"

#include "Core/EventLoop/EventLoop.h"
#include "Core/EventLoop/Timer.h"
#include "Net/Http/Auth/JwtVerifier.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

#include <openssl/evp.h>

namespace AsynGyanis::Net
{
    using Core::EventLoop;
    using Core::Timer;

    /**
     * @brief JWKS 供给器的取值
     *
     * @details 几项时间值的分工不同：refreshInterval 是常态轮换的节奏，refreshRequestSlice 是等待
     *          期间的醒来粒度（未知 kid 触发的提前刷新以它为上限，所以它直接决定「新密钥多久能被认出」），
     *          maximumKeySetAge 是兜底——后台拉取连续失败时，超过这个年龄的键集宁可让 verify() 拒，
     *          也不继续拿可能已被吊销的公钥验签。三者都为 0 的语义各不相同，不能当同一个旋钮调。
     * @note 全部字段在构造供给器时一次性校验（refreshInterval / requestTimeout / refreshRequestSlice
     *       必须为正，maximumKeySetAge 不得为负），非正值会让轮换忙等或让超时立即触发。
     */
    struct JwksKeyProviderOptions
    {
        std::string               jwksUrl;                                 ///< JWKS 端点（必填；https，或回环地址上的 http）
        std::chrono::seconds      refreshInterval{300};                    ///< 后台轮换周期
        std::chrono::milliseconds requestTimeout{5000};                    ///< 单次拉取超时
        std::chrono::milliseconds refreshRequestSlice{1000};               ///< 等待周期时的醒来粒度（未知 kid 触发的提前刷新以它为上限；必须为正，非正会让轮换忙等）
        std::chrono::milliseconds maximumKeySetAge{std::chrono::hours{1}}; ///< 密钥集最长陈旧时间；0 表示不设上限
    };

    /**
     * @brief JWKS 密钥供给器
     *
     * @details 生命周期：`start()` 起（立即拉取一次 + 挂周期协程）→ `verify()` 任意次 →
     *          对象析构时协程随之收束。实例经 shared_ptr 持有（协程帧引用它保活）。
     */
    class ASYN_NET_API JwksKeyProvider
    {
    public:
        /**
         * @brief 起一个供给器并立即发起首次拉取（异步，不阻塞调用方）
         * @param loop 事件循环；必须比返回的供给器活得久
         * @param options 取值；jwksUrl 为空或不是 https 且不在回环地址上、refreshInterval 非正、requestTimeout 非正、refreshRequestSlice 非正或 maximumKeySetAge 为负即抛
         * @return std::shared_ptr<JwksKeyProvider> 供给器
         * @throws Base::InvalidArgumentException 取值缺失、端点不满足安全传输要求或明显非法
         * @note 首次拉取完成前 verify() 一律拒（键集为空）——启动期的短暂拒绝好过在 verify 里
         *       同步等一手网络
         */
        [[nodiscard]] static std::shared_ptr<JwksKeyProvider> start(EventLoop &loop, JwksKeyProviderOptions options);

        /**
         * @brief 析构：收束后台协程（挂起中的帧随成员析构销毁，等待器一并撤销）
         */
        ~JwksKeyProvider();

        JwksKeyProvider(const JwksKeyProvider &)            = delete;
        JwksKeyProvider &operator=(const JwksKeyProvider &) = delete;
        JwksKeyProvider(JwksKeyProvider &&)                 = delete;
        JwksKeyProvider &operator=(JwksKeyProvider &&)      = delete;

        /**
         * @brief 同步判定一枚令牌（解析 → 按 kid 选键 → RS256 验签 → 声明校验）
         * @details 不做任何 IO：只读当前键集快照，可直接作为 `BearerAuthOptions::verify` 的一层。
         *          选键规则：头里有 kid 时只试该 kid；没有 kid 时遍历当前全部键（单键服务常不写 kid，
         *          全部键都是我们信任的签发方已发布的）。未知 kid（轮换的先导信号）会请求后台
         *          提前刷新一次，本次仍按现有键集判定——不影响本请求的延迟。
         * @param token 令牌
         * @param expectations 声明期望
         * @param now 当前时刻
         * @return std::optional<std::string> 通过为空；不通过给出中文原因
         */
        [[nodiscard]] std::optional<std::string> verify(std::string_view token, const JwtClaimExpectations &expectations, std::chrono::system_clock::time_point now) const;

        /**
         * @brief 当前缓存里的键数（0 = 还没成功拉到过）
         * @note 可从任意线程调用（原子读）
         */
        [[nodiscard]] std::size_t cachedKeyCount() const noexcept;

        /**
         * @brief 最近一次拉取/解析失败原因；最近一次成功之后为空
         * @note 可从任意线程调用（互斥量保护的短串；本方法是低频诊断路径）
         */
        [[nodiscard]] std::string lastError() const;

    private:
        JwksKeyProvider(EventLoop &loop, JwksKeyProviderOptions options);

        /// 冻结的键集：kid → 公钥（不可变；刷新成功时整份原子换入）
        using KeySet = std::unordered_map<std::string, std::shared_ptr<EVP_PKEY>>;

        /**
         * @brief 键集与它成功拉取的时刻：verify 据此判陈旧，读侧仍只做一次原子读
         *
         * @details 两样必须成对换入：分成两个原子量的话，读侧可能拿到「新键集 + 旧时刻」，
         *          maximumKeySetAge 的判定就会误报；装进一个 shared_ptr 里换，
         *          一次原子操作就同时更新了内容与时刻。
         * @note keys 是 const 的整份快照：刷新成功时整份换入而不是逐条改，正在验签的调用方
         *       手里那份不会被中途改写，也不需要加锁。
         */
        struct KeySnapshot
        {
            std::shared_ptr<const KeySet>         keys;
            std::chrono::steady_clock::time_point fetchedAt{};
        };

        /// 后台循环：拉取 → 分片等待（被未知 kid 请求时提前醒）→ 再拉取
        Core::Task<void> refreshLoop();

        /// 拉取一次并原子换入键集；失败保留旧快照
        Core::Task<void> fetchOnce();

        /// 记一次失败原因（互斥量保护，低频）
        void recordFailure(std::string reason);

        EventLoop                      &m_loop;  ///< 所属循环（非拥有；比本对象活得久）
        Timer                           m_timer; ///< 挂在循环上的定时器
        JwksKeyProviderOptions          m_options;
        std::optional<Core::Task<void>> m_refreshTask; ///< 后台循环的帧（Task 无默认构造，故包一层；挂起期间析构安全）

        /// 当前键集快照（不可变）：verify 走原子读、刷新走原子换入，读写两侧都无锁
        std::atomic<std::shared_ptr<const KeySnapshot>> m_keys;

        /// 「有未知 kid 来过，请提前刷新」的请求标记（verify 侧置位、后台循环取走）
        mutable std::atomic<bool> m_refreshRequested{false};

        mutable std::mutex m_errorMutex; ///< 保护 m_lastError 的短临界区（低频诊断路径）
        std::string        m_lastError;
    };

} // namespace AsynGyanis::Net
