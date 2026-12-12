#include "Net/WebSocket/PerMessageDeflate.h"
#include "Net/WebSocket/WebSocketError.h"

#include <zlib.h>

#include <algorithm>
#include <array>
#include <cstring>

namespace AsynGyanis::Net
{
    namespace
    {
        /// 每条压缩消息末尾的固定四字节空块尾（RFC 7692 §7.2.1）：线上负载不含它，收发两侧各自增删
        constexpr std::array<char, 4> kDeflateTail{'\x00', '\x00', '\xFF', '\xFF'};

        /// 逐块解压时的块大小
        constexpr std::size_t kInflateChunkBytes = 16 * 1024;

        /// 压缩输出缓冲相对输入的余量：同步刷新的空块最多几字节，给 64 足够且不占什么内存
        constexpr std::size_t kDeflateOutputHeadroomBytes = 64;

        /**
         * @brief 本线程复用的压缩流：避免每条消息重建一次 deflate 状态
         *
         * @details 协商里两端都选了 `*_no_context_takeover`（每条消息不延续字典），这恰好等于
         *          `deflateReset` 的语义——把流恢复到「刚 init 完」的状态，产出与「每条消息新建一条流」
         *          逐字节一致，却免去每次 deflateInit2/End 重建约 200KB 内部状态（短消息上那比压缩本身还贵）。
         *          thread_local 让每条事件循环线程各持一份，天然无跨线程共享；出错路径就地 End 并标记关闭，
         *          下一次调用重新 init，绝不在可疑状态上继续复用。
         *          窗口位数是按连接协商出来的，而同一条线程会服务多条连接，所以复用的前提加上
         *          「位数与上次 init 的一致」：不一致就先 End 再按新位数 init，绝不能沿用上一条连接的窗口
         *          压这一条的连接（那等于把本端声明过的上限作废）。
         */
        struct ReusableDeflateStream
        {
            z_stream stream{};      ///< 复用的 deflate 流
            bool     isOpen{false}; ///< 是否已 init 且可复用（false 表示下次调用需重新 init）
            int      windowBits{0}; ///< 本流 init 时用的窗口位数（正数口径，init 时取负）

            ~ReusableDeflateStream()
            {
                // 线程退出时释放长期持有的 deflate 状态
                if (isOpen)
                {
                    ::deflateEnd(&stream);
                }
            }
        };

        /**
         * @brief 本线程复用的解压流与 16KiB 输出块缓冲，理由同 ReusableDeflateStream
         *        （含「位数变了必须重新 init」那一条）
         * @details 逐消息新建 inflate 流要付一次字典与窗口分配，而 permessage-deflate 的消息
         *          是连续来的，复用能把这份开销摊掉。复用的前提是参数不变：对端把 window_bits
         *          或 memLevel 换掉时旧流的状态（尤其是已建立的 32KiB 窗口）与新参数不匹配，
         *          必须重新 init，否则解出来的字节从某一处开始就是错的，且不报错。
         */
        struct ReusableInflateStream
        {
            z_stream    stream{};      ///< 复用的 inflate 流
            std::string chunk;         ///< 逐块解压用的暂存缓冲，容量跨消息保留
            bool        isOpen{false}; ///< 是否已 init 且可复用
            int         windowBits{0}; ///< 本流 init 时用的窗口位数

            ~ReusableInflateStream()
            {
                if (isOpen)
                {
                    ::inflateEnd(&stream);
                }
            }
        };

        /**
         * @brief 取下一个逗号分隔项并前移游标
         * @param text 全部分隔文本
         * @param offset 输入输出：当前游标
         * @return std::string_view 本项（已去首尾空白）
         */
        [[nodiscard]] std::string_view takeNextItem(const std::string_view text, std::size_t &offset)
        {
            const std::size_t commaPosition = text.find(',', offset);
            const std::size_t itemEnd       = commaPosition == std::string_view::npos ? text.size() : commaPosition;
            std::string_view  item          = text.substr(offset, itemEnd - offset);
            offset                          = itemEnd + 1;

            while (!item.empty() && (item.front() == ' ' || item.front() == '\t'))
            {
                item.remove_prefix(1);
            }
            while (!item.empty() && (item.back() == ' ' || item.back() == '\t'))
            {
                item.remove_suffix(1);
            }
            return item;
        }

