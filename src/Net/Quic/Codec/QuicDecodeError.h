/**
 * @file QuicDecodeError.h
 * @brief QUIC 报文解码失败的类别与中文原因，供上层按类别决定怎么回对端
 * @author Gyanis
 * @date 2026-09-19
 * @version 1.0.0
 * @copyright Copyright (c) . All rights reserved.
 *
 * @details 报文来自不可信的对端，解不开是可恢复错误而不是调用方的用法错误，因此走
 *          `std::expected` 的失败分支返回，不抛异常。类别按「怎么回才对端有用」划分，
 *          与 `Http2FrameErrorKind` 同一套判据：文案会改，分类才是契约。
 */

#pragma once

#include "AsynGyanisExport.h"

#include <expected>
#include <string>

namespace AsynGyanis::Net
{
    /**
     * @brief QUIC 报文层解码失败的类别
     *
     * @details 新增类别一律追加在末尾：取值可能被记进日志与指标，中间插入会让既有取值的含义整体位移。
     */
    enum class QuicDecodeErrorKind
    {
        Truncated,            ///< 字段越过报文末尾（含 Length 域声明的长度大于实收字节数）：整包无法解释，按不可解报文丢弃
        Malformed,            ///< 字段值违反 QUIC v1 的硬性规则（长头固定位为 0、连接标识长度超 20 等）：RFC 9000 §17.2/§17.3.1 要求丢弃，上层也可按章节回 PROTOCOL_VIOLATION
        AuthenticationFailed, ///< AEAD 标签校验不过：可能是密钥不合、包号被改或中途被篡改。RFC 9001 §4.1.4 要求整包静默丢弃，不算对端违规
    };

    /**
     * @brief 一次解码失败的完整说明
     *
     * @details kind 给机器看，message 给人看，与 QPACK 侧同构：上层按 kind 决定处置方式，
     *          message 里带实际取值与 RFC 章节，供排查时直接对上规范条文。三类失败的上线后果
     *          刻意不同——Truncated 与 AuthenticationFailed 只丢包（后者按 RFC 9001 §4.1.4 还要
     *          静默丢），Malformed 才可能被上层回 PROTOCOL_VIOLATION。
     * @note 默认类别是 Malformed：裸构造表示「字节本身不成立」，不会把「只是没读全」错报成
     *       对端违规——那会让一次正常的分片到达被当成协议错误处理。
     */
    struct ASYN_NET_API QuicDecodeError
    {
        QuicDecodeErrorKind kind{QuicDecodeErrorKind::Malformed}; ///< 失败类别：上层据此选上线错误码，不去匹配文案
        std::string         message;                              ///< 中文原因，含实际取值与对应的 RFC 章节
    };

    /**
     * @brief QUIC 报文解码的结果形状：成功带 Value，失败侧固定为 QuicDecodeError
     */
    template<typename Value>
    using QuicDecodeExpected = std::expected<Value, QuicDecodeError>;

    using QuicDecodeStatus = std::expected<void, QuicDecodeError>; ///< 只问成不成的解码结果
} // namespace AsynGyanis::Net
