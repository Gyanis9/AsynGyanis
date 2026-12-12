/**
 * @file HttpResponseParser.h
 * @brief 出站 HTTP 响应报文解析器：增量喂字节，把状态行、头部块与三种正文定界方式解成一条响应
 * @author Gyanis
 * @date 2026-09-14
 * @version 1.0.0
 * @copyright Copyright (c) . All rights reserved.
 */
#pragma once

#include "AsynGyanisExport.h"
#include "Net/Http/Message/HttpParserLimits.h"
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
namespace AsynGyanis::Net
{
    /**
     * @brief 一条已解析的响应头部：状态码与原因短语
     *
     * @details 只保留状态行里两个语义位，且都是「原样转述对端」：204 与 304 这类「无正文」的语义不折进来，
     *          去留存哪一份判据由消费方按自己的复用模型决定。状态码用 int 而非枚举，是因为本类要能报出
     *          未登记在案的三位扩展码（RFC 9110 §15），枚举一开就得为「未来码」留一格，反而丢掉原值。
     */
    struct ASYN_NET_API ParsedStatus
    {
        int         statusCode{0};
        std::string reasonPhrase;
    };
    /**
     * @brief 一条响应解析完成后可见的全部事实：状态行、头部、正文与尾部字段
     *
     * @details 打成一个值而不是在解析器上开多个取值口，是为了让调用方只握住一份快照：解析器随后被复用
     *          或析构都不影响已经取走的结果，交给下游（连接复用判定、重试决策）时也不必回指解析器。
     *          代价是这份结构整块持有正文字节，大正文会多一次驻留；想省掉这次复制就先用 takeBody() 把
     *          正文取走，再让 result() 里的 body 留空。
     */
    struct ASYN_NET_API HttpResponseInfo
    {
        int                                              statusCode{0};
        std::string                                      reasonPhrase;
        std::vector<std::pair<std::string, std::string>> headers;
        std::string                                      body;
        /// 正文之后到达的尾部字段（trailers），按到达顺序留着。三条出站通道都填这一格：HTTP/1.1 的
        /// chunked trailer 段、h2 与 h3 的尾部头块。与 headers 分开是有意义的：trailer 在正文之后才到，
        /// 混进头部就让消费方分不清「请求时就定的属性」与「收完正文才知道的结果」
        std::vector<std::pair<std::string, std::string>> trailers;
    };
    /**
     * @brief 出站侧收到 1xx 时该按哪一档处置
     *
     * @details 分档的唯一依据是「这条连接的 HTTP 报文边界还在不在」：101 之后协议已经换成别的，不会再
     *          有一条 HTTP 响应，所以它必须算作本次请求的结局；其余 1xx 只是招呼，连接仍在 HTTP 语义下，
     *          丢掉继续等最终响应。只设两档是刻意的——多一格就等于允许调用方对未登记的 1xx 自行发明处置。
     */
    enum class ASYN_NET_API OutboundInformationalDisposition
    {
        DiscardAndWaitForFinal, ///< 招呼过后继续等最终响应：100 Continue 与 103 Early Hints 这一族
        CompletesResponse       ///< 这一条就是本次请求的收尾响应：101 Switching Protocols（RFC 6455 §4.1）
    };

    /**
     * @brief 把出站侧的 1xx 分成「招呼」与「收尾」两档
     * @details 判据只有一条线上事实：101 之后这条连接的协议就换了，后面不会再有一条 HTTP 响应，
     *          所以它不能按 RFC 9110 §15.2 那套「丢掉再等下一条」处理——那样会把升级读成一次永久挂起。
     * @param statusCode 刚解析出来的状态码
     * @return OutboundInformationalDisposition 该按哪一档处置
     */
    [[nodiscard]] ASYN_NET_API constexpr OutboundInformationalDisposition classifyOutboundInformational(const int statusCode) noexcept
    {
        return statusCode == 101 ? OutboundInformationalDisposition::CompletesResponse : OutboundInformationalDisposition::DiscardAndWaitForFinal;
    }

    /**
     * @brief 自顶向下解析 HTTP 响应报文
     * @details 状态行 → 头部 → 正文。正文定界按 RFC 9112 §6 取信：有 Transfer-Encoding
     *          时按 chunked 解读，只有 Content-Length 时按长度，两者同时出现按非法拒绝
     *          （「挑一个信」正是响应走私的入口）。
     */
    class ASYN_NET_API HttpResponseParser
    {
    public:
        /**
         * @brief 正文默认上限：与服务端请求解析器同一量级（8 MiB）
         * @details 客户端同样需要这道闸：chunked 与「读到连接关闭」两种定界方式下，
         *          正文长度由对端说了算，没有上限就是让对端决定本进程分配多少内存
         */
        static constexpr std::size_t kDefaultMaximumBodySize = HttpParserLimits{}.maximumBodySize;