        /**
         * @brief 取扩展参数列表里的下一项（参数之间以分号分隔，见 RFC 6455 §9.1 的扩展语法）
         * @param text 某个扩展名之后的参数文本
         * @param offset 输入输出：当前游标
         * @return std::string_view 本参数（已去首尾空白）
         */
        [[nodiscard]] std::string_view takeNextParameter(const std::string_view text, std::size_t &offset)
        {
            const std::size_t semicolonPosition = text.find(';', offset);
            const std::size_t parameterEnd      = semicolonPosition == std::string_view::npos ? text.size() : semicolonPosition;
            std::string_view  parameter         = text.substr(offset, parameterEnd - offset);
            offset                              = parameterEnd + 1;

            while (!parameter.empty() && (parameter.front() == ' ' || parameter.front() == '\t'))
            {
                parameter.remove_prefix(1);
            }
            while (!parameter.empty() && (parameter.back() == ' ' || parameter.back() == '\t'))
            {
                parameter.remove_suffix(1);
            }
            return parameter;
        }

        /**
         * @brief token 语义的相等判断（大小写不敏感、长度必须一致）
         * @param actual 收到的 token
         * @param expected 期望的 token（本身已是小写）
         * @return true 相等
         */
        [[nodiscard]] bool tokenEqualsIgnoringCase(const std::string_view actual, const std::string_view expected)
        {
            if (actual.size() != expected.size())
            {
                return false;
            }
            for (std::size_t index = 0; index < expected.size(); ++index)
            {
                const char character = actual[index];
                const char lowered   = (character >= 'A' && character <= 'Z') ? static_cast<char>(character - 'A' + 'a') : character;
                if (lowered != expected[index])
                {
                    return false;
                }
            }
            return true;
        }

        /**
         * @brief 判断一个扩展名是不是 permessage-deflate（token 语义，大小写不敏感）
         * @param extensionName 扩展名
         * @return true 是 permessage-deflate
         */
        [[nodiscard]] bool isPerMessageDeflateName(const std::string_view extensionName)
        {
            return tokenEqualsIgnoringCase(extensionName, kPerMessageDeflateExtensionName);
        }

        /**
         * @brief 去掉参数值外围的双引号（扩展语法允许 quoted-string，见 RFC 6455 §9.1）
         * @param value 等号右侧的原始文本
         * @return std::string_view 去引号后的值；不成对的引号原样交回，交给下一步的数字判定
         */
        [[nodiscard]] std::string_view unquote(const std::string_view value)
        {
            if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
            {
                return value.substr(1, value.size() - 2);
            }
            return value;
        }

        /**
         * @brief 解析窗口位数参数
         *
         * @details 只接受纯十进制且落在 RFC 7692 §7.1.1/§7.1.2 允许的那八档。带符号、带小数、
         *          非数字、越界一律判为「无法履约」：这些形状说明对端要么实现不对、要么在探本端，
         *          按缺省窗口继续开连接会把一条解不开的流发到线上。前导零同样判非法——§7.1.2.1 与
         *          §7.1.2.2 明写取值是「without leading zeroes」的十进制数，「09」这种写法只在
         *          语法上沾边，放行等于把一条对不上规范的表当真。
         * @param rawValue 等号右侧已去引号的文本；空表示参数不带值（是否合法由调用方按参数方向判）
         * @return std::optional<int> 合法位数；非法时为空
         */
        [[nodiscard]] std::optional<int> parseWindowBits(const std::string_view rawValue)
        {
            if (rawValue.empty())
            {
                return std::nullopt;
            }
            // 前导零：多位数以 '0' 开头即非法（「09」「015」）；单个 '0' 走下面的值域判定挡住
            if (rawValue.size() > 1 && rawValue.front() == '0')
            {
                return std::nullopt;
            }
            int value = 0;
            for (const char character: rawValue)
            {
                if (character < '0' || character > '9')
                {
                    return std::nullopt;
                }
                // 位数上限只有两位十进制，累加不会溢出；出现更多位就直接判越界
                value = value * 10 + (character - '0');
                if (value > kWebSocketDefaultWindowBits)
                {
                    return std::nullopt;
                }
            }
            if (value < kWebSocketMinimumWindowBits)
            {
                return std::nullopt;
            }
            return value;
        }
    } // namespace

