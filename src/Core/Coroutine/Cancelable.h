/**
 * @file Cancelable.h
 * @brief 基于 std::stop_token 的协作取消混入类
 * @author Gyanis
 * @date 2026-09-12
 * @version 1.0.0
 * @copyright Copyright (c) 2026
 */
#pragma once

#include "AsynGyanisExport.h"

#include <stop_token>

namespace AsynGyanis::Core
{
    /**
     * @brief 可取消混入类，提供标准的协作取消机制。
     * @details 状态寄存在 std::stop_source 里而不是一个 bool 成员：bool 只能被本对象读到，
     *          而取消要传达到「正在等 I/O 的协程」「正在跑的线程」与「注册过的回调」三处，
     *          只有 stop_source/stop_token 这一对能把它们串起来——令牌可以任意复制、跨线程读，
     *          注册进 stop_callback 的回调在请求时刻被调用一次。
     *          拷贝被删除：两个对象共用同一个停止状态会让 requestStop() 的返回值失去意义
     *          （到底是谁发的请求），也会让「搬空源对象」这一步无从下手；移动则跟随
     *          stop_source 自身的移动语义。
     * @note 取消是协作式的：本类只置位，不打断任何在途操作。挂起点能否被打断取决于它是否
     *       监听了令牌（等待 socket 可读一类的地方要在每次醒来时自己查 isStopRequested()）。
     */
    class ASYN_CORE_API Cancelable
    {
    public:
        /**
         * @brief 默认构造函数，创建一个新的停止源。
         */
        Cancelable() = default;

        Cancelable(const Cancelable &) = delete;

        Cancelable &operator=(const Cancelable &) = delete;

        Cancelable(Cancelable &&) noexcept = default;

        Cancelable &operator=(Cancelable &&) noexcept = default;

        /**
         * @brief 请求停止操作。
         * @return 如果该停止源之前未请求停止且成功发出停止请求，则返回 true；
         *         如果已经请求过停止，则返回 false。
         */
        bool requestStop()
        {
            return m_stopSource.request_stop();
        }

        /**
         * @brief 检查是否已请求停止。
         * @return 如果已请求停止则返回 true，否则 false。
         */
        [[nodiscard]] bool isStopRequested() const
        {
            return m_stopSource.stop_requested();
        }

        /**
         * @brief 获取与该停止源关联的停止令牌。
         * @return std::stop_token 对象，可用于检测取消请求。
         */
        [[nodiscard]] std::stop_token stopToken() const
        {
            return m_stopSource.get_token();
        }

        /**
         * @brief 获取停止源的非 const 引用。
         * @return 停止源对象引用，可用于进一步操作（如注册回调）。
         */
        [[nodiscard]] std::stop_source &stopSource()
        {
            return m_stopSource;
        }

    private:
        std::stop_source m_stopSource; ///< 内部的停止源，管理取消状态
    };

} // namespace AsynGyanis::Core
