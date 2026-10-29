/**
 * @file HttpServerLimits.h
 * @brief HTTP 连接级限额：空闲 / 读 / 写超时、请求头总时限与单连接请求数上限
 * @author Gyanis
 * @date 2026-09-13
 * @version 1.0.0
 * @copyright Copyright (c) . All rights reserved.
 */

#pragma once

#include "AsynGyanisExport.h"

#include <chrono>
#include <cstddef>

namespace AsynGyanis::Net
{
    /**
     * @brief 单条 HTTP 连接的限额配置。
     *
     * @details 会话把对应时限刷进连接的空闲截止时间，清扫协程按固定节拍检查并关闭超期连接，因此实际超时是
     *          「时限 + 清扫间隔」量级；取值 0 一律表示关闭该项保护。readTimeout 与 nginx 的
     *          client_body_timeout 同义：约束相邻两次成功读取的间隔而非读总时长。时限与相位的对应：等新请求
     *          与帧间用 idleTimeout、收请求头用 requestHeaderTimeout 总预算与 readTimeout 间隔、收正文用
     *          readTimeout、处理器运行与发送响应用 writeTimeout。
     * @note 空闲、读、写三项时限由两条 TCP 通道（HTTP/1 与 HTTP/2）消费；requestHeaderTimeout 三条通道都执行
     *       （h1 在会话读循环，头部块与尾段各起一份预算；h2 在连接层，从 HEADERS 帧首字节或连接协商完成起算；
     *       h3 在头段收齐后）。HTTP/3 的空闲不在这把钟上：那条通道由 QUIC 传输层的 max_idle_timeout 收口
     *       （`QuicServer::Configuration::idleTimeout`），收的是整条连接，隧道里的 WebSocket 帧间空闲也归它兜
     *       ——两处默认值不同（75 秒与 30 秒）是刻意的。
     * @note 会话按 shared_ptr 只读共享一份配置；要改配置请走 HttpServer::setLimits()，
     *       它整体换代而不是就地改写，避免在途会话读到半新半旧的组合。
     * @note 本结构只管时间与请求条数，单条报文的内存占用由 HttpParserLimits 负责（两者独立生效：
     *       把某一项设为 0 只关掉它自己那道保护，不会牵连另一半）。
     * @see HttpParserLimits, HttpServer::setLimits(), HttpServer::setParserLimits()
     */
    struct ASYN_NET_API HttpServerLimits
    {
        std::chrono::milliseconds idleTimeout{
                std::chrono::seconds(75)}; ///< 两次请求之间收不到新字节的容忍时长（keep-alive 空闲与 WebSocket 帧间空闲；h3 走传输层那把钟，见类说明）
        std::chrono::milliseconds readTimeout{std::chrono::seconds(60)};  ///< 相邻两次成功读取之间的最长空闲（慢速攻击防线）；处理器运行期不适用，那一段按 writeTimeout 计
        std::chrono::milliseconds writeTimeout{std::chrono::seconds(60)}; ///< 响应产出预算：处理器执行与等待可写（发送响应）的最长时长（慢消费者与长处理器防线）

        /// HTTP/2 握手期专项：等对端 ACK 本端 SETTINGS 的最长时长，单位毫秒，从本端发出 SETTINGS 起算
        /// （RFC 9113 §6.5.3 的 SETTINGS_TIMEOUT）。握手期等待与业务空闲是两件事，故单列一项；0 表示不设这项保护
        std::chrono::milliseconds settingsAcknowledgementTimeout{std::chrono::seconds(10)};

        /// WebSocket 心跳专项：本端发出一帧 Ping 后，等多久没收到 Pong 就把那条连接判为已死，单位毫秒；
        /// 0 表示不设这项保护（默认，与其余各项的 0 语义一致）。计时与「收到过字节」无关：对端一直发数据
        /// 却不回 Pong 同样判死（RFC 6455 §5.5.3 要求尽快回 Pong，那是唯一的应用层存活证据）。
        /// 三条通道都吃这一格，但收口的单位不同：h1/h2 走连接的空闲清扫那一拍，收的是整条 TCP 连接
        /// （隧道之外若还有别的流会一起断开——同一个对端不回心跳，那条连接上没有什么还值得留）；
        /// h3 走会话的到期节拍，只收那一条隧道流。两处节拍（250 毫秒与 10 毫秒）就是本项的误差上界
        std::chrono::milliseconds webSocketPongTimeout{0};

        std::size_t maximumRequestsPerConnection{1000}; ///< 单连接最多处理的请求条数，达到后回完当前响应即收口；0 表示不限

        /// 静态文件的映射缓存条数上限：同时保留多少份已建好的映射。命中一次即省掉「打开文件 + 建立映射」
        /// 那约 17 µs 的固定开销。0 表示关闭缓存、退回每请求现建一次；上限只管条数，不管累计字节数。
        /// Windows 上本项一律按 0 处理：挂着活动映射的文件既不能被截断也不能被 rename 覆盖，
        /// 启用会挡掉「写临时文件 + rename」这种常规发布方式（HttpServer 在建静态配置时降级并记一条 INFO）
        std::size_t maximumMappedStaticFiles{64};

        /// 从一条请求的首字节到请求头收齐的总预算；0 表示关闭。
        /// h2 从 HEADERS 帧的前 4 个字节（3 字节长度 + 类型）起算；协商完成后还没有任何 HEADERS 时从连接进入 Open 起算；
        /// h1 的尾段是头部块之后的另一段字段块，另起一份同样的预算。
        /// 正文总时限不在这里：慢速大上传会被误杀，正文由 readTimeout、大小上限与连接限额兜底
        std::chrono::milliseconds requestHeaderTimeout{std::chrono::seconds(30)};

        /**
         * @brief 单连接的请求条数是否已到上限（到量就该收口这条连接）
         * @details 0 表示不限。这条规矩此前由三条通道各自解释一遍，写法还不一致（h1 判「>0 且达到」，
         *          h2 把「不限」写成提前返回，h3 拆成两句），改一处口径就得同时核对三处。
         * @param servedRequestCount 本连接已服务（h3 为已答完）的请求条数
         * @return true 已达上限，本连接不再受理新请求
         */
        [[nodiscard]] constexpr bool reachesPerConnectionRequestCap(const std::size_t servedRequestCount) const noexcept
        {
            return maximumRequestsPerConnection != 0 && servedRequestCount >= maximumRequestsPerConnection;
        }
    };

} // namespace AsynGyanis::Net