    PerMessageDeflateNegotiation negotiatePerMessageDeflate(const std::string_view extensionsHeader)
    {
        PerMessageDeflateNegotiation negotiation;

        // 逐项扫描：头里可以并列多个扩展（RFC 6455 §9.1），只认 permessage-deflate 那一个
        std::size_t offset = 0;
        while (offset < extensionsHeader.size())
        {
            std::string_view item = takeNextItem(extensionsHeader, offset);
            if (item.empty())
            {
                continue;
            }

            const std::size_t      semicolonPosition = item.find(';');
            const std::string_view extensionName     = item.substr(0, semicolonPosition);
            if (!isPerMessageDeflateName(extensionName))
            {
                continue;
            }

            // 参数扫描：RFC 7692 §9.1 列出了「服务器必须婉拒这条要约」的几种形态，其中三条落在这里：
            // ① 要约里出现了本扩展没定义的参数名、② 同名参数重复出现、③ 取值不合法。
            // 要约方向只定义了四条（§7.1.1–§7.1.4）：两个窗口位数与两条 no_context_takeover。
            // 婉拒的形态是「101 里不回 Sec-WebSocket-Extensions」，连接照常按明文收发，因此严格化不会
            // 打断真客户端——浏览器与 aioquic 都不发这三类形态。
            int  compressBits    = kWebSocketDefaultWindowBits; // 本端压缩位数：受对端 server_max_window_bits 约束
            int  decompressBits  = kWebSocketDefaultWindowBits; // 本端解压位数：按对端 client_max_window_bits 收小
            bool hasServerWindow = false;                       ///< 对端是否提到了 server_max_window_bits（决定是否要回显）
            bool unusable        = false;                       ///< 遇到必须婉拒的形态：整条扩展不接受
            /// 各参数名在本次要约里出现的次数：同名重复即无从判断对端声明的到底是哪个配置
            int serverWindowOccurrences    = 0;
            int clientWindowOccurrences    = 0;
            int serverNoContextOccurrences = 0;
            int clientNoContextOccurrences = 0;

            std::size_t parameterOffset = semicolonPosition == std::string_view::npos ? item.size() : semicolonPosition + 1;
            while (parameterOffset < item.size() && !unusable)
            {
                const std::string_view parameter      = takeNextParameter(item, parameterOffset);
                const std::size_t      equalsPosition = parameter.find('=');
                const std::string_view parameterName  = parameter.substr(0, equalsPosition);
                const bool             hasValue       = equalsPosition != std::string_view::npos;
                const std::string_view rawValue       = hasValue ? unquote(parameter.substr(equalsPosition + 1)) : std::string_view{};

                const bool isServerWindow            = tokenEqualsIgnoringCase(parameterName, "server_max_window_bits");
                const bool isClientWindow            = tokenEqualsIgnoringCase(parameterName, "client_max_window_bits");
                const bool isServerNoContextTakeover = tokenEqualsIgnoringCase(parameterName, "server_no_context_takeover");
                // ①：不认识的名字不能当「与本端无关、忽略即可」放过——§9.1 把它列在必须婉拒的清单里，
                // 因为本端无从知道对端多出来的那条要求要不要履约
                if (!isServerWindow && !isClientWindow && !isServerNoContextTakeover && !tokenEqualsIgnoringCase(parameterName, "client_no_context_takeover"))
                {
                    unusable = true;
                    break;
                }

                if (isServerWindow)
                {
                    // ②：同名重复时「取最严的那个」是替对端猜，婉拒才是这条给的处置
                    if (++serverWindowOccurrences > 1)
                    {
                        unusable = true;
                        break;
                    }
                    hasServerWindow = true;
                    // §7.1.2.1 要求带 8..15 的值，无值婉拒
                    const std::optional<int> requested = hasValue ? parseWindowBits(rawValue) : std::nullopt;
                    if (!requested.has_value())
                    {
                        unusable = true;
                        break;
                    }
                    compressBits = std::min(compressBits, *requested);
                } else if (isClientWindow)
                {
                    if (++clientWindowOccurrences > 1)
                    {
                        unusable = true;
                        break;
                    }
                    if (hasValue)
                    {
                        const std::optional<int> requested = parseWindowBits(rawValue);
                        if (!requested.has_value())
                        {
                            unusable = true;
                            break;
                        }
                        decompressBits = std::min(decompressBits, *requested);
                    }
                    // 本端不回显这一条：回显一个更低的值等于要求对端改小它的压缩窗口，而那要求
                    // 需要本端的实现来兜住对端不遵守的情形，收益只是内存——留给真有需求的一端
                } else if (isServerNoContextTakeover)
                {
                    // 这两条是布尔参数：带值即取值不合法（③）。识别即可——本端本来就按
                    // 「每条消息重置上下文」实现，而 §7.1.3/§7.1.4 明确允许回应里带它们即使对端没提
                    if (++serverNoContextOccurrences > 1 || hasValue)
                    {
                        unusable = true;
                        break;
                    }
                } else
                {
                    if (++clientNoContextOccurrences > 1 || hasValue)
                    {
                        unusable = true;
                        break;
                    }
                }
            }

            if (unusable)
            {
                // 无法履约就整条扩展不接受：101 里不回 Sec-WebSocket-Extensions，对端按明文收发，
                // 连接照常可用。带着一个对端解不开的窗口把连接开起来才是最坏的一种「看起来成功了」
                return negotiation;
            }

            // 接受并回本端选定的参数：两条 no_context_takeover 都要求「每条消息重置上下文」，
            // 于是收发两侧都不必保存跨消息的 z_stream（本端实现细节里写明这笔取舍）
            negotiation.accepted = true;
            negotiation.window   = PerMessageDeflateWindow{.compressBits = compressBits, .decompressBits = decompressBits};

            std::string responseValue = "permessage-deflate; server_no_context_takeover; client_no_context_takeover";
            if (hasServerWindow)
            {
                // 对端提过这个参数就把它选定的位数回过去（RFC 7692 §7.1.2 的应答形态）：
                // 对端据此分配自己的解压窗口，本端随后确实按这个数压
                responseValue += "; server_max_window_bits=" + std::to_string(compressBits);
            }
            negotiation.responseValue = std::move(responseValue);
            return negotiation;
        }

        return negotiation;
    }

