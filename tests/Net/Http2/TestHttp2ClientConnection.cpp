// HTTP/2 客户端连接层的端到端用例：对端是自家服务端（已过 h2spec 146/146 那一侧）
#include "Core/Socket/AsyncSocket.h"
#include "Http2TestSupport.h"
#include "HttpTestSupport.h"
#include "Net/Http/Client/HttpOutboundConnectionPool.h"
#include "Net/Http2/Http2ClientConnection.h"
#include "Net/Tcp/TcpClient.h"
#include "Net/Tcp/TcpStream.h"
#include "Platform/IO/FileDescriptor.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <coroutine>
#include <format>
#include <memory>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace AsynGyanis::Net
{
    namespace
    {
        using namespace HttpTestSupport;
        using namespace TestSupport; // 帧包装与头值查找小工具（Http2TestSupport.h）
        using namespace std::chrono_literals;
        constexpr auto kClientWaitTimeout = std::chrono::seconds{10};

        /**
         * @brief 一轮「建连 → 发 N 次同样的请求 → 收尾」的结论
         * @details 三个向量按请求顺序一一对应：失败的那条在 errors 里留中文原因，statusCodes 就留在 0 上，
         *          因而不必再另立「第几条失败」的标记——空串与 0 本身就是位置信息。
         */
        struct ClientRunOutcome
        {
            bool                     isStarted{false}; ///< 前奏与本端 SETTINGS 是否走完（含收到对端 SETTINGS）
            std::vector<int>         statusCodes;      ///< 每次请求的状态码，0 表示没拿到响应
            std::vector<std::string> bodies;           ///< 每次请求的正文
            std::vector<std::string> errors;           ///< 每次请求的中文失败原因（成功时为空串）
        };

        /**
         * @brief 连上一台 h2c 服务端并走完连接前奏
         * @param loop 客户端事件循环
         * @param port 服务端端口
         * @return std::unique_ptr<Http2ClientConnection> 可用的连接；失败为空
         */
        Core::Task<std::unique_ptr<Http2ClientConnection>> openConnection(Core::EventLoop &loop, const std::uint16_t port)
        {
            auto stream = co_await TcpClient::connect(loop, "127.0.0.1", port);
            if (!stream)
            {
                co_return nullptr;
            }
            auto connection =
                    std::make_unique<Http2ClientConnection>(loop, HttpOutboundConnection::forPlain(HttpOutboundEndpointKey{"127.0.0.1", port, false}, std::move(*stream)));
            if (!co_await connection->start(kClientWaitTimeout))
            {
                co_return nullptr;
            }
            co_return connection;
        }

        Core::Task<void> runClientTask(Core::EventLoop &loop, const std::uint16_t port, const std::string &method, const std::string &path, const std::string &body,
                                       const std::size_t requestCount, const std::chrono::milliseconds requestTimeout, ClientRunOutcome &outcome)
        {
            auto connection   = co_await openConnection(loop, port);
            outcome.isStarted = connection != nullptr;
            if (connection != nullptr)
            {
                for (std::size_t index = 0; index < requestCount; ++index)
                {
                    Http2ClientResponse response = co_await connection->request("http", "127.0.0.1:" + std::to_string(port), method, path, {}, body, requestTimeout);
                    outcome.statusCodes.push_back(response.statusCode);
                    outcome.bodies.push_back(std::move(response.body));
                    outcome.errors.push_back(std::move(response.errorMessage));
                }
                co_await connection->shutdown();
            }
            loop.stop();
            co_return;
        }

        ClientRunOutcome runClientRequests(const std::uint16_t port, const std::string &method, const std::string &path, const std::string &body = {},
                                           const std::size_t requestCount = 1, const std::chrono::milliseconds requestTimeout = kClientWaitTimeout)
        {
            Core::EventLoop  loop;
            ClientRunOutcome outcome;
            auto             work = runClientTask(loop, port, method, path, body, requestCount, requestTimeout, outcome);
            if (!work.isReady())
            {
                loop.scheduler().schedule(work.handle());
            }
            loop.run();
            return outcome;
        }

        /// 带 /echo 路由（把请求正文原样回出）的夹具参数
        void registerEchoRoute(Router &router, Core::EventLoop &)
        {
            router.post("/echo",
                        [](HttpRequest &request, HttpResponse &response) -> Core::Task<void>
                        {
                            response.setBody(request.body());
                            co_return;
                        });
        }

        /**
         * @brief 脚本化对端读到的一串帧，以及读过程中出的错
         * @details 解码器由调用方跨次调用持有（见 readPeerFrames），半帧要拼完才能算一条，所以 errorText 记的
         *          是「拼帧失败」而不是「读失败」：读不到字节时直接把手上的帧交回去，由用例去分「对端收口」
         *          与「帧不合规」这两种收场。
         */
        struct PeerFrames
        {
            std::vector<Http2Frame> frames;    ///< 解出来的帧，按到达顺序
            std::string             errorText; ///< 帧层解码失败的原因；空表示一路正常
        };

        /**
         * @brief 从通路上读字节并解帧，攒到 expectedFrameCount 条为止
         * @param stream 对端一侧的通路
         * @param decoder 跨次调用留存的解码器（半帧要靠它拼完）
         * @param expectedFrameCount 至少解出几条帧
         * @return Core::Task<PeerFrames> 攒到的帧；通路收口时可能少于请求条数
         */
        Core::Task<PeerFrames> readPeerFrames(TcpStream &stream, Http2FrameDecoder &decoder, const std::size_t expectedFrameCount)
        {
            PeerFrames batch;
            while (batch.frames.size() < expectedFrameCount && batch.errorText.empty())
            {
                std::array<char, 4096> buffer{};
                const ssize_t          receivedByteCount = co_await stream.read(buffer.data(), buffer.size());
                if (receivedByteCount <= 0)
                {
                    break; // 对端收口或读错：把手上已有的帧交回去，由用例断言
                }
                std::size_t offset = 0;
                while (offset < static_cast<std::size_t>(receivedByteCount))
                {
                    const Http2FrameDecodeStatus status = decoder.parse(buffer.data() + offset, static_cast<std::size_t>(receivedByteCount) - offset);
                    if (status == Http2FrameDecodeStatus::NeedMore)
                    {
                        break;
                    }
                    if (status == Http2FrameDecodeStatus::Error)
                    {
                        batch.errorText = decoder.errorMessage();
                        break;
                    }
                    offset += decoder.consumedByteCount();
                    batch.frames.push_back(decoder.takeFrame());
                }
            }
            co_return batch;
        }

        /// 在收到的帧里按类型找一条（requiresAck 同时判 ACK 位的有无）
        const Http2Frame *findFrame(const std::vector<Http2Frame> &frames, const Http2FrameType type, const bool requiresAck)
        {
            for (const Http2Frame &frame: frames)
            {
                if (frame.header.type == type && ((frame.header.flags & kHttp2FlagAcknowledge) != 0U) == requiresAck)
                {
                    return &frame;
                }
            }
            return nullptr;
        }

        /**
         * @brief 手拼一帧：绕过帧编码器对「未定义类型」的拒绝
         * @details 自家的 encodeHttp2Frame 不接受 §6 之外的类型值（那是写出侧的守门，合理），而对端可以
         *          照 §4.1 送来任意类型字节——要验本端「忽略未知帧」这条 MUST，只能按线上格式自己排字节。
         * @param type 线上类型字节
         * @param flags 标志位
         * @param streamId 流号（R 位须为 0）
         * @param payload 负载
         * @return std::string 9 字节帧头加负载
         */
        std::string rawFrameBytes(const std::uint8_t type, const std::uint8_t flags, const std::uint32_t streamId, const std::string_view payload)
        {
            const std::size_t length = payload.size();
            std::string       bytes;
            bytes.reserve(kHttp2FrameHeaderByteCount + length);
            bytes.push_back(static_cast<char>((length >> 16) & 0xFFU));
            bytes.push_back(static_cast<char>((length >> 8) & 0xFFU));
            bytes.push_back(static_cast<char>(length & 0xFFU));
            bytes.push_back(static_cast<char>(type));
            bytes.push_back(static_cast<char>(flags));
            bytes.push_back(static_cast<char>((streamId >> 24) & 0xFFU));
            bytes.push_back(static_cast<char>((streamId >> 16) & 0xFFU));
            bytes.push_back(static_cast<char>((streamId >> 8) & 0xFFU));
            bytes.push_back(static_cast<char>(streamId & 0xFFU));
            bytes.append(payload);
            return bytes;
        }

        /**
         * @brief 一条按脚本行事的对端：验前奏、发自己的 SETTINGS 与 PING、回一条 200
         * @details 脚本不做任何宽松处理：本端少发一条 ACK、把空正文请求的 END_STREAM 漏掉，这里都会
         *          直接体现在「攒到的帧」上，由用例逐条断言。通路被本端关掉时不报错，只把已攒到的交出。
         * @param paddedResponseHeaderValue 非空时在 200 响应里追加一个该长度的头值，用来把头列表撑过上限
         */
        Core::Task<void> runScriptedPeer(Core::EventLoop &loop, TcpStream peer, PeerFrames &received, std::string &prefaceText,
                                         const std::string_view paddedResponseHeaderValue = {})
        {
            Http2FrameDecoder decoder;
            try
            {
                std::array<char, 24> preface{};
                co_await peer.readExact(preface.data(), preface.size());
                prefaceText.assign(preface.data(), preface.size());

                bool isGreetingSent = false;
                bool isAnswered     = false;
                while (true)
                {
                    PeerFrames batch = co_await readPeerFrames(peer, decoder, 1);
                    for (const Http2Frame &frame: batch.frames)
                    {
                        received.frames.push_back(frame);
                        const bool isSettings = frame.header.type == Http2FrameType::Settings;
                        if (isSettings && (frame.header.flags & kHttp2FlagAcknowledge) == 0U && !isGreetingSent)
                        {
                            // 自己的 SETTINGS 空负载（全按协议默认），外加一条 PING 探本端会不会原样 ACK
                            isGreetingSent             = true;
                            const std::string greeting = makeFrame(Http2FrameType::Settings, 0U, 0U, {}) +
                                                         makeFrame(Http2FrameType::Ping, 0U, 0U, "12345678")
                                                         // 夹一条本端不认识的帧类型：§4.1/§5.5 要求「忽略」而不是
                                                         // 判死，判死的话这条请求就拿不到 200 了。未定义类型只能
                                                         // 手拼——自家的帧编码器会拒绝产出它
                                                         + rawFrameBytes(100U, 0U, 1U, "noise");
                            co_await peer.writeAll(greeting.data(), greeting.size());
                        }
                        if (frame.header.type == Http2FrameType::Headers && !isAnswered)
                        {
                            isAnswered = true;
                            std::vector<HpackHeaderField> responseFields{{":status", "200"}};
                            if (!paddedResponseHeaderValue.empty())
                            {
                                // 解出来的头列表净大小按 RFC 9113 §6.5.2 算：名长 + 值长 + 32
                                responseFields.push_back(HpackHeaderField{"x-padded", std::string(paddedResponseHeaderValue)});
                            }
                            HpackEncoder      peerEncoder;
                            const std::string headerBlock = peerEncoder.encode(responseFields);
                            const std::string responseFrame =
                                    makeFrame(Http2FrameType::Headers, static_cast<std::uint8_t>(kHttp2FlagEndHeaders | kHttp2FlagEndStream), frame.header.streamId, headerBlock);
                            co_await peer.writeAll(responseFrame.data(), responseFrame.size());
                        }
                    }
                    if (!batch.errorText.empty())
                    {
                        received.errorText = std::move(batch.errorText);
                        break;
                    }
                    if (batch.frames.empty())
                    {
                        break; // 通路收口
                    }
                }
            } catch (const std::exception &)
            {
                // 本端中途关掉了通路：脚本就此为止，已攒到的帧照样交给用例
            }
            loop.stop();
            co_return;
        }

        /**
         * @brief 本端走完全程的结论（走「描述符对 + 脚本对端」这一趟）
         * @details 这一趟没有真实服务端，通路两端都攥在用例手里，所以只留状态码与失败原因两位：正文与头部
         *          另由收帧的对端自己看，不在这里重复留一份。
         */
        struct RawPairRunOutcome
        {
            bool        isStarted{false}; ///< 前奏是否走完
            int         statusCode{0};    ///< 响应状态码
            std::string errorMessage;     ///< 失败原因
        };

        /// 在已连好的通路上走完「前奏 → 一条 GET → 礼貌收尾」
        Core::Task<void> runRawPairClient(Core::EventLoop &loop, TcpStream clientSide, RawPairRunOutcome &outcome)
        {
            auto connection   = std::make_unique<Http2ClientConnection>(loop, HttpOutboundConnection::forPlain(HttpOutboundEndpointKey{"peer", 0U, false}, std::move(clientSide)));
            outcome.isStarted = co_await connection->start(kClientWaitTimeout);

            // 前奏没成也要把 request 问一句：它会把连接判死的原话带回来，否则用例只剩「没走通」一个字。
            // 附加头部先落成一份具名的量再交出去：把花括号初始化列表直接写在 co_await 的实参位上，
            // 容器里那件与 CI 同档的 GCC 会在协程帧里当场 internal compiler error（build_special_member_call），
            // 而 MSVC 编得过——这是一条只在 Linux 门禁才暴露的坑，本文件其余用例同样走具名变量
            const std::vector<std::pair<std::string, std::string>> outboundHeaders{{"host", "elsewhere"}, {"x-trace", "keep-me"}};
            Http2ClientResponse                                    response = co_await connection->request("http", "peer", "GET", "/tick", outboundHeaders, {}, kClientWaitTimeout);
            outcome.statusCode                                              = response.statusCode;
            outcome.errorMessage                                            = std::move(response.errorMessage);
            co_await connection->shutdown();
            co_return;
        }

        /// 用指定配置走完「前奏 → 一条 GET → 礼貌收尾」
        Core::Task<void> runRawPairClientWithConfig(Core::EventLoop &loop, TcpStream clientSide, Http2ClientConnection::Config config, RawPairRunOutcome &outcome)
        {
            auto connection =
                    std::make_unique<Http2ClientConnection>(loop, HttpOutboundConnection::forPlain(HttpOutboundEndpointKey{"peer", 0U, false}, std::move(clientSide)), config);
            outcome.isStarted = co_await connection->start(kClientWaitTimeout);

            const std::vector<std::pair<std::string, std::string>> outboundHeaders{{"host", "elsewhere"}, {"x-trace", "keep-me"}};
            Http2ClientResponse                                    response = co_await connection->request("http", "peer", "GET", "/tick", outboundHeaders, {}, kClientWaitTimeout);
            outcome.statusCode                                              = response.statusCode;
            outcome.errorMessage                                            = std::move(response.errorMessage);
            co_await connection->shutdown();
            co_return;
        }

        /**
         * @brief 「一条连接只许开一条流」那趟的结论
         * @details 额度从默认的 2^30 压到 1 才有这个形状（见 runStreamBudgetClient），第一条收齐之后连接应当
         *          自己退场，第二条因此拿不到状态码。isHealthyAfterFirst 记的就是「退场走得干不干净」——
         *          缺了它，第二条被拒这件事分不清是额度闸生效还是连接已经坏了。
         */
        struct StreamBudgetRunOutcome
        {
            bool        isStarted{false};   ///< 前奏是否走完
            int         firstStatusCode{0}; ///< 第一条请求的状态码
            std::string firstErrorMessage;  ///< 第一条失败时的中文原因
            /// 第一条收齐之后连接是否还算健康：额度见顶且没有在途的流时，本端应当自己退场
            bool        isHealthyAfterFirst{true};
            int         secondStatusCode{0}; ///< 第二条请求的状态码（提不出流就该是 0）
            std::string secondErrorMessage;  ///< 第二条被拒时带回来的中文原因
        };

        /**
         * @brief 用「最多开一条流」的配置走完「一条成功 → 连接自己退场 → 第二条被拒」
         * @details 那条额度平时是 2^30（RFC 9113 §5.1.1 给客户端流号的上界：奇数、严格递增、不过
         *          2^31-1），压到 1 才测得到见顶之后的行为。真实场景并不遥远：一条待命连接按一万请求
         *          每秒约 30 小时就用完了流号。
         * @param loop 客户端事件循环
         * @param clientSide 本端一侧的通路
         * @param outcome 就地收集结论
         */
        Core::Task<void> runStreamBudgetClient(Core::EventLoop &loop, TcpStream clientSide, StreamBudgetRunOutcome &outcome)
        {
            Http2ClientConnection::Config config;
            config.maximumOpenedStreamCount = 1U;
            auto connection =
                    std::make_unique<Http2ClientConnection>(loop, HttpOutboundConnection::forPlain(HttpOutboundEndpointKey{"peer", 0U, false}, std::move(clientSide)), config);
            outcome.isStarted = co_await connection->start(kClientWaitTimeout);

            const Http2ClientResponse first = co_await connection->request("http", "peer", "GET", "/tick", {}, {}, kClientWaitTimeout);
            outcome.firstStatusCode         = first.statusCode;
            outcome.firstErrorMessage       = first.errorMessage;
            outcome.isHealthyAfterFirst     = connection->isHealthy();

            const Http2ClientResponse second = co_await connection->request("http", "peer", "GET", "/tick-again", {}, {}, kClientWaitTimeout);
            outcome.secondStatusCode         = second.statusCode;
            outcome.secondErrorMessage       = second.errorMessage;
            co_return;
        }

        /**
         * @brief 「一条在途、额度刚见顶」时提第二条的结论
         * @details 第一条刻意挂在半路（对端只收不答）才测得着闸本身：顺序那趟里第一条已收齐、连接随即退场，
         *          闸拆掉也照样绿。isFirstStillPending 是反证——第二条被拒不该连坐在途的第一条。
         */
        struct BusyBudgetRunOutcome
        {
            bool        isStarted{false};           ///< 前奏是否走完
            std::size_t inFlightWhenRefused{0};     ///< 提第二条那一刻本端在途几条流
            int         secondStatusCode{0};        ///< 第二条的状态码（被拒就该是 0）
            std::string secondErrorMessage;         ///< 第二条被拒的中文原因
            bool        isFirstStillPending{false}; ///< 第二条被拒之后，在途的第一条是否没被连坐
        };

        /**
         * @brief 提起一条请求并把结论写回调用方给的格子
         * @param connection 被测连接
         * @param path 请求路径
         * @param waitTimeout 这条请求的等待上限
         * @param statusCode 输出：状态码
         * @param errorMessage 输出：失败原因
         */
        Core::Task<void> runOneBudgetRequest(Http2ClientConnection &connection, const std::string_view path, const std::chrono::milliseconds waitTimeout, int &statusCode,
                                             std::string &errorMessage)
        {
            const Http2ClientResponse response = co_await connection.request("http", "peer", "GET", path, {}, {}, waitTimeout);
            statusCode                         = response.statusCode;
            errorMessage                       = response.errorMessage;
            co_return;
        }

        /**
         * @brief 额度只有 1 的连接上：第一条挂在半路（对端只收不答），再提第二条
         * @details 这一条测的是闸本身：上面那条顺序用例里第一条已收齐，连接随即自己退场，第二条
         *          是被「连接已不可用」挡下的，闸拆掉也照样绿——所以要制造「到界且仍有流在途」这个
         *          中间态。在途数读的是本端自己的账，不靠睡；第二条刻意给一个短时限，让「闸没拦住」
         *          表现为「等到超时、原因不点名额度」而不是把用例挂死。
         * @param loop 客户端事件循环
         * @param clientSide 本端一侧的通路
         * @param outcome 就地收集结论
         */
        Core::Task<void> runBusyBudgetClient(Core::EventLoop &loop, TcpStream clientSide, BusyBudgetRunOutcome &outcome)
        {
            Http2ClientConnection::Config config;
            config.maximumOpenedStreamCount = 1U;
            auto connection =
                    std::make_unique<Http2ClientConnection>(loop, HttpOutboundConnection::forPlain(HttpOutboundEndpointKey{"peer", 0U, false}, std::move(clientSide)), config);
            outcome.isStarted = co_await connection->start(kClientWaitTimeout);

            int              firstStatus = 0;
            std::string      firstError;
            Core::Task<void> firstWork = runOneBudgetRequest(*connection, "/tick", kClientWaitTimeout, firstStatus, firstError);
            if (!firstWork.isReady())
            {
                loop.scheduler().schedule(firstWork.handle());
            }

            const auto settleDeadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
            while (connection->inFlightStreamCount() == 0U && std::chrono::steady_clock::now() < settleDeadline)
            {
                Core::Timer settleTimer(loop);
                co_await settleTimer.waitFor(std::chrono::milliseconds{1});
            }
            outcome.inFlightWhenRefused = connection->inFlightStreamCount();

            const Http2ClientResponse second = co_await connection->request("http", "peer", "GET", "/tick-again", {}, {}, std::chrono::milliseconds{150});
            outcome.secondStatusCode         = second.statusCode;
            outcome.secondErrorMessage       = second.errorMessage;
            outcome.isFirstStillPending      = connection->inFlightStreamCount() == 1U;

            // 收尾：本端关掉通路，对端的读取循环与本端那条在途的请求都随之收场
            connection->close();
            const auto drainDeadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
            while (connection->inFlightStreamCount() > 0U && std::chrono::steady_clock::now() < drainDeadline)
            {
                Core::Timer drainTimer(loop);
                co_await drainTimer.waitFor(std::chrono::milliseconds{1});
            }
            co_return;
        }

        /**
         * @brief 「头块切片」「尾部头块」「响应收齐之后还来一帧」几趟共用的结论
         * @details 几趟共用一份结构，字段自然比单趟需要的多：headers 与 trailers 分开放，是因为尾部头块要在
         *          正文之后才到；isGuaranteedUnprocessed 认的是 RFC 9113 §8.7 那两种「保证没被处理过」的形状
         *          （REFUSED_STREAM 或 GOAWAY 的 last-stream-id），有它才能把「可以安全重试」与「可能已执行」
         *          分开。
         */
        struct HeaderBlockRunOutcome
        {
            bool                                             isStarted{false};
            bool                                             isOk{false}; ///< 请求交回的结论算不算成功
            int                                              statusCode{0};
            std::string                                      body;
            std::vector<std::pair<std::string, std::string>> headers;     ///< 本端解出的响应头部
            std::vector<std::pair<std::string, std::string>> trailers;    ///< 正文之后的尾部头块字段（与头部分开留）
            std::vector<std::pair<std::string, std::string>> peerHeaders; ///< 对端把切片拼回去后解出的请求字段
            std::string                                      errorMessage;
            /// RFC 9113 §8.7 那两种「保证没被处理过」的形状有没有被认出来（REFUSED_STREAM／GOAWAY 的 last-stream-id）
            bool isGuaranteedUnprocessed{false};
            /// 这条流上有没有收到过对端的任何帧：答过话就不该再重来
            bool isAnyByteReceived{false};
            /// 这一趟跑完之后连接还算不算健康：池据此决定还要不要把新请求派给它
            bool        isHealthyAtEnd{true};
            std::string peerDecodeErrorText;      ///< 对端解帧的报错（越界的单帧会在这里露出来）
            std::size_t headersFrameCount{0};     ///< 对端看到的 HEADERS 帧数
            std::size_t continuationCount{0};     ///< CONTINUATION 帧数
            std::size_t largestFrameByteCount{0}; ///< 对端看到的最长帧负载
        };

        /**
         * @brief 收本端一个大头块、要求切片的对端：解到头块结束就回一句 200
         * @details 对端用自家的帧解码器（默认就按 16384 的上界卡），所以本端不切片会直接被它判错
         */
        Core::Task<void> runFragmentCollectingPeer(TcpStream peer, HeaderBlockRunOutcome &outcome)
        {
            Http2FrameDecoder    decoder;
            std::array<char, 24> preface{};
            static_cast<void>(co_await peer.readExact(preface.data(), preface.size()));
            static_cast<void>(co_await readPeerFrames(peer, decoder, 1)); // 本端的 SETTINGS
            const std::string greeting = makeFrame(Http2FrameType::Settings, 0U, 0U, {});
            co_await peer.writeAll(greeting.data(), greeting.size());

            std::string headBlock;
            bool        isHeadBlockEnded = false;
            while (!isHeadBlockEnded)
            {
                const PeerFrames batch = co_await readPeerFrames(peer, decoder, 1);
                if (!batch.errorText.empty())
                {
                    outcome.peerDecodeErrorText = batch.errorText;
                    co_return;
                }
                for (const Http2Frame &frame: batch.frames)
                {
                    outcome.largestFrameByteCount = std::max(outcome.largestFrameByteCount, frame.payload.size());
                    if (frame.header.type == Http2FrameType::Headers)
                    {
                        ++outcome.headersFrameCount;
                        headBlock += frame.payload;
                    } else if (frame.header.type == Http2FrameType::Continuation)
                    {
                        ++outcome.continuationCount;
                        headBlock += frame.payload;
                    } else
                    {
                        continue;
                    }
                    if ((frame.header.flags & kHttp2FlagEndHeaders) != 0U)
                    {
                        isHeadBlockEnded = true;
                    }
                }
            }

            HpackDecoderLimits headLimits;
            headLimits.maximumHeaderListByteCount = 64U * 1024U; // 显式写死而不靠出厂值：出厂数将来改动不该让这条用例悄悄换语义
            HpackDecoder                  headDecoder{headLimits};
            std::vector<HpackHeaderField> headFields;
            std::string                   headErrorText;
            if (!headDecoder.decode(headBlock, headFields, &headErrorText))
            {
                outcome.peerDecodeErrorText = "拼起来的头块解不开：" + headErrorText;
            } else
            {
                for (const HpackHeaderField &field: headFields)
                {
                    outcome.peerHeaders.emplace_back(field.name, field.value);
                }
            }

            HpackEncoder      peerEncoder;
            const std::string headerBlock = peerEncoder.encode({HpackHeaderField{":status", "200"}});
            const std::string answer      = makeFrame(Http2FrameType::Headers, static_cast<std::uint8_t>(kHttp2FlagEndHeaders | kHttp2FlagEndStream), 1U, headerBlock);
            co_await peer.writeAll(answer.data(), answer.size());
            co_return;
        }

        /// 提一条带大头部字段的 GET，把「切了几片」与「解出来是什么」带回来
        Core::Task<void> runFragmentedHeaderClient(Core::EventLoop &loop, TcpStream clientSide, HeaderBlockRunOutcome &outcome)
        {
            auto connection   = std::make_unique<Http2ClientConnection>(loop, HttpOutboundConnection::forPlain(HttpOutboundEndpointKey{"peer", 0U, false}, std::move(clientSide)));
            outcome.isStarted = co_await connection->start(kClientWaitTimeout);
            // 六个 4 KiB 的字段：合起来越过 16384 的帧上限要切片，单条又都在 HPACK 的头值上限之内
            std::vector<std::pair<std::string, std::string>> extraHeaders;
            for (std::size_t index = 0U; index < 6U; ++index)
            {
                extraHeaders.emplace_back("x-big-" + std::to_string(index), std::string(4U * 1024U, 'k'));
            }
            const Http2ClientResponse response = co_await connection->request("http", "peer", "GET", "/tick", extraHeaders, {}, kClientWaitTimeout);
            outcome.statusCode                 = response.statusCode;
            outcome.body                       = response.body;
            outcome.headers                    = response.headers;

            outcome.trailers     = response.trailers;
            outcome.errorMessage = response.errorMessage;
            loop.stop();
            co_return;
        }

        /**
         * @brief 回「头部 + 正文 + 尾部头块」的对端：尾部不带 :status，只把正文收尾
         * @details 两段头块用同一个编码器实例，动态表才与对端的解码器同步（HPACK 的表是连接状态）
         * @param peer 对端那一头的通路
         */
        Core::Task<void> runTrailingPeer(TcpStream peer)
        {
            Http2FrameDecoder    decoder;
            std::array<char, 24> preface{};
            static_cast<void>(co_await peer.readExact(preface.data(), preface.size()));
            static_cast<void>(co_await readPeerFrames(peer, decoder, 1)); // 本端的 SETTINGS
            const std::string greeting = makeFrame(Http2FrameType::Settings, 0U, 0U, {});
            co_await peer.writeAll(greeting.data(), greeting.size());
            static_cast<void>(co_await readPeerFrames(peer, decoder, 1)); // 本端的 HEADERS

            HpackEncoder      peerEncoder;
            const std::string headBlock    = peerEncoder.encode({HpackHeaderField{":status", "200"}, HpackHeaderField{"content-type", "text/plain"}});
            const std::string trailerBlock = peerEncoder.encode({HpackHeaderField{"x-trace", "done"}});
            const std::string bytes        = makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, headBlock) + makeFrame(Http2FrameType::Data, 0U, 1U, "body") +
                                             makeFrame(Http2FrameType::Headers, static_cast<std::uint8_t>(kHttp2FlagEndHeaders | kHttp2FlagEndStream), 1U, trailerBlock);
            co_await peer.writeAll(bytes.data(), bytes.size());
            static_cast<void>(co_await readPeerFrames(peer, decoder, 1)); // 等本端收口，顺带收掉它的回帧
            co_return;
        }

        /// 提一条普通 GET，把本端交回的状态码、正文与头部带回来
        Core::Task<void> runTrailingClient(Core::EventLoop &loop, TcpStream clientSide, HeaderBlockRunOutcome &outcome)
        {
            auto connection   = std::make_unique<Http2ClientConnection>(loop, HttpOutboundConnection::forPlain(HttpOutboundEndpointKey{"peer", 0U, false}, std::move(clientSide)));
            outcome.isStarted = co_await connection->start(kClientWaitTimeout);
            const Http2ClientResponse response = co_await connection->request("http", "peer", "GET", "/tick", {}, {}, kClientWaitTimeout);
            outcome.statusCode                 = response.statusCode;
            outcome.body                       = response.body;
            outcome.headers                    = response.headers;

            outcome.trailers     = response.trailers;
            outcome.errorMessage = response.errorMessage;
            loop.stop();
            co_return;
        }

        /**
         * @brief 同上，但不叫停循环：收场由「一直读到 GOAWAY」的那一侧负责
         * @details 本端一收口就 stop()，会把还排在读 GOAWAY 的那个对端一起截掉——现场就成了「本端
         *          没交代」，判的是用例自己的收尾顺序而不是被测行为。这类用例的对端一定要读到 GOAWAY
         *          或通路断开才退场，所以循环也由它停。
         * @param loop 本端一侧跑的循环（本协程不叫停它）
         * @param clientSide 本端那一头的通路
         * @param outcome 就地收集结论
         */
        Core::Task<void> runLateFrameClient(Core::EventLoop &loop, TcpStream clientSide, HeaderBlockRunOutcome &outcome, std::string method = "GET")
        {
            auto connection   = std::make_unique<Http2ClientConnection>(loop, HttpOutboundConnection::forPlain(HttpOutboundEndpointKey{"peer", 0U, false}, std::move(clientSide)));
            outcome.isStarted = co_await connection->start(kClientWaitTimeout);
            const Http2ClientResponse response = co_await connection->request("http", "peer", method, "/tick", {}, {}, kClientWaitTimeout);
            outcome.statusCode                 = response.statusCode;
            outcome.body                       = response.body;
            outcome.headers                    = response.headers;

            outcome.trailers                = response.trailers;
            outcome.errorMessage            = response.errorMessage;
            outcome.isGuaranteedUnprocessed = response.isGuaranteedUnprocessed;
            outcome.isAnyByteReceived       = response.isAnyByteReceived;
            outcome.isHealthyAtEnd          = connection->isHealthy();
            co_return;
        }

        /// 用指定配置跑一条请求，把结论带回来
        Core::Task<void> runScriptedClientWithConfig(Core::EventLoop &loop, TcpStream clientSide, Http2ClientConnection::Config config, HeaderBlockRunOutcome &outcome)
        {
            auto connection =
                    std::make_unique<Http2ClientConnection>(loop, HttpOutboundConnection::forPlain(HttpOutboundEndpointKey{"peer", 0U, false}, std::move(clientSide)), config);
            outcome.isStarted                  = co_await connection->start(kClientWaitTimeout);
            const Http2ClientResponse response = co_await connection->request("http", "peer", "GET", "/tick", {}, {}, kClientWaitTimeout);
            outcome.isOk                       = response.isOk();
            outcome.statusCode                 = response.statusCode;
            outcome.body                       = response.body;
            outcome.headers                    = response.headers;
            outcome.trailers                   = response.trailers;
            outcome.errorMessage               = response.errorMessage;
            outcome.isAnyByteReceived          = response.isAnyByteReceived;
            outcome.isHealthyAtEnd             = connection->isHealthy();
            co_return;
        }
        std::string singleSettingFrameBytes(const Http2SettingIdentifier identifier, const std::uint32_t value)
        {
            Http2SettingsPayload payload;
            payload.parameters.push_back(Http2Setting{.identifier = static_cast<std::uint16_t>(identifier), .value = value});
            return encodeHttp2SettingsFrame(payload);
        }

        /**
         * @brief 「请求发出过、对端没答」这一位的结论
         * @details 「发出过」与「收到过」分开记：对端先把请求读完再收口，字节确实上了路却一个字都没答，
         *          两位合起来才判得出这是「可以重试」而不是「根本没发出去」。
         */
        struct SentFlagRunOutcome
        {
            bool isStarted{false};
            bool isAnyByteSent{false};
            bool isAnyByteReceived{false};
            int  statusCode{0};
            bool isOk{false};
        };

        /**
         * @brief 把本端发来的请求整段读掉、却始终不作答，然后收口的对端
         * @details 先读后关是关键：不读就关会把已发出去的字节连着 RST 一起丢掉，那一支应当判成
         *          「没发出去、可以重来」，就测不到「发出去了但没人答」这一位了。
         */
        Core::Task<void> runSilentClosingPeer(TcpStream peer)
        {
            Http2FrameDecoder    decoder;
            std::array<char, 24> preface{};
            static_cast<void>(co_await peer.readExact(preface.data(), preface.size()));
            static_cast<void>(co_await readPeerFrames(peer, decoder, 1)); // 本端的 SETTINGS
            const std::string greeting = makeFrame(Http2FrameType::Settings, 0U, 0U, {});
            co_await peer.writeAll(greeting.data(), greeting.size());
            // 把 HEADERS 与 DATA 读干净（正文只有一条帧），然后一个字都不答就退栈收口
            static_cast<void>(co_await readPeerFrames(peer, decoder, 2));
            co_return;
        }

        /// 提一条带正文的 POST，把两位「发出过 / 收到过」带回来
        Core::Task<void> runSentFlagClient(Core::EventLoop &loop, TcpStream clientSide, SentFlagRunOutcome &outcome)
        {
            auto connection   = std::make_unique<Http2ClientConnection>(loop, HttpOutboundConnection::forPlain(HttpOutboundEndpointKey{"peer", 0U, false}, std::move(clientSide)));
            outcome.isStarted = co_await connection->start(kClientWaitTimeout);
            const Http2ClientResponse response = co_await connection->request("http", "peer", "POST", "/upload", {}, std::string(4U * 1024U, 'y'), kClientWaitTimeout);
            outcome.isAnyByteSent              = response.isAnyByteSent;
            outcome.isAnyByteReceived          = response.isAnyByteReceived;
            outcome.statusCode                 = response.statusCode;
            outcome.isOk                       = response.isOk();
            loop.stop();
            co_return;
        }

        /**
         * @brief 「对端只给了半截响应就收口」的结论
         * @details 状态码与正文都停在 200 与那半截上——解出 200 只说明头块完好，正文有没有等到 END_STREAM
         *          才决定这条流成不成立，所以主判据是 isOk 而不是状态码。
         */
        struct TruncatedRunOutcome
        {
            bool        isStarted{false};
            int         statusCode{0}; ///< 解出来的状态码：它确实是 200，判据不在这里
            std::string body;          ///< 已收到的那半截正文
            std::string errorMessage;  ///< 失败原因；修之前这里是空的
            bool        isOk{false};   ///< isOk() 的返回值——这条用例的主判据
        };

        /**
         * @brief 回一句 200 与一段 DATA 就把通路收口的对端（两边都不给 END_STREAM）
         * @details 收口发生在协程 co_return 时：通路是本协程按值持有的，帧栈一退套接字就关掉
         */
        Core::Task<void> runTruncatingPeer(Core::EventLoop &loop, TcpStream peer)
        {
            Http2FrameDecoder    decoder;
            std::array<char, 24> preface{};
            static_cast<void>(co_await peer.readExact(preface.data(), preface.size()));
            static_cast<void>(co_await readPeerFrames(peer, decoder, 1)); // 本端的 SETTINGS
            const std::string greeting = makeFrame(Http2FrameType::Settings, 0U, 0U, {});
            co_await peer.writeAll(greeting.data(), greeting.size());
            static_cast<void>(co_await readPeerFrames(peer, decoder, 1)); // 本端的 HEADERS

            HpackEncoder      peerEncoder;
            const std::string headerBlock = peerEncoder.encode({HpackHeaderField{":status", "200"}});
            const std::string bytes       = makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, headerBlock) + makeFrame(Http2FrameType::Data, 0U, 1U, "half-body");
            co_await peer.writeAll(bytes.data(), bytes.size());
            // 之后什么都不发：本端要等的 END_STREAM 永远不会来。按住通路不收也不断，让本端自己的
            // 请求时限去掐——比「关掉套接字制造 EOF」稳定：回路上带未读数据收口会变成 RST，
            // 那时连已经送出去的那句 200 都可能一起丢掉，判据就测不到「截断」这件事了
            Core::Timer holdTimer(loop);
            co_await holdTimer.waitFor(std::chrono::milliseconds{600});
            co_return;
        }

        /// 走一趟「半截响应」：本端必须把它判成失败，而不是「200 加一段短正文」
        Core::Task<void> runTruncatedClient(Core::EventLoop &loop, TcpStream clientSide, TruncatedRunOutcome &outcome)
        {
            auto connection   = std::make_unique<Http2ClientConnection>(loop, HttpOutboundConnection::forPlain(HttpOutboundEndpointKey{"peer", 0U, false}, std::move(clientSide)));
            outcome.isStarted = co_await connection->start(kClientWaitTimeout);
            const Http2ClientResponse response = co_await connection->request("http", "peer", "GET", "/tick", {}, {}, std::chrono::milliseconds{200});
            outcome.statusCode                 = response.statusCode;
            outcome.body                       = response.body;
            outcome.errorMessage               = response.errorMessage;
            outcome.isOk                       = response.isOk();
            loop.stop();
            co_return;
        }

        /**
         * @brief 「正文越过本端上限」这一趟的结论
         * @details body 记的是越界之后本端实际留下的字节，isHealthyAfterBreach 记的是连接还能不能被池派新请求：
         *          正文越界是流级错误，不该当作整条连接坏了。
         */
        struct BodyLimitRunOutcome
        {
            bool        isStarted{false};
            int         statusCode{0};              ///< 状态码：它确实是 200，判据不在这里
            bool        isOk{true};                 ///< isOk() 的返回值——这条用例的主判据
            std::string body;                       ///< 本端实际留下的正文字节
            std::string errorMessage;               ///< 失败原因
            bool        isHealthyAfterBreach{true}; ///< 越界之后连接还算不算可用
        };

        /**
         * @brief 回一句 200、再连发若干段正文的对端（用来撞本端的正文上限）
         * @details 分多段发且总量明显越过上限：只发一段大帧会被帧上限钳住，测不出「越过之后还收
         *          不收」。最后一段带 END_STREAM，对端随后正常退场。
         * @param peer 对端一侧的通路
         * @param chunkByteCount 每段正文的字节数
         * @param chunkCount 段数
         */
        Core::Task<void> runFloodedBodyPeer(TcpStream peer, const std::size_t chunkByteCount, const std::size_t chunkCount)
        {
            Http2FrameDecoder    decoder;
            std::array<char, 24> preface{};
            static_cast<void>(co_await peer.readExact(preface.data(), preface.size()));
            static_cast<void>(co_await readPeerFrames(peer, decoder, 1)); // 本端的 SETTINGS
            const std::string greeting = makeFrame(Http2FrameType::Settings, 0U, 0U, {});
            co_await peer.writeAll(greeting.data(), greeting.size());
            static_cast<void>(co_await readPeerFrames(peer, decoder, 1)); // 本端的 HEADERS

            HpackEncoder      peerEncoder;
            const std::string headerBlock = peerEncoder.encode({HpackHeaderField{":status", "200"}});
            std::string       bytes       = makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, headerBlock);
            for (std::size_t index = 0; index < chunkCount; ++index)
            {
                const bool isLast = index + 1 == chunkCount;
                bytes += makeFrame(Http2FrameType::Data, isLast ? kHttp2FlagEndStream : 0U, 1U, std::string(chunkByteCount, 'x'));
            }
            co_await peer.writeAll(bytes.data(), bytes.size());
            co_return;
        }

        /**
         * @brief 用给定的正文上限走一趟「一句 200 + 一段超量的正文」
         * @param loop 客户端事件循环
         * @param clientSide 本端一侧的通路
         * @param maximumBodyBytes 本端的正文上限
         * @param outcome 就地收集结论
         */
        Core::Task<void> runBodyLimitClient(Core::EventLoop &loop, TcpStream clientSide, const std::size_t maximumBodyBytes, BodyLimitRunOutcome &outcome)
        {
            Http2ClientConnection::Config config;
            config.maximumResponseBodyBytes = maximumBodyBytes;
            auto connection =
                    std::make_unique<Http2ClientConnection>(loop, HttpOutboundConnection::forPlain(HttpOutboundEndpointKey{"peer", 0U, false}, std::move(clientSide)), config);
            outcome.isStarted                  = co_await connection->start(kClientWaitTimeout);
            const Http2ClientResponse response = co_await connection->request("http", "peer", "GET", "/tick", {}, {}, kClientWaitTimeout);
            outcome.statusCode                 = response.statusCode;
            outcome.isOk                       = response.isOk();
            outcome.body                       = response.body;
            outcome.errorMessage               = response.errorMessage;
            outcome.isHealthyAfterBreach       = connection->isHealthy();
            co_await connection->shutdown();
            loop.stop();
            co_return;
        }

        /**
         * @brief 「两条大正文同时堵在写上」的结论
         * @details 量的是「两个协程同时堵在同一条通路的写上」那一刻的 isHealthyWhileStalled 与 inFlightWhileStalled，
         *          而 peerDecodeErrorText 用来抓被撕开的字节：两路写入交错写坏了帧边界，就会在对端的解码处露出来。
         */
        struct ContendedWriteRunOutcome
        {
            bool        isStarted{false};
            bool        isHealthyWhileStalled{false}; ///< 两条都堵着、通路还活着时连接是否仍算可用
            std::size_t inFlightWhileStalled{0};      ///< 同一刻在途的流数
            std::size_t finishedRequestCount{0};      ///< 两条是否都收了口
            std::string peerDecodeErrorText;          ///< 对端解帧的报错：被撕开的字节会在这里露出来
        };

        /**
         * @brief 先通告一个大接收窗口、按住一段时间不收字节、之后才开始解帧的对端
         * @details 窗口必须大：协议默认的 65535 发送窗口会让第二条流卡在流控上，压根到不了套接字，
         *          而本条要量的正是「两个协程同时堵在同一条通路的写上」。按住不收，512 KiB 的正文
         *          一定能把套接字缓冲塞满，两边都在等可写。
         */
        Core::Task<void> runSlowDrainingPeer(Core::EventLoop &loop, TcpStream peer, PeerFrames &received, const std::chrono::milliseconds holdTime)
        {
            Http2SettingsPayload window;
            window.parameters.push_back(Http2Setting{.identifier = static_cast<std::uint16_t>(Http2SettingIdentifier::InitialWindowSize), .value = 8U * 1024U * 1024U});
            const std::string greeting = encodeHttp2SettingsFrame(window);
            co_await peer.writeAll(greeting.data(), greeting.size());

            Core::Timer holdTimer(loop);
            co_await holdTimer.waitFor(holdTime);

            Http2FrameDecoder decoder;
            // 解帧之前先把 24 字节前奏吃掉：它不是帧，直接喂给解码器只会报「帧头不合规」
            std::array<char, 24> preface{};
            static_cast<void>(co_await peer.readExact(preface.data(), preface.size()));
            try
            {
                while (true)
                {
                    const PeerFrames batch = co_await readPeerFrames(peer, decoder, 1);
                    for (const Http2Frame &frame: batch.frames)
                    {
                        received.frames.push_back(frame);
                    }
                    if (!batch.errorText.empty())
                    {
                        received.errorText = batch.errorText;
                        break;
                    }
                    if (batch.frames.empty())
                    {
                        break; // 通路收口
                    }
                }
            } catch (const std::exception &)
            {
                // 本端按时限掐掉通路：解到哪儿算哪儿
            }
            co_return;
        }

        /// 提起一条大正文的 POST：正文注定发不完，要看的只有它有没有把连接弄坏
        Core::Task<void> runStalledPost(Http2ClientConnection &connection, const std::string &body, std::size_t &finishedRequestCount)
        {
            static_cast<void>(co_await connection.request("http", "peer", "POST", "/upload", {}, body, std::chrono::milliseconds{400}));
            ++finishedRequestCount;
            co_return;
        }

        /**
         * @brief 给足窗口、之后一个字节都不读的对端
         * @details 上面那条慢读对端要的是「解帧无错」，这一条要的是「写一定堵住在套接字上」：连接窗口
         *          先按 8 MiB 续上（不然两条流各发 64 KiB 就停在流控上，压根到不了套接字缓冲），
         *          之后本端不 read——套接字发送缓冲一满，两边就同时堵在写上。
         */
        Core::Task<void> runNeverReadingPeer(Core::EventLoop &loop, TcpStream peer, const std::chrono::milliseconds holdTime)
        {
            Http2SettingsPayload window;
            window.parameters.push_back(Http2Setting{.identifier = static_cast<std::uint16_t>(Http2SettingIdentifier::InitialWindowSize), .value = 8U * 1024U * 1024U});
            // 连接级 WINDOW_UPDATE 的增量按 32 位大端排：这里是 8 MiB。0 是非法增量（§6.9.1），不能写
            const std::string connectionCredit{static_cast<char>(0x00), static_cast<char>(0x80), static_cast<char>(0x00), static_cast<char>(0x00)};
            const std::string greeting = encodeHttp2SettingsFrame(window) + rawFrameBytes(static_cast<std::uint8_t>(Http2FrameType::WindowUpdate), 0U, 0U, connectionCredit);
            co_await peer.writeAll(greeting.data(), greeting.size());
            Core::Timer holdTimer(loop);
            co_await holdTimer.waitFor(holdTime);
            co_return; // 就此退栈：本端看到的是一句 200 都没有、通路还在但字节发不出去
        }

        /**
         * @brief 两条 512 KiB 正文并发提交，在它们都堵在写上时采样连接状态
         */
        Core::Task<void> runContendedWriteClient(Core::EventLoop &loop, TcpStream clientSide, ContendedWriteRunOutcome &outcome, const std::size_t bodyByteCount)
        {
            auto connection   = std::make_unique<Http2ClientConnection>(loop, HttpOutboundConnection::forPlain(HttpOutboundEndpointKey{"peer", 0U, false}, std::move(clientSide)));
            outcome.isStarted = co_await connection->start(kClientWaitTimeout);
            if (outcome.isStarted)
            {
                const std::string body(bodyByteCount, 'x');
                std::size_t       finishedRequestCount = 0;
                Core::Task<void>  first                = runStalledPost(*connection, body, finishedRequestCount);
                Core::Task<void>  second               = runStalledPost(*connection, body, finishedRequestCount);
                if (!first.isReady())
                {
                    loop.scheduler().schedule(first.handle());
                }
                if (!second.isReady())
                {
                    loop.scheduler().schedule(second.handle());
                }

                // 等两条都真的挂上去了再采样：这是在等本端自己的计数，不是在睡
                const auto settleDeadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
                while (connection->inFlightStreamCount() < 2U && std::chrono::steady_clock::now() < settleDeadline)
                {
                    Core::Timer settleTimer(loop);
                    co_await settleTimer.waitFor(std::chrono::milliseconds{1});
                }
                outcome.inFlightWhileStalled  = connection->inFlightStreamCount();
                outcome.isHealthyWhileStalled = connection->isHealthy();

                const auto drainDeadline = std::chrono::steady_clock::now() + std::chrono::seconds{3};
                while (finishedRequestCount < 2U && std::chrono::steady_clock::now() < drainDeadline)
                {
                    Core::Timer drainTimer(loop);
                    co_await drainTimer.waitFor(std::chrono::milliseconds{1});
                }
                outcome.finishedRequestCount = finishedRequestCount;
            }
            loop.stop();
            co_return;
        }

        /**
         * @brief 开局按脚本回一段字节、之后只等本端收场的对端
         * @details 本端遇到连接级违规时应当按 §6.8 交代一条带错误码的 GOAWAY，而不是无声把通路关掉——
         *          现场只剩「连接没了」对排查没有价值，对端也无从知道自己哪一步踩了线。收场之后本端
         *          可能还会先发自己的请求帧（正文洪泛那条就是这种顺序），所以要一直读到看见 GOAWAY。
         */
        Core::Task<void> runOpeningPeer(Core::EventLoop &loop, TcpStream peer, PeerFrames &received, const std::string openingBytes)
        {
            Http2FrameDecoder decoder;
            try
            {
                std::array<char, 24> preface{};
                co_await peer.readExact(preface.data(), preface.size());
                static_cast<void>(co_await readPeerFrames(peer, decoder, 1)); // 本端的 SETTINGS
                co_await peer.writeAll(openingBytes.data(), openingBytes.size());
                while (findFrame(received.frames, Http2FrameType::GoAway, false) == nullptr)
                {
                    PeerFrames batch = co_await readPeerFrames(peer, decoder, 1);
                    for (const Http2Frame &frame: batch.frames)
                    {
                        received.frames.push_back(frame);
                    }
                    if (!batch.errorText.empty())
                    {
                        received.errorText = std::move(batch.errorText);
                        break;
                    }
                    if (batch.frames.empty())
                    {
                        break; // 通路收口而没等到 GOAWAY：让用例去判这条失败
                    }
                }
            } catch (const std::exception &)
            {
                // 本端中途关掉了通路：已攒到的帧照样交给用例
            }
            loop.stop();
            co_return;
        }

        /**
         * @brief 等本端的请求上路、再按脚本回一段响应的对端
         * @details 与 runOpeningPeer 的分别是「先收一条 HEADERS 再回话」：本端登记在途流与读到响应帧
         *          之间不能留空隙，否则响应落在一条本端还不认识的流上，测的就是「孤儿流」那一支而不是
         *          这里要钉的「收齐之后还来一帧」。回完脚本就一直读到本端收场（GOAWAY 或通路断开），
         *          把看到的帧都交给用例。
         * @param loop 对端一侧跑的循环（收场时叫停它）
         * @param peer 对端那一头的通路
         * @param received 输出：本端发来的帧与解帧报错
         * @param answerBytes 要回的脚本（不含 SETTINGS，那条在前奏里就发出去了）
         */
        Core::Task<void> runAnsweringPeer(Core::EventLoop &loop, TcpStream peer, PeerFrames &received, const std::string answerBytes)
        {
            Http2FrameDecoder decoder;
            try
            {
                std::array<char, 24> preface{};
                co_await peer.readExact(preface.data(), preface.size());
                static_cast<void>(co_await readPeerFrames(peer, decoder, 1)); // 本端的 SETTINGS
                const std::string greeting = makeFrame(Http2FrameType::Settings, 0U, 0U, {});
                co_await peer.writeAll(greeting.data(), greeting.size());
                static_cast<void>(co_await readPeerFrames(peer, decoder, 1)); // 本端的 HEADERS（请求已上路）
                co_await peer.writeAll(answerBytes.data(), answerBytes.size());
                while (findFrame(received.frames, Http2FrameType::GoAway, false) == nullptr)
                {
                    const PeerFrames batch = co_await readPeerFrames(peer, decoder, 1);
                    for (const Http2Frame &frame: batch.frames)
                    {
                        received.frames.push_back(frame);
                    }
                    if (!batch.errorText.empty())
                    {
                        received.errorText = batch.errorText;
                        break;
                    }
                    if (batch.frames.empty())
                    {
                        break; // 通路收口而没等到 GOAWAY：让用例去判这条失败
                    }
                }
            } catch (const std::exception &)
            {
                // 本端中途关掉了通路：已攒到的帧照样交给用例
            }
            loop.stop();
            co_return;
        }

        /**
         * @brief 先收一条自带 END_STREAM 的响应，再在（预期已判死的）连接上提第二条请求取失败原因
         * @details 第一条响应收齐时本端就已经把它交回调用方，连接级的判死原因写不进那份响应；
         *          第二条请求被 isHealthy() 挡在门口，交回来的正是连接最后那句失败原因
         * @param loop 本端一侧的循环
         * @param clientSide 本端那一头的通路
         * @param outcome 输出：第一条响应的状态码与正文、第二条请求带回的失败原因、连接健康位
         */
        Core::Task<void> runClientThenProbeTheConnectionError(Core::EventLoop &loop, TcpStream clientSide, HeaderBlockRunOutcome &outcome)
        {
            auto connection   = std::make_unique<Http2ClientConnection>(loop, HttpOutboundConnection::forPlain(HttpOutboundEndpointKey{"peer", 0U, false}, std::move(clientSide)));
            outcome.isStarted = co_await connection->start(kClientWaitTimeout);
            const Http2ClientResponse response = co_await connection->request("http", "peer", "GET", "/tick", {}, {}, kClientWaitTimeout);
            outcome.statusCode                 = response.statusCode;
            outcome.body                       = response.body;
            // 判死已经发生：这一条被 isHealthy() 挡住，交回的就是连接最后那句原因
            const Http2ClientResponse probe = co_await connection->request("http", "peer", "GET", "/tick", {}, {}, kClientWaitTimeout);
            outcome.errorMessage            = probe.errorMessage;
            outcome.isHealthyAtEnd          = connection->isHealthy();
            co_return;
        }

        /**
         * @brief 一趟「脚本化响应」的结论：本端看到的结果与对端收到的回帧
         * @details 一趟里同时留两边的结论，省得调用方再拼两份返回值；脚本对端与本端跑在同一条循环上，
         *          run() 返回时两边都已收口。
         */
        struct ScriptedResponseRun
        {
            PeerFrames            received; ///< 对端收到的本端回帧
            HeaderBlockRunOutcome outcome;  ///< 本端交回的响应与连接状态
        };

        /**
         * @brief 用一段脚本响应跑一条请求：建一对描述符，起脚本对端与本端，返回两边的结论
         * @param method 请求方法（HEAD 与 GET 的长度规则不同）
         * @param script 对端要回的完整帧序列（不含 SETTINGS，那条由对端先发）
         * @return ScriptedResponseRun 本端结论与对端收到的回帧
         */
        ScriptedResponseRun runScriptedResponse(const std::string &method, const std::string &script)
        {
            Core::EventLoop loop;
            int             clientDescriptor = -1;
            int             peerDescriptor   = -1;
            EXPECT_TRUE(Platform::FileDescriptor::createPair(clientDescriptor, peerDescriptor));

            ScriptedResponseRun run;
            auto                peerWork   = runAnsweringPeer(loop, TcpStream(Core::AsyncSocket(loop, peerDescriptor)), run.received, script);
            auto                clientWork = runLateFrameClient(loop, TcpStream(Core::AsyncSocket(loop, clientDescriptor)), run.outcome, method);
            static_cast<void>(peerWork.handle().resume());
            static_cast<void>(clientWork.handle().resume());
            loop.run();
            return run;
        }

        /**
         * @brief 断言对端收到一枚落在流 1 上、带指定错误码的 RST_STREAM
         * @param received 对端收到的帧
         * @param expectedCode 期望的流错误码
         */
        void expectResetForStreamOne(const PeerFrames &received, const Http2ErrorCode expectedCode)
        {
            const Http2Frame *reset = findFrame(received.frames, Http2FrameType::RstStream, false);
            ASSERT_NE(reset, nullptr) << "本端没有回 RST_STREAM：这条流没有被按流错误结掉";
            EXPECT_EQ(reset->header.streamId, 1U) << "RST_STREAM 落到了别的流上";
            Http2RstStreamPayload resetPayload;
            std::string           resetErrorText;
            ASSERT_TRUE(parseHttp2RstStreamPayload(*reset, resetPayload, &resetErrorText)) << resetErrorText;
            EXPECT_EQ(resetPayload.errorCode, expectedCode) << "流错误码不对，排查会被带去别处";
        }

        /// 本端一侧只走到前奏：start() 的结论就是判据
        Core::Task<void> runBadSettingsClient(Core::EventLoop &loop, TcpStream clientSide, bool &isStarted)
        {
            auto connection = std::make_unique<Http2ClientConnection>(loop, HttpOutboundConnection::forPlain(HttpOutboundEndpointKey{"peer", 0U, false}, std::move(clientSide)));
            isStarted       = co_await connection->start(kClientWaitTimeout);
            co_return;
        }
        /**
         * @brief 两条请求同时在一条连接上跑完之后留下的结论
         * @details bodies 与 errors 按提交顺序放，而不是按完成顺序：对端倒序作答、正文按各自的 :path 回，
         *          判据因此不依赖子协程被调度的先后。
         */
        struct MultiplexRunOutcome
        {
            bool                     isStarted{false};
            std::vector<std::string> bodies; ///< 每条请求的正文，按提交顺序
            std::vector<std::string> errors; ///< 每条请求的失败原因（成功时为空串）
        };

        /**
         * @brief 会合点：等 N 个子协程全部回来，再叫起驱动者
         * @details 最后一个完成的人负责唤醒，且走循环的调度器而不是在子协程的栈上直接恢复——
         *          驱动者一收尾就会销毁存着子协程的容器，那正好是正在跑 arrive() 的那个自己。
         */
        class JoinGate
        {
        public:
            /**
             * @brief 构造会合点
             * @param loop 唤醒投递到哪条循环
             * @param expectedCount 要等几个子协程
             */
            JoinGate(Core::EventLoop &loop, const std::size_t expectedCount) noexcept : m_loop(&loop), m_remaining(expectedCount)
            {
            }

            /// 一个子协程回来了；最后一个负责把驱动者排上调度器
            void arrive() noexcept
            {
                if (--m_remaining != 0U || m_waiter == nullptr)
                {
                    return;
                }
                const std::coroutine_handle<> waiter = std::exchange(m_waiter, nullptr);
                m_loop->scheduler().schedule(waiter);
            }

            /**
             * @brief 已经到齐就不挂
             * @return bool true 表示计数已归零，驱动者不必挂起
             */
            [[nodiscard]] bool await_ready() const noexcept
            {
                return m_remaining == 0U;
            }

            /**
             * @brief 登记驱动协程，等最后一个子协程来叫醒
             * @param waiter 当前协程句柄
             * @return true 恒挂起（构造时 expectedCount>=1，不会到齐后才进来）
             */
            bool await_suspend(const std::coroutine_handle<> waiter) noexcept
            {
                m_waiter = waiter;
                return true;
            }

            /**
             * @brief 被叫醒后没有值可交：这个 awaiter 只负责「等齐」
             * @details 结果是各子协程自己写进调用方格子的，这里空实现；写成有返回值反而会让调用方
             *          误以为会合能带回结果。
             */
            void await_resume() const noexcept
            {
            }

        private:
            Core::EventLoop        *m_loop;      ///< 唤醒投递的目标循环
            std::size_t             m_remaining; ///< 还差几个子协程
            std::coroutine_handle<> m_waiter{};  ///< 挂着等他们的驱动协程
        };

        /**
         * @brief 一条「先把两条请求都收下、再倒序作答」的对端脚本
         * @details 判并发不能靠计时：慢机器上「排队也来得及」的读法会假绿。这里让对端收齐两条
         *          HEADERS 才开始回答，并且按倒序作答（后到的那条先回），每条响应的正文写成
         *          「peer-body-<那条请求的 :path>」：正文按请求各自的身份回，判据就不依赖子协程被
         *          调度的先后，只看每条请求拿回的是不是自己那份。
         * @param peer 对端一侧的通路
         * @param openedRequests 输出：开始作答之前收到的「流号 + :path」，按到达顺序
         */
        Core::Task<void> runMultiplexPeer(TcpStream peer, std::vector<std::pair<std::uint32_t, std::string>> &openedRequests)
        {
            Http2FrameDecoder decoder;
            HpackDecoder      pathDecoder;
            try
            {
                std::array<char, 24> preface{};
                co_await peer.readExact(preface.data(), preface.size());
                static_cast<void>(co_await readPeerFrames(peer, decoder, 1)); // 本端的 SETTINGS
                const std::string greeting = makeFrame(Http2FrameType::Settings, 0U, 0U, {});
                co_await peer.writeAll(greeting.data(), greeting.size());

                while (openedRequests.size() < 2U)
                {
                    PeerFrames batch = co_await readPeerFrames(peer, decoder, 1);
                    for (const Http2Frame &frame: batch.frames)
                    {
                        if (frame.header.type == Http2FrameType::Headers)
                        {
                            std::vector<HpackHeaderField> headerFields;
                            std::string                   decodeErrorText;
                            // 头块照样得解完：本端的编码器在动态表里留着前面几条，跳过就不动了
                            if (pathDecoder.decode(frame.payload, headerFields, &decodeErrorText))
                            {
                                openedRequests.emplace_back(frame.header.streamId, findHeaderValue(headerFields, ":path"));
                            }
                        }
                    }
                    if (!batch.errorText.empty() || batch.frames.empty())
                    {
                        co_return; // 解帧出错或通路收口：把已收到的部分交给用例
                    }
                }

                for (auto iterator = openedRequests.rbegin(); iterator != openedRequests.rend(); ++iterator)
                {
                    const std::uint32_t streamId = iterator->first;
                    HpackEncoder        peerEncoder;
                    const std::string   headerBlock = peerEncoder.encode({HpackHeaderField{":status", "200"}});
                    std::string         answer      = makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, streamId, headerBlock);
                    const std::string   bodyText    = "peer-body-" + iterator->second;
                    answer += makeFrame(Http2FrameType::Data, kHttp2FlagEndStream, streamId, bodyText);
                    co_await peer.writeAll(answer.data(), answer.size());
                }

                // 本端收尾会发一条 GOAWAY；收到或通路断开就结束
                while (true)
                {
                    PeerFrames batch = co_await readPeerFrames(peer, decoder, 1);
                    for (const Http2Frame &frame: batch.frames)
                    {
                        if (frame.header.type == Http2FrameType::GoAway)
                        {
                            co_return;
                        }
                    }
                    if (batch.frames.empty())
                    {
                        co_return;
                    }
                }
            } catch (const std::exception &)
            {
                // 本端收口了通路：脚本就此为止，已收到的部分交给用例
            }
            co_return;
        }

        /// 一条并发请求：结果写进 outcome 的第 index 格，回来就在 gate 上记一笔
        Core::Task<void> runOneMultiplexRequest(Http2ClientConnection &connection, const std::size_t index, MultiplexRunOutcome &outcome, JoinGate &gate)
        {
            Http2ClientResponse response = co_await connection.request("http", "peer", "GET", index == 0U ? "/tick-a" : "/tick-b", {}, {}, kClientWaitTimeout);
            outcome.bodies[index]        = std::move(response.body);
            outcome.errors[index]        = std::move(response.errorMessage);
            gate.arrive();
            co_return;
        }

        /// 走「描述符对 + 多路复用对端」这一趟：两条请求同时在一条连接上
        Core::Task<void> runMultiplexTask(Core::EventLoop &loop, TcpStream clientSide, MultiplexRunOutcome &outcome)
        {
            auto connection   = std::make_unique<Http2ClientConnection>(loop, HttpOutboundConnection::forPlain(HttpOutboundEndpointKey{"peer", 0U, false}, std::move(clientSide)));
            outcome.isStarted = co_await connection->start(kClientWaitTimeout);
            if (outcome.isStarted)
            {
                constexpr std::size_t kRequestCount = 2U;
                outcome.bodies.resize(kRequestCount);
                outcome.errors.resize(kRequestCount);
                JoinGate                      gate(loop, kRequestCount);
                std::vector<Core::Task<void>> children;
                children.reserve(kRequestCount);
                for (std::size_t index = 0; index < kRequestCount; ++index)
                {
                    children.push_back(runOneMultiplexRequest(*connection, index, outcome, gate));
                }
                for (Core::Task<void> &child: children)
                {
                    if (!child.isReady())
                    {
                        loop.scheduler().schedule(child.handle());
                    }
                }
                co_await gate;
                co_await connection->shutdown();
            }
            loop.stop();
            co_return;
        }

        /**
         * @brief 「逐批交付」这一趟的结论（对端是自家服务端）
         * @details 接收口交来的每一批按交付顺序留在 batches 与 isLastFlags 里，returnedBody 应恒为空——挂了接收口
         *          之后正文不再交回请求；末尾两条是同一连接上紧接着那一发普通请求的结论，用来证明收口没把
         *          连接弄坏。
         */
        struct BatchDeliveryRunOutcome
        {
            bool isStarted{false}; ///< 前奏是否走完

            std::vector<std::string> batches;                  ///< 接收口每次拿到的那一批，按交付顺序
            std::vector<bool>        isLastFlags;              ///< 每批上带的「是收尾」标记
            int                      statusCode{0};            ///< 请求交回的状态码
            bool                     isOk{false};              ///< 请求交回的结论算不算成功
            std::string              returnedBody;             ///< 交回的正文字节：挂了接收口就该是空的
            std::string              errorMessage;             ///< 失败原因
            bool                     isHealthyAfterRun{false}; ///< 这一趟跑完连接还算不算可用

            int         followUpStatusCode{0}; ///< 同一条连接上紧接着那条普通请求的状态码
            std::string followUpBody;          ///< 它答回来的正文
        };

        /**
         * @brief 挂上接收口走一条 /echo 请求；交够 stopAfterBatchCount 批就主动收口
         * @details 接收口只在事件循环线程上被叫到，记录直接落进 outcome，因此不需要跨线程同步。
         * @param loop 客户端事件循环
         * @param port 服务端端口
         * @param payload 发上去、再由 /echo 原样答回来的字节
         * @param stopAfterBatchCount 收到这么多批就返回 false；0 表示交完整个流
         * @param outcome 就地收集结论
         */
        Core::Task<void> runBatchDeliveringClient(Core::EventLoop &loop, const std::uint16_t port, const std::string &payload, const std::size_t stopAfterBatchCount,
                                                  BatchDeliveryRunOutcome &outcome)
        {
            auto connection   = co_await openConnection(loop, port);
            outcome.isStarted = connection != nullptr;
            if (connection != nullptr)
            {
                // 接收口会被按值存进这条流的记录里，它引用的这两份对象都得活到请求结束：outcome 由
                // 用例持有并活到 loop.run() 之后，payload 是本协程帧上的形参
                const Http2ResponseBodyReceiver receiver = [&outcome, stopAfterBatchCount](const Http2ClientResponse &, const std::string_view batch,
                                                                                           const bool isLastBatch) -> Core::Task<bool>
                {
                    outcome.batches.emplace_back(batch);
                    outcome.isLastFlags.push_back(isLastBatch);
                    co_return stopAfterBatchCount == 0U || outcome.batches.size() < stopAfterBatchCount;
                };
                const Http2ClientResponse response =
                        co_await connection->request("http", "127.0.0.1:" + std::to_string(port), "POST", "/echo", {}, payload, kClientWaitTimeout, receiver);
                outcome.statusCode        = response.statusCode;
                outcome.isOk              = response.isOk();
                outcome.returnedBody      = std::move(response.body);
                outcome.errorMessage      = std::move(response.errorMessage);
                outcome.isHealthyAfterRun = connection->isHealthy();

                // 再问一条普通的：h2 收口一条流不该牵连别人，这条能答上来才是「连接仍可复用」的证据
                const Http2ClientResponse followUp = co_await connection->request("http", "127.0.0.1:" + std::to_string(port), "GET", "/hello", {}, {}, kClientWaitTimeout);
                outcome.followUpStatusCode         = followUp.statusCode;
                outcome.followUpBody               = std::move(followUp.body);
                if (stopAfterBatchCount == 0U)
                {
                    co_await connection->shutdown();
                }
            }
            loop.stop();
            co_return;
        }

        /**
         * @brief 「接收口收口」这一趟的结论（对端是脚本化的假对端，重点是它看见本端发了哪些帧）
         * @details 帧本身由对端收进 PeerFrames（见 runBatchPeerCapturingFrames），这里只留批数与连接状态：
         *          isHealthyAfterStop 说明半路收口是流级动作，不该把整条连接判死。
         */
        struct ReceiverStopRunOutcome
        {
            bool        isStarted{false};          ///< 前奏是否走完
            std::size_t deliveredBatchCount{0};    ///< 一共交了几批
            int         statusCode{0};             ///< 交回的状态码
            bool        isOk{false};               ///< 交回的结论算不算成功
            std::string returnedBody;              ///< 交回的正文字节
            std::string errorMessage;              ///< 失败原因
            bool        isHealthyAfterStop{false}; ///< 收口之后连接还算不算可用
        };

        /**
         * @brief 回一句 200、连发若干段正文，然后把本端发出的帧全收集起来的对端
         * @details 收集是这条用例的重点：要判的不是「请求成功了」，而是本端在这条流上到底发了哪些帧、
         *          顺序对不对（窗口更新该在 RST 之前，之后一条都不许再有流级的）。
         * @note 正文总量要小到一次 `writeAll` 就能塞进回环缓冲：接收口半路收口会关掉通路，那时还堵在
         *       写上的字节会让这个脚本带着异常退场，后面的帧就一条也收不到了。
         * @param loop 脚本所属的事件循环（脚本负责在收口时把它停下来）
         * @param peer 对端一侧的通路
         * @param received 输出：本端发出的帧，按到达顺序
         * @param chunkByteCount 每段正文的字节数
         * @param chunkCount 段数（最后一段带 END_STREAM）
         */
        Core::Task<void> runBatchPeerCapturingFrames(Core::EventLoop &loop, TcpStream peer, PeerFrames &received, const std::size_t chunkByteCount, const std::size_t chunkCount)
        {
            Http2FrameDecoder    decoder;
            std::array<char, 24> preface{};
            static_cast<void>(co_await peer.readExact(preface.data(), preface.size()));
            static_cast<void>(co_await readPeerFrames(peer, decoder, 1)); // 本端的 SETTINGS
            try
            {
                const std::string greeting = makeFrame(Http2FrameType::Settings, 0U, 0U, {});
                co_await peer.writeAll(greeting.data(), greeting.size());
                const PeerFrames headBatch = co_await readPeerFrames(peer, decoder, 1); // 本端的 HEADERS
                for (const Http2Frame &frame: headBatch.frames)
                {
                    received.frames.push_back(frame);
                }

                HpackEncoder      peerEncoder;
                const std::string headerBlock = peerEncoder.encode({HpackHeaderField{":status", "200"}});
                std::string       bytes       = makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, headerBlock);
                for (std::size_t index = 0; index < chunkCount; ++index)
                {
                    const bool isLast = index + 1 == chunkCount;
                    bytes += makeFrame(Http2FrameType::Data, isLast ? kHttp2FlagEndStream : 0U, 1U, std::string(chunkByteCount, 'x'));
                }
                co_await peer.writeAll(bytes.data(), bytes.size());

                // 答完之后一直读到本端收口：它该发的窗口更新与 RST 都落在这一段里
                while (true)
                {
                    const PeerFrames batch = co_await readPeerFrames(peer, decoder, 1);
                    for (const Http2Frame &frame: batch.frames)
                    {
                        received.frames.push_back(frame);
                    }
                    if (!batch.errorText.empty() || batch.frames.empty())
                    {
                        break; // 通路收口或解不下去了：已攒到的帧照样交给用例
                    }
                }
            } catch (const std::exception &)
            {
                // 本端先把通路关掉了：脚本就此为止
            }
            // 收 loop 的是这条脚本而不是客户端：本端一收口就关掉通路，那之后还堵在套接字里的
            // 最后几帧要留给上面的读取循环排空，否则用例看不见本端最后发出去的动作
            loop.stop();
            co_return;
        }

        /**
         * @brief 在脚本对端上挂接收口，交够 stopAfterBatchCount 批就返回 false 收口
         * @param loop 客户端事件循环
         * @param clientSide 本端一侧的通路
         * @param stopAfterBatchCount 交多少批之后收口
         * @param outcome 就地收集结论
         */
        Core::Task<void> runReceiverStoppingClient(Core::EventLoop &loop, TcpStream clientSide, const std::size_t stopAfterBatchCount, ReceiverStopRunOutcome &outcome)
        {
            auto connection   = std::make_unique<Http2ClientConnection>(loop, HttpOutboundConnection::forPlain(HttpOutboundEndpointKey{"peer", 0U, false}, std::move(clientSide)));
            outcome.isStarted = co_await connection->start(kClientWaitTimeout);

            std::size_t deliveredBatchCount = 0;
            // deliveredBatchCount 是本协程帧上的对象：接收口被复制进流记录之后仍指着它，而这条流
            // 由本协程从头等到尾，因此活到最后一次叫停
            const Http2ResponseBodyReceiver receiver = [&deliveredBatchCount, stopAfterBatchCount](const Http2ClientResponse &, const std::string_view,
                                                                                                   const bool) -> Core::Task<bool>
            {
                ++deliveredBatchCount;
                co_return deliveredBatchCount < stopAfterBatchCount;
            };

            const Http2ClientResponse response = co_await connection->request("http", "peer", "GET", "/tick", {}, {}, kClientWaitTimeout, receiver);
            outcome.deliveredBatchCount        = deliveredBatchCount;
            outcome.statusCode                 = response.statusCode;
            outcome.isOk                       = response.isOk();
            outcome.returnedBody               = std::move(response.body);
            outcome.errorMessage               = std::move(response.errorMessage);
            outcome.isHealthyAfterStop         = connection->isHealthy();
            co_return;
        }

        /**
         * @brief 「收进活链那一步顺手把没人再访问的死链摘掉」这一趟在 h2 侧的结论
         * @details 三个计数卡的是「摘除只在收新链那一步顺手做」：死链关掉而没人再取用时还留在表上，等给另一个
         *          端点收进活链时才被摘掉，且留下的必须就是活的那条——顺序或时机错了，计数会先对不上。
         */
        struct Http2PruneRoundTripOutcome
        {
            bool        isOpened{false};                 ///< 两条链路是否都握上手（前提，缺了后面几条都是空的）
            std::size_t linkCountAfterDeadClosed{0};     ///< 死链关掉而没人再取用时表上的条数：应当还留着
            std::size_t linkCountAfterPruneOnAdopt{0};   ///< 给另一个端点收进一条活链之后表上的条数
            bool        isLiveLinkTheOneRetained{false}; ///< 表上留下的那条是不是活的那条
        };

        /**
         * @brief 在循环线程上走完 h2 侧的死链场景：收一条 → 关掉 → 不再取用 → 给别的端点收一条活链
         * @details 两个键只是「端点身份」的标签（h3 侧那条用例同写法）：两条通路都连到同一个服务端
         *          端口，注册成不同的键才造得出「一台此后不再被访问」的形状。
         * @param loop 客户端事件循环
         * @param port h2c 服务端的端口
         * @param pool 被测的池
         * @param outcome 就地收集结论
         */
        Core::Task<void> runHttp2PruneTask(Core::EventLoop &loop, const std::uint16_t port, HttpOutboundConnectionPool &pool, Http2PruneRoundTripOutcome &outcome)
        {
            const HttpOutboundEndpointKey deadKey{std::string{"127.0.0.1"}, port, false};
            const HttpOutboundEndpointKey liveKey{std::string{"127.0.0.2"}, port, false};

            std::shared_ptr<Http2ClientConnection> dead{std::unique_ptr<Http2ClientConnection>(co_await openConnection(loop, port))};
            std::shared_ptr<Http2ClientConnection> live{std::unique_ptr<Http2ClientConnection>(co_await openConnection(loop, port))};
            outcome.isOpened = dead != nullptr && live != nullptr;
            if (!outcome.isOpened)
            {
                loop.stop();
                co_return;
            }

            pool.adoptHttp2(deadKey, dead);
            dead->close(); // 关掉而不再取用：健康位随之转假，而没人再来这一格按它
            outcome.linkCountAfterDeadClosed = pool.idleHttp2LinkCount();

            pool.adoptHttp2(liveKey, live); // 收链那一步会扫一遍全表
            outcome.linkCountAfterPruneOnAdopt = pool.idleHttp2LinkCount();
            outcome.isLiveLinkTheOneRetained   = (pool.acquireHttp2(liveKey) == live);

            pool.closeAll();
            loop.stop();
            co_return;
        }

    } // namespace

    /**
     * @brief 钉住：客户端连接层能走完 h2c 前奏并拿到一条完整的 200 响应
     * @details 对端是自家服务端。这一条同时验了两件事：本端发出的前奏与 SETTINGS 被对端接受（对端
     *          若判成协议错误就会回 GOAWAY/RST，这里拿不到响应），以及本端能把 HEADERS 里的 :status
     *          与普通字段解出来。
     */
    TEST(Http2ClientConnection, GetsResponseOverCleartextHttp2)
    {
        RunningHttpServerFixture fixture(HttpServerLimits{}, std::chrono::milliseconds{100}, SlowRouteOptions{}, RouteRegistrar{}, HttpParserLimits{},
                                         [](TestHttpServer &server) { static_cast<void>(server.setHttp2CleartextEnabled(true)); });
        ASSERT_TRUE(fixture.awaitRunning(kClientWaitTimeout)) << "服务端未在时限内进入接受循环";

        const ClientRunOutcome outcome = runClientRequests(fixture.listeningPort(), "GET", "/hello");
        EXPECT_TRUE(outcome.isStarted) << "连接前奏没走完";
        ASSERT_EQ(outcome.statusCodes.size(), 1U);
        EXPECT_TRUE(outcome.errors[0].empty()) << "失败原因：" << outcome.errors.at(0);
        EXPECT_EQ(outcome.statusCodes[0], 200);
        EXPECT_NE(outcome.bodies[0].find("served-hello"), std::string::npos) << "正文：" << outcome.bodies[0];
    }

    /**
     * @brief 钉住：同一条连接上的第二个头块仍与对端解码器同步（HPACK 动态表）
     * @details 第一个头块把伪头与普通头带增量索引塞进了两边的表，第二个头块因此可以按索引引用。
     *          本端编码器与解码器的表只要有一侧修剪不一致，对端就解不开、这条请求拿不到 200。
     */
    TEST(Http2ClientConnection, KeepsHeaderCompressionInSyncAcrossRequests)
    {
        RunningHttpServerFixture fixture(HttpServerLimits{}, std::chrono::milliseconds{100}, SlowRouteOptions{}, RouteRegistrar{}, HttpParserLimits{},
                                         [](TestHttpServer &server) { static_cast<void>(server.setHttp2CleartextEnabled(true)); });
        ASSERT_TRUE(fixture.awaitRunning(kClientWaitTimeout)) << "服务端未在时限内进入接受循环";

        const ClientRunOutcome outcome = runClientRequests(fixture.listeningPort(), "GET", "/hello", {}, 3);
        EXPECT_TRUE(outcome.isStarted);
        ASSERT_EQ(outcome.statusCodes.size(), 3U);
        for (std::size_t index = 0; index < outcome.statusCodes.size(); ++index)
        {
            EXPECT_EQ(outcome.statusCodes[index], 200) << "第 " << index + 1 << " 条失败：" << outcome.errors[index];
            EXPECT_NE(outcome.bodies[index].find("served-hello"), std::string::npos) << "第 " << index + 1 << " 条正文";
        }
    }

    /**
     * @brief 钉住流控：正文越过对端窗口时必须等 WINDOW_UPDATE 续发，收的一方要按时归还窗口
     * @details 200 KiB 远大于协议默认的 65535 窗口，两头都要动起来才走得完：本端发正文时按窗口切片
     *          并等增量，收响应时按已消费字节回 WINDOW_UPDATE。少任何一边都是死等，用例表现为超时。
     */
    TEST(Http2ClientConnection, ExchangesBodyLargerThanTheFlowControlWindow)
    {
        RunningHttpServerFixture fixture(
                HttpServerLimits{}, std::chrono::milliseconds{100}, SlowRouteOptions{}, [](Router &router, Core::EventLoop &loop) { registerEchoRoute(router, loop); },
                HttpParserLimits{}, [](TestHttpServer &server) { static_cast<void>(server.setHttp2CleartextEnabled(true)); });
        ASSERT_TRUE(fixture.awaitRunning(kClientWaitTimeout)) << "服务端未在时限内进入接受循环";

        const std::string      payload(200U * 1024U, 'x');
        const ClientRunOutcome outcome = runClientRequests(fixture.listeningPort(), "POST", "/echo", payload);
        EXPECT_TRUE(outcome.isStarted);
        ASSERT_EQ(outcome.statusCodes.size(), 1U);
        EXPECT_EQ(outcome.statusCodes[0], 200) << "失败原因：" << outcome.errors[0];
        EXPECT_EQ(outcome.bodies[0].size(), payload.size()) << "回显正文长度不符（流控或分帧漏了字节）";
        EXPECT_EQ(outcome.bodies[0], payload);
    }

    /**
     * @brief 带 padding 的 DATA 帧按整段负载归还流控窗口
     * @details RFC 9113 §6.9.1：「The entire DATA frame payload is included in flow control, including
     *          the Pad Length and Padding fields if present」。帧层交出的净负载已经剥掉 padding，只
     *          剩业务正文；窗口却要按帧头声明的 payloadLength 归还，否则每收一帧带 padding 的 DATA，
     *          本端就少还一截额度，对端的发送窗口会在一笔早已还清的账上先耗尽
     * @note 证伪：把归还量换回 payload.data.size()，两条 WINDOW_UPDATE 的增量都会是 4 而不是 9
     */
    TEST(Http2ClientConnection, CreditsTheWholePaddedDataPayloadAgainstFlowControl)
    {
        constexpr std::size_t   kBodyByteCount           = 4U;
        constexpr std::size_t   kPaddingByteCount        = 4U;
        constexpr std::uint32_t kExpectedCreditByteCount = static_cast<std::uint32_t>(1U + kBodyByteCount + kPaddingByteCount); // Pad Length 自己也算

        HpackEncoder      peerEncoder;
        const std::string headerBlock = peerEncoder.encode({HpackHeaderField{":status", "200"}});
        // 线上负载 = 1 字节 Pad Length + 正文 + 填充；帧层剥掉首尾之后只剩正文
        std::string paddedPayload(1U, static_cast<char>(kPaddingByteCount));
        paddedPayload.append(kBodyByteCount, 'b');
        paddedPayload.append(kPaddingByteCount, '\0');
        const std::string script = makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, headerBlock) +
                                   makeFrame(Http2FrameType::Data, static_cast<std::uint8_t>(kHttp2FlagPadded | kHttp2FlagEndStream), 1U, paddedPayload);

        Core::EventLoop loop;
        int             clientDescriptor = -1;
        int             peerDescriptor   = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(clientDescriptor, peerDescriptor));

        PeerFrames            received;
        HeaderBlockRunOutcome outcome;
        auto                  peerWork   = runAnsweringPeer(loop, TcpStream(Core::AsyncSocket(loop, peerDescriptor)), received, script);
        auto                  clientWork = runLateFrameClient(loop, TcpStream(Core::AsyncSocket(loop, clientDescriptor)), outcome);
        static_cast<void>(peerWork.handle().resume());
        static_cast<void>(clientWork.handle().resume());
        loop.run();

        ASSERT_TRUE(outcome.isStarted) << "前奏没走完，请求根本没上路";
        ASSERT_EQ(outcome.statusCode, 200) << "失败原因：" << outcome.errorMessage;
        EXPECT_EQ(outcome.body, std::string(kBodyByteCount, 'b')) << "padding 混进了交给调用方的正文：" << outcome.body;

        std::size_t creditedStreamByteCount     = 0;
        std::size_t creditedConnectionByteCount = 0;
        for (const Http2Frame &frame: received.frames)
        {
            if (frame.header.type != Http2FrameType::WindowUpdate)
            {
                continue;
            }
            Http2WindowUpdatePayload windowUpdatePayload;
            std::string              errorText;
            ASSERT_TRUE(parseHttp2WindowUpdatePayload(frame, windowUpdatePayload, &errorText)) << errorText;
            if (frame.header.streamId == 1U)
            {
                creditedStreamByteCount += windowUpdatePayload.windowSizeIncrement;
            } else if (frame.header.streamId == 0U)
            {
                creditedConnectionByteCount += windowUpdatePayload.windowSizeIncrement;
            }
        }
        EXPECT_EQ(creditedStreamByteCount, kExpectedCreditByteCount) << "流级窗口只还了净负载那份，padding 漏账";
        EXPECT_EQ(creditedConnectionByteCount, kExpectedCreditByteCount) << "连接级窗口只还了净负载那份，padding 漏账";
        EXPECT_TRUE(outcome.errorMessage.empty()) << outcome.errorMessage;
    }

    /**
     * @brief 钉住：路由没命中的 404 也要被解成状态码，而不是当成失败
     * @details 状态码来自 :status 伪头；把它丢掉或与普通字段混在一起，调用方就分不清「拿到了响应」与
     *          「连接坏了」这两件事。
     */
    TEST(Http2ClientConnection, ReportsStatusForRouteMisses)
    {
        RunningHttpServerFixture fixture(HttpServerLimits{}, std::chrono::milliseconds{100}, SlowRouteOptions{}, RouteRegistrar{}, HttpParserLimits{},
                                         [](TestHttpServer &server) { static_cast<void>(server.setHttp2CleartextEnabled(true)); });
        ASSERT_TRUE(fixture.awaitRunning(kClientWaitTimeout)) << "服务端未在时限内进入接受循环";

        const ClientRunOutcome outcome = runClientRequests(fixture.listeningPort(), "GET", "/no-such-route");
        EXPECT_TRUE(outcome.isStarted);
        ASSERT_EQ(outcome.statusCodes.size(), 1U);
        EXPECT_EQ(outcome.statusCodes[0], 404) << "失败原因：" << outcome.errors[0];
        EXPECT_TRUE(outcome.errors[0].empty()) << "拿到响应就不该再报失败原因：" << outcome.errors[0];
    }

    /**
     * @brief 钉住请求级时限：对端迟迟不响应时到点就掐断，调用方不会被永远挂住
     * @details 收发协程挂在套接字的等待器上，而等待器没有取消接口——时限只能靠「关掉通路」让它醒来。
     *          这条通路一旦抛异常，异常必须在本层折成失败：穿过协程帧会让调用方的 co_await 再也回不来，
     *          用例表现就不是失败而是挂死（本条正是那处的回归判据）。
     */
    TEST(Http2ClientConnection, CutOffByRequestDeadlineAgainstSlowServer)
    {
        constexpr auto kSlowRouteTime  = std::chrono::milliseconds{900};
        constexpr auto kRequestTimeout = std::chrono::milliseconds{150};

        SlowRouteOptions slowRoute;
        slowRoute.processingTime = kSlowRouteTime;
        RunningHttpServerFixture fixture(HttpServerLimits{}, std::chrono::milliseconds{100}, slowRoute, RouteRegistrar{}, HttpParserLimits{},
                                         [](TestHttpServer &server) { static_cast<void>(server.setHttp2CleartextEnabled(true)); });
        ASSERT_TRUE(fixture.awaitRunning(kClientWaitTimeout)) << "服务端未在时限内进入接受循环";

        const auto             startTime     = std::chrono::steady_clock::now();
        const ClientRunOutcome outcome       = runClientRequests(fixture.listeningPort(), "GET", "/slow", {}, 1, kRequestTimeout);
        const auto             elapsedMillis = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - startTime);

        EXPECT_TRUE(outcome.isStarted) << "前奏都没走完就测不出请求级时限";
        ASSERT_EQ(outcome.statusCodes.size(), 1U);
        EXPECT_EQ(outcome.statusCodes[0], 0) << "超时不该给出一个看起来像成功的状态码";
        EXPECT_FALSE(outcome.errors[0].empty()) << "超时必须把原因带回给调用方";
        EXPECT_LT(elapsedMillis, kSlowRouteTime) << "一直等到了服务端写完响应（" << elapsedMillis.count() << " 毫秒）：时限没有生效";

        // 收尾前让那条慢路由自己跑完：夹具销毁会先让循环停手，不该把一条要靠定时器才结束的在途请求留到那之后
        std::this_thread::sleep_for(kSlowRouteTime);
    }

    /**
     * @brief 钉住取消一条 h2 流不会连累同连接上的另一条，也不会把连接判死
     * @details 取消要落在流级：RST_STREAM(CANCEL) 结掉这一条，连接仍能服务兄弟流。
     *          单条请求的取消若只能关整条连接，多路复用就失去了意义。
     */
    TEST(Http2ClientConnection, CancelOneStreamWithoutHarmingSibling)
    {
        constexpr auto   kSlowRouteTime = std::chrono::milliseconds{900};
        SlowRouteOptions slowRoute;
        slowRoute.processingTime = kSlowRouteTime;
        RunningHttpServerFixture fixture(HttpServerLimits{}, std::chrono::milliseconds{100}, slowRoute, RouteRegistrar{}, HttpParserLimits{},
                                         [](TestHttpServer &server) { static_cast<void>(server.setHttp2CleartextEnabled(true)); });
        ASSERT_TRUE(fixture.awaitRunning(kClientWaitTimeout)) << "服务端未在时限内进入接受循环";

        Core::EventLoop           loop;
        std::stop_source          source;
        Http2ClientResponse       cancelledResponse;
        Http2ClientResponse       siblingResponse;
        bool                      isHealthyAfter = false;
        std::chrono::milliseconds cancelElapsed{0};
        auto                      drive = [&]() -> Core::Task<void>
        {
            std::unique_ptr<Http2ClientConnection> connection = co_await openConnection(loop, fixture.listeningPort());
            if (connection == nullptr)
            {
                loop.stop();
                co_return;
            }
            const std::string               authority     = "127.0.0.1:" + std::to_string(fixture.listeningPort());
            Core::Task<Http2ClientResponse> cancelledTask = connection->request("http", authority, "GET", "/slow", {}, {}, std::chrono::seconds{3}, {}, source.get_token());
            Core::Task<Http2ClientResponse> siblingTask   = connection->request("http", authority, "GET", "/hello", {}, {}, std::chrono::seconds{3});
            loop.scheduler().schedule(cancelledTask.handle());
            loop.scheduler().schedule(siblingTask.handle());

            Core::Timer cancelTimer(loop);
            auto        canceller = [&]() -> Core::Task<void>
            {
                co_await cancelTimer.waitFor(std::chrono::milliseconds{50});
                static_cast<void>(source.request_stop());
                co_return;
            };
            Core::Task<void> cancelTask = canceller();
            loop.scheduler().schedule(cancelTask.handle());

            Core::Timer pollTimer(loop);
            const auto  started  = std::chrono::steady_clock::now();
            const auto  deadline = started + std::chrono::seconds{4};
            while ((!cancelledTask.isReady() || !siblingTask.isReady()) && std::chrono::steady_clock::now() < deadline)
            {
                co_await pollTimer.waitFor(std::chrono::milliseconds{5});
            }
            cancelElapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
            if (cancelledTask.isReady())
            {
                cancelledResponse = cancelledTask.handle().promise().result();
            }
            if (siblingTask.isReady())
            {
                siblingResponse = siblingTask.handle().promise().result();
            }
            isHealthyAfter = connection->isHealthy();
            co_await connection->shutdown();
            loop.stop();
            co_return;
        };
        auto work = drive();
        loop.scheduler().schedule(work.handle());
        loop.run();

        EXPECT_EQ(cancelledResponse.statusCode, 0) << "取消的流交出了成功状态码";
        EXPECT_NE(cancelledResponse.errorMessage.find("取消"), std::string::npos) << "取消原因没有点明调用方请求停止：" << cancelledResponse.errorMessage;
        EXPECT_LT(cancelElapsed, std::chrono::milliseconds{500}) << "取消没有及时收场";
        EXPECT_EQ(siblingResponse.statusCode, 200) << "兄弟流被取消连累：" << siblingResponse.errorMessage;
        EXPECT_NE(siblingResponse.body.find("served-hello"), std::string::npos);
        EXPECT_TRUE(isHealthyAfter) << "取消一条流把整条 h2 连接判死了";
        std::this_thread::sleep_for(kSlowRouteTime);
    }

    /**
     * @brief 钉住本端发出去的字节符合协议：对着一个脚本化对端逐帧验
     * @details 上面几条都拿自家服务端当对端，而它是宽松的一侧（h2spec 只裁服务端方向，反方向没有现成
     *          oracle）：漏回 SETTINGS ACK、漏 ACK PING、空正文请求不带 END_STREAM、收尾不发 GOAWAY，
     *          服务端都不会立刻把这几件事变成可见的失败。这一条把判据从「服务端接了」换成「对端逐帧看见」。
     */
    TEST(Http2ClientConnection, SendsSpecLegalFramesToRawPeer)
    {
        Core::EventLoop loop;
        int             clientDescriptor = -1;
        int             peerDescriptor   = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(clientDescriptor, peerDescriptor));

        PeerFrames        received;
        std::string       prefaceText;
        RawPairRunOutcome outcome;
        auto              peerWork   = runScriptedPeer(loop, TcpStream(Core::AsyncSocket(loop, peerDescriptor)), received, prefaceText);
        auto              clientWork = runRawPairClient(loop, TcpStream(Core::AsyncSocket(loop, clientDescriptor)), outcome);
        static_cast<void>(peerWork.handle().resume());
        static_cast<void>(clientWork.handle().resume());
        loop.run();

        EXPECT_TRUE(received.errorText.empty()) << "对端解帧就失败了：" << received.errorText;
        ASSERT_EQ(prefaceText, "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n") << "前奏要逐字节是这 24 个字符（RFC 9113 §3.3）";
        EXPECT_TRUE(outcome.isStarted) << "前奏没走完，后面的帧自然无从谈起";
        EXPECT_EQ(outcome.statusCode, 200) << "失败原因：" << outcome.errorMessage;

        const Http2Frame *ownSettings    = findFrame(received.frames, Http2FrameType::Settings, false);
        const Http2Frame *settingsAck    = findFrame(received.frames, Http2FrameType::Settings, true);
        const Http2Frame *pingAck        = findFrame(received.frames, Http2FrameType::Ping, true);
        const Http2Frame *requestHeaders = nullptr;
        for (const Http2Frame &frame: received.frames)
        {
            if (frame.header.type == Http2FrameType::Headers)
            {
                requestHeaders = &frame;
                break;
            }
        }
        const Http2Frame *goAway = findFrame(received.frames, Http2FrameType::GoAway, false);

        ASSERT_NE(ownSettings, nullptr) << "客户端 SETTINGS 都没发出来";
        EXPECT_EQ(ownSettings->header.streamId, 0U) << "SETTINGS 只能是连接级帧（§6.5）";
        Http2SettingsPayload ownSettingsPayload;
        std::string          ownSettingsErrorText;
        ASSERT_TRUE(parseHttp2SettingsPayload(*ownSettings, ownSettingsPayload, &ownSettingsErrorText)) << ownSettingsErrorText;
        std::uint32_t maximumHeaderListSize = 0;
        ASSERT_TRUE(tryGetHttp2Setting(ownSettingsPayload, Http2SettingIdentifier::MaxHeaderListSize, maximumHeaderListSize))
                << "客户端 SETTINGS 没有通告 MAX_HEADER_LIST_SIZE：对端不知道本端能收多大的头列表";
        EXPECT_EQ(maximumHeaderListSize, 64U * 1024U) << "通告值要等于解码器的头列表上限";
        ASSERT_NE(settingsAck, nullptr) << "收到对端 SETTINGS 必须回 ACK，否则对端会一直等在确认上（§6.5.3）";
        EXPECT_EQ(settingsAck->header.streamId, 0U);
        EXPECT_EQ(settingsAck->payload.size(), 0U) << "ACK 的 SETTINGS 负载必须为空（§6.5）";
        ASSERT_NE(pingAck, nullptr) << "未 ACK 的 PING 必须原样回（§6.7）";
        EXPECT_EQ(pingAck->payload, "12345678") << "PING ACK 要带回同样的 8 字节不透明数据";

        ASSERT_NE(requestHeaders, nullptr) << "没有 HEADERS，请求根本没提出来";
        EXPECT_EQ(requestHeaders->header.streamId, 1U) << "客户端首条流必须是 1，且只能是奇数（§5.1.1）";
        EXPECT_EQ(requestHeaders->header.flags & kHttp2FlagEndHeaders, kHttp2FlagEndHeaders) << "单帧头块要置 END_HEADERS";
        EXPECT_EQ(requestHeaders->header.flags & kHttp2FlagEndStream, kHttp2FlagEndStream) << "没有正文的请求必须用 END_HEADERS 就把流收口（§8.1）";

        HpackDecoder                  peerSideDecoder;
        std::vector<HpackHeaderField> headerFields;
        std::string                   decodeErrorText;
        ASSERT_TRUE(peerSideDecoder.decode(requestHeaders->payload, headerFields, &decodeErrorText)) << decodeErrorText;
        EXPECT_EQ(findHeaderValue(headerFields, ":method"), "GET");
        EXPECT_EQ(findHeaderValue(headerFields, ":path"), "/tick");
        EXPECT_EQ(findHeaderValue(headerFields, ":scheme"), "http");
        EXPECT_EQ(findHeaderValue(headerFields, ":authority"), "peer") << "四个伪头缺一不可，且必须排在普通头之前（§8.3）";
        // 调用方另塞的那份 Host 不得上线：本端每条请求都带 :authority，而 §8.3.1 要客户端不得生成两者取值
        // 不同的请求。留着就是自己撞自己的闸门——本端 intake 现在正按这一条拒入站请求
        EXPECT_EQ(findHeaderValue(headerFields, "host"), "") << "普通头里不该再有 host，权威取值只有 :authority 那一份";
        EXPECT_EQ(findHeaderValue(headerFields, "x-trace"), "keep-me") << "只该摘掉 Host，其余普通头原样带上";

        ASSERT_NE(goAway, nullptr) << "礼貌收尾要发 GOAWAY，对端才知道这条连接不再有新流（§6.8）";
        EXPECT_EQ(goAway->header.streamId, 0U);
        Http2GoAwayPayload goAwayPayload;
        std::string        goAwayErrorText;
        ASSERT_TRUE(parseHttp2GoAwayPayload(*goAway, goAwayPayload, &goAwayErrorText)) << goAwayErrorText;
        EXPECT_EQ(goAwayPayload.lastStreamId, 1U) << "已受理的最后一条流之外，对端可以把更后面的流整个不当回事";
        EXPECT_EQ(static_cast<std::uint16_t>(goAwayPayload.errorCode), static_cast<std::uint16_t>(Http2ErrorCode::NoError)) << "正常收尾不该带错误码";
    }

    /**
     * @brief 钉住：客户端通告的 MAX_HEADER_LIST_SIZE 来自 Config，不再写死 64 KiB
     */
    TEST(Http2ClientConnection, AdvertisesTheConfiguredMaximumHeaderListSize)
    {
        Core::EventLoop loop;
        int             clientDescriptor = -1;
        int             peerDescriptor   = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(clientDescriptor, peerDescriptor)) << "无法创建套接字对";

        PeerFrames                    received;
        std::string                   prefaceText;
        RawPairRunOutcome             outcome;
        Http2ClientConnection::Config config;
        config.maximumHeaderListByteCount = 1024;
        auto peerWork                     = runScriptedPeer(loop, TcpStream(Core::AsyncSocket(loop, peerDescriptor)), received, prefaceText);
        auto clientWork                   = runRawPairClientWithConfig(loop, TcpStream(Core::AsyncSocket(loop, clientDescriptor)), config, outcome);
        static_cast<void>(peerWork.handle().resume());
        static_cast<void>(clientWork.handle().resume());
        loop.run();

        const Http2Frame *ownSettings = findFrame(received.frames, Http2FrameType::Settings, false);
        ASSERT_NE(ownSettings, nullptr) << "对端没收到客户端的 SETTINGS";
        Http2SettingsPayload payload;
        std::string          errorText;
        ASSERT_TRUE(parseHttp2SettingsPayload(*ownSettings, payload, &errorText)) << errorText;
        std::uint32_t advertised = 0;
        ASSERT_TRUE(tryGetHttp2Setting(payload, Http2SettingIdentifier::MaxHeaderListSize, advertised)) << "SETTINGS 里没有 MAX_HEADER_LIST_SIZE";
        EXPECT_EQ(advertised, 1024U) << "SETTINGS 仍在通告出厂值";
    }

    /**
     * @brief 钉住：响应头列表越过配置上限时，只结这一条流，连接留给别的流
     * @details 只钉 SETTINGS 通告值挡不住「通告接了配置、解码器仍停在 64 KiB」这种半截实现：
     *          配置 1024 字节，让对端在 200 响应里追加一个 2048 字节的头值，解出来的头列表净大小
     *          远超上限，解码器必须拒收。越限只是这一条响应超出本端胃口，HPACK 解码器已把整块解完、
     *          动态表仍与对端同步，因此按流错误收场：本端回一枚 RST_STREAM，连接不判死也不发 GOAWAY。
     */
    TEST(Http2ClientConnection, RejectsResponseHeaderListOverTheConfiguredLimit)
    {
        Core::EventLoop loop;
        int             clientDescriptor = -1;
        int             peerDescriptor   = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(clientDescriptor, peerDescriptor)) << "无法创建套接字对";

        PeerFrames                    received;
        std::string                   prefaceText;
        HeaderBlockRunOutcome         outcome;
        Http2ClientConnection::Config config;
        config.maximumHeaderListByteCount = 1024;
        // 具名变量而不是临时量：协程帧只拷视图，临时 std::string 在调用表达式结束时就没了
        const std::string paddedHeaderValue(2048, 'x');
        auto              peerWork   = runScriptedPeer(loop, TcpStream(Core::AsyncSocket(loop, peerDescriptor)), received, prefaceText, paddedHeaderValue);
        auto              clientWork = runScriptedClientWithConfig(loop, TcpStream(Core::AsyncSocket(loop, clientDescriptor)), config, outcome);
        static_cast<void>(peerWork.handle().resume());
        static_cast<void>(clientWork.handle().resume());
        loop.run();

        ASSERT_TRUE(outcome.isStarted) << "前奏与 SETTINGS 交换要先走完，否则这条用例测的是连接前奏而不是解码器";
        EXPECT_EQ(outcome.statusCode, 0) << "头列表越限的响应不该带着状态码交回去";
        EXPECT_NE(outcome.errorMessage.find("头列表"), std::string::npos) << "失败原因要点名头列表越限，实际是：" << outcome.errorMessage;
        EXPECT_NE(outcome.errorMessage.find("1024"), std::string::npos) << "失败原因要点名配置的上限值，实际是：" << outcome.errorMessage;
        EXPECT_TRUE(outcome.isAnyByteReceived) << "对端答过头块，这一位不该因为越限被抹掉";

        expectResetForStreamOne(received, Http2ErrorCode::EnhanceYourCalm);
        EXPECT_EQ(findFrame(received.frames, Http2FrameType::GoAway, false), nullptr) << "头列表越限只该结这一条流，不该交代 GOAWAY";
        EXPECT_TRUE(outcome.isHealthyAtEnd) << "越限之后连接仍要留给别的流，不该被判死";
    }

    /**
     * @brief 钉住：头列表上限填 0 表示任何头字段都不许通过，不是不限
     * @details 这个取值很容易被误读成「0 即关闭上限」。客户端的配置字段按「允许通过的字节数」定义：
     *          填 0 时连一条 `:status: 200`（名长 + 值长 + 32）都过不去。这里用一条最普通的响应验证
     *          它当场被拒，连接照样健康——与越限同一处置，只结这条流。服务端侧的同类配置不接受 0，
     *          传入即抛异常，两端对 0 的解读也不是「不限」。
     */
    TEST(Http2ClientConnection, TreatsAZeroHeaderListLimitAsRejectingEveryField)
    {
        Core::EventLoop loop;
        int             clientDescriptor = -1;
        int             peerDescriptor   = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(clientDescriptor, peerDescriptor)) << "无法创建套接字对";

        PeerFrames                    received;
        std::string                   prefaceText;
        HeaderBlockRunOutcome         outcome;
        Http2ClientConnection::Config config;
        config.maximumHeaderListByteCount = 0;
        auto peerWork                     = runScriptedPeer(loop, TcpStream(Core::AsyncSocket(loop, peerDescriptor)), received, prefaceText);
        auto clientWork                   = runScriptedClientWithConfig(loop, TcpStream(Core::AsyncSocket(loop, clientDescriptor)), config, outcome);
        static_cast<void>(peerWork.handle().resume());
        static_cast<void>(clientWork.handle().resume());
        loop.run();

        ASSERT_TRUE(outcome.isStarted);
        EXPECT_EQ(outcome.statusCode, 0) << "上限为 0 时连 :status 都不该交回来";
        EXPECT_NE(outcome.errorMessage.find("头列表"), std::string::npos) << "失败原因要点名头列表越限，实际是：" << outcome.errorMessage;
        EXPECT_TRUE(outcome.isAnyByteReceived) << "对端答过头块，这一位不该因为越限被抹掉";
        expectResetForStreamOne(received, Http2ErrorCode::EnhanceYourCalm);
        EXPECT_EQ(findFrame(received.frames, Http2FrameType::GoAway, false), nullptr) << "上限为 0 不是连接级错误";
        EXPECT_TRUE(outcome.isHealthyAtEnd) << "上限为 0 只拒响应，连接仍可复用";
    }

    /**
     * @brief 钉住：单条头值越限时，失败原因要带解码器给出的那一条，而不是只指头列表开关
     * @details 头列表上限保持出厂 64 KiB，对端发一个 9 KiB 的头值：越的是解码器的单条头值上限
     *          （8 KiB），与头列表开关无关。失败原因必须带上解码器的原文，否则排查会去调
     *          `maximumHeaderListByteCount`，调了也没用。
     */
    TEST(Http2ClientConnection, NamesTheFieldLengthLimitWhenASingleHeaderValueIsTooLong)
    {
        Core::EventLoop loop;
        int             clientDescriptor = -1;
        int             peerDescriptor   = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(clientDescriptor, peerDescriptor)) << "无法创建套接字对";

        PeerFrames            received;
        std::string           prefaceText;
        HeaderBlockRunOutcome outcome;
        // 具名变量而不是临时量：协程帧只拷视图，临时 std::string 在调用表达式结束时就没了
        const std::string oversizedHeaderValue(9U * 1024U, 'x');
        auto              peerWork   = runScriptedPeer(loop, TcpStream(Core::AsyncSocket(loop, peerDescriptor)), received, prefaceText, oversizedHeaderValue);
        auto              clientWork = runScriptedClientWithConfig(loop, TcpStream(Core::AsyncSocket(loop, clientDescriptor)), Http2ClientConnection::Config{}, outcome);
        static_cast<void>(peerWork.handle().resume());
        static_cast<void>(clientWork.handle().resume());
        loop.run();

        ASSERT_TRUE(outcome.isStarted);
        EXPECT_EQ(outcome.statusCode, 0) << "越限的响应不该带着状态码交回去";
        EXPECT_NE(outcome.errorMessage.find("maximum_header_field_value_length"), std::string::npos)
                << "失败原因没有带上解码器点名的单条上限，排查会被引到头列表开关上：" << outcome.errorMessage;
        expectResetForStreamOne(received, Http2ErrorCode::EnhanceYourCalm);
        EXPECT_EQ(findFrame(received.frames, Http2FrameType::GoAway, false), nullptr) << "单条头值越限只是这条流的胃口问题";
        EXPECT_TRUE(outcome.isHealthyAtEnd) << "单条头值越限不该判死连接";
    }

    /**
     * @brief 钉住：本端没开过的流回来一段越限头块时，既不复位它，也不丢同批读入的响应
     * @details 对端在一段脚本里先发流 3（本端从未开过）的越限头块，紧接着发流 1 的正常响应。
     *          孤儿流的越限只该影响它自己：本端没有它的响应记录，也没有可复位的流，不能补一枚
     *          RST_STREAM；处理完它还得继续解同一批字节，否则流 1 的响应被整段丢掉，请求只能等超时。
     */
    TEST(Http2ClientConnection, KeepsLaterFramesAfterAnOverLimitHeaderBlockOnAnUnopenedStream)
    {
        Core::EventLoop loop;
        int             clientDescriptor = -1;
        int             peerDescriptor   = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(clientDescriptor, peerDescriptor)) << "无法创建套接字对";

        PeerFrames                    received;
        HeaderBlockRunOutcome         outcome;
        Http2ClientConnection::Config config;
        config.maximumHeaderListByteCount = 1024;
        HpackEncoder      peerEncoder;
        const std::string orphanBlock   = peerEncoder.encode({HpackHeaderField{":status", "200"}, HpackHeaderField{"x-padded", std::string(2048, 'x')}});
        const std::string responseBlock = peerEncoder.encode({HpackHeaderField{":status", "200"}});
        const std::string script        = makeFrame(Http2FrameType::Headers, static_cast<std::uint8_t>(kHttp2FlagEndHeaders | kHttp2FlagEndStream), 3U, orphanBlock) +
                                          makeFrame(Http2FrameType::Headers, static_cast<std::uint8_t>(kHttp2FlagEndHeaders | kHttp2FlagEndStream), 1U, responseBlock);
        auto              peerWork      = runAnsweringPeer(loop, TcpStream(Core::AsyncSocket(loop, peerDescriptor)), received, script);
        auto              clientWork    = runScriptedClientWithConfig(loop, TcpStream(Core::AsyncSocket(loop, clientDescriptor)), config, outcome);
        static_cast<void>(peerWork.handle().resume());
        static_cast<void>(clientWork.handle().resume());
        loop.run();

        ASSERT_TRUE(outcome.isStarted);
        EXPECT_EQ(outcome.statusCode, 200) << "孤儿流之后同批读入的响应被丢掉，请求没拿到应答：" << outcome.errorMessage;
        EXPECT_TRUE(outcome.isHealthyAtEnd) << "孤儿流的越限不该判死连接";
        EXPECT_EQ(findFrame(received.frames, Http2FrameType::GoAway, false), nullptr) << "孤儿流越限不是连接级错误";
        EXPECT_FALSE(std::ranges::any_of(received.frames, [](const Http2Frame &frame) { return frame.header.type == Http2FrameType::RstStream && frame.header.streamId == 3U; }))
                << "本端给一条没开过的流回了 RST_STREAM";
    }

    /**
     * @brief 钉住：开流额度见顶之后，本端交代一条 NO_ERROR 的 GOAWAY 退场，并不再提出新流
     * @details 客户端流号是「奇数、严格递增、不超过 2^31-1」（§5.1.1），一条连接最多提 2^30 条流；
     *          不缺这条闸的话，`m_nextStreamId` 到顶会回绕成小号甚至偶数，之后每一条请求都被对端按
     *          PROTOCOL_ERROR 判死——而一条待命连接按一万请求每秒约 30 小时就到界，不是理论问题。
     *          判据四条一起看：第一条照常 200、它收齐之后连接已不算健康、第二条提不出来且原因点名
     *          「额度」、对端那侧确实收到一条 last-stream-id 为 1 且不带错误码的 GOAWAY（只掐通路不
     *          吭声，对端就只能看到一个断掉的连接）。
     */
    TEST(Http2ClientConnection, RetiresConnectionWhenTheStreamIdBudgetIsSpent)
    {
        Core::EventLoop loop;
        int             clientDescriptor = -1;
        int             peerDescriptor   = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(clientDescriptor, peerDescriptor));

        PeerFrames             received;
        std::string            prefaceText;
        StreamBudgetRunOutcome outcome;
        auto                   peerWork   = runScriptedPeer(loop, TcpStream(Core::AsyncSocket(loop, peerDescriptor)), received, prefaceText);
        auto                   clientWork = runStreamBudgetClient(loop, TcpStream(Core::AsyncSocket(loop, clientDescriptor)), outcome);
        static_cast<void>(peerWork.handle().resume());
        static_cast<void>(clientWork.handle().resume());
        loop.run();

        EXPECT_TRUE(received.errorText.empty()) << "对端解帧就失败了：" << received.errorText;
        EXPECT_TRUE(outcome.isStarted) << "前奏没走完，后面的额度判定无从谈起";
        EXPECT_EQ(outcome.firstStatusCode, 200) << "第一条本该照常走完，失败原因：" << outcome.firstErrorMessage;
        EXPECT_FALSE(outcome.isHealthyAfterFirst) << "额度见顶且最后一条流已收齐，本端应当自己退场而不是留着待用";
        EXPECT_EQ(outcome.secondStatusCode, 0) << "额度见顶之后还提出了第二条流：流号就要回绕了";
        EXPECT_NE(outcome.secondErrorMessage.find("额度"), std::string::npos) << "第二条被拒的原因没点名额度，排查时会以为是网络问题：「" << outcome.secondErrorMessage << "」";

        const Http2Frame *goAway = findFrame(received.frames, Http2FrameType::GoAway, false);
        ASSERT_NE(goAway, nullptr) << "退场要按 §6.8 交代一句 GOAWAY，不能直接掐通路";
        EXPECT_EQ(goAway->header.streamId, 0U) << "GOAWAY 是连接级帧";
        Http2GoAwayPayload goAwayPayload;
        std::string        goAwayErrorText;
        ASSERT_TRUE(parseHttp2GoAwayPayload(*goAway, goAwayPayload, &goAwayErrorText)) << goAwayErrorText;
        EXPECT_EQ(goAwayPayload.lastStreamId, 1U) << "已受理的最后一条流是 1：更后面的流对端可以整个不当回事";
        EXPECT_EQ(static_cast<std::uint16_t>(goAwayPayload.errorCode), static_cast<std::uint16_t>(Http2ErrorCode::NoError)) << "配额用完不是谁的违规，GOAWAY 不该带错误码";
    }

    /**
     * @brief 钉住：额度见顶而最后一条流还在途时，闸要当场拒掉新请求，而不是再占一条流
     * @details 上面那条顺序用例测的是「到点退场」，这一条测的是闸本身：那条用例里第一条已经收齐、
     *          连接随即自己退场，第二条其实是被「连接已不可用」挡下的——把额度判断整个拆掉它照样绿。
     *          这里让对端只收不答，第一条就一直挂在途上，于是「到界 + 有流在途」这个中间态真的被走到。
     *          最硬的一条判据在对端那侧：只应看到一条 HEADERS。闸失效时第二条会以流号 3 上过通路，
     *          用例这边则表现为「原因不点名额度」（它等满了自己那个 150 毫秒时限）。
     */
    TEST(Http2ClientConnection, RefusesANewStreamWhenTheBudgetIsSpentWhileOneIsInFlight)
    {
        Core::EventLoop loop;
        int             clientDescriptor = -1;
        int             peerDescriptor   = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(clientDescriptor, peerDescriptor));

        PeerFrames           received;
        BusyBudgetRunOutcome outcome;
        const std::string    greeting   = makeFrame(Http2FrameType::Settings, 0U, 0U, {});
        auto                 peerWork   = runOpeningPeer(loop, TcpStream(Core::AsyncSocket(loop, peerDescriptor)), received, greeting);
        auto                 clientWork = runBusyBudgetClient(loop, TcpStream(Core::AsyncSocket(loop, clientDescriptor)), outcome);
        static_cast<void>(peerWork.handle().resume());
        static_cast<void>(clientWork.handle().resume());
        loop.run();

        EXPECT_TRUE(received.errorText.empty()) << "对端解帧就失败了：" << received.errorText;
        EXPECT_TRUE(outcome.isStarted) << "前奏没走完，后面的额度判定无从谈起";
        EXPECT_EQ(outcome.inFlightWhenRefused, 1U) << "第一条没挂在途上：这条用例没测到「到界且有流在途」";
        EXPECT_EQ(outcome.secondStatusCode, 0) << "额度见顶且第一条还在途，第二条不该再占一条流";
        EXPECT_NE(outcome.secondErrorMessage.find("额度"), std::string::npos) << "第二条没被额度闸挡下（它等满了自己的时限），原因：「" << outcome.secondErrorMessage << "」";
        EXPECT_TRUE(outcome.isFirstStillPending) << "第二条被拒时把在途的第一条连坐了：拒绝新流不该动已有的流";

        std::size_t peerHeadersFrameCount = 0;
        for (const Http2Frame &frame: received.frames)
        {
            if (frame.header.type == Http2FrameType::Headers)
            {
                ++peerHeadersFrameCount;
            }
        }
        EXPECT_EQ(peerHeadersFrameCount, 1U) << "对端看到了第二条 HEADERS：额度闸没拦住，流号会一路涨到回绕";
    }

    /**
     * @brief 钉住「发出过字节」这一位：请求整个交上通路、对端一个字节没答就收口
     * @details 出站侧「能不能重来一次」就靠这两位（发出过 / 收到过）分开判：只看收到过没有，会把
     *          「POST 已整个发出、对端只是没答完」当成空闲期被对端收掉的连接，于是重发一遍。
     *          这条用例钉的是判据的输入：isAnyByteSent 为真、isAnyByteReceived 为假、整体算失败。
     *          置位刻意放在写成功之后——通路本来就死着时那次写会失败，那一支仍该是「可以重来」。
     */
    TEST(Http2ClientConnection, MarksARequestAsSentWhenThePeerAnsweredNothing)
    {
        Core::EventLoop loop;
        int             clientDescriptor = -1;
        int             peerDescriptor   = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(clientDescriptor, peerDescriptor));

        SentFlagRunOutcome outcome;
        auto               peerWork   = runSilentClosingPeer(TcpStream(Core::AsyncSocket(loop, peerDescriptor)));
        auto               clientWork = runSentFlagClient(loop, TcpStream(Core::AsyncSocket(loop, clientDescriptor)), outcome);
        static_cast<void>(peerWork.handle().resume());
        static_cast<void>(clientWork.handle().resume());
        loop.run();

        EXPECT_TRUE(outcome.isStarted) << "前奏没走完，请求根本没上路";
        EXPECT_TRUE(outcome.isAnyByteSent) << "正文已整个交上通路，这一位却为假：复用侧会把它当成可以重来一次";
        EXPECT_FALSE(outcome.isAnyByteReceived) << "对端一个字都没答，这一位不该为真";
        EXPECT_EQ(outcome.statusCode, 0);
        EXPECT_FALSE(outcome.isOk) << "发出过却什么也没收到，必须算失败（重发与否由调用方按这两位决定）";
    }

    /**
     * @brief 钉住头块切片：越过对端帧上限的头块要拆成 HEADERS + CONTINUATION
     * @details §4.2 把帧负载上界钉在 SETTINGS_MAX_FRAME_SIZE（协议默认 16384），一条 HEADERS 塞 20 KiB
     *          是对端会拒的帧尺寸错误；规范给的办法是 §6.10 的 CONTINUATION：同一条流的头块片段，
     *          最后一片带 END_HEADERS。判据四条：对端解帧一路无错、恰好一条 HEADERS、至少一条
     *          CONTINUATION、没有单帧越过 16384；再把片段拼回来用 HPACK 解一次，确认切的是字节而不是
     *          字段（拼完仍是那六条 4 KiB 的 x-big，一条不多一条不少）。
     */
    TEST(Http2ClientConnection, SplitsAnOverSizedHeaderBlockIntoContinuationFrames)
    {
        Core::EventLoop loop;
        int             clientDescriptor = -1;
        int             peerDescriptor   = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(clientDescriptor, peerDescriptor));

        HeaderBlockRunOutcome outcome;
        auto                  peerWork   = runFragmentCollectingPeer(TcpStream(Core::AsyncSocket(loop, peerDescriptor)), outcome);
        auto                  clientWork = runFragmentedHeaderClient(loop, TcpStream(Core::AsyncSocket(loop, clientDescriptor)), outcome);
        static_cast<void>(peerWork.handle().resume());
        static_cast<void>(clientWork.handle().resume());
        loop.run();

        EXPECT_TRUE(outcome.isStarted) << "前奏没走完，请求根本没上路";
        EXPECT_TRUE(outcome.peerDecodeErrorText.empty()) << "对端解帧失败：" << outcome.peerDecodeErrorText;
        EXPECT_EQ(outcome.headersFrameCount, 1U) << "一条头块只能有一个 HEADERS 帧（§6.10）";
        EXPECT_GE(outcome.continuationCount, 1U) << "越界的头块没被切片：单帧超过了SETTINGS_MAX_FRAME_SIZE";
        EXPECT_LE(outcome.largestFrameByteCount, 16384U) << "有一帧的负载越过了协议默认上限";
        ASSERT_EQ(outcome.statusCode, 200) << "失败原因：" << outcome.errorMessage;
        ASSERT_EQ(outcome.peerHeaders.size(), 10U) << "拼起来的头块解不出那六条附加字段";
        for (std::size_t index = 0U; index < 6U; ++index)
        {
            EXPECT_EQ(outcome.peerHeaders[4U + index].first, "x-big-" + std::to_string(index));
            EXPECT_EQ(outcome.peerHeaders[4U + index].second.size(), 4U * 1024U) << "切片切错了位置：字段内容不完整";
        }
    }

    /**
     * @brief 钉住尾部头块：响应头部不被抹掉，尾字段落在另一张表里
     * @details 带 :status 的那一段才算「一个新的响应头部」（含 1xx 之后真正的响应），清空旧的才有
     *          意义；正文之后那一段 trailers 不带伪头，它是往已有头部后面接的。过去每段都先 clear，
     *          gRPC 那类「正文 + trailers」的响应就只剩尾部字段，业务读 content-type 会读到空。
     * @note 本条断言按 RFC 9113 §8.1 改了语义：旧写法把尾字段与响应头部混进同一张 `headers` 表，
     *       「先头部后尾部」的顺序成了两段的唯一区分——而混表会让消费方把「收完正文才知道的结果」
     *       当成请求时就定的属性（同名时还会排成一条看似被覆盖的头部）。现在两段各落各的表：
     *       `headers` 只有响应头部，`trailers` 只有尾字段，两段的到达顺序各自保持。
     */
    TEST(Http2ClientConnection, KeepsResponseHeadersAndSeparatesTrailerFields)
    {
        Core::EventLoop loop;
        int             clientDescriptor = -1;
        int             peerDescriptor   = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(clientDescriptor, peerDescriptor));

        HeaderBlockRunOutcome outcome;
        auto                  peerWork   = runTrailingPeer(TcpStream(Core::AsyncSocket(loop, peerDescriptor)));
        auto                  clientWork = runTrailingClient(loop, TcpStream(Core::AsyncSocket(loop, clientDescriptor)), outcome);
        static_cast<void>(peerWork.handle().resume());
        static_cast<void>(clientWork.handle().resume());
        loop.run();

        EXPECT_TRUE(outcome.isStarted) << "前奏没走完，后面的判据无从谈起";
        ASSERT_EQ(outcome.statusCode, 200) << "失败原因：" << outcome.errorMessage;
        EXPECT_EQ(outcome.body, "body") << "正文（到 END_STREAM 为止）：" << outcome.body;
        ASSERT_EQ(outcome.headers.size(), 1U) << "响应头部只剩 content-type，尾字段不该混进来：" << outcome.headers.size();
        EXPECT_EQ(outcome.headers[0].first, "content-type");
        ASSERT_EQ(outcome.trailers.size(), 1U) << "尾部头块的字段要收下，只是落在另一张表里";
        EXPECT_EQ(outcome.trailers[0].first, "x-trace");
        EXPECT_EQ(outcome.trailers[0].second, "done") << "尾字段的值要原样交到调用方手上：" << outcome.trailers[0].second;
    }

    /**
     * @brief 钉住：响应声明 content-length 为 5，实际只收到 3 字节就 END_STREAM 时按流错误 RST
     * @details RFC 9110 §8.6 要求正文长度与 content-length 一致；两处说法不同时，中间设备与业务
     *          会按不同的边界理解这份响应，正是响应走私的形态。§8.1.1 要求畸形响应按流错误
     *          PROTOCOL_ERROR 处置，连接留给别的流。
     */
    TEST(Http2ClientConnection, RejectsResponseBodyShorterThanDeclaredContentLength)
    {
        HpackEncoder      peerEncoder;
        const std::string headerBlock = peerEncoder.encode({HpackHeaderField{":status", "200"}, HpackHeaderField{"content-length", "5"}});
        const std::string script      = makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, headerBlock) + makeFrame(Http2FrameType::Data, kHttp2FlagEndStream, 1U, "abc");

        const ScriptedResponseRun run = runScriptedResponse("GET", script);
        EXPECT_TRUE(run.outcome.isStarted) << "前奏没走完，请求根本没上路";
        EXPECT_NE(run.outcome.errorMessage.find("content-length"), std::string::npos) << "声明 5 实收 3 被当成成功响应收下了：" << run.outcome.errorMessage;
        expectResetForStreamOne(run.received, Http2ErrorCode::ProtocolError);
        EXPECT_TRUE(run.outcome.isHealthyAtEnd) << "一条流的长度不符不该把整条连接判死";
    }

    /**
     * @brief 钉住：响应头里出现连接特定头时按协议错误拒收
     * @details RFC 9113 §8.2.2 规定 connection/keep-alive/proxy-connection/transfer-encoding/upgrade
     *          不得出现在 HTTP/2 报文里。收下它们等于让下游按 h1 的连接语义理解一份 h2 响应，
     *          中间设备与业务可能各按一套规矩处理同一条连接。
     */
    TEST(Http2ClientConnection, RejectsConnectionSpecificResponseHeaderField)
    {
        HpackEncoder      peerEncoder;
        const std::string headerBlock = peerEncoder.encode({HpackHeaderField{":status", "200"}, HpackHeaderField{"connection", "close"}});
        const std::string script      = makeFrame(Http2FrameType::Headers, static_cast<std::uint8_t>(kHttp2FlagEndHeaders | kHttp2FlagEndStream), 1U, headerBlock);

        const ScriptedResponseRun run = runScriptedResponse("GET", script);
        EXPECT_TRUE(run.outcome.isStarted) << "前奏没走完，请求根本没上路";
        EXPECT_NE(run.outcome.errorMessage.find("连接特定头"), std::string::npos) << "Connection: close 被原样收下了：" << run.outcome.errorMessage;
        expectResetForStreamOne(run.received, Http2ErrorCode::ProtocolError);
        EXPECT_TRUE(run.outcome.isHealthyAtEnd) << "一条流收到坏头部不该把整条连接判死";
    }

    /**
     * @brief 钉住：响应头值含 CR 时按协议错误拒收
     * @details CR/LF/NUL 既不是合法字段值字节（RFC 9110 §5.5），又是响应拆分的经典入口；
     *          HPACK 解出来的字节必须逐条过这一关，不能因为它是二进制帧就跳过。
     */
    TEST(Http2ClientConnection, RejectsResponseHeaderValueContainingCarriageReturn)
    {
        HpackEncoder      peerEncoder;
        const std::string headerBlock = peerEncoder.encode({HpackHeaderField{":status", "200"}, HpackHeaderField{"x-note", "a\rb"}});
        const std::string script      = makeFrame(Http2FrameType::Headers, static_cast<std::uint8_t>(kHttp2FlagEndHeaders | kHttp2FlagEndStream), 1U, headerBlock);

        const ScriptedResponseRun run = runScriptedResponse("GET", script);
        EXPECT_TRUE(run.outcome.isStarted) << "前奏没走完，请求根本没上路";
        EXPECT_NE(run.outcome.errorMessage.find("控制字符"), std::string::npos) << "含 CR 的头值被原样收下了：" << run.outcome.errorMessage;
        expectResetForStreamOne(run.received, Http2ErrorCode::ProtocolError);
        EXPECT_TRUE(run.outcome.isHealthyAtEnd) << "一条流收到坏头部不该把整条连接判死";
    }

    /**
     * @brief 钉住：content-length 与 DATA 累计一致时响应照常交付
     * @details 上一条用例的反面判据：把长度闸门写成「凡声明就拒」会让所有正常响应都失败。
     */
    TEST(Http2ClientConnection, KeepsSuccessfulResponseWithMatchingContentLength)
    {
        HpackEncoder      peerEncoder;
        const std::string headerBlock =
                peerEncoder.encode({HpackHeaderField{":status", "200"}, HpackHeaderField{"content-type", "text/plain"}, HpackHeaderField{"content-length", "5"}});
        const std::string script = makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, headerBlock) + makeFrame(Http2FrameType::Data, kHttp2FlagEndStream, 1U, "hello");

        const ScriptedResponseRun run = runScriptedResponse("GET", script);
        EXPECT_TRUE(run.outcome.isStarted) << "前奏没走完，请求根本没上路";
        EXPECT_TRUE(run.outcome.errorMessage.empty()) << "正常响应被判失败：" << run.outcome.errorMessage;
        EXPECT_EQ(run.outcome.statusCode, 200);
        EXPECT_EQ(run.outcome.body, "hello");
        EXPECT_TRUE(findFrame(run.received.frames, Http2FrameType::RstStream, false) == nullptr) << "正常响应不该被 RST";
    }

    /**
     * @brief 钉住：重复且相等的 content-length 合并成一条，不当作两条声明
     * @details RFC 9110 §8.6 允许重复出现，但要求取值一致。合并之后调用方读到的是一份没有歧义的
     *          正文长度；不合并会让下游看到两条同名头部，各自猜一条。
     */
    TEST(Http2ClientConnection, MergesEqualDuplicateContentLength)
    {
        HpackEncoder      peerEncoder;
        const std::string headerBlock = peerEncoder.encode({HpackHeaderField{":status", "200"}, HpackHeaderField{"content-length", "3"}, HpackHeaderField{"content-length", "3"}});
        const std::string script      = makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, headerBlock) + makeFrame(Http2FrameType::Data, kHttp2FlagEndStream, 1U, "abc");

        const ScriptedResponseRun run = runScriptedResponse("GET", script);
        EXPECT_TRUE(run.outcome.isStarted) << "前奏没走完，请求根本没上路";
        EXPECT_TRUE(run.outcome.errorMessage.empty()) << "相等的重复 content-length 被判失败：" << run.outcome.errorMessage;
        EXPECT_EQ(run.outcome.body, "abc");
        const auto contentLengthCount = std::ranges::count_if(run.outcome.headers, [](const auto &header) { return header.first == "content-length"; });
        EXPECT_EQ(contentLengthCount, 1) << "重复的 content-length 没有合并，调用方看到的是两条同名头部";
    }

    /**
     * @brief 钉住：重复但取值不同的 content-length 按协议错误拒收
     * @details 两个不同的长度指向两条不同的正文边界，收下哪一条都会让另一条成为走私的缝隙
     *          （RFC 9110 §8.6 要求重复出现时取值一致）。
     */
    TEST(Http2ClientConnection, RejectsConflictingDuplicateContentLength)
    {
        HpackEncoder      peerEncoder;
        const std::string headerBlock = peerEncoder.encode({HpackHeaderField{":status", "200"}, HpackHeaderField{"content-length", "5"}, HpackHeaderField{"content-length", "6"}});
        const std::string script      = makeFrame(Http2FrameType::Headers, static_cast<std::uint8_t>(kHttp2FlagEndHeaders | kHttp2FlagEndStream), 1U, headerBlock);

        const ScriptedResponseRun run = runScriptedResponse("GET", script);
        EXPECT_TRUE(run.outcome.isStarted) << "前奏没走完，请求根本没上路";
        EXPECT_NE(run.outcome.errorMessage.find("content-length"), std::string::npos) << "冲突的长度被原样收下了：" << run.outcome.errorMessage;
        expectResetForStreamOne(run.received, Http2ErrorCode::ProtocolError);
    }

    /**
     * @brief 钉住：HEAD、204 与 304 的响应跳过 content-length 与实际正文的比对
     * @details HEAD 的 content-length 说的是同一个资源用 GET 取时的长度（RFC 9110 §9.3.2），
     *          204 与 304 按定义没有正文（§15.3.5、§15.4.5）。这三类响应带一个非零长度却没有 DATA
     *          是合规范的，不能按「声明 5 实收 0」拒掉。
     */
    TEST(Http2ClientConnection, SkipsContentLengthCheckForHeadAndBodylessStatuses)
    {
        const auto runCase = [](const std::string &method, const std::string &statusCode)
        {
            HpackEncoder      peerEncoder;
            const std::string headerBlock = peerEncoder.encode({HpackHeaderField{":status", statusCode}, HpackHeaderField{"content-length", "5"}});
            const std::string script      = makeFrame(Http2FrameType::Headers, static_cast<std::uint8_t>(kHttp2FlagEndHeaders | kHttp2FlagEndStream), 1U, headerBlock);
            return runScriptedResponse(method, script);
        };

        const ScriptedResponseRun headRun = runCase("HEAD", "200");
        EXPECT_TRUE(headRun.outcome.errorMessage.empty()) << "HEAD 响应被长度比对误伤了：" << headRun.outcome.errorMessage;
        EXPECT_EQ(headRun.outcome.statusCode, 200);
        EXPECT_TRUE(headRun.outcome.body.empty());

        const ScriptedResponseRun noContentRun = runCase("GET", "204");
        EXPECT_TRUE(noContentRun.outcome.errorMessage.empty()) << "204 响应被长度比对误伤了：" << noContentRun.outcome.errorMessage;
        EXPECT_EQ(noContentRun.outcome.statusCode, 204);

        const ScriptedResponseRun notModifiedRun = runCase("GET", "304");
        EXPECT_TRUE(notModifiedRun.outcome.errorMessage.empty()) << "304 响应被长度比对误伤了：" << notModifiedRun.outcome.errorMessage;
        EXPECT_EQ(notModifiedRun.outcome.statusCode, 304);
    }

    /**
     * @brief 钉住：HEAD、204、304 的响应收到 DATA 时按畸形响应 RST，不把字节 append 进正文
     * @details RFC 9110 §6.4.1 规定 HEAD、1xx、204、304 不带内容；RFC 9113 §8.1.1 把额外帧列为
     *          畸形，并要求按流错误 PROTOCOL_ERROR 处置。收下这些字节等于让调用方拿到一份规范
     *          明确说不可能存在的正文。
     */
    TEST(Http2ClientConnection, RejectsDataOnResponsesThatCannotCarryContent)
    {
        const auto runCase = [](const std::string &method, const std::string &statusCode)
        {
            HpackEncoder      peerEncoder;
            const std::string headerBlock = peerEncoder.encode({HpackHeaderField{":status", statusCode}});
            const std::string script =
                    makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, headerBlock) + makeFrame(Http2FrameType::Data, kHttp2FlagEndStream, 1U, "sneaky");
            return runScriptedResponse(method, script);
        };

        for (const auto &[method, statusCode]: std::vector<std::pair<std::string, std::string>>{{"HEAD", "200"}, {"GET", "204"}, {"GET", "304"}})
        {
            const ScriptedResponseRun run = runCase(method, statusCode);
            EXPECT_TRUE(run.outcome.isStarted) << method << " " << statusCode << "：前奏没走完";
            EXPECT_NE(run.outcome.errorMessage.find("DATA"), std::string::npos) << method << " " << statusCode << "：" << run.outcome.errorMessage;
            expectResetForStreamOne(run.received, Http2ErrorCode::ProtocolError);
            EXPECT_TRUE(run.outcome.body.empty()) << method << " " << statusCode << "：被拒的字节混进了正文";
            // 这条流已被本端 RST：再替它发窗口更新是 §5.1 对 closed 流的非法动作
            EXPECT_FALSE(std::ranges::any_of(run.received.frames,
                                             [](const Http2Frame &frame) { return frame.header.type == Http2FrameType::WindowUpdate && frame.header.streamId == 1U; }))
                    << method << " " << statusCode << "：拒绝了 DATA 却又替这条流还了窗口";
            EXPECT_TRUE(run.outcome.isHealthyAtEnd) << method << " " << statusCode << "：一条流的畸形响应不该把整条连接判死";
        }
    }

    /**
     * @brief 钉住：204 响应上的带 padding DATA 同样按畸形响应 RST
     * @details PADDED 只说明帧尾多了填充字节，剥掉之后仍是正文帧；RFC 9110 §6.4.1 规定 204
     *          不带内容，RFC 9113 §8.1.1 要求把这种额外 DATA 按畸形响应处置。只看净负载就当成
     *          正文收下，会让这段本不该存在的字节混进调用方手里。
     */
    TEST(Http2ClientConnection, RejectsPaddedDataOnBodylessResponse)
    {
        HpackEncoder      peerEncoder;
        const std::string headerBlock = peerEncoder.encode({HpackHeaderField{":status", "204"}});
        std::string       paddedPayload(1U, static_cast<char>(1U)); // Pad Length 字段写明填充 1 字节
        paddedPayload.append("b");
        paddedPayload.push_back('\0');
        const std::string script = makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, headerBlock) +
                                   makeFrame(Http2FrameType::Data, static_cast<std::uint8_t>(kHttp2FlagPadded | kHttp2FlagEndStream), 1U, paddedPayload);

        const ScriptedResponseRun run = runScriptedResponse("GET", script);
        EXPECT_TRUE(run.outcome.isStarted) << "前奏没走完，请求根本没上路";
        EXPECT_NE(run.outcome.errorMessage.find("DATA"), std::string::npos) << run.outcome.errorMessage;
        EXPECT_TRUE(run.outcome.body.empty()) << "被拒的字节混进了正文";
        expectResetForStreamOne(run.received, Http2ErrorCode::ProtocolError);
        EXPECT_TRUE(run.outcome.isHealthyAtEnd) << "一条流的畸形响应不该把整条连接判死";
        const bool hasStreamWindowUpdate =
                std::ranges::any_of(run.received.frames, [](const Http2Frame &frame) { return frame.header.type == Http2FrameType::WindowUpdate && frame.header.streamId == 1U; });
        EXPECT_FALSE(hasStreamWindowUpdate) << "已复位的流仍收到流级 WINDOW_UPDATE";
    }

    /**
     * @brief 钉住：最终状态码还没到就收到 DATA 同样按畸形响应 RST
     * @details RFC 9113 §8.1 要求响应以带最终状态码的 HEADERS 收尾；103 之后直接来 DATA，
     *          说明这段字节不属于任何一份可交付的响应。
     */
    TEST(Http2ClientConnection, RejectsDataBeforeFinalResponseHeaders)
    {
        HpackEncoder      peerEncoder;
        const std::string interimBlock = peerEncoder.encode({HpackHeaderField{":status", "103"}});
        const std::string script = makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, interimBlock) + makeFrame(Http2FrameType::Data, kHttp2FlagEndStream, 1U, "early");
        const ScriptedResponseRun run = runScriptedResponse("GET", script);
        EXPECT_TRUE(run.outcome.isStarted) << "前奏没走完，请求根本没上路";
        EXPECT_NE(run.outcome.errorMessage.find("DATA"), std::string::npos) << run.outcome.errorMessage;
        expectResetForStreamOne(run.received, Http2ErrorCode::ProtocolError);
        EXPECT_TRUE(run.outcome.body.empty()) << "最终状态码之前到达的被拒字节混进了正文";
        EXPECT_FALSE(
                std::ranges::any_of(run.received.frames, [](const Http2Frame &frame) { return frame.header.type == Http2FrameType::WindowUpdate && frame.header.streamId == 1U; }))
                << "拒绝了 DATA 却又替这条流还了窗口";
        EXPECT_TRUE(run.outcome.isHealthyAtEnd) << "一条流的畸形响应不该把整条连接判死";
    }

    /**
     * @brief 钉住：任何响应头都还没到就先收到 DATA 时按畸形响应 RST
     * @details RFC 9113 §8.1 规定响应以 HEADERS 起头；DATA 落在一条还没见过任何响应头块的流上，
     *          说明这段字节不属于任何一份可交付的响应。按 §8.1.1 以流错误 PROTOCOL_ERROR
     *          处置，连接留给别的流。
     */
    TEST(Http2ClientConnection, RejectsDataBeforeAnyResponseHeaders)
    {
        const std::string         script = makeFrame(Http2FrameType::Data, kHttp2FlagEndStream, 1U, "early");
        const ScriptedResponseRun run    = runScriptedResponse("GET", script);
        EXPECT_TRUE(run.outcome.isStarted) << "前奏没走完，请求根本没上路";
        EXPECT_NE(run.outcome.errorMessage.find("DATA"), std::string::npos) << run.outcome.errorMessage;
        EXPECT_TRUE(run.outcome.body.empty()) << "被拒的字节混进了正文";
        expectResetForStreamOne(run.received, Http2ErrorCode::ProtocolError);
        EXPECT_TRUE(run.outcome.isHealthyAtEnd) << "一条流的畸形响应不该把整条连接判死";
    }

    /**
     * @brief 钉住：无正文响应已经带 END_STREAM 收尾之后再来 DATA，走关闭流的规则而不是畸形响应
     * @details 204 的头段自己带着 END_STREAM：本端收到 HEADERS 那一刻这条流就已收齐，随后的 DATA
     *          命中的是「响应已完」那一支——按 RFC 9113 §5.1「closed」段判连接错误 STREAM_CLOSED，
     *          而不是按畸形响应的流错误 RST PROTOCOL_ERROR。两种处置一重一轻，文档里那句话必须
     *          按收尾前后分开写，否则读者会以为这一形状只是条流错误。
     */
    TEST(Http2ClientConnection, TreatsDataAfterAnEndedNoContentResponseAsClosedStream)
    {
        HpackEncoder      peerEncoder;
        const std::string headBlock = peerEncoder.encode({HpackHeaderField{":status", "204"}});
        const std::string script    = makeFrame(Http2FrameType::Headers, static_cast<std::uint8_t>(kHttp2FlagEndHeaders | kHttp2FlagEndStream), 1U, headBlock) +
                                      makeFrame(Http2FrameType::Data, 0U, 1U, "sneaky");

        Core::EventLoop loop;
        int             clientDescriptor = -1;
        int             peerDescriptor   = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(clientDescriptor, peerDescriptor));

        PeerFrames            received;
        HeaderBlockRunOutcome outcome;
        auto                  peerWork   = runAnsweringPeer(loop, TcpStream(Core::AsyncSocket(loop, peerDescriptor)), received, script);
        auto                  clientWork = runClientThenProbeTheConnectionError(loop, TcpStream(Core::AsyncSocket(loop, clientDescriptor)), outcome);
        static_cast<void>(peerWork.handle().resume());
        static_cast<void>(clientWork.handle().resume());
        loop.run();

        EXPECT_TRUE(outcome.isStarted) << "前奏没走完，请求根本没上路";
        EXPECT_EQ(outcome.statusCode, 204) << "END_STREAM 落在头段上的 204 本身就是一份完整响应";
        EXPECT_TRUE(outcome.body.empty()) << "关闭流上的字节混进了正文";
        EXPECT_NE(outcome.errorMessage.find("STREAM_CLOSED"), std::string::npos) << outcome.errorMessage;
        const Http2Frame *goAway = findFrame(received.frames, Http2FrameType::GoAway, false);
        ASSERT_NE(goAway, nullptr) << "关闭流上的 DATA 按 §5.1 是连接错误，本端要交代一条 GOAWAY";
        Http2GoAwayPayload goAwayPayload;
        std::string        errorText;
        ASSERT_TRUE(parseHttp2GoAwayPayload(*goAway, goAwayPayload, &errorText)) << errorText;
        EXPECT_EQ(static_cast<std::uint16_t>(goAwayPayload.errorCode), static_cast<std::uint16_t>(Http2ErrorCode::StreamClosed))
                << "收尾之后来的 DATA 要报 STREAM_CLOSED，报成 PROTOCOL_ERROR 就把两种处置混成了一条";
        EXPECT_FALSE(outcome.isHealthyAtEnd) << "连接错误之后这条连接不该再算健康";
    }

    /**
     * @brief 过渡响应（1xx）要照收照解、但不算响应：字段丢弃，最终响应照常交付
     * @details RFC 9110 §15.2「客户端必须能解析最终响应之前收到的一条或多条 1xx」，§15.2.1 说 100 那条
     *          「客户端应当继续发请求并丢弃它」。h2 侧过去靠「带 :status 的那一段就清空旧头部」顺带把 1xx
     *          盖掉，看着像是对的，但过渡响应的状态码与字段会先落进这条流的响应记录里，而 RFC 9113 §6.2
     *          那两条畸形判据一条都没接（见后三条用例）
     * @note 证伪：把入站的过渡响应改回「当普通响应头处理」，本条与后面三条一起红
     */
    TEST(Http2ClientConnection, DiscardsInterimResponseBeforeTheFinalOne)
    {
        HpackEncoder      peerEncoder;
        const std::string interimBlock = peerEncoder.encode({HpackHeaderField{":status", "103"}, HpackHeaderField{"link", "</s.css>; rel=preload"}});
        const std::string finalBlock   = peerEncoder.encode({HpackHeaderField{":status", "200"}, HpackHeaderField{"content-type", "text/plain"}});
        const std::string script = makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, interimBlock) +
                                   makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, finalBlock) + makeFrame(Http2FrameType::Data, kHttp2FlagEndStream, 1U, "body");

        Core::EventLoop loop;
        int             clientDescriptor = -1;
        int             peerDescriptor   = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(clientDescriptor, peerDescriptor));

        PeerFrames            received;
        HeaderBlockRunOutcome outcome;
        auto                  peerWork   = runAnsweringPeer(loop, TcpStream(Core::AsyncSocket(loop, peerDescriptor)), received, script);
        auto                  clientWork = runLateFrameClient(loop, TcpStream(Core::AsyncSocket(loop, clientDescriptor)), outcome);
        static_cast<void>(peerWork.handle().resume());
        static_cast<void>(clientWork.handle().resume());
        loop.run();

        EXPECT_TRUE(outcome.isStarted) << "前奏没走完，请求根本没上路";
        ASSERT_EQ(outcome.statusCode, 200) << "失败原因：" << outcome.errorMessage;
        EXPECT_EQ(outcome.body, "body");
        ASSERT_EQ(outcome.headers.size(), 1U) << "过渡响应的字段混进了响应头部";
        EXPECT_EQ(outcome.headers[0].first, "content-type");
        EXPECT_TRUE(outcome.trailers.empty()) << "过渡响应的字段落进了尾字段那张表";
        EXPECT_TRUE(outcome.errorMessage.empty()) << outcome.errorMessage;
    }

    /**
     * @brief 带 END_STREAM 的过渡响应是畸形的：按流错误 PROTOCOL_ERROR 结掉这一条，连接留着
     * @details RFC 9113 §6.2 原句：「A HEADERS frame with the END_STREAM flag set that carries an
     *          informational status code is malformed」；§8.1.1 接着说畸形响应「MUST be treated as a
     *          stream error of type PROTOCOL_ERROR」，而「Clients MUST NOT accept a malformed response」。
     *          本端过去照收：状态码停在 100、这条流算收齐，调用方拿一个 100 当最终答案
     * @note 证伪：摘掉「过渡响应带 END_STREAM 即畸形」这一支，本条在状态码与 RST_STREAM 两处红
     */
    TEST(Http2ClientConnection, RejectsInterimResponseCarryingEndStream)
    {
        HpackEncoder      peerEncoder;
        const std::string interimBlock = peerEncoder.encode({HpackHeaderField{":status", "100"}});
        const std::string script       = makeFrame(Http2FrameType::Headers, static_cast<std::uint8_t>(kHttp2FlagEndHeaders | kHttp2FlagEndStream), 1U, interimBlock);

        Core::EventLoop loop;
        int             clientDescriptor = -1;
        int             peerDescriptor   = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(clientDescriptor, peerDescriptor));

        PeerFrames            received;
        HeaderBlockRunOutcome outcome;
        auto                  peerWork   = runAnsweringPeer(loop, TcpStream(Core::AsyncSocket(loop, peerDescriptor)), received, script);
        auto                  clientWork = runLateFrameClient(loop, TcpStream(Core::AsyncSocket(loop, clientDescriptor)), outcome);
        static_cast<void>(peerWork.handle().resume());
        static_cast<void>(clientWork.handle().resume());
        loop.run();

        EXPECT_TRUE(outcome.isStarted) << "前奏没走完，请求根本没上路";
        EXPECT_NE(outcome.statusCode, 100) << "带 END_STREAM 的过渡响应被当成了最终响应";
        EXPECT_FALSE(outcome.errorMessage.empty()) << "本端没交代这条流为什么被拒";
        const Http2Frame *reset = findFrame(received.frames, Http2FrameType::RstStream, false);
        ASSERT_NE(reset, nullptr) << "§8.1.1 要求按流错误处置，本端却一帧都没回";
        Http2RstStreamPayload resetPayload;
        std::string           errorText;
        ASSERT_TRUE(parseHttp2RstStreamPayload(*reset, resetPayload, &errorText)) << errorText;
        EXPECT_EQ(static_cast<std::uint16_t>(resetPayload.errorCode), static_cast<std::uint16_t>(Http2ErrorCode::ProtocolError))
                << "畸形响应要报 PROTOCOL_ERROR，报成别的码会把排查带去别处";
        EXPECT_EQ(findFrame(received.frames, Http2FrameType::GoAway, false), nullptr) << "畸形的响应只该结掉那一条流，不该牵连整条连接";
    }

    /**
     * @brief 最终状态码之后再来一段不带 END_STREAM 的头块是畸形的
     * @details RFC 9113 §6.2 原句：收到打开请求的那段头块、或收到最终（非信息性）状态码之后，再来一段
     *          不带 END_STREAM 的 HEADERS，MUST 按畸形处置（§8.1.1）。这一条同时盖住两种现场：过渡
     *          响应排在最终响应之后，以及尾部头块忘了带 END_STREAM（§8.8.5 的图里尾段那帧是
     *          「+ END_STREAM」）。本端过去把它当尾字段收下
     * @note 证伪：摘掉「最终状态码之后不带 END_STREAM 即畸形」这一支，本条在尾字段与 RST_STREAM 两处红
     */
    TEST(Http2ClientConnection, RejectsHeaderBlockWithoutEndStreamAfterTheFinalStatus)
    {
        HpackEncoder      peerEncoder;
        const std::string finalBlock = peerEncoder.encode({HpackHeaderField{":status", "200"}, HpackHeaderField{"content-type", "text/plain"}});
        const std::string lateBlock  = peerEncoder.encode({HpackHeaderField{"x-late", "yes"}});
        const std::string script     = makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, finalBlock) +
                                       makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, lateBlock) + makeFrame(Http2FrameType::Data, kHttp2FlagEndStream, 1U, "body");

        Core::EventLoop loop;
        int             clientDescriptor = -1;
        int             peerDescriptor   = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(clientDescriptor, peerDescriptor));

        PeerFrames            received;
        HeaderBlockRunOutcome outcome;
        auto                  peerWork   = runAnsweringPeer(loop, TcpStream(Core::AsyncSocket(loop, peerDescriptor)), received, script);
        auto                  clientWork = runLateFrameClient(loop, TcpStream(Core::AsyncSocket(loop, clientDescriptor)), outcome);
        static_cast<void>(peerWork.handle().resume());
        static_cast<void>(clientWork.handle().resume());
        loop.run();

        EXPECT_TRUE(outcome.isStarted) << "前奏没走完，请求根本没上路";
        EXPECT_TRUE(outcome.trailers.empty()) << "最终状态码之后不带 END_STREAM 的头块被当成了尾字段";
        EXPECT_FALSE(outcome.errorMessage.empty()) << "本端没交代这条流为什么被拒";
        const Http2Frame *reset = findFrame(received.frames, Http2FrameType::RstStream, false);
        ASSERT_NE(reset, nullptr) << "§8.1.1 要求按流错误处置";
        Http2RstStreamPayload resetPayload;
        std::string           errorText;
        ASSERT_TRUE(parseHttp2RstStreamPayload(*reset, resetPayload, &errorText)) << errorText;
        EXPECT_EQ(static_cast<std::uint16_t>(resetPayload.errorCode), static_cast<std::uint16_t>(Http2ErrorCode::ProtocolError));
        EXPECT_EQ(findFrame(received.frames, Http2FrameType::GoAway, false), nullptr) << "只该结掉这一条流";
    }

    /**
     * @brief 钉住：响应尾段里的 host 与 content-length 按畸形响应拒绝
     * @details RFC 9110 §6.5.1 把消息定界与路由字段列为不得作为 trailer 发送；服务端三条通道都已拒绝，
     *          客户端不限的话，下游把尾字段当头部读就会改变正文边界。
     */
    TEST(Http2ClientConnection, RejectsFramingAndRoutingFieldsInResponseTrailers)
    {
        for (const std::string &fieldName: {std::string{"content-length"}, std::string{"host"}})
        {
            HpackEncoder      peerEncoder;
            const std::string finalBlock   = peerEncoder.encode({HpackHeaderField{":status", "200"}, HpackHeaderField{"content-type", "text/plain"}});
            const std::string trailerBlock = peerEncoder.encode({HpackHeaderField{fieldName, "5"}});
            const std::string script       = makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, finalBlock) + makeFrame(Http2FrameType::Data, 0U, 1U, "body") +
                                             makeFrame(Http2FrameType::Headers, static_cast<std::uint8_t>(kHttp2FlagEndHeaders | kHttp2FlagEndStream), 1U, trailerBlock);

            const ScriptedResponseRun run = runScriptedResponse("GET", script);
            EXPECT_TRUE(run.outcome.trailers.empty()) << "尾字段 " << fieldName << " 被当成了可交付的 trailer";
            EXPECT_NE(run.outcome.errorMessage.find(fieldName), std::string::npos) << "失败原因没有点名字段：" << run.outcome.errorMessage;
            expectResetForStreamOne(run.received, Http2ErrorCode::ProtocolError);
            EXPECT_EQ(findFrame(run.received.frames, Http2FrameType::GoAway, false), nullptr) << "畸形响应只该结掉这一条流";
        }
    }

    /**
     * @brief 最终响应之后再来一段带 :status 的头块：按畸形响应结掉这条流
     * @details RFC 9113 §8.1 规定尾部头块不得含伪头，§8.1.1 要求把畸形响应按流错误
     *          PROTOCOL_ERROR 处置。过去这一支会把 `isFinalStatusReceived` 再置一次、`headers.clear()`
     *          抹掉已有响应头——调用方最后拿到的是第二段头块凭空给出的状态码，前面那份 200 连同它的
     *          字段一起消失，而且对端收不到任何拒绝的信号
     * @note 证伪：摘掉 `finishHeaderBlock` 里 `isFinalStatusReceived` 那道判据，状态码变成 500、
     *       响应头被清空、对端也看不到 RST_STREAM
     */
    TEST(Http2ClientConnection, RejectsStatusPseudoHeaderAfterTheFinalResponse)
    {
        HpackEncoder      peerEncoder;
        const std::string finalBlock  = peerEncoder.encode({HpackHeaderField{":status", "200"}, HpackHeaderField{"content-type", "text/plain"}});
        const std::string secondBlock = peerEncoder.encode({HpackHeaderField{":status", "500"}});
        const std::string script      = makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, finalBlock) +
                                        makeFrame(Http2FrameType::Headers, static_cast<std::uint8_t>(kHttp2FlagEndHeaders | kHttp2FlagEndStream), 1U, secondBlock);

        Core::EventLoop loop;
        int             clientDescriptor = -1;
        int             peerDescriptor   = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(clientDescriptor, peerDescriptor));

        PeerFrames            received;
        HeaderBlockRunOutcome outcome;
        auto                  peerWork   = runAnsweringPeer(loop, TcpStream(Core::AsyncSocket(loop, peerDescriptor)), received, script);
        auto                  clientWork = runLateFrameClient(loop, TcpStream(Core::AsyncSocket(loop, clientDescriptor)), outcome);
        static_cast<void>(peerWork.handle().resume());
        static_cast<void>(clientWork.handle().resume());
        loop.run();

        EXPECT_TRUE(outcome.isStarted) << "前奏没走完，请求根本没上路";
        EXPECT_NE(outcome.statusCode, 500) << "第二段带 :status 的头块把最终状态码盖掉了";
        ASSERT_EQ(outcome.headers.size(), 1U) << "最终响应的头部被第二段头块抹掉了";
        EXPECT_EQ(outcome.headers[0].first, "content-type");
        EXPECT_FALSE(outcome.errorMessage.empty()) << "本端没交代这条流为什么被拒";
        const Http2Frame *reset = findFrame(received.frames, Http2FrameType::RstStream, false);
        ASSERT_NE(reset, nullptr) << "§8.1.1 要求按流错误处置，本端却一帧都没回";
        Http2RstStreamPayload resetPayload;
        std::string           errorText;
        ASSERT_TRUE(parseHttp2RstStreamPayload(*reset, resetPayload, &errorText)) << errorText;
        EXPECT_EQ(static_cast<std::uint16_t>(resetPayload.errorCode), static_cast<std::uint16_t>(Http2ErrorCode::ProtocolError));
        EXPECT_EQ(findFrame(received.frames, Http2FrameType::GoAway, false), nullptr) << "畸形的响应只该结掉那一条流，不该牵连整条连接";
    }

    /**
     * @brief 一条只发过过渡响应就收尾的流，不能当成一份 100 的响应交上去
     * @details RFC 9113 §8.1：「A response stream starts with zero or more interim responses in HEADERS
     *          frames, followed by a HEADERS frame containing a final status code.」只有 1xx 就 END_STREAM
     *          等于没有最终状态码，按 §8.1.1 是畸形响应。本端过去把 100 连同随后那段正文一起交上去，
     *          调用方看到的是一个「状态码 100、还带正文」的响应
     * @note 证伪：摘掉「收齐时还没有最终状态码即畸形」这一支，本条在状态码与 RST_STREAM 两处红
     */
    TEST(Http2ClientConnection, RejectsAStreamThatEndsWithoutAFinalStatus)
    {
        HpackEncoder      peerEncoder;
        const std::string interimBlock = peerEncoder.encode({HpackHeaderField{":status", "100"}});
        const std::string script = makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, interimBlock) + makeFrame(Http2FrameType::Data, kHttp2FlagEndStream, 1U, "late");

        Core::EventLoop loop;
        int             clientDescriptor = -1;
        int             peerDescriptor   = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(clientDescriptor, peerDescriptor));

        PeerFrames            received;
        HeaderBlockRunOutcome outcome;
        auto                  peerWork   = runAnsweringPeer(loop, TcpStream(Core::AsyncSocket(loop, peerDescriptor)), received, script);
        auto                  clientWork = runLateFrameClient(loop, TcpStream(Core::AsyncSocket(loop, clientDescriptor)), outcome);
        static_cast<void>(peerWork.handle().resume());
        static_cast<void>(clientWork.handle().resume());
        loop.run();

        EXPECT_TRUE(outcome.isStarted) << "前奏没走完，请求根本没上路";
        EXPECT_NE(outcome.statusCode, 100) << "只有过渡响应的流被当成一份 100 的响应";
        EXPECT_FALSE(outcome.errorMessage.empty()) << "本端没交代这条流为什么被拒";
        const Http2Frame *reset = findFrame(received.frames, Http2FrameType::RstStream, false);
        ASSERT_NE(reset, nullptr) << "§8.1.1 要求按流错误处置";
        Http2RstStreamPayload resetPayload;
        std::string           errorText;
        ASSERT_TRUE(parseHttp2RstStreamPayload(*reset, resetPayload, &errorText)) << errorText;
        EXPECT_EQ(static_cast<std::uint16_t>(resetPayload.errorCode), static_cast<std::uint16_t>(Http2ErrorCode::ProtocolError));
        EXPECT_EQ(findFrame(received.frames, Http2FrameType::GoAway, false), nullptr) << "只该结掉这一条流";
    }

    /**
     * @brief END_STREAM 落在被 CONTINUATION 续的那帧 HEADERS 上时，这条流照样要算收齐
     * @details RFC 9113 §6.10 与 §8.8.5 的例子正是这个形状：「a HEADERS frame with the END_STREAM flag
     *          set can be followed by CONTINUATION frames that carry any remaining fragments of the field
     *          block」。本端过去只在 HEADERS 那一帧就地读 END_STREAM，而那一帧没带 END_HEADERS 时它会
     *          先去等 CONTINUATION、把这一位丢掉——头块收完也没人推进「收齐」，这条流只能被时限掐死，
     *          调用方拿到的是一句超时而不是一份完整的响应
     * @note 证伪：把 `isPendingEndStream` 的记账摘掉（CONTINUATION 收完时按「没有 END_STREAM」处理），
     *       本条在状态码那处红成超时
     */
    TEST(Http2ClientConnection, CompletesAResponseWhoseEndStreamRidesTheContinuedHeadersFrame)
    {
        HpackEncoder      peerEncoder;
        const std::string headerBlock = peerEncoder.encode({HpackHeaderField{":status", "200"}, HpackHeaderField{"content-type", "text/plain"}});
        // 头块切成两帧：第一帧带 END_STREAM 但不带 END_HEADERS，字段块的余下部分由 CONTINUATION 补齐
        const std::size_t splitAt = headerBlock.size() / 2;
        const std::string script  = makeFrame(Http2FrameType::Headers, kHttp2FlagEndStream, 1U, headerBlock.substr(0, splitAt)) +
                                    makeFrame(Http2FrameType::Continuation, kHttp2FlagEndHeaders, 1U, headerBlock.substr(splitAt));

        Core::EventLoop loop;
        int             clientDescriptor = -1;
        int             peerDescriptor   = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(clientDescriptor, peerDescriptor));

        PeerFrames            received;
        HeaderBlockRunOutcome outcome;
        auto                  peerWork   = runAnsweringPeer(loop, TcpStream(Core::AsyncSocket(loop, peerDescriptor)), received, script);
        auto                  clientWork = runLateFrameClient(loop, TcpStream(Core::AsyncSocket(loop, clientDescriptor)), outcome);
        static_cast<void>(peerWork.handle().resume());
        static_cast<void>(clientWork.handle().resume());
        loop.run();

        EXPECT_TRUE(outcome.isStarted) << "前奏没走完，请求根本没上路";
        ASSERT_EQ(outcome.statusCode, 200) << "失败原因：" << outcome.errorMessage;
        ASSERT_EQ(outcome.headers.size(), 1U) << "被续的那段头块要照常解出字段";
        EXPECT_EQ(outcome.headers[0].first, "content-type");
        EXPECT_TRUE(outcome.errorMessage.empty()) << outcome.errorMessage;
    }

    /**
     * @brief 头块没收完（缺 END_HEADERS）时插入的任何帧都按连接错误 PROTOCOL_ERROR 收口
     * @details RFC 9113 §6.10 的原句是「If the END_HEADERS flag is not set, this frame MUST be followed by
     *          another CONTINUATION frame. A receiver MUST treat the receipt of any other type of frame or a
     *          frame on a different stream as a connection error (Section 5.4.1) of type PROTOCOL_ERROR」。
     *          要紧的不是「多收了一帧」，而是 HPACK 的动态表是连接级的：对端按「先把这一段编完」的顺序
     *          更新表，本端却先解了插进来的那一段，此后每条响应都解歪——而解歪不报错，报出来的是别的流的
     *          字段。服务端侧（`Http2Connection::handleFrame`）早就有这道闸，出站这侧此前只按流记
     *          「在等 CONTINUATION」，插入的帧照收。两格分别是插入一条 DATA（同流但不是 CONTINUATION）
     *          与插入另一条流上的 HEADERS（§6.10 点名的第二种形状，也正是会让解码顺序错位的那一种）
     * @note 证伪：摘掉 `handleFrame` 顶上那道闸，两格各红两处——格一 1940（状态码仍是 200）与 1923
     *       （本端一条 GOAWAY 都没交代），格二 1949 与同一处 1923。闸里「必须是同一条流」那半句没有独立的
     *       突变：放过它的形状是「别的流上的 CONTINUATION」，而那条流在本端压根不存在，会先被既有的
     *       「没有前置 HEADERS 的 CONTINUATION」那道判据拦下，两处红的都是同一个 PROTOCOL_ERROR，分不出来；
     *       「同流的 CONTINUATION 照常放行」这半边由 CompletesAResponseWhoseEndStreamRidesTheContinuedHeadersFrame 看着
     */
    TEST(Http2ClientConnection, RefusesAnyFrameInsertedIntoAnUnfinishedHeaderBlock)
    {
        HpackEncoder      peerEncoder;
        const std::string headerBlock = peerEncoder.encode({HpackHeaderField{":status", "200"}, HpackHeaderField{"content-type", "text/plain"}});
        const std::size_t splitAt     = headerBlock.size() / 2;
        // 第一帧不带 END_HEADERS：这一段头块要到 CONTINUATION 才收得完
        const std::string unfinishedHead = makeFrame(Http2FrameType::Headers, 0U, 1U, headerBlock.substr(0, splitAt));
        const std::string continuation   = makeFrame(Http2FrameType::Continuation, kHttp2FlagEndHeaders, 1U, headerBlock.substr(splitAt));

        const auto runScript = [](const std::string &script)
        {
            Core::EventLoop loop;
            int             clientDescriptor = -1;
            int             peerDescriptor   = -1;
            EXPECT_TRUE(Platform::FileDescriptor::createPair(clientDescriptor, peerDescriptor));
            PeerFrames            received;
            HeaderBlockRunOutcome outcome;
            auto                  peerWork   = runAnsweringPeer(loop, TcpStream(Core::AsyncSocket(loop, peerDescriptor)), received, script);
            auto                  clientWork = runLateFrameClient(loop, TcpStream(Core::AsyncSocket(loop, clientDescriptor)), outcome);
            static_cast<void>(peerWork.handle().resume());
            static_cast<void>(clientWork.handle().resume());
            loop.run();
            return std::make_pair(received, outcome);
        };

        // 两格共用这一段判据。刻意用 ADD_FAILURE／EXPECT 而不是 ASSERT：第一格一红就中止整个用例的话，
        // 第二格的红就归不出来（突变实测过一次：ASSERT 让「插入 DATA」那一格吃掉了整条用例的失败）
        const auto expectProtocolErrorGoAway = [](const PeerFrames &peerFrames)
        {
            const Http2Frame *goAway = findFrame(peerFrames.frames, Http2FrameType::GoAway, false);
            if (goAway == nullptr)
            {
                ADD_FAILURE() << "§6.10 要求按连接错误处置，本端却什么也没交代";
                return;
            }
            Http2GoAwayPayload goAwayPayload;
            std::string        errorText;
            if (!parseHttp2GoAwayPayload(*goAway, goAwayPayload, &errorText))
            {
                ADD_FAILURE() << "本端交代的 GOAWAY 解不开：" << errorText;
                return;
            }
            EXPECT_EQ(static_cast<std::uint16_t>(goAwayPayload.errorCode), static_cast<std::uint16_t>(Http2ErrorCode::ProtocolError));
        };

        // 格一：同一条流上插一帧 DATA
        {
            const auto [received, outcome] = runScript(unfinishedHead + makeFrame(Http2FrameType::Data, 0U, 1U, "x") + continuation);
            EXPECT_TRUE(outcome.isStarted) << "前奏没走完，请求根本没上路";
            EXPECT_NE(outcome.statusCode, 200) << "插进来的帧被放过了：这段头块与 HPACK 上下文已经错位";
            expectProtocolErrorGoAway(received);
        }

        // 格二：插一条别的流上的完整 HEADERS——正是会让解码顺序与对端的编码顺序错开的那一种
        {
            HpackEncoder      otherEncoder;
            const std::string otherBlock   = otherEncoder.encode({HpackHeaderField{":status", "500"}});
            const auto [received, outcome] = runScript(unfinishedHead + makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 3U, otherBlock) + continuation);
            EXPECT_NE(outcome.statusCode, 200) << "别的流上的头块被先解了：本端的动态表从此与对端不同步";
            EXPECT_NE(outcome.statusCode, 500) << "那条插进来的响应压根不属于本端开过的流";
            expectProtocolErrorGoAway(received);
        }
    }

    /**
     * @brief 只有 §8.7 那两种形状才算「对端保证没处理过」，别的 RST 与答过话的流都不算
     * @details RFC 9113 §8.7 给了客户端两个「这条请求没被处理过」的保证：REFUSED_STREAM（§6.4：「the
     *          stream is being closed prior to any processing having occurred. Any request that was sent
     *          on the reset stream can be safely retried」）与 GOAWAY 的 last-stream-id（「Requests on
     *          streams with higher numbers are therefore guaranteed to be safe to retry」），并明写
     *          「clients MAY automatically retry them, even those with non-idempotent methods」。本端过去
     *          把任何 RST_STREAM 都记成「对端答过话」，于是服务端优雅停机时被拒的那个 POST 只会失败一次，
     *          而规范说它本该被安全重试
     * @note 证伪：把 REFUSED_STREAM 那一支改回「一律记成对端答过话」，格一红；把 GOAWAY 那一支的保证摘掉，
     *       格三红；把「答过话就不认保证」这道防御摘掉，格四红；把健康位里「对端没通告收尾」那一项摘掉，
     *       格三红在 isHealthyAtEnd 上（池会继续把这条正在排空的连接派出去）；把该项写成「任何 RST 都不健康」，
     *       格一红——一条流被复位不等于整条连接用完
     */
    TEST(Http2ClientConnection, MarksOnlyTheSpecGuaranteedUnprocessedShapesAsRetryable)
    {
        const auto runScript = [](const std::string &script)
        {
            Core::EventLoop loop;
            int             clientDescriptor = -1;
            int             peerDescriptor   = -1;
            EXPECT_TRUE(Platform::FileDescriptor::createPair(clientDescriptor, peerDescriptor));
            PeerFrames            received;
            HeaderBlockRunOutcome outcome;
            auto                  peerWork   = runAnsweringPeer(loop, TcpStream(Core::AsyncSocket(loop, peerDescriptor)), received, script);
            auto                  clientWork = runLateFrameClient(loop, TcpStream(Core::AsyncSocket(loop, clientDescriptor)), outcome);
            static_cast<void>(peerWork.handle().resume());
            static_cast<void>(clientWork.handle().resume());
            loop.run();
            return outcome;
        };

        // 格一：REFUSED_STREAM
        const HeaderBlockRunOutcome refused = runScript(encodeHttp2RstStreamFrame(Http2RstStreamPayload{.errorCode = Http2ErrorCode::RefusedStream}, 1U));
        EXPECT_TRUE(refused.isStarted) << "前奏没走完，请求根本没上路";
        EXPECT_EQ(refused.statusCode, 0);
        EXPECT_FALSE(refused.isAnyByteReceived) << "REFUSED_STREAM 的意思正是「没处理过」，不该记成对端答过话";
        EXPECT_TRUE(refused.isGuaranteedUnprocessed) << "§8.7 的保证没被认出来：优雅停机里被拒的非幂等请求会白失败一次";
        EXPECT_TRUE(refused.isHealthyAtEnd) << "一条流被 RST 不等于整条连接用完：这条连接上别的流照旧，池不该就此丢掉它";

        // 格二：CANCEL 不带这个保证（对端动过手，可能已经执行过）
        const HeaderBlockRunOutcome cancelled = runScript(encodeHttp2RstStreamFrame(Http2RstStreamPayload{.errorCode = Http2ErrorCode::Cancel}, 1U));
        EXPECT_FALSE(cancelled.isGuaranteedUnprocessed) << "只有 REFUSED_STREAM 才是「没处理过」，CANCEL 不是";
        EXPECT_TRUE(cancelled.isAnyByteReceived);

        // 格三：GOAWAY 的 last-stream-id 低于本条流号
        const HeaderBlockRunOutcome goAway = runScript(encodeHttp2GoAwayFrame(Http2GoAwayPayload{.lastStreamId = 0U, .errorCode = Http2ErrorCode::NoError}));
        EXPECT_TRUE(goAway.isGuaranteedUnprocessed) << "§8.7：last-stream-id 之上的流保证可以安全重试";
        EXPECT_FALSE(goAway.isAnyByteReceived);
        EXPECT_FALSE(goAway.isHealthyAtEnd) << "§6.8：收到 GOAWAY 之后本端不得再在这条连接上开新流，"
                                               "而健康位还报真就意味着池会一直把它派出去、每次取用都先撞一次失败再换连接";

        // 格四：对端答过话之后再来 REFUSED_STREAM——那是它违反 §8.7 的 MUST NOT，本端不认这个保证
        HpackEncoder                peerEncoder;
        const std::string           headBlock           = peerEncoder.encode({HpackHeaderField{":status", "200"}});
        const HeaderBlockRunOutcome answeredThenRefused = runScript(makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, headBlock) +
                                                                    encodeHttp2RstStreamFrame(Http2RstStreamPayload{.errorCode = Http2ErrorCode::RefusedStream}, 1U));
        EXPECT_EQ(answeredThenRefused.statusCode, 200) << "已经解出的响应不该被随后那帧 RST 抹掉";
        EXPECT_TRUE(answeredThenRefused.isAnyByteReceived);
        EXPECT_FALSE(answeredThenRefused.isGuaranteedUnprocessed) << "对端答过话又说没处理过：不能拿它的话把非幂等请求做两遍";
    }

    /**
     * @brief 钉住：响应已 END_STREAM，对端又来一帧 DATA 时按连接错误 STREAM_CLOSED 收口，且不接正文
     * @details §5.1 的「closed」段：双向 END_STREAM 之后这条流不再有下一个字节，对端还发就是违规。
     *          入站侧早按这一条判死（`Http2Connection` 里同文判据），出站侧过去却把它当正文的续段
     *          append 上去——放远看就是响应体注入：服务端宣告完长度之后再塞一段，本端交回调用方的
     *          长度比流上宣告的长，且没有任何一处会报错。判据两条：交回的正文仍是 END_STREAM 之前
     *          那一段，本端按 §6.8 交代一条带 STREAM_CLOSED 的 GOAWAY。
     */
    TEST(Http2ClientConnection, RejectsDataThatArrivesAfterTheResponseEnded)
    {
        HpackEncoder      peerEncoder;
        const std::string headBlock = peerEncoder.encode({HpackHeaderField{":status", "200"}});
        const std::string script = makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, headBlock) + makeFrame(Http2FrameType::Data, kHttp2FlagEndStream, 1U, "keep-me") +
                                   makeFrame(Http2FrameType::Data, 0U, 1U, "injected");

        Core::EventLoop loop;
        int             clientDescriptor = -1;
        int             peerDescriptor   = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(clientDescriptor, peerDescriptor));

        PeerFrames            received;
        HeaderBlockRunOutcome outcome;
        auto                  peerWork   = runAnsweringPeer(loop, TcpStream(Core::AsyncSocket(loop, peerDescriptor)), received, script);
        auto                  clientWork = runLateFrameClient(loop, TcpStream(Core::AsyncSocket(loop, clientDescriptor)), outcome);
        static_cast<void>(peerWork.handle().resume());
        static_cast<void>(clientWork.handle().resume());
        loop.run();

        EXPECT_TRUE(outcome.isStarted) << "前奏没走完，请求根本没上路";
        EXPECT_EQ(outcome.body, "keep-me") << "收齐之后来的字节被接进了正文：" << outcome.body;
        const Http2Frame *goAway = findFrame(received.frames, Http2FrameType::GoAway, false);
        ASSERT_NE(goAway, nullptr) << "本端静默关掉通路，对端不知道为什么（§6.8 要交代 GOAWAY）";
        Http2GoAwayPayload goAwayPayload;
        std::string        errorText;
        ASSERT_TRUE(parseHttp2GoAwayPayload(*goAway, goAwayPayload, &errorText)) << errorText;
        EXPECT_EQ(static_cast<std::uint16_t>(goAwayPayload.errorCode), static_cast<std::uint16_t>(Http2ErrorCode::StreamClosed))
                << "越界的一帧要报 STREAM_CLOSED，报成别的码会把排查带去别处";
    }

    /**
     * @brief 钉住：响应已 END_STREAM，对端又来一段 HEADERS 时同样按 STREAM_CLOSED 收口，且不接头部
     * @details 尾部头块（trailers）legal 的写法是「它自己带 END_STREAM、且在响应收齐之前到」；收齐之后
     *          再来的头块不是尾部，而是往一条已关闭的流上动手脚。这一支比 DATA 那一支更隐蔽：上一条
     *          用例钉的正是「尾部要接不要清」，若把「已收齐后的头块」也一并接上去，对端就能往响应的
     *          头部名单里追加调用方从没打算接受的字段。判据两条：头部名单还只有响应头部那一条，
     *          GOAWAY 里带 STREAM_CLOSED。
     */
    TEST(Http2ClientConnection, RejectsHeadersThatArriveAfterTheResponseEnded)
    {
        HpackEncoder      peerEncoder;
        const std::string headBlock = peerEncoder.encode({HpackHeaderField{":status", "200"}, HpackHeaderField{"content-type", "text/plain"}});
        const std::string lateBlock = peerEncoder.encode({HpackHeaderField{"x-injected", "yes"}});
        const std::string script    = makeFrame(Http2FrameType::Headers, static_cast<std::uint8_t>(kHttp2FlagEndHeaders | kHttp2FlagEndStream), 1U, headBlock) +
                                      makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, lateBlock);

        Core::EventLoop loop;
        int             clientDescriptor = -1;
        int             peerDescriptor   = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(clientDescriptor, peerDescriptor));

        PeerFrames            received;
        HeaderBlockRunOutcome outcome;
        auto                  peerWork   = runAnsweringPeer(loop, TcpStream(Core::AsyncSocket(loop, peerDescriptor)), received, script);
        auto                  clientWork = runLateFrameClient(loop, TcpStream(Core::AsyncSocket(loop, clientDescriptor)), outcome);
        static_cast<void>(peerWork.handle().resume());
        static_cast<void>(clientWork.handle().resume());
        loop.run();

        EXPECT_TRUE(outcome.isStarted) << "前奏没走完，请求根本没上路";
        ASSERT_EQ(outcome.headers.size(), 1U) << "收齐之后的头块被当成尾部接上了";
        EXPECT_EQ(outcome.headers[0].first, "content-type") << "头部名单里多出来的那一条是：" << outcome.headers[0].first;
        const Http2Frame *goAway = findFrame(received.frames, Http2FrameType::GoAway, false);
        ASSERT_NE(goAway, nullptr) << "本端静默关掉通路，对端不知道为什么（§6.8 要交代 GOAWAY）";
        Http2GoAwayPayload goAwayPayload;
        std::string        errorText;
        ASSERT_TRUE(parseHttp2GoAwayPayload(*goAway, goAwayPayload, &errorText)) << errorText;
        EXPECT_EQ(static_cast<std::uint16_t>(goAwayPayload.errorCode), static_cast<std::uint16_t>(Http2ErrorCode::StreamClosed))
                << "越界的一段头块要报 STREAM_CLOSED，报成 COMPRESSION_ERROR 会把排查带去 HPACK 那边";
    }

    /**
     * @brief 钉住：没等到 END_STREAM 的响应不算收齐，即便状态码已经解出来
     * @details 对端先回一句 200 和一段 DATA 就再没下文（这里由请求时限把通路掐断来制造），本端手里
     *          确实有「200」——但把它连同半截正文当成一次成功响应交出去，是最坏的结局：调用方看不出
     *          自己拿到的是残缺正文，正文短了、校验失败了都只能事后猜。判据三条一起看：状态码保留
     *          （排查时要看得出是对端半路没写完）、isOk() 为假、失败原因非空。
     */
    TEST(Http2ClientConnection, RejectsAResponseThatNeverGotEndStream)
    {
        Core::EventLoop loop;
        int             clientDescriptor = -1;
        int             peerDescriptor   = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(clientDescriptor, peerDescriptor));

        TruncatedRunOutcome outcome;
        auto                peerWork   = runTruncatingPeer(loop, TcpStream(Core::AsyncSocket(loop, peerDescriptor)));
        auto                clientWork = runTruncatedClient(loop, TcpStream(Core::AsyncSocket(loop, clientDescriptor)), outcome);
        static_cast<void>(peerWork.handle().resume());
        static_cast<void>(clientWork.handle().resume());
        loop.run();

        EXPECT_TRUE(outcome.isStarted) << "前奏没走完，后面的判据无从谈起";
        EXPECT_EQ(outcome.statusCode, 200) << "已解出的状态码要留着：它说明这是「截断」而不是「什么都没收到」";
        EXPECT_EQ(outcome.body, "half-body") << "半截正文本身要原样交回来，正文长度：" << outcome.body.size();
        EXPECT_FALSE(outcome.isOk) << "没有 END_STREAM 就不是一个收齐的响应，200 也不能算成功";
        EXPECT_FALSE(outcome.errorMessage.empty()) << "判成失败就得给一句原因，否则调用方不知道断在哪";
    }

    /**
     * @brief 钉住：两条大正文同时堵在写上时，后到的那个排队等写权，不去撞开第二条写
     * @details 通路读只能有一个等待者，这一点由驱动租约管住了；写没有这个限制，但「一次 send 只送一段
     *          字节」意味着两个协程同时在写会把同一帧的字节撕成两段交错送出去，而传输层的等待器一个
     *          方向只登记一个等待者——第二个会当场撞出用法错误，本层把它折成「通路不可用」，一条好好的
     *          连接就因为没人读套接字而死掉了。判据两条各拦一种失效：连接仍然可用（没被第二次写撞死）、
     *          对端解帧无错（字节没被撕开）。
     */
    TEST(Http2ClientConnection, KeepsTheConnectionUsableWhileTwoWritersAreStalled)
    {
        Core::EventLoop loop;
        int             clientDescriptor = -1;
        int             peerDescriptor   = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(clientDescriptor, peerDescriptor));

        PeerFrames               received;
        ContendedWriteRunOutcome outcome;
        auto                     peerWork   = runSlowDrainingPeer(loop, TcpStream(Core::AsyncSocket(loop, peerDescriptor)), received, std::chrono::milliseconds{200});
        auto                     clientWork = runContendedWriteClient(loop, TcpStream(Core::AsyncSocket(loop, clientDescriptor)), outcome, 512U * 1024U);
        static_cast<void>(peerWork.handle().resume());
        static_cast<void>(clientWork.handle().resume());
        loop.run();

        EXPECT_TRUE(outcome.isStarted) << "前奏没走完，两条请求根本没机会上路";
        ASSERT_EQ(outcome.inFlightWhileStalled, 2U) << "两条大正文没能同时在途：这条用例没测到并发写";
        EXPECT_TRUE(outcome.isHealthyWhileStalled) << "第二个写协程撞开了同一条通路的写：连接被自己人判死了";
        EXPECT_EQ(outcome.finishedRequestCount, 2U) << "两条请求都该在自己的时限到点后收口，不能被写权挂住";
        EXPECT_TRUE(received.errorText.empty()) << "对端解帧报错，说明写出去的字节被撕开了：" << received.errorText;

        // 同一趟顺带钉住连接级窗口的账：本端通告的是流级大窗口，连接窗口仍是协议默认的 65535，而对端
        // 一次 WINDOW_UPDATE 都没发 —— 两条流合起来发的 DATA 就不能越过那 65535 字节。窗口是在写之前
        // 扣还是之后扣，差别正在这里：之后扣的话第二条看到的还是满窗，两条各发一轮就越了界
        std::size_t dataPayloadByteCount = 0;
        for (const Http2Frame &frame: received.frames)
        {
            if (frame.header.type == Http2FrameType::Data)
            {
                dataPayloadByteCount += frame.payload.size();
            }
        }
        EXPECT_LE(dataPayloadByteCount, 65535U) << "越过对端连接发送窗口：" << dataPayloadByteCount << " 字节";
    }

    /**
     * @brief 钉住写权：两条流真的同时堵在套接字写上时，连接不能被自己人判死
     * @details 上一条靠「对端晚点才开始读」限制总量，顺带钉住连接窗口；这一条把连接窗口也续到 8 MiB
     *          并且一个字节都不读，让两条 8 MiB 的正文确实堆在套接字发送缓冲上——只有堵在那里，
     *          「第二个写协程自己去碰通路」这件事才会发生。传输层的等待器一个方向只登记一个等待者，
     *          第二个会撞出用法错误，本层把它折成「通路不可用」：一条只是没人读的连接就此死掉。
     *          判据取堵在那儿那一刻的采样：连接仍算可用、两条流都还在途。
     */
    TEST(Http2ClientConnection, QueuesSecondWriterWhileTheSocketBufferIsFull)
    {
        Core::EventLoop loop;
        int             clientDescriptor = -1;
        int             peerDescriptor   = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(clientDescriptor, peerDescriptor));

        ContendedWriteRunOutcome outcome;
        auto                     peerWork   = runNeverReadingPeer(loop, TcpStream(Core::AsyncSocket(loop, peerDescriptor)), std::chrono::milliseconds{600});
        auto                     clientWork = runContendedWriteClient(loop, TcpStream(Core::AsyncSocket(loop, clientDescriptor)), outcome, 8U * 1024U * 1024U);
        static_cast<void>(peerWork.handle().resume());
        static_cast<void>(clientWork.handle().resume());
        loop.run();

        EXPECT_TRUE(outcome.isStarted) << "前奏没走完，两条请求根本没机会上路";
        ASSERT_EQ(outcome.inFlightWhileStalled, 2U) << "两条大正文没能同时在途：这条用例没测到并发写";
        EXPECT_TRUE(outcome.isHealthyWhileStalled) << "第二个写协程自己去碰了通路，把一条只是没人读的连接判死了";
        EXPECT_EQ(outcome.finishedRequestCount, 2U) << "两条请求都该在自己的时限到点后收口";
    }

    /**
     * @brief 钉住：对端 SETTINGS 的越界取值一条都不能落进账本，且收场要带 GOAWAY 说明原因
     * @details 三条各踩中 §6.5.2 的一档：MAX_FRAME_SIZE 低于下界（本端按它切正文，收到 0 就是每帧 0
     *          字节的死循环）、INITIAL_WINDOW_SIZE 越过 2^31-1、ENABLE_PUSH 不是布尔。判据两条一起看：
     *          start() 必须失败，且本端要说出一条带对应错误码的 GOAWAY——只把连接判死而不吭声，对端
     *          只看到一个断掉的通路，排查时什么也问不出来。
     */
    TEST(Http2ClientConnection, RejectsIllegalPeerSettingsWithGoAway)
    {
        /// 一条越界的 SETTINGS 参数，连同本端应当回的错误码
        struct IllegalSetting
        {
            const char            *label;        ///< 失败信息里说清踩了哪一档
            Http2SettingIdentifier identifier;   ///< 参数标识
            std::uint32_t          value;        ///< 越界取值
            Http2ErrorCode         expectedCode; ///< 本端该在 GOAWAY 里带的错误码
        };
        const std::vector<IllegalSetting> illegalSettings = {
                IllegalSetting{"MAX_FRAME_SIZE 低于下界", Http2SettingIdentifier::MaxFrameSize, 1U, Http2ErrorCode::ProtocolError},
                IllegalSetting{"INITIAL_WINDOW_SIZE 越过 2^31-1", Http2SettingIdentifier::InitialWindowSize, 0x80000000U, Http2ErrorCode::FlowControlError},
                IllegalSetting{"ENABLE_PUSH 不是布尔", Http2SettingIdentifier::EnablePush, 2U, Http2ErrorCode::ProtocolError},
        };

        for (const IllegalSetting &entry: illegalSettings)
        {
            int clientDescriptor = -1;
            int peerDescriptor   = -1;
            ASSERT_TRUE(Platform::FileDescriptor::createPair(clientDescriptor, peerDescriptor)) << entry.label;

            Core::EventLoop loop;
            PeerFrames      received;
            bool            isStarted  = true;
            auto            peerWork   = runOpeningPeer(loop, TcpStream(Core::AsyncSocket(loop, peerDescriptor)), received, singleSettingFrameBytes(entry.identifier, entry.value));
            auto            clientWork = runBadSettingsClient(loop, TcpStream(Core::AsyncSocket(loop, clientDescriptor)), isStarted);
            static_cast<void>(peerWork.handle().resume());
            static_cast<void>(clientWork.handle().resume());
            loop.run();

            EXPECT_FALSE(isStarted) << entry.label << "：越界的通告被当合法参数收下了";
            const Http2Frame *goAway = findFrame(received.frames, Http2FrameType::GoAway, false);
            ASSERT_NE(goAway, nullptr) << entry.label << "：本端判死却没按 §6.8 发 GOAWAY，对端只看到一个断掉的连接";
            Http2GoAwayPayload payload;
            std::string        errorText;
            ASSERT_TRUE(parseHttp2GoAwayPayload(*goAway, payload, &errorText)) << errorText;
            EXPECT_EQ(static_cast<std::uint16_t>(payload.errorCode), static_cast<std::uint16_t>(entry.expectedCode))
                    << entry.label << "：GOAWAY 里的错误码不对，现场会顺着错方向查";
            EXPECT_EQ(payload.lastStreamId, 0U) << entry.label << "：还没提过任何流，last-stream-id 该是 0";
        }
    }

    /**
     * @brief 钉住：对端用一串 CONTINUATION 洪泛头块时，本端在撑爆内存之前收口
     * @details 帧上限只钳得住单帧，攒起来的头块可以一段一段无限续——不设闸门就是一个远端可打的内存
     *          DoS。两条判据：这次请求必须以失败收场（半个头块不能当响应交回调用方），且要按 §6.8 回
     *          一条 ENHANCE_YOUR_CALM 的 GOAWAY。只结这条流不行：本端不肯存下的片段交不给 HPACK
     *          解码器，两边的动态表就此错位，留着连接只会让后面每条响应都解歪。
     */
    TEST(Http2ClientConnection, RefusesToBufferAnOverSizedHeaderBlock)
    {
        const std::string flood = makeFrame(Http2FrameType::Settings, 0U, 0U, {}) + makeFrame(Http2FrameType::Headers, 0U, 1U, std::string(8192U, 'x')) +
                                  makeFrame(Http2FrameType::Continuation, 0U, 1U, std::string(8193U, 'x'));

        Core::EventLoop loop;
        int             clientDescriptor = -1;
        int             peerDescriptor   = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(clientDescriptor, peerDescriptor));

        PeerFrames        received;
        RawPairRunOutcome outcome;
        auto              peerWork   = runOpeningPeer(loop, TcpStream(Core::AsyncSocket(loop, peerDescriptor)), received, flood);
        auto              clientWork = runRawPairClient(loop, TcpStream(Core::AsyncSocket(loop, clientDescriptor)), outcome);
        static_cast<void>(peerWork.handle().resume());
        static_cast<void>(clientWork.handle().resume());
        loop.run();

        EXPECT_EQ(outcome.statusCode, 0) << "越界的头块被当响应收了：" << outcome.errorMessage;
        EXPECT_FALSE(outcome.errorMessage.empty()) << "收场原因必须带回给调用方";
        const Http2Frame *goAway = findFrame(received.frames, Http2FrameType::GoAway, false);
        ASSERT_NE(goAway, nullptr) << "本端静默关掉通路，对端不知道为什么";
        Http2GoAwayPayload payload;
        std::string        errorText;
        ASSERT_TRUE(parseHttp2GoAwayPayload(*goAway, payload, &errorText)) << errorText;
        EXPECT_EQ(static_cast<std::uint16_t>(payload.errorCode), static_cast<std::uint16_t>(Http2ErrorCode::EnhanceYourCalm))
                << "内存闸门触发的收口要报 ENHANCE_YOUR_CALM，报成协议错误会把排查带去别处";
    }

    /**
     * @brief 钉住：响应正文越过本端上限时只结这一条流，且本端不再往里存字节
     * @details 与上面「头块洪泛」那条的处置正好相反，理由是责任方不同：头块存不下会让两边的 HPACK
     *          动态表错位，留着连接只会让后面每条响应都解歪，那必须收整条连接；正文越界是本端自己的
     *          胃口，对端没犯任何法，收连接等于把一个 DoS 防护做成一次自我伤害——同连接上别人的
     *          请求全跟着丢。三条判据：请求以失败收场且原因点名这是本端上限；本端留在内存里的正文
     *          不超过上限（越过之后还继续 append，闸门就形同虚设——对端收到 RST 之前那几段照样会到）；
     *          连接还算健康。
     */
    TEST(Http2ClientConnection, RejectsResponseBodyBeyondTheClientLimitWithoutClosingTheConnection)
    {
        constexpr std::size_t kLimitByteCount = 8192U;
        constexpr std::size_t kChunkByteCount = 4096U;
        constexpr std::size_t kChunkCount     = 5U; ///< 两倍的量，明显越过上限

        Core::EventLoop loop;
        int             clientDescriptor = -1;
        int             peerDescriptor   = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(clientDescriptor, peerDescriptor));

        BodyLimitRunOutcome outcome;
        auto                peerWork   = runFloodedBodyPeer(TcpStream(Core::AsyncSocket(loop, peerDescriptor)), kChunkByteCount, kChunkCount);
        auto                clientWork = runBodyLimitClient(loop, TcpStream(Core::AsyncSocket(loop, clientDescriptor)), kLimitByteCount, outcome);
        static_cast<void>(peerWork.handle().resume());
        static_cast<void>(clientWork.handle().resume());
        loop.run();

        ASSERT_TRUE(outcome.isStarted) << "前奏没走完，后面的判据都没有前提";
        // 状态码确实是 200：头块收齐了，越界发生在正文上。所以判据不能看状态码，得看这次收场算不算成功
        EXPECT_EQ(outcome.statusCode, 200) << "对端的 :status 200 本该照收，越界的只是正文";
        EXPECT_FALSE(outcome.isOk) << "越过本端上限的正文被当成功收了：" << outcome.errorMessage;
        EXPECT_NE(outcome.errorMessage.find("上限"), std::string::npos) << "原因要说清是「本端的上限」而不是对端犯规：" << outcome.errorMessage;
        EXPECT_LE(outcome.body.size(), kLimitByteCount) << "越过之后还在往里存字节：留下了 " << outcome.body.size() << " 字节";
        EXPECT_TRUE(outcome.isHealthyAfterBreach) << "本端的胃口问题收掉了整条连接：同连接上别的流被连坐";
    }

    /**
     * @brief 钉住：正文越限那一帧带 END_STREAM 且声明长度不符，也只发一枚 CANCEL
     * @details 越限先按本端胃口发 CANCEL；随后若再按 content-length 不符发 PROTOCOL_ERROR，
     *          对端会收到两枚互相矛盾的复位。第一枚已经终止这条流，后续判据不再执行。
     */
    TEST(Http2ClientConnection, SendsOnlyOneResetWhenTheOverLimitDataAlsoEndsTheStream)
    {
        HpackEncoder      peerEncoder;
        const std::string finalBlock = peerEncoder.encode({HpackHeaderField{":status", "200"}, HpackHeaderField{"content-length", "100"}});
        const std::string script =
                makeFrame(Http2FrameType::Headers, kHttp2FlagEndHeaders, 1U, finalBlock) + makeFrame(Http2FrameType::Data, kHttp2FlagEndStream, 1U, std::string(2048, 'x'));

        Core::EventLoop loop;
        int             clientDescriptor = -1;
        int             peerDescriptor   = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(clientDescriptor, peerDescriptor));

        PeerFrames                    received;
        HeaderBlockRunOutcome         outcome;
        Http2ClientConnection::Config config;
        config.maximumResponseBodyBytes = 1024;
        auto peerWork                   = runAnsweringPeer(loop, TcpStream(Core::AsyncSocket(loop, peerDescriptor)), received, script);
        auto clientWork                 = runScriptedClientWithConfig(loop, TcpStream(Core::AsyncSocket(loop, clientDescriptor)), config, outcome);
        static_cast<void>(peerWork.handle().resume());
        static_cast<void>(clientWork.handle().resume());
        loop.run();

        ASSERT_TRUE(outcome.isStarted);
        EXPECT_FALSE(outcome.isOk);
        EXPECT_NE(outcome.errorMessage.find("上限"), std::string::npos) << "第二枚复位把原因换成了长度不符：" << outcome.errorMessage;
        const std::size_t resetCount = static_cast<std::size_t>(
                std::count_if(received.frames.begin(), received.frames.end(), [](const Http2Frame &frame) { return frame.header.type == Http2FrameType::RstStream; }));
        EXPECT_EQ(resetCount, 1U) << "同一帧越限发出了多枚 RST";
        expectResetForStreamOne(received, Http2ErrorCode::Cancel);
    }

    /**
     * @brief 钉住：一条连接上同时跑两条请求，且响应按流号各归各的
     * @details 对端收齐两条 HEADERS 才开始回答，并按倒序作答——本端要是把两条排成队，第一条永远
     *          等不到「两条都到」；本端要是按到达顺序而不是按流号分发响应，正文就会串到另一条请求上。
     *          两条判据都是结构性的，不靠计时，慢机器上不会假绿也不会假红。
     */
    TEST(Http2ClientConnection, ServesTwoConcurrentRequestsOnOneConnection)
    {
        Core::EventLoop loop;
        int             clientDescriptor = -1;
        int             peerDescriptor   = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(clientDescriptor, peerDescriptor));

        std::vector<std::pair<std::uint32_t, std::string>> openedRequests;
        MultiplexRunOutcome                                outcome;
        auto                                               peerWork   = runMultiplexPeer(TcpStream(Core::AsyncSocket(loop, peerDescriptor)), openedRequests);
        auto                                               clientWork = runMultiplexTask(loop, TcpStream(Core::AsyncSocket(loop, clientDescriptor)), outcome);
        static_cast<void>(peerWork.handle().resume());
        static_cast<void>(clientWork.handle().resume());
        loop.run();

        ASSERT_TRUE(outcome.isStarted) << "连接前奏没走完";
        ASSERT_EQ(outcome.bodies.size(), 2U);
        EXPECT_TRUE(outcome.errors[0].empty()) << "第一条失败：" << outcome.errors[0];
        EXPECT_TRUE(outcome.errors[1].empty()) << "第二条失败：" << outcome.errors[1];
        ASSERT_EQ(openedRequests.size(), 2U) << "对端没能同时收到两条请求：本端还在排队发";
        // 流号按提交顺序可能是 1、3 也可能是 3、1（调度先后不由本层规定），但两条合起来必须是 1 与 3：
        // 客户端流号必须奇数且严格递增（§5.1.1）
        std::vector<std::uint32_t> streamIds{openedRequests[0].first, openedRequests[1].first};
        std::sort(streamIds.begin(), streamIds.end());
        EXPECT_EQ(streamIds[0], 1U) << "客户端首条流必须是 1（§5.1.1）";
        EXPECT_EQ(streamIds[1], 3U) << "第二条该是 3：流号奇数且严格递增";
        EXPECT_EQ(outcome.bodies[0], "peer-body-/tick-a") << "第一条拿到了别人的响应：" << outcome.bodies[0];
        EXPECT_EQ(outcome.bodies[1], "peer-body-/tick-b") << "第二条拿到了别人的响应：" << outcome.bodies[1];
    }
    /**
     * @brief 钉住：挂着接收口时响应正文一批一批交出去，且额度按交付进度归还
     * @details 判据为什么是「批数 > 1」：本端给连接级的窗口是协议默认的 65535，而 /echo 答回来的是
     *          200 KiB——对端发满一档就得等本端的 WINDOW_UPDATE，本端那一档里到的货会被合成一批交出去，
     *          于是「多条窗口边界」必然落成「多次交付」，不靠调度运气。反过来，只在收齐之后一次性交付的
     *          实现这里只会看到一批。
     * @note 证伪：把 `handleDataFrame` 里「挂了接收口就攒着待交」改回直接 append 进 body → 接收口一批
     *       也拿不到、batches 为空而红；把交付时的 `creditWindow` 摘掉 → 对端发满一档就再也推不动，
     *       整条请求等到时限而红。
     */
    TEST(Http2ClientConnection, DeliversResponseBodyInBatchesAndCreditsAfterEachDelivery)
    {
        RunningHttpServerFixture fixture(
                HttpServerLimits{}, std::chrono::milliseconds{100}, SlowRouteOptions{}, [](Router &router, Core::EventLoop &loop) { registerEchoRoute(router, loop); },
                HttpParserLimits{}, [](TestHttpServer &server) { static_cast<void>(server.setHttp2CleartextEnabled(true)); });
        ASSERT_TRUE(fixture.awaitRunning(kClientWaitTimeout)) << "服务端未在时限内进入接受循环";

        const std::string       payload(200U * 1024U, 'y');
        Core::EventLoop         loop;
        BatchDeliveryRunOutcome outcome;
        auto                    work = runBatchDeliveringClient(loop, fixture.listeningPort(), payload, 0U, outcome);
        static_cast<void>(work.handle().resume());
        loop.run();

        ASSERT_TRUE(outcome.isStarted) << "前奏没走完，后面的判据都是空的";
        EXPECT_TRUE(outcome.isOk) << "这一趟本该正常收完：" << outcome.errorMessage;
        EXPECT_TRUE(outcome.returnedBody.empty()) << "挂了接收口还把整份正文留在响应里：白攒一份内存";
        ASSERT_FALSE(outcome.batches.empty()) << "一批都没交出去";
        EXPECT_GT(outcome.batches.size(), 1U) << "只在收齐之后交了一次：逐批交付没生效";
        std::string stitched;
        for (const std::string &batch: outcome.batches)
        {
            stitched += batch;
        }
        EXPECT_EQ(stitched, payload) << "拼接后的正文与对端答出来的不等（交了多少批：" << outcome.batches.size() << "）";
        ASSERT_EQ(outcome.isLastFlags.size(), outcome.batches.size());
        EXPECT_TRUE(outcome.isLastFlags.back()) << "最后一批没带上收尾标记：接收口分不清「走完了」与「断了」";
        EXPECT_EQ(std::count(outcome.isLastFlags.begin(), outcome.isLastFlags.end(), true), 1) << "收尾标记出现了不止一次";
    }

    /**
     * @brief 钉住：接收口返回 false 时本端只结这一条流，且不再替它发窗口更新
     * @details 这是 h2 比 h1 强的那一点：h1 收口只能关掉整条连接，h2 的帧是分流的，RST_STREAM 结掉
     *          这一条就够（§5.3.2）。三条判据各钉一处：交够指定的批数、对端看见一条带 CANCEL 的
     *          RST_STREAM、而 RST 之后不许再出现这一条流的 WINDOW_UPDATE——§5.1 把「已关闭流上的窗口
     *          更新」判成 STREAM_CLOSED，发出去就是把本端的收口做成对端眼里的协议错。
     * @note 证伪：把 `deliverReceivedBody` 里那句 RST 摘掉 → 对端看不见 RST 而红；把收口那一批的归还
     *       从 `creditConnectionWindow` 换成 `creditWindow` → RST 之后多出一条流级窗口更新而红。
     */
    TEST(Http2ClientConnection, ResetsOnlyThatStreamWhenTheReceiverClosesIt)
    {
        constexpr std::size_t kStopAfterBatchCount = 2U;
        constexpr std::size_t kChunkByteCount      = 8192U;
        constexpr std::size_t kChunkCount          = 3U; ///< 交完两批就该收口，第三段还用不上

        Core::EventLoop loop;
        int             clientDescriptor = -1;
        int             peerDescriptor   = -1;
        ASSERT_TRUE(Platform::FileDescriptor::createPair(clientDescriptor, peerDescriptor));

        PeerFrames             peerSaw;
        ReceiverStopRunOutcome outcome;
        auto                   peerWork   = runBatchPeerCapturingFrames(loop, TcpStream(Core::AsyncSocket(loop, peerDescriptor)), peerSaw, kChunkByteCount, kChunkCount);
        auto                   clientWork = runReceiverStoppingClient(loop, TcpStream(Core::AsyncSocket(loop, clientDescriptor)), kStopAfterBatchCount, outcome);
        static_cast<void>(peerWork.handle().resume());
        static_cast<void>(clientWork.handle().resume());
        loop.run();

        ASSERT_TRUE(outcome.isStarted) << "前奏没走完，后面的判据都是空的";
        EXPECT_EQ(outcome.deliveredBatchCount, kStopAfterBatchCount) << "交出去的批数不对：接收口说的「不要了」没被当数";
        EXPECT_TRUE(outcome.isOk) << "主动收口是一次成功的交换，不是失败：" << outcome.errorMessage;
        EXPECT_TRUE(outcome.returnedBody.empty());
        EXPECT_TRUE(outcome.isHealthyAfterStop) << "收掉一条流把整条连接也判死了：同连接上别的流被连坐";

        // 帧序列进报错文本：这三条判据红的时候，「对端到底看见了什么」就是唯一的线索
        std::string peerSawText;
        for (const Http2Frame &frame: peerSaw.frames)
        {
            peerSawText += std::format("{}(stream={}) ", http2FrameTypeName(frame.header.type), frame.header.streamId);
        }
        std::size_t resetFrameIndex        = peerSaw.frames.size();
        std::size_t streamWindowUpdate     = 0;
        std::size_t streamCreditAfterReset = 0;
        for (std::size_t index = 0; index < peerSaw.frames.size(); ++index)
        {
            const Http2Frame &frame = peerSaw.frames[index];
            if (frame.header.type == Http2FrameType::RstStream && frame.header.streamId == 1U)
            {
                Http2RstStreamPayload payload;
                if (parseHttp2RstStreamPayload(frame, payload) && payload.errorCode == Http2ErrorCode::Cancel)
                {
                    resetFrameIndex = index;
                }
            }
            if (frame.header.type == Http2FrameType::WindowUpdate && frame.header.streamId == 1U)
            {
                if (index < resetFrameIndex)
                {
                    ++streamWindowUpdate;
                } else
                {
                    ++streamCreditAfterReset;
                }
            }
        }
        EXPECT_LT(resetFrameIndex, peerSaw.frames.size()) << "本端没替这条流交代 RST_STREAM(CANCEL)：对端会一直发下去。看见的帧：" << peerSawText;
        EXPECT_GE(streamWindowUpdate, 1U) << "交出去的那一批没还窗口：背压的落点没接上。看见的帧：" << peerSawText;
        EXPECT_EQ(streamCreditAfterReset, 0U) << "RST 之后还在替这条流发 WINDOW_UPDATE（§5.1：对已关闭的流是非法动作）。看见的帧：" << peerSawText;
    }

    /**
     * @brief 钉住：池在「收进一条活链」那一步把没人再访问的 h2 死链摘掉，h3 侧那条判据在 h2 这半同样成立
     * @details `forgetDeadLinks()` 是两段循环，此前只有 h3 那一段被端到端钉住（见
     *          `Http3OutboundLink.IsPooledAndEvictedLikeTheHttp2Side`）——把 h2 这段循环删掉，整套用例
     *          仍然全绿，那是一条假绿。这里的形状与那条一致：一条链收进池后关掉而不再取用，
     *          健康位已经转假却没人来摘它；随后给另一个端点收一条活链，死链必须自己消失。
     * @note 三条判据各自能单独失效：前提那条（关掉之后表上仍留着一条）钉的是「死链确实留得住」，
     *       没有它下面那条可以空过；条数那条是 eviction 本身；身份那条防的是「摘错了人」——
     *       只数条数看不出留的是死链还是活链。
     * @note 证伪：删掉 `forgetDeadLinks()` 里 h2 的那段循环，红的应当只有条数那一条（2 对 1），
     *       前提与身份两条仍绿。
     */
    TEST(Http2OutboundLink, IsPrunedWhenAnotherEndpointAdoptsALiveLink)
    {
        RunningHttpServerFixture fixture(HttpServerLimits{}, std::chrono::milliseconds{100}, SlowRouteOptions{}, RouteRegistrar{}, HttpParserLimits{},
                                         [](TestHttpServer &server) { static_cast<void>(server.setHttp2CleartextEnabled(true)); });
        ASSERT_TRUE(fixture.awaitRunning(kClientWaitTimeout)) << "服务端未在时限内进入接受循环";

        Core::EventLoop            loop;
        HttpOutboundConnectionPool pool;
        Http2PruneRoundTripOutcome outcome;
        auto                       work = runHttp2PruneTask(loop, fixture.listeningPort(), pool, outcome);
        if (!work.isReady())
        {
            loop.scheduler().schedule(work.handle());
        }
        loop.run();

        ASSERT_TRUE(outcome.isOpened) << "两条 h2 链路没都握上手，后面的判据都是空的";
        EXPECT_EQ(outcome.linkCountAfterDeadClosed, 1U) << "用例前提：关掉而没人再取用的那条应当还留在表上（否则下面那条判据是空的）";
        EXPECT_EQ(outcome.linkCountAfterPruneOnAdopt, 1U) << "另一台主机收进活链之后，那台不再被访问的死链还占着表：它握着描述符与一张 HPACK 动态表，"
                                                             "攒下去就是「再也建不出新连接」，而不是配额";
        EXPECT_TRUE(outcome.isLiveLinkTheOneRetained) << "表上留下的不是活的那条：扫全表时摘错了端点";
    }

} // namespace AsynGyanis::Net