        /// 头部条数上限：与服务端请求解析器同档，防对端用无限头部把客户端顶爆
        static constexpr std::size_t kDefaultMaximumHeaderCount = HttpParserLimits{}.maximumHeaderCount;

        /// 头部块净字节上限（名 + 值，不含分隔与 CRLF）：与服务端同档
        static constexpr std::size_t kDefaultMaximumHeaderBlockByteCount = HttpParserLimits{}.maximumHeaderBlockLength;

        /**
         * @brief 单行上限（状态行、头部行、分块大小行共用）
         * @details 一行永不含 CRLF 的字节流会让行缓冲无界增长；闸门跟着「缓冲真要增长」那一步下判，
         *          量的是行体（不含 CRLF），与入站解析器同一把尺（见 HttpParser::takeLine 与
         *          HttpHeaderRules.h）。
         */
        static constexpr std::size_t kDefaultMaximumLineByteCount = HttpParserLimits{}.headerLineLengthLimit();

        /**
         * @brief 构造解析器
         * @param maximumBodySize 正文长度上限（字节，chunked 按解码后累计）；0 表示不限
         */
        explicit HttpResponseParser(std::size_t maximumBodySize = kDefaultMaximumBodySize) noexcept;

        /// 解析推进到的阶段
        enum class Stage
        {
            StatusLine, ///< 状态行还没拿到
            Headers,    ///< 正在收头部块
            Body,       ///< 头部收完，正在按定界方式收正文
            Complete,   ///< 一条响应收齐
            Failed,     ///< 报文不合规或正文越出上限，本解析器不再推进
        };

        /// 喂入数据，返回本轮消费的字节数（返回 0 表示需要更多数据）
        std::size_t feed(std::string_view data);
        /**
         * @brief 解析是否已完成（所有期望的正文都收到了）
         * @return 收齐一条完整响应时为 true；进入 Failed 阶段后恒为 false
         */
        [[nodiscard]] bool isComplete() const noexcept
        {
            return m_stage == Stage::Complete;
        }
        /**
         * @brief 当前状态是否为失败
         * @return 报文不合规或正文越出上限时为 true，此后本解析器不再推进
         */
        [[nodiscard]] bool hasFailed() const noexcept
        {
            return m_stage == Stage::Failed;
        }
        /**
         * @brief 取解析结果
         * @return 解析器内部持有的响应快照；只有 isComplete() 为 true 时内容才完整，其余阶段读到的是半成品
         */
        [[nodiscard]] const HttpResponseInfo &result() const noexcept
        {
            return m_result;
        }
        /**
         * @brief 取走已收齐的正文，免去调用方再整块复制一次
         * @details 只在 isComplete() 为 true 时有意义；取走之后 result().body 为空串，
         *          其余字段（状态码、头部、trailer）原样保留。连接复用前解析器会 reset，
         *          因此这里交出的串不会再被本解析器写到。
         * @return std::string 正文；未收齐时为空串
         */
        [[nodiscard]] std::string takeBody() noexcept
        {
            return std::move(m_result.body);
        }
        /// 通知对端已关闭（close-delimited 模式下据此完成解析）
        void endOfStream();

        /**
         * @brief 把 101 这类「本次请求的收尾响应」就地收尾
         * @details 101 之后这条连接的协议已经换了，既没有正文也没有下一条 HTTP 响应；
         *          定界标志必须一起复位，否则残留的 chunked 会把后续读帧的形状带歪。
         */
        void finishAsFinalInformationalResponse() noexcept;

        /**
         * @brief 丢掉一条过渡响应（100/102/103），回到状态行等最终响应
         * @details 招呼带来的头部与定界标志随它一起作废——留着就会把最终响应的正文按错的定界解读。
         */
        void discardInterimInformationalResponse() noexcept;

        /**
         * @brief 头部是否已收齐（状态行与头部完整，正文可以开始逐批交付）
         * @return true `result()` 里的状态码与头部已可信；正文还一条字节都没交出来时也为 true
         * @note 失败态不算「头部收齐」：那份头部本身不可信，调用方不该拿它当响应头用
         */
        [[nodiscard]] bool isHeadComplete() const noexcept
        {
            return m_stage == Stage::Body || m_stage == Stage::Complete;
        }

        /**
         * @brief 把已收到的正文段取走（清空内部缓冲，不动累计计数）
         * @param target 取回的字节（调用方的旧内容被覆盖）
         * @return std::size_t 取回的字节数
         * @details 给「边到边交」的接收口用：正文不必整份攒在本端内存里，交完一段就腾出来，
         *          于是峰值占用是一段的大小而不是整条响应的。上限照旧按累计收到的字节判
         *          （见 `isAccumulatedBodyOverLimit()`），所以取走字节绝不会把上限掏空。
         */
        std::size_t takeBodyBytes(std::string &target);