    std::optional<std::string> deflateWebSocketMessage(const std::string_view payload, const int windowBits)
    {
        if (windowBits < kWebSocketMinimumWindowBits || windowBits > kWebSocketDefaultWindowBits)
        {
            return std::nullopt;
        }

        // 复用本线程的 deflate 流：见 ReusableDeflateStream 注释——no_context_takeover 下每条消息独立，
        // deflateReset 即等价于「新建一条流」，却免去约 200KB 内部状态的反复重建
        thread_local ReusableDeflateStream context;
        if (!context.isOpen || context.windowBits != windowBits)
        {
            // 位数与上次 init 的不同：这条线程正在换一条连接服务，窗口必须跟着新连接的协商走
            if (context.isOpen)
            {
                ::deflateEnd(&context.stream);
                context.isOpen = false;
                context.stream = z_stream{};
            }
            // 裸 deflate 的 windowBits 取负值：不带 zlib 头尾，直接产 RFC 1951 字节流
            if (::deflateInit2(&context.stream, kWebSocketDeflateLevel, Z_DEFLATED, -windowBits, 8, Z_DEFAULT_STRATEGY) != Z_OK)
            {
                context.windowBits = 0;
                return std::nullopt;
            }
            context.isOpen     = true;
            context.windowBits = windowBits;
        }

        z_stream &stream = context.stream;
        // 每次使用前复位到「刚 init」的状态；复位失败说明流已不可信，关掉让下次重新 init
        if (::deflateReset(&stream) != Z_OK)
        {
            ::deflateEnd(&stream);
            context.isOpen = false;
            return std::nullopt;
        }

        // 输入只有消息本身：RFC 7692 §7.2.1 的「消息后接四字节尾」不是让调用方手工拼进输入，
        // 而是 Z_SYNC_FLUSH 的既有行为——它总会以空块收尾，其最后四字节正是 00 00 FF FF。
        // 因此这里压完再把输出末尾那四字节去掉，解压侧自行补回，两侧互为逆运算。
        // 若把尾字节当数据喂进去，它会被当成消息内容压进输出，解压后凭空多出四字节
        const std::string_view input = payload;

        // 输出缓冲按「输入 + 余量」给：deflateBound() 给的是 Z_FINISH 一次压完的上界，
        // 而这里用的是 Z_SYNC_FLUSH（尾部要多一个空块），踩在它的边界上会得到「缓冲写满、
        // 尾部没写出来」的结果。数据量本来就不大，直接给足余量比抠上界划算
        std::string output(input.size() + kDeflateOutputHeadroomBytes, '\0');
        stream.next_in   = reinterpret_cast<Bytef *>(const_cast<char *>(input.data()));
        stream.avail_in  = static_cast<uInt>(input.size());
        stream.next_out  = reinterpret_cast<Bytef *>(output.data());
        stream.avail_out = static_cast<uInt>(output.size());

        // Z_SYNC_FLUSH 而不是 Z_FINISH：前者产出的尾部正是可被截掉、也可被解压侧补回的空块，
        // 后者会写终结块，截掉四字节后剩下的字节流解压侧补尾也解不开。
        // 循环到「输入吃光且本轮没写满缓冲」为止：写满就说明还有待写出的字节
        std::size_t producedBytes = 0;
        while (true)
        {
            const int result = ::deflate(&stream, Z_SYNC_FLUSH);
            if (result != Z_OK && result != Z_BUF_ERROR && result != Z_STREAM_END)
            {
                ::deflateEnd(&stream);
                context.isOpen = false;
                return std::nullopt;
            }

            producedBytes = output.size() - stream.avail_out;
            if (stream.avail_in == 0 && stream.avail_out > 0)
            {
                break;
            }
            if (result == Z_BUF_ERROR && stream.avail_out == 0)
            {
                // 缓冲真的不够（理论上有余量就不该发生）：放弃压缩而不是发出半截流
                ::deflateEnd(&stream);
                context.isOpen = false;
                return std::nullopt;
            }
        }
        // 成功路径不再 deflateEnd：把流留给下一条消息 reset 复用（线程退出时由析构释放）

        // 输出必须真的以那四字节收尾：不是的话说明 zlib 行为与预期不符，宁可放弃压缩也不要发出
        // 一段对端解不开的负载；此刻流状态存疑，关掉让下次重新 init
        if (producedBytes < kDeflateTail.size() || std::memcmp(output.data() + producedBytes - kDeflateTail.size(), kDeflateTail.data(), kDeflateTail.size()) != 0)
        {
            ::deflateEnd(&stream);
            context.isOpen = false;
            return std::nullopt;
        }

        output.resize(producedBytes - kDeflateTail.size());
        return output;
    }

