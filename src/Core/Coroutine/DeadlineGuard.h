/**
 * @file DeadlineGuard.h
 * @brief 到点就把被监视对象关掉的看门狗：让挂在收发上的协程在时限到达时立刻收口
 * @author Gyanis
 * @date 2026-09-26
 * @version 1.0.0
 * @copyright Copyright (c) . All rights reserved.
 */
#pragma once

#include "Base/Log/LogMacros.h"
#include "Core/Coroutine/Task.h"
#include "Core/EventLoop/EventLoop.h"
#include "Core/EventLoop/Timer.h"

#include <chrono>
#include <optional>
#include <string_view>
#include <utility>

namespace AsynGyanis::Core
{
    /**
     * @brief 到期就关掉被监视对象的看门狗协程
     * @details 收发协程挂在套接字的等待器上，而等待器没有取消接口；「关掉」是本框架里让它们立刻收尾的
     *          既定手段（与 stop()/close() 收尾走同一条路径）。被监视对象只要有 `close()` 就行：套接字、
     *          池化连接、HTTP/2 客户端连接都满足。
     * @tparam WatchedType 被监视对象
     * @param loop 所属事件循环（提供定时器）
     * @param watched 被监视对象（非拥有；生命周期由调用方保证长于本协程）
     * @param timeout 时限
     * @param isCancelled 监视已结束的标志；为真时看门狗醒来什么都不做
     * @param description 日志里写的对象名，便于现场分辨是哪一层掐断了
     */
    template<typename WatchedType>
    Task<void> watchDeadline(EventLoop &loop, WatchedType &watched, const std::chrono::milliseconds timeout, const bool &isCancelled, const std::string_view description)
    {
        Timer timer(loop);
        co_await timer.waitFor(timeout);
        if (isCancelled)
        {
            co_return;
        }
        // 超时是「对端不说话」这类外部状况，调用方只会拿到一个空结果，因此在这里留一条日志：否则排查
        // 现场时只能看到「没结果」，看不出是被时限掐断的
        LOG_WARN_FMT("{}: 超过 {} 毫秒仍未完成，已关闭连接", description, timeout.count());
        watched.close();
        co_return;
    }

    /**
     * @brief 看门狗的持有者：析构（含异常展开）时先撤销看门狗，被监视对象随后才销毁
     * @details 声明顺序即安全：把它声明在被监视对象之后，任何返回路径都会先销毁本对象，绝不留下
     *          一个还在等时限、醒来却要关一个已销毁对象的协程帧。撤销即销毁协程帧——帧里等待中的定时器
     *          随帧析构一起注销，不留常驻等待。
     * @tparam WatchedType 被监视对象
     */
    template<typename WatchedType>
    class DeadlineGuard
    {
    public:
        /**
         * @brief 启动看门狗
         * @param loop 所属事件循环
         * @param watched 被监视对象
         * @param timeout 时限
         * @param description 日志里写的对象名
         */
        DeadlineGuard(EventLoop &loop, WatchedType &watched, const std::chrono::milliseconds timeout, const std::string_view description) :
            m_watchdog(watchDeadline(loop, watched, timeout, m_isCancelled, description))
        {
            m_watchdog->handle().resume(); // 惰性协程：手动启动
        }

        /**
         * @brief 停掉看门狗并按需撤销协程帧
         * @details 置上 m_isCancelled 只是让「已经醒来、正在等调度」的看门狗什么都不做；紧接着
         *          reset() 才是真正撤销。两道一起做是因为两者都在超时之后才成立的竞态里：先置标志
         *          再撤销，任何时刻醒来都不会去关一个正在销毁的对象。
         * @note 不抛（析构即撤销，协程帧与其中等待中的定时器随帧析构一起注销）
         */
        ~DeadlineGuard()
        {
            m_isCancelled = true;
            m_watchdog.reset();
        }

        DeadlineGuard(const DeadlineGuard &)            = delete;
        DeadlineGuard &operator=(const DeadlineGuard &) = delete;
        DeadlineGuard(DeadlineGuard &&)                 = delete;
        DeadlineGuard &operator=(DeadlineGuard &&)      = delete;

    private:
        bool                  m_isCancelled{false}; ///< 监视已结束（看门狗协程按引用持有）
        std::optional<Task<>> m_watchdog;           ///< 看门狗协程帧：置空即撤销
    };
} // namespace AsynGyanis::Core