        /**
         * @brief 当前生效的正文上限（字节）
         * @return std::size_t 上限；0 表示不限
         */
        [[nodiscard]] std::size_t maximumBodySize() const noexcept
        {
            return m_maximumBodySize;
        }

        /**
         * @brief 这次失败是不是「正文越过本端上限」触发的
         * @return true 失败原因是正文长度超过 maximumBodySize()，含对端声明的长度本身就超限
         * @details 调用方据此把「对端发了不合规范的报文」与「本端胃口有限」分成两句话：前者是链路上
         *          出的事，后者是使用方自己设的数，报成同一句会让人去查对端。判的是记下来的事实而不是
         *          「已收字节 > 上限」——Content-Length 那条路在头部阶段就按声明值拒了，一个正文字节
         *          都没收，按字节数判会说「没越界」
         */
        [[nodiscard]] bool isBodyOverLimit() const noexcept
        {
            return m_isBodyLimitHit;
        }

        /**
         * @brief 改正文上限（0 表示不限）
         * @param maximumBodySize 新的正文字节上限
         * @note 建好连接之后由池按自己的配置落这一项：解析器是连接的成员初值（默认档）建的，
         *       而「这台客户端允许收多大的响应」是使用方定的
         */
        void setMaximumBodySize(const std::size_t maximumBodySize) noexcept
        {
            m_maximumBodySize = maximumBodySize;
        }

        /**
         * @brief 标记「接下来解析的是 HEAD 请求的应答」
         * @details RFC 9112 §6.3 第 1 条：对 HEAD 的应答一律在头块之后结束，无论带不带定界头，
         *          正文都为空。解析器本身不知道请求方法，由调用方在喂字节之前告知——不标记的话，
         *          「HEAD 应答不带 Content-Length」会被按「读到连接关闭」处理，客户端只能干等
         *          对端关闭（keep-alive 连接上是等不到结果的）
         */
        void markAsHeadResponse() noexcept
        {
            m_isHeadResponse = true;
        }

        /// 重置解析器状态
        void reset();

    private:
        /// chunked 正文的读取阶段（RFC 9112 §7.1）
        enum class ChunkPhase
        {
            SizeLine,       ///< 块大小行（可带 ;ext 扩展）
            Data,           ///< 当前块的块数据
            DataTerminator, ///< 块数据之后的 CRLF
            Trailer         ///< 0 块之后的 trailer 段，空行收尾
        };

        Stage            m_stage{Stage::StatusLine}; ///< 现在正在解哪一段
        HttpResponseInfo m_result;                   ///< 累积中的解析结果，收齐后才完整
        std::string      m_lineBuffer;               ///< 跨馈送的半行暂存，凑满一行才清
        /// 上一次跨馈送取行把手里的视图交出去了：下一次取行时才能清暂存
        /// （交出去就清会让 std::string 在首字节写 NUL，调用方读到坏内容）
        bool        m_isLineHandedOut{false};
        std::size_t m_headerBlockByteCount{0};                  ///< 已收头部块的净字节数（名 + 值）
        std::size_t m_receivedBodyByteCount{0};                 ///< 累计收到的正文字节数（取走的段也算，上限按它判）
        std::size_t m_expectedBodyBytes{0};                     ///< 还欠多少正文字节（Content-Length 或块边界给的）
        bool        m_isChunked{false};                         ///< 正文按 chunked 分块定界
        bool        m_isCloseDelimited{false};                  ///< 正文靠对端关闭连接定界
        bool        m_isHeadResponse{false};                    ///< 接下来解析的是 HEAD 请求的应答（RFC 9112 §6.3 第 1 条）
        ChunkPhase  m_chunkPhase{ChunkPhase::SizeLine};         ///< chunked 读取当前停在哪一步
        std::size_t m_chunkSize{0};                             ///< 当前块还剩多少字节没收
        std::size_t m_maximumBodySize{kDefaultMaximumBodySize}; ///< 正文上限（0 表示不限）
        bool        m_isBodyLimitHit{false};                    ///< 这次失败是否由正文越界触发（对外的那句话靠它）

        /**
         * @brief 已收正文的字节数是否已越过上限
         * @return true 越界；调用方据此把解析置为失败，并把 m_isBodyLimitHit 记下来
         * @details chunked 与「读到连接关闭」两条路只能边收边判（长度由对端一段一段给），而
         *          Content-Length 那条在头部阶段按声明值判——三条路都记同一个位
         */
        [[nodiscard]] bool isAccumulatedBodyOverLimit() const noexcept
        {
            // 按累计收到的字节判，不按「还留在缓冲里多少」判：接收口可以逐段把字节取走
            // （takeBodyBytes），留着的字节会一直很小，用缓冲大小当上限等于把闸门拆了
            return exceedsBudget(m_receivedBodyByteCount, m_maximumBodySize);
        }
    };
} // namespace AsynGyanis::Net