    std::optional<std::string> inflateWebSocketMessage(const std::string_view payload, const std::size_t maximumOutputBytes, const int windowBits)
    {
        if (windowBits < kWebSocketMinimumWindowBits || windowBits > kWebSocketDefaultWindowBits)
        {
            return std::nullopt;
        }

        // 与压缩侧对称：复用本线程的 inflate 流与块缓冲，每条消息前 inflateReset；
        // 位数变了同样要重新 init（见 ReusableInflateStream 注释）
        thread_local ReusableInflateStream context;
        if (!context.isOpen || context.windowBits != windowBits)
        {
            if (context.isOpen)
            {
                ::inflateEnd(&context.stream);
                context.isOpen = false;
                context.stream = z_stream{};
            }
            if (::inflateInit2(&context.stream, -windowBits) != Z_OK)
            {
                context.windowBits = 0;
                return std::nullopt;
            }
            context.isOpen     = true;
            context.windowBits = windowBits;
        }

        z_stream &stream = context.stream;
        if (::inflateReset(&stream) != Z_OK)
        {
            ::inflateEnd(&stream);
            context.isOpen = false;
            return std::nullopt;
        }

        std::string input;
        input.reserve(payload.size() + kDeflateTail.size());
        input.append(payload);
        input.append(kDeflateTail.data(), kDeflateTail.size());

        stream.next_in  = reinterpret_cast<Bytef *>(input.data());
        stream.avail_in = static_cast<uInt>(input.size());

        std::string output;
        // 块缓冲容量跨消息保留，省掉每条消息重填 16KiB；resize 到固定块大小供本轮写入
        context.chunk.resize(kInflateChunkBytes);
        std::string &chunk = context.chunk;

        while (true)
        {
            stream.next_out  = reinterpret_cast<Bytef *>(chunk.data());
            stream.avail_out = static_cast<uInt>(chunk.size());

            const int result = ::inflate(&stream, Z_SYNC_FLUSH);
            if (result != Z_OK && result != Z_STREAM_END && result != Z_BUF_ERROR)
            {
                ::inflateEnd(&stream);
                context.isOpen = false;
                return std::nullopt;
            }

            const std::size_t producedBytes = chunk.size() - stream.avail_out;
            // 上限在累加之前判：压缩比可以做到几百倍，先累加再判等于先把内存吃下去
            if (maximumOutputBytes != 0 && output.size() + producedBytes > maximumOutputBytes)
            {
                ::inflateEnd(&stream);
                context.isOpen = false;
                return std::nullopt;
            }
            output.append(chunk.data(), producedBytes);

            // 输入吃完且本轮没能再产出，或已到流末尾：两种情况都没有更多可解的内容
            if (result == Z_STREAM_END || (stream.avail_in == 0 && producedBytes < chunk.size()))
            {
                break;
            }
            if (result == Z_BUF_ERROR && stream.avail_in == 0)
            {
                break;
            }
        }
        // 成功路径不再 inflateEnd：留给下一条消息 reset 复用

        return output;
    }

    namespace
    {
        /**
         * @brief 一侧参数扫描的产出：四个参数的出现情况与取值
         * @details 协商要同时看客户端与服务端两侧的 offer，而每侧都可能缺项、重复或给出非法值。
         *          把「出现过没有」与「值是多少」分开记：缺项时要能回落到默认值，出现过但非法时
         *          要整侧判失败（problem 非空）而不是悄悄回落。返回整份产出而非一对值，是为了让
         *          调用方一次就判完「这一侧的参数规则是否满足」，不必再遍历一遍原始文本。
         */
        struct ScanResult
        {
            bool               foundExtension{false}; ///< 找到了 permessage-deflate 元素
            std::string        problem{};             ///< 非空即这一侧违反 §7.1 的参数规则（未定义名/重复/非法值）
            bool               hasServerNoContext{false};
            bool               hasClientNoContext{false};
            bool               hasServerWindowParameter{false};
            bool               hasClientWindowParameter{false};
            std::optional<int> serverWindowBits{}; ///< 只在带值时填
            std::optional<int> clientWindowBits{}; ///< 只在带值时填
        };

        /**
         * @brief 把两侧的参数扫描结果合成最终结论（RFC 7692 §7.1 的四类客户端失败条件）
         * @details 响应本身的坏形态（第 1-3 类）、响应未提及扩展、以及响应与要约的一致性（第 4 类）
         *          都收在这一处；与扫描器分开是让「两侧对照的那一段判据」独立成段、逐条可对表。
         * @param response 响应侧扫描结果
         * @param offer 要约侧扫描结果（本端自己拼的，坏形态按内部不一致拒）
         * @return WebSocketUpgradeExpected<std::optional<PerMessageDeflateWindow>> 同 acceptPerMessageDeflateResponse 的约定
         */
        WebSocketUpgradeExpected<std::optional<PerMessageDeflateWindow>> reconcilePerMessageDeflateParameters(const ScanResult &response, const ScanResult &offer)
        {
            if (!response.problem.empty())
            {
                return std::unexpected(WebSocketUpgradeError{WebSocketUpgradeErrorKind::DeflateNegotiationRejected,
                                                             "101 应答的 permessage-deflate 无法接受：" + response.problem + "（RFC 7692 §7.1 的客户端失败条件）"});
            }
            if (!response.foundExtension)
            {
                // 响应没回这个扩展：连接按明文继续，这不是失败
                return std::optional<PerMessageDeflateWindow>{};
            }

            if (!offer.problem.empty() || !offer.foundExtension)
            {
                // 要约是本端自己拼的：走到这里说明两张表脱节，按内部不一致拒并点名（不该发生）
                return std::unexpected(WebSocketUpgradeError{WebSocketUpgradeErrorKind::LocalRequestInvalid,
                                                             "本端发出的 permessage-deflate 要约不合规（" + (offer.problem.empty() ? "要约里没有这个扩展" : offer.problem) +
                                                                     "）：本端内部实现不一致"});
            }

            // 第四类失败条件之一：要约要求了 server_no_context_takeover，响应却没承诺。本端解压器按
            // 「每条消息独立」实现（PerMessageDeflateWindow 的窗口参数就是全部跨消息状态），服务端保留
            // 上下文时本端接不住（RFC 7692 §7.1.1：接受带该参数要约的方式就是在响应里带上它）
            if (offer.hasServerNoContext && !response.hasServerNoContext)
            {
                return std::unexpected(WebSocketUpgradeError{WebSocketUpgradeErrorKind::DeflateNegotiationRejected,
                                                             "响应对要约没有回 server_no_context_takeover（RFC 7692 §7.1.1）：服务端不承诺每条消息重置上下文，"
                                                             "而本端解压器无状态、接不住可能跨消息复用上下文的配置，本次握手按失败处理"});
            }

            // §7.1.2.2：要约没带 client_max_window_bits 时响应 MUST NOT 带它——对上了说明对面实现不对
            if (response.hasClientWindowParameter && !offer.hasClientWindowParameter)
            {
                return std::unexpected(WebSocketUpgradeError{WebSocketUpgradeErrorKind::DeflateNegotiationRejected,
                                                             "响应带了 client_max_window_bits 而本端要约里没有这一项（RFC 7692 §7.1.2.2 明写这种响应 MUST NOT 出现）："
                                                             "对端实现有问题，本次握手按失败处理"});
            }

            // §7.1.2.1：要约限了服务端压缩窗口时，响应只能 same or smaller
            if (offer.serverWindowBits.has_value() && response.serverWindowBits.has_value() && *response.serverWindowBits > *offer.serverWindowBits)
            {
                return std::unexpected(WebSocketUpgradeError{WebSocketUpgradeErrorKind::DeflateNegotiationRejected,
                                                             "响应的 server_max_window_bits=" + std::to_string(*response.serverWindowBits) + " 大于本端要约限制的 " +
                                                                     std::to_string(*offer.serverWindowBits) + "（RFC 7692 §7.1.2.1 要求 same or smaller）：本次握手按失败处理"});
            }

            // 窗口各归各位：本端压缩窗口按响应的 client_max_window_bits 收（服务端限制本端）、
            // 本端解压窗口按响应的 server_max_window_bits 开（服务端按它为压缩窗口），缺省都是 15
            return std::optional<PerMessageDeflateWindow>{PerMessageDeflateWindow{.compressBits   = response.clientWindowBits.value_or(kWebSocketDefaultWindowBits),
                                                                                  .decompressBits = response.serverWindowBits.value_or(kWebSocketDefaultWindowBits)}};
        }
        /**
         * @brief 扫描单个 permessage-deflate 元素的参数段并就地判掉前三类失败条件（问题写进 result.problem）
         * @details 从 scanPerMessageDeflateParameters 里拆出：这一段是「单元素四参数」的完整判据，
         *          独立成段才与 §7.1 的条款逐条对得上表。
         * @param item 该元素的原文（名字 + 分号参数段）
         * @param semicolonPosition 名字后第一个分号的位置；npos 表示没有参数段
         * @param isResponse 这一侧是不是响应（响应里的 client_max_window_bits 必须带值）
         * @param result 出参：参数的出现情况与取值；遇到坏形态时写入 problem 并返回
         */
        void scanPerMessageDeflateElementParameters(const std::string_view item, const std::size_t semicolonPosition, const bool isResponse, ScanResult &result)
        {
            int         serverWindowOccurrences    = 0;
            int         clientWindowOccurrences    = 0;
            int         serverNoContextOccurrences = 0;
            int         clientNoContextOccurrences = 0;
            std::size_t parameterOffset            = semicolonPosition == std::string_view::npos ? item.size() : semicolonPosition + 1;
            while (parameterOffset < item.size())
            {
                const std::string_view parameter      = takeNextParameter(item, parameterOffset);
                const std::size_t      equalsPosition = parameter.find('=');
                const std::string_view parameterName  = parameter.substr(0, equalsPosition);
                const bool             hasValue       = equalsPosition != std::string_view::npos;
                const std::string_view rawValue       = hasValue ? unquote(parameter.substr(equalsPosition + 1)) : std::string_view{};

                if (tokenEqualsIgnoringCase(parameterName, "server_no_context_takeover"))
                {
                    result.hasServerNoContext = true;
                    if (++serverNoContextOccurrences > 1 || hasValue)
                    {
                        result.problem = "参数 server_no_context_takeover 重复出现或带了取值（它是布尔参数，不带值）";
                        return;
                    }
                } else if (tokenEqualsIgnoringCase(parameterName, "client_no_context_takeover"))
                {
                    result.hasClientNoContext = true;
                    if (++clientNoContextOccurrences > 1 || hasValue)
                    {
                        result.problem = "参数 client_no_context_takeover 重复出现或带了取值（它是布尔参数，不带值）";
                        return;
                    }
                } else if (tokenEqualsIgnoringCase(parameterName, "server_max_window_bits"))
                {
                    result.hasServerWindowParameter = true;
                    if (++serverWindowOccurrences > 1)
                    {
                        result.problem = "参数 server_max_window_bits 重复出现";
                        return;
                    }
                    // 这一参数两侧都必须带值（RFC 7692 §7.1.2.1：offer 与 response 里都有值）
                    if (!hasValue)
                    {
                        result.problem = "参数 server_max_window_bits 没有带值：它必须是 8..15 的十进制位数";
                        return;
                    }
                    const std::optional<int> bits = parseWindowBits(rawValue);
                    if (!bits.has_value())
                    {
                        result.problem = "参数 server_max_window_bits 的取值「" + std::string(rawValue) + "」不是 8..15 的十进制位数（无前导零）";
                        return;
                    }
                    result.serverWindowBits = *bits;
                } else if (tokenEqualsIgnoringCase(parameterName, "client_max_window_bits"))
                {
                    result.hasClientWindowParameter = true;
                    if (++clientWindowOccurrences > 1)
                    {
                        result.problem = "参数 client_max_window_bits 重复出现";
                        return;
                    }
                    if (hasValue)
                    {
                        const std::optional<int> bits = parseWindowBits(rawValue);
                        if (!bits.has_value())
                        {
                            result.problem = "参数 client_max_window_bits 的取值「" + std::string(rawValue) + "」不是 8..15 的十进制位数（无前导零）";
                            return;
                        }
                        result.clientWindowBits = *bits;
                    } else if (isResponse)
                    {
                        // 响应里这一参数必须带值；无值形态只在要约里合法（§7.1.2.2）
                        result.problem = "响应里的 client_max_window_bits 没有带值：响应形态必须是 8..15 的十进制位数";
                        return;
                    }
                } else
                {
                    // 未定义的参数名不能当「与本端无关」放过（§7.1 的第一类失败条件）
                    result.problem = "permessage-deflate 出现了未定义的参数「" + std::string(parameterName) + "」";
                    return;
                }
            }
        }

    } // namespace

    WebSocketUpgradeExpected<std::optional<PerMessageDeflateWindow>> acceptPerMessageDeflateResponse(const std::string_view responseHeaderValue,
                                                                                                     const std::string_view offerHeaderValue)
    {
        // 两侧共用同一套参数判据：名字集合、重名、取值形态（RFC 7692 §7.1 的前三类失败条件）
        const auto scan = [](const std::string_view headerValue, const bool isResponse) -> ScanResult
        {
            ScanResult  result;
            std::size_t offset = 0;
            while (offset < headerValue.size())
            {
                const std::string_view item = takeNextItem(headerValue, offset);
                if (item.empty())
                {
                    continue;
                }
                const std::size_t      semicolonPosition = item.find(';');
                const std::string_view extensionName     = item.substr(0, semicolonPosition);
                if (!isPerMessageDeflateName(extensionName))
                {
                    continue;
                }
                if (result.foundExtension)
                {
                    // 两段 permessage-deflate 元素：哪一段是真正的意思无从判断，按同名重复拒绝
                    result.problem = "同一份头部里出现了两段 permessage-deflate 元素，无法判断对端真正的意思";
                    return result;
                }
                result.foundExtension = true;

                scanPerMessageDeflateElementParameters(item, semicolonPosition, isResponse, result);
                if (!result.problem.empty())
                {
                    return result;
                }
            }
            return result;
        };

        const ScanResult response = scan(responseHeaderValue, true);
        const ScanResult offer    = scan(offerHeaderValue, false);
        return reconcilePerMessageDeflateParameters(response, offer);
    }
} // namespace AsynGyanis::Net
