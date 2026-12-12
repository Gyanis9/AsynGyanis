// TestHttpStreaming.cpp —— 响应侧 chunked 流式发送（HttpResponse::startChunkedResponse/writeChunk + 会话收尾）：
//   一. 帧与头部：用假发送回调逐段核对 <hex 长度>\r\n<数据>\r\n 帧、头部只发一次、
//       带 transfer-encoding: chunked 且不带 content-length、空段不发；
//   二. 拒绝面：1xx/204/304 不能进流式模式、已设整块正文不能再进流式、流式下不能再设整块正文、
//       未进模式或未装配回调时 writeChunk 报错；
//   三. 真正流式：真实回环请求上分三段写出，客户端拿到按序相邻的三帧并以 0\r\n\r\n 收尾；
//   四. 边写边到：处理器写出第一段后等客户端读到它才继续写，客户端因此必须在该处理器结束前
//       拿到第一段与承载它的头部 —— 这是本功能的要点，必须实测；
//   五. 消息边界：终止块之后同一条连接上的后续请求（含「一段都没写的流式响应」）照常应答；
//   六. 半途断开与半途异常：客户端中途关闭、处理器写了一段后抛异常，两种都不得崩溃或挂死，
//       前者还必须把传输层失败折成 writeChunk 的 false 交给处理器（而不是以异常打穿它）；
//   七. 卡住的写侧必须被放出来：客户端中途关闭（内核回 RST）与客户端只停读（只能靠写超时 + 清扫
//       关连接）两种情况，停等可写的处理器协程都要在有限时间内被唤醒并收手（帧释放为判据）。
//   八. 失败日志口径：一次传输失败只留一条日志（异常与非正返回值不得各记一条），本侧收口之后的
//       再次写出返回 false 且不新增日志。
//
// 回环夹具（RunningHttpServerFixture / LoopbackClient）在 HttpTestSupport.h 中，与其它回环用例共用一份。

#include "Base/Exception/Exception.h"
#include "Base/Exception/LogicException.h"
#include "Core/Coroutine/Task.h"
#include "HttpTestSupport.h"
#include "AssertionSupport.h"
#include "Net/Http/Message/HttpResponse.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <thread>

namespace AsynGyanis::Net
{
    using namespace HttpTestSupport;

    namespace
    {
        /// 客户端中途断开后的等待上限：写侧要等内核回 RST 或等写超时清扫，比一般等待更宽松
        constexpr std::chrono::milliseconds kDisconnectWaitTimeout{6000};

        /// 发送失败日志的识别片段：只有失败路径会输出它，用它数「同一次失败记了几条」
        constexpr std::string_view kResponseWriteFailureFragment = "响应写出失败";

        /**
         * @brief 在测试线程上同步驱动一次 writeChunk 并取出结果
         * @details writeChunk 是惰性协程：不 resume 就不执行函数体，因此「直接 EXPECT_THROW 包住
         *          writeChunk(...)」什么都测不到。这里按「resume 到终结点 + await_resume 取结果」
         *          两步驱动（与 TestTask 同一手法），抛出的异常会在取结果时重新抛出
         * @param chunkTask writeChunk 返回的任务，所有权随参数转移
         * @return true 该段已写出
         */
        bool driveWriteChunk(Core::Task<bool> chunkTask)
        {
            chunkTask.handle().resume();
            return chunkTask.await_resume();
        }

        /**
         * @brief 处理器协程帧的存活探针
         * @details 进入协程体置位、退出（正常返回或异常展开）复位。处理器卡在写等待上时该标记
         *          会一直为真，因此它是「协程到底有没有被唤醒并收手」的唯一可靠判据——
         *          帧若一直挂着，既不写日志也不会让任何别的断言失败
         */
        class HandlerFrameGuard
        {
        public:
            explicit HandlerFrameGuard(std::atomic<bool> &isAlive) : m_isAlive(isAlive)
            {
                m_isAlive.store(true, std::memory_order_release);
            }

            /**
             * @brief 退出协程体时复位存活标记（正常返回与异常展开都走这里）
             * @details 复位用 release 语义，与构造里的 store 对称；若写成 relaxed，标记可能与后续日志写出重排，
             *          用例就会看到「帧已收手」却还没记日志的假象
             */
            ~HandlerFrameGuard()
            {
                m_isAlive.store(false, std::memory_order_release);
            }

            HandlerFrameGuard(const HandlerFrameGuard &) = delete;

            HandlerFrameGuard &operator=(const HandlerFrameGuard &) = delete;

        private:
            std::atomic<bool> &m_isAlive; ///< 被观测的存活标记（非拥有，随用例局部量存活）
        };

        /**
         * @brief 注册一条把三段正文依次写出的流式路由
         * @param router 目标路由器
         * @param path 路由路径
         * @param loop 事件循环，供处理函数内建定时器
         * @param parts 依次写出的正文段
         * @details 段间空一小会儿：分段是真被发出去的，而不是在内存里攒成一份整块正文
         */
        void addStreamingRoute(Router &router, const std::string &path, Core::EventLoop &loop, const std::array<std::string_view, 3> &parts)
        {
            router.get(path,
                       [&loop, parts](HttpRequest &, HttpResponse &response) -> Core::Task<>
                       {
                           response.startChunkedResponse(200);
                           response.setHeader("content-type", "text/event-stream");

                           Core::Timer gapTimer(loop);
                           for (const std::string_view part: parts)
                           {
                               co_await gapTimer.waitFor(std::chrono::milliseconds(5));
                               if (!co_await response.writeChunk(part))
                               {
                                   co_return;
                               }
                           }
                           co_return;
                       });
        }
    } // namespace

    TEST(HttpStreaming, WritesChunkFramesAndChunkedHeadExactlyOnce)
    {
        // 钉住序列化层：头部长什么样、帧长什么样、头部只发一次、空段不发。
        // 用假发送回调驱动，不依赖任何传输层
        HttpResponse response;
        std::string  sentBytes;
        response.setChunkSender(
                [&sentBytes](const std::string_view segment) -> Core::Task<bool>
                {
                    sentBytes.append(segment);
                    co_return true;
                });

        response.startChunkedResponse(201);
        EXPECT_TRUE(response.isChunkedResponse());
        EXPECT_FALSE(response.hasSentChunkedHead());
        response.setHeader("content-type", "text/event-stream");

        // 第一段：头部（含 chunked 声明）随首段一起上线
        ASSERT_TRUE(driveWriteChunk(response.writeChunk("hello")));
        EXPECT_TRUE(response.hasSentChunkedHead());

        const std::size_t headEndPosition = sentBytes.find("\r\n\r\n");
        ASSERT_NE(headEndPosition, std::string::npos) << "首段里没有完整的头部块：" << sentBytes;
        const std::string headText = sentBytes.substr(0, headEndPosition);
        EXPECT_NE(headText.find("HTTP/1.1 201"), std::string::npos) << headText;
        EXPECT_NE(headText.find("transfer-encoding: chunked"), std::string::npos) << headText;
        EXPECT_NE(headText.find("content-type: text/event-stream"), std::string::npos) << headText;
        EXPECT_EQ(headText.find("content-length"), std::string::npos) << "流式响应不得出现 content-length：" << headText;
        EXPECT_EQ(sentBytes.substr(headEndPosition + 4), "5\r\nhello\r\n") << "首段之后应紧跟一个分块帧：" << sentBytes;

        // 第二段：头部不再重复，只有帧本身
        const std::size_t firstFrameEndPosition = sentBytes.size();
        ASSERT_TRUE(driveWriteChunk(response.writeChunk(" world!")));
        EXPECT_EQ(sentBytes.substr(firstFrameEndPosition), "7\r\n world!\r\n");
        EXPECT_EQ(countStatusLines(sentBytes), 1u) << "头部被重复发出：" << sentBytes;

        // 空段：允许调用但不发任何字节（零长度块是终止块的语义）
        const std::size_t lengthBeforeEmptyChunk = sentBytes.size();
        EXPECT_TRUE(driveWriteChunk(response.writeChunk("")));
        EXPECT_EQ(sentBytes.size(), lengthBeforeEmptyChunk) << "空段不该产生任何字节";
    }

    TEST(HttpStreaming, RejectsMisuseOfStreamingApi)
    {
        // 钉住拒绝面：状态码不允许正文、正文与流式互斥（两个方向）、未进模式与未装配回调
        for (const int bodylessStatusCode: {100, 103, 204, 304})
        {
            HttpResponse response;
            AsynGyanis::TestSupport::expectFailure<Base::LogicException>([&] { response.startChunkedResponse(bodylessStatusCode); }, "不允许携带正文",
                                                                         "无正文状态码 " + std::to_string(bodylessStatusCode));
        }

        // 方向一：已经设过整块正文，再进流式模式（不报错就等于把这段正文悄悄丢掉）
        HttpResponse withBody;
        withBody.setBody("already-set");
        AsynGyanis::TestSupport::expectFailure<Base::LogicException>([&] { withBody.startChunkedResponse(200); }, "已经设置过整块正文", "先设正文再进流式");

        // 方向二：流式模式下不能再设整块正文，堆正文与映射正文两条路都要拦
        HttpResponse chunked;
        chunked.startChunkedResponse(200);
        AsynGyanis::TestSupport::expectFailure<Base::LogicException>([&] { chunked.setBody("late-body"); }, "已进入流式模式", "流式下 setBody");
        AsynGyanis::TestSupport::expectFailure<Base::LogicException>([&] { chunked.setMappedBody(Platform::MemoryMappedFile{}); }, "已进入流式模式", "流式下 setMappedBody");

        // 未装配发送回调（会话之外构造的响应对象）：报错而不是把正文段静默丢掉
        AsynGyanis::TestSupport::expectFailure<Base::LogicException>([&] { static_cast<void>(driveWriteChunk(chunked.writeChunk("data"))); }, "没有装配发送回调", "未装配回调");

        // 未进入流式模式就写正文段：文案必须指出正确的做法
        HttpResponse plain;
        try
        {
            static_cast<void>(driveWriteChunk(plain.writeChunk("data")));
            FAIL() << "非流式模式下 writeChunk 应当抛异常";
        } catch (const Base::LogicException &exception)
        {
            EXPECT_NE(std::string(exception.what()).find("startChunkedResponse"), std::string::npos) << "报错文案应指出先调用 startChunkedResponse：" << exception.what();
        }

        // 头部上线之后再改状态码：改什么都到不了对端，必须报错
        HttpResponse streaming;
        streaming.setChunkSender([](const std::string_view) -> Core::Task<bool> { co_return true; });
        streaming.startChunkedResponse(200);
        ASSERT_TRUE(driveWriteChunk(streaming.writeChunk("first")));
        EXPECT_TRUE(streaming.hasSentChunkedHead());
        AsynGyanis::TestSupport::expectFailure<Base::LogicException>([&] { streaming.startChunkedResponse(503); }, "头部已经写出", "写完头再改状态码");
    }

    TEST(HttpStreaming, StreamsThreeChunksInOrderOverRealLoopback)
    {
        // 钉住真正流式：一条真实连接上分三次写出的正文，客户端按序拿到三帧并以终止块收尾
        RunningHttpServerFixture fixture(HttpServerLimits{}, std::chrono::milliseconds{50}, {}, [](Router &router, Core::EventLoop &loop)
                                         { addStreamingRoute(router, "/stream", loop, std::array<std::string_view, 3>{"first-part", "second-part", "third-part"}); });
        ASSERT_TRUE(fixture.awaitRunning(kWaitTimeout)) << "服务器未在时限内进入接受循环：上界 kWaitTimeout";
        EXPECT_FALSE(fixture.startThrew());

        const std::uint16_t listeningPort = fixture.listeningPort();
        ASSERT_NE(listeningPort, 0);
        LoopbackClient client(listeningPort);
        ASSERT_TRUE(client.isValid()) << "回环连接失败";
        ASSERT_TRUE(client.sendText(makeRequestText("GET /stream HTTP/1.1"), kWaitTimeout));

        std::string responseText;
        ASSERT_TRUE(client.waitForText(responseText, "0\r\n\r\n", kWaitTimeout)) << "流式响应未以终止块收尾：上界 kWaitTimeout，已收到：" << responseText;

        EXPECT_NE(responseText.find("HTTP/1.1 200"), std::string::npos) << responseText;
        EXPECT_NE(responseText.find("transfer-encoding: chunked"), std::string::npos) << responseText;
        EXPECT_EQ(responseText.find("content-length"), std::string::npos) << "流式响应不得写 content-length：" << responseText;

        // 三帧相邻且按序：中间没有别的内容，正文就是三段拼接（长度分别为 a/b/a 的十六进制）
        constexpr std::string_view kFirstFrame  = "a\r\nfirst-part\r\n";
        constexpr std::string_view kSecondFrame = "b\r\nsecond-part\r\n";
        constexpr std::string_view kThirdFrame  = "a\r\nthird-part\r\n";

        const std::size_t firstFramePosition  = responseText.find(kFirstFrame);
        const std::size_t secondFramePosition = responseText.find(kSecondFrame);
        const std::size_t thirdFramePosition  = responseText.find(kThirdFrame);
        ASSERT_NE(firstFramePosition, std::string::npos) << responseText;
        ASSERT_NE(secondFramePosition, std::string::npos) << responseText;
        ASSERT_NE(thirdFramePosition, std::string::npos) << responseText;
        EXPECT_EQ(secondFramePosition, firstFramePosition + kFirstFrame.size()) << "两段之间夹了别的内容：" << responseText;
        EXPECT_EQ(thirdFramePosition, secondFramePosition + kSecondFrame.size()) << "两段之间夹了别的内容：" << responseText;
        EXPECT_TRUE(responseText.ends_with(std::string(kThirdFrame) + "0\r\n\r\n")) << "末尾应当是最后一段紧跟终止块：" << responseText;

        client.closeNow();
    }

    /**
     * @brief 钉住：流式响应在线上的收尾是「终止块 + 尾部字段段 + 空行」，头部事先声明过这些字段
     * @details 只测响应对象的拼接不够：会话有两条收尾出口（业务跑完、业务抛异常），拼法一旦分叉，
     *          对端就要在同一种消息末尾读两种形状。这里走真实回环，逐字节认末尾那一段。
     *          另外两条边界顺带钉住：分块响应不写 content-length（两条定界声明并存对端按哪条解都错位），
     *          以及声明必须排在头部里——`Trailer:` 的意义就是让收端知道正文之后还有东西可读。
     */
    TEST(HttpStreaming, DeliversTrailerFieldsAfterTheTerminatingChunk)
    {
        RunningHttpServerFixture fixture(HttpServerLimits{}, std::chrono::milliseconds{50}, {},
                                         [](Router &router, Core::EventLoop &)
                                         {
                                             router.get("/trailing",
                                                        [](HttpRequest &, HttpResponse &response) -> Core::Task<>
                                                        {
                                                            response.startChunkedResponse(200);
                                                            // 声明只在头部上线前那一刻有效：字段要在写第一段之前登记完，
                                                            // 否则对端收到字段却读不到承诺（RFC 9110 §6.5.1 允许严格收端忽略未声明的）
                                                            static_cast<void>(response.addTrailerField("x-checksum", "abc123"));
                                                            static_cast<void>(response.addTrailerField("x-rows", "2"));
                                                            if (!co_await response.writeChunk("first-part"))
                                                            {
                                                                co_return;
                                                            }
                                                            static_cast<void>(co_await response.writeChunk("second"));
                                                            co_return;
                                                        });
                                         });
        ASSERT_TRUE(fixture.awaitRunning(kWaitTimeout)) << "服务器未在时限内进入接受循环：上界 kWaitTimeout";
        EXPECT_FALSE(fixture.startThrew());

        LoopbackClient client(fixture.listeningPort());
        ASSERT_TRUE(client.isValid()) << "回环连接失败";
        ASSERT_TRUE(client.sendText(makeRequestText("GET /trailing HTTP/1.1"), kWaitTimeout));

        std::string responseText;
        ASSERT_TRUE(client.waitForText(responseText, "x-rows: 2\r\n\r\n", kWaitTimeout))
                << "流式响应末尾没有以「终止块 + 尾部字段段」收口：上界 kWaitTimeout，已收到 " << responseText;

        EXPECT_NE(responseText.find("trailer: x-checksum, x-rows\r\n"), std::string::npos) << "头部缺声明或与到货的字段对不上号：" << responseText;
        EXPECT_EQ(responseText.find("content-length"), std::string::npos) << "流式响应不得写 content-length：" << responseText;
        EXPECT_TRUE(responseText.ends_with("6\r\nsecond\r\n0\r\nx-checksum: abc123\r\nx-rows: 2\r\n\r\n")) << "两段正文之后依次是终止块、字段段、收尾空行：" << responseText;

        client.closeNow();
    }

    TEST(HttpStreaming, FirstChunkReachesClientBeforeHandlerFinishes)
    {
        // 钉住「边写边到」：处理器写完第一段后卡在「等客户端读到它」上，客户端因此只能在
        // 处理器尚未结束时读到第一段与承载它的头部。框架若把正文攒到处理器结束才发，
        // 这个等待必然超时（客户端读不到）或读到时处理器已结束（断言失败）
        std::atomic<bool> clientObservedFirstChunk{false};
        std::atomic<bool> handlerFinished{false};

        RunningHttpServerFixture fixture(HttpServerLimits{}, std::chrono::milliseconds{50}, {},
                                         [&clientObservedFirstChunk, &handlerFinished](Router &router, Core::EventLoop &loop)
                                         {
                                             router.get("/early",
                                                        [&loop, &clientObservedFirstChunk, &handlerFinished](HttpRequest &, HttpResponse &response) -> Core::Task<>
                                                        {
                                                            response.startChunkedResponse(200);
                                                            response.setHeader("content-type", "text/event-stream");
                                                            if (!co_await response.writeChunk("first-part"))
                                                            {
                                                                handlerFinished.store(true, std::memory_order_release);
                                                                co_return;
                                                            }

                                                            // 第一段没被对端读到就不往下写。轮询上限 2 秒（远大于客户端读第一段的
                                                            // 期望耗时）保证实现有问题时用例干净失败，而不是把测试线程挂死
                                                            Core::Timer waitTimer(loop);
                                                            for (int pollRound = 0; pollRound < 2000 && !clientObservedFirstChunk.load(std::memory_order_acquire); ++pollRound)
                                                            {
                                                                co_await waitTimer.waitFor(std::chrono::milliseconds(1));
                                                            }

                                                            co_await response.writeChunk("second-part");
                                                            handlerFinished.store(true, std::memory_order_release);
                                                            co_return;
                                                        });
                                         });

        ASSERT_TRUE(fixture.awaitRunning(kWaitTimeout));
        const std::uint16_t listeningPort = fixture.listeningPort();
        ASSERT_NE(listeningPort, 0);
        LoopbackClient client(listeningPort);
        ASSERT_TRUE(client.isValid()) << "回环连接失败";
        ASSERT_TRUE(client.sendText(makeRequestText("GET /early HTTP/1.1"), kWaitTimeout));

        std::string responseText;
        ASSERT_TRUE(client.waitForText(responseText, "a\r\nfirst-part\r\n", kWaitTimeout))
                << "处理器结束之前没能读到第一段（正文被攒到处理器结束才发）：上界 kWaitTimeout，已收到：" << responseText;
        EXPECT_FALSE(handlerFinished.load(std::memory_order_acquire)) << "读到第一段时处理器已经结束，无法证明正文是边写边到的";
        EXPECT_NE(responseText.find("transfer-encoding: chunked"), std::string::npos) << "第一段到达时，承载它的头部也必须已经到达：" << responseText;
        EXPECT_EQ(responseText.find("second-part"), std::string::npos) << "读到第一段时不该已经出现第二段";

        // 放行处理器：它接着写第二段，会话再补终止块
        clientObservedFirstChunk.store(true, std::memory_order_release);
        ASSERT_TRUE(client.waitForText(responseText, "0\r\n\r\n", kWaitTimeout)) << "第二段与终止块未在时限内到达：上界 kWaitTimeout，已收到：" << responseText;
        EXPECT_TRUE(handlerFinished.load(std::memory_order_acquire));
        EXPECT_NE(responseText.find("b\r\nsecond-part\r\n"), std::string::npos) << responseText;
        EXPECT_TRUE(responseText.ends_with("0\r\n\r\n")) << responseText;

        client.closeNow();
    }

    TEST(HttpStreaming, KeepsConnectionUsableAcrossChunkedAndPlainResponses)
    {
        // 钉住消息边界：chunked 的 0\r\n\r\n 就是本条消息的末尾，因此同一条连接上还能继续发请求；
        // 「一段都没写的流式响应」也必须补出头部与终止块，否则对端会一直等下去
        RunningHttpServerFixture fixture(HttpServerLimits{}, std::chrono::milliseconds{50}, {},
                                         [](Router &router, Core::EventLoop &)
                                         {
                                             router.get("/stream-once",
                                                        [](HttpRequest &, HttpResponse &response) -> Core::Task<>
                                                        {
                                                            response.startChunkedResponse(200);
                                                            response.setHeader("x-stream", "once");
                                                            co_await response.writeChunk("streamed-once");
                                                            co_return;
                                                        });
                                             // 只声明进入流式模式、一段都不写：收尾由会话补头部与终止块
                                             router.get("/empty-stream",
                                                        [](HttpRequest &, HttpResponse &response) -> Core::Task<>
                                                        {
                                                            response.startChunkedResponse(200);
                                                            co_return;
                                                        });
                                         });

        ASSERT_TRUE(fixture.awaitRunning(kWaitTimeout));
        const std::uint16_t listeningPort = fixture.listeningPort();
        ASSERT_NE(listeningPort, 0);
        LoopbackClient client(listeningPort);
        ASSERT_TRUE(client.isValid()) << "回环连接失败";

        // 第一条：写了正文段的流式响应
        ASSERT_TRUE(client.sendText(makeRequestText("GET /stream-once HTTP/1.1"), kWaitTimeout));
        std::string responseText;
        ASSERT_TRUE(client.waitForText(responseText, "0\r\n\r\n", kWaitTimeout)) << "流式响应未以终止块收尾：上界 kWaitTimeout，已收到：" << responseText;
        const std::size_t firstResponseLength = responseText.size();
        EXPECT_NE(responseText.find("d\r\nstreamed-once\r\n"), std::string::npos) << responseText;
        EXPECT_EQ(responseText.find("content-length"), std::string::npos) << "流式响应不得写 content-length：" << responseText;
        EXPECT_EQ(responseText.find("connection: close"), std::string::npos) << "消息边界已由终止块给出，不必为流式响应额外宣告 close：" << responseText;

        // 第二条：同一连接上的空流式响应（头部与终止块一起发出）
        ASSERT_TRUE(client.sendText(makeRequestText("GET /empty-stream HTTP/1.1"), kWaitTimeout));
        ASSERT_TRUE(client.waitForText(responseText, "\r\n\r\n0\r\n\r\n", kWaitTimeout)) << "空流式响应未在时限内补出头部与终止块：上界 kWaitTimeout，已收到：" << responseText;
        const std::string emptyStreamResponse = responseText.substr(firstResponseLength);
        EXPECT_NE(emptyStreamResponse.find("HTTP/1.1 200"), std::string::npos) << emptyStreamResponse;
        EXPECT_NE(emptyStreamResponse.find("transfer-encoding: chunked"), std::string::npos) << emptyStreamResponse;
        EXPECT_EQ(emptyStreamResponse.find("content-length"), std::string::npos) << "流式响应不得写 content-length：" << emptyStreamResponse;

        // 第三条：普通响应照常被服务，证明两条流式消息的边界都没有多算或漏算
        ASSERT_TRUE(client.sendText(makeRequestText("GET /hello HTTP/1.1"), kWaitTimeout));
        ASSERT_TRUE(client.waitForText(responseText, "served-hello", kWaitTimeout)) << "流式响应之后同一条连接上的普通请求没被服务：上界 kWaitTimeout，已收到：" << responseText;
        EXPECT_EQ(countStatusLines(responseText), 3u) << "应当恰好三条响应：" << responseText;

        client.closeNow();
    }

    /**
     * @brief 钉住 HEAD 对流式响应的抑制：一个正文字节都不发，头部仍描述 GET 的形状，连接还可继续用
     * @details 流式路径的正文由分块帧与终止块两段组成，HEAD 必须两段都不发；漏掉任一段都会让
     *          对端把正文当成了下一条响应的开始，正是管线化 keep-alive 的经典错位。
     */
    TEST(HttpStreaming, HeadSuppressesChunkedBodyAndKeepsConnectionUsable)
    {
        RunningHttpServerFixture fixture(HttpServerLimits{}, std::chrono::milliseconds{50}, {},
                                         [](Router &router, Core::EventLoop &)
                                         {
                                             router.get("/head-stream",
                                                        [](HttpRequest &, HttpResponse &response) -> Core::Task<>
                                                        {
                                                            response.startChunkedResponse(200);
                                                            response.setHeader("content-type", "text/plain");
                                                            co_await response.writeChunk("stream-secret-body");
                                                            co_return;
                                                        });
                                         });
        ASSERT_TRUE(fixture.awaitRunning(kWaitTimeout));
        LoopbackClient client(fixture.listeningPort());
        ASSERT_TRUE(client.isValid()) << "回环连接失败";

        ASSERT_TRUE(client.sendText(makeRequestText("HEAD /head-stream HTTP/1.1"), kWaitTimeout));
        std::string responseText;
        ASSERT_TRUE(client.waitForText(responseText, "\r\n\r\n", kWaitTimeout)) << "HEAD 响应头没到达：" << responseText;
        const std::size_t headEnd = responseText.find("\r\n\r\n");
        ASSERT_NE(headEnd, std::string::npos);
        EXPECT_NE(responseText.find("HTTP/1.1 200"), std::string::npos) << responseText;
        EXPECT_NE(responseText.find("transfer-encoding: chunked"), std::string::npos) << "HEAD 头部应保留 GET 会用的分块声明：" << responseText;
        EXPECT_EQ(responseText.find("stream-secret-body"), std::string::npos) << "HEAD 响应出现了正文：" << responseText;
        EXPECT_EQ(responseText.size(), headEnd + 4U) << "HEAD 头部之后出现了字节（分块帧或终止块）：" << responseText;

        // 同一条连接再发 GET：HEAD 没有留下任何正文残渣，消息边界仍对齐
        ASSERT_TRUE(client.sendText(makeRequestText("GET /head-stream HTTP/1.1"), kWaitTimeout));
        ASSERT_TRUE(client.waitForText(responseText, "0\r\n\r\n", kWaitTimeout)) << "HEAD 之后的 GET 没有完整流式响应：" << responseText;
        const std::string secondResponse = responseText.substr(headEnd + 4U);
        EXPECT_NE(secondResponse.find("stream-secret-body"), std::string::npos) << secondResponse;
        EXPECT_TRUE(secondResponse.ends_with("0\r\n\r\n")) << secondResponse;
        EXPECT_EQ(countStatusLines(responseText), 2U) << "HEAD 与 GET 应当恰好两条响应：" << responseText;

        client.closeNow();
    }

    TEST(HttpStreaming, TerminatesAndClosesWhenHandlerThrowsAfterFirstChunk)
    {
        // 钉住异常收尾：头部已随第一段上线，改 500 是不可能的，只能补终止块并按关闭收口
        RunningHttpServerFixture fixture(HttpServerLimits{}, std::chrono::milliseconds{50}, {},
                                         [](Router &router, Core::EventLoop &)
                                         {
                                             router.get("/boom-stream",
                                                        [](HttpRequest &, HttpResponse &response) -> Core::Task<>
                                                        {
                                                            response.startChunkedResponse(200);
                                                            // 登记一条尾部字段：异常这一路不该把它补上线（见下面那条断言）
                                                            static_cast<void>(response.addTrailerField("x-checksum", "abc123"));
                                                            co_await response.writeChunk("half-body");
                                                            throw Base::Exception("测试用：流式响应写到一半业务抛异常");
                                                            co_return;
                                                        });
                                         });

        ASSERT_TRUE(fixture.awaitRunning(kWaitTimeout));
        const std::uint16_t listeningPort = fixture.listeningPort();
        ASSERT_NE(listeningPort, 0);
        LoopbackClient client(listeningPort);
        ASSERT_TRUE(client.isValid()) << "回环连接失败";
        ASSERT_TRUE(client.sendText(makeRequestText("GET /boom-stream HTTP/1.1"), kWaitTimeout));

        std::string responseText;
        ASSERT_TRUE(client.waitForText(responseText, "0\r\n\r\n", kWaitTimeout)) << "半途抛异常后没有补终止块：上界 kWaitTimeout，已收到：" << responseText;
        EXPECT_NE(responseText.find("HTTP/1.1 200"), std::string::npos) << responseText;
        EXPECT_EQ(responseText.find("500"), std::string::npos) << "头部已上线，不可能再改 500：" << responseText;
        EXPECT_NE(responseText.find("9\r\nhalf-body\r\n"), std::string::npos) << responseText;
        EXPECT_TRUE(responseText.ends_with("0\r\n\r\n")) << responseText;
        // 尾部字段是业务对「它自己算完的那段正文」的承诺（校验和、行数之类）。正文只发了一半就把承诺
        // 补上线，对端按字段一校验必然失败——而这条连接本来也不保活，报文已作废，多补几行只会把
        // 「消息形状完整」误报成「消息内容可信」。头部的声明仍保留：RFC 9110 §6.5.1 说的是「可能有」
        EXPECT_EQ(responseText.find("x-checksum: "), std::string::npos) << "异常路径不该带出尾部字段的取值：" << responseText;

        // 正文只发了一半，连接不复用：会话收口，客户端读到 EOF
        EXPECT_TRUE(client.waitForClosure(responseText, kWaitTimeout)) << "半途失败之后连接没有收口";
        EXPECT_TRUE(fixture.awaitConnectionsDrained(kWaitTimeout)) << "会话没有从连接管理器摘除";
        EXPECT_FALSE(fixture.startThrew());
    }

    TEST(HttpStreaming, ReturnsFalseInsteadOfThrowingWhenClientAbortsMidStream)
    {
        // 钉住发送失败契约：对端带未读数据关闭（内核回 RST）后，正在等可写的 writeChunk 必须以
        // false 返回，而不是把传输层异常抛给处理器——文档让调用方按 `if (!co_await ...)` 收手，
        // 契约就必须真的成立。处理器内断言「失败之后再写一段仍是 false」（异常打穿时执行不到
        // 这两行），并置位标记让主线程确认它确实拿到了 false 而不是被异常带走
        HttpServerLimits limits;
        limits.writeTimeout = std::chrono::milliseconds{200};

        std::atomic<bool> didHandlerObserveWriteFailure{false};
        std::atomic<bool> isHandlerFrameAlive{false};

        RunningHttpServerFixture fixture(limits, std::chrono::milliseconds{50}, {},
                                         [&didHandlerObserveWriteFailure, &isHandlerFrameAlive](Router &router, Core::EventLoop &)
                                         {
                                             router.get("/abort-mid-stream",
                                                        [&didHandlerObserveWriteFailure, &isHandlerFrameAlive](HttpRequest &, HttpResponse &response) -> Core::Task<>
                                                        {
                                                            const HandlerFrameGuard frameGuard(isHandlerFrameAlive);
                                                            response.startChunkedResponse(200);

                                                            // 一直写到对端不再可用为止：对端停读让发送缓冲填满，处理器随即停在等可写上，
                                                            // RST 到达时正是这次挂起的写把失败交回来
                                                            const std::string payload(64 * 1024, 'x');
                                                            for (int round = 0; round < 64; ++round)
                                                            {
                                                                if (!co_await response.writeChunk(payload))
                                                                {
                                                                    // 连接已不可用：再写一段仍应是 false，绝不换成异常
                                                                    const bool isRetryChunkWritten = co_await response.writeChunk("retry-after-failure");
                                                                    EXPECT_FALSE(isRetryChunkWritten) << "连接已不可用，writeChunk 仍应返回 false 而不是抛异常";
                                                                    didHandlerObserveWriteFailure.store(true, std::memory_order_release);
                                                                    co_return;
                                                                }
                                                            }
                                                            co_return;
                                                        });
                                         });

        ASSERT_TRUE(fixture.awaitRunning(kWaitTimeout));
        const std::uint16_t listeningPort = fixture.listeningPort();
        ASSERT_NE(listeningPort, 0);
        LoopbackClient client(listeningPort);
        ASSERT_TRUE(client.isValid()) << "回环连接失败";
        ASSERT_TRUE(client.sendText(makeRequestText("GET /abort-mid-stream HTTP/1.1"), kWaitTimeout));

        // 读到第一段正文（64 KiB 段的十六进制长度就是 10000）即说明流已经开始：此刻客户端接收
        // 缓冲里还留着大量未读字节，直接关闭会让内核回 RST，而不是一条优雅的 EOF
        std::string responseText;
        ASSERT_TRUE(client.waitForText(responseText, "10000\r\nx", kWaitTimeout)) << "第一段正文没发出来：" << responseText;
        client.closeNow();

        EXPECT_TRUE(fixture.awaitConnectionsDrained(kDisconnectWaitTimeout)) << "会话在客户端断开后没有收口";
        EXPECT_TRUE(didHandlerObserveWriteFailure.load(std::memory_order_acquire)) << "处理器没有被 writeChunk 的 false 唤醒：传输层失败以异常打穿了处理器，或写侧一直宣称成功";
        EXPECT_FALSE(isHandlerFrameAlive.load(std::memory_order_acquire)) << "会话都收口了，处理器协程仍挂在写等待上";
        EXPECT_FALSE(fixture.startThrew()) << "一条断开的流式连接把服务器主协程带崩了";
    }

    TEST(HttpStreaming, SurvivesClientDisconnectMidStream)
    {
        // 钉住半途断开：客户端读到第一段后关闭连接，写侧迟早失败，处理器据此收手、会话正常收尾，
        // 整个过程不得崩溃或挂死，且处理器协程必须在有限时间内被释放（帧一直挂着同样是缺陷：
        // 它连同连接与缓冲会滞留到进程退出，而这一点不会有任何日志或断言失败来提示）。
        //
        // 本平台（Windows/wepoll）上写侧有两条被唤醒的路径，两条都在断言覆盖之下：
        // 一、对端带未读数据关闭会让内核回 RST，epoll 上报错误事件，等可写的协程由该事件恢复；
        // 二、关闭描述符本身不会唤醒 epoll 等待者——唤醒由 IoWatcher 析构把等待者投回调度器完成
        //     （见 Core 侧 CloseWakesCoroutineBlockedOnSend 与本文件 ReleasesWriterParkedOnSweepClose）。
        // 两条路径都把传输层失败折成 writeChunk 的 false 交给处理器，因此「处理器观察到失败」
        // 与「帧已释放」一起构成判据：前者由处理器自己置的标记证明，后者由存活探针证明
        HttpServerLimits limits;
        limits.writeTimeout = std::chrono::milliseconds{200};

        std::atomic<bool> isHandlerFrameAlive{false};
        std::atomic<bool> didHandlerObserveWriteFailure{false};
        std::atomic<int>  writtenChunkCount{0};

        RunningHttpServerFixture fixture(
                limits, std::chrono::milliseconds{50}, {},
                [&isHandlerFrameAlive, &didHandlerObserveWriteFailure, &writtenChunkCount](Router &router, Core::EventLoop &)
                {
                    router.get("/endless",
                               [&isHandlerFrameAlive, &didHandlerObserveWriteFailure, &writtenChunkCount](HttpRequest &, HttpResponse &response) -> Core::Task<>
                               {
                                   const HandlerFrameGuard frameGuard(isHandlerFrameAlive);
                                   response.startChunkedResponse(200);

                                   // 一直写到对端不再可用为止：断开的信号从 writeChunk 的返回值上来。
                                   // 轮数上限只为兜住极端情况
                                   const std::string payload(64 * 1024, 'x');
                                   for (int round = 0; round < 64; ++round)
                                   {
                                       if (!co_await response.writeChunk(payload))
                                       {
                                           // 传输层失败以 false 抵达：处理器据此收手，并留下可核对的证据
                                           didHandlerObserveWriteFailure.store(true, std::memory_order_release);
                                           break;
                                       }
                                       writtenChunkCount.fetch_add(1, std::memory_order_relaxed);
                                   }

                                   co_return;
                               });
                });

        ASSERT_TRUE(fixture.awaitRunning(kWaitTimeout));
        const std::uint16_t listeningPort = fixture.listeningPort();
        ASSERT_NE(listeningPort, 0);
        LoopbackClient client(listeningPort, HttpTestSupport::kSlowReaderReceiveBufferBytes);
        ASSERT_TRUE(client.isValid()) << "回环连接失败";
        ASSERT_TRUE(client.sendText(makeRequestText("GET /endless HTTP/1.1"), kWaitTimeout));

        // 先确认流真的在往外写：读到头部即说明首段（头部随首段上线）已经发出
        std::string responseText;
        ASSERT_TRUE(client.waitForText(responseText, "transfer-encoding: chunked", kWaitTimeout)) << "流式响应未开始：上界 kWaitTimeout，已收到：" << responseText;
        // 64 KiB 的段长写出来就是十六进制的 10000，后面紧跟正文首字节
        ASSERT_TRUE(client.waitForText(responseText, "10000\r\nx", kWaitTimeout)) << "第一段正文没发出来：" << responseText;

        // 中途断开：客户端接收缓冲里还有未读字节，close 会让内核回 RST，写侧随即失败
        client.closeNow();

        // 会话必须收口（写超时 + 清扫兜底），且服务器主协程不得被带崩
        EXPECT_FALSE(fixture.startThrew()) << "一条断开的流式连接把服务器主协程带崩了";
        EXPECT_TRUE(fixture.awaitConnectionsDrained(kDisconnectWaitTimeout)) << "会话在客户端断开后没有收口";
        EXPECT_TRUE(didHandlerObserveWriteFailure.load(std::memory_order_acquire)) << "对端已断开，处理器没有观察到 writeChunk 的 false（异常打穿或写侧一直宣称成功）";
        // 会话收口意味着处理器已被 await 完：此刻它必须已经离开等可写、帧已释放
        EXPECT_FALSE(isHandlerFrameAlive.load(std::memory_order_acquire)) << "会话都收口了，处理器协程仍挂在写等待上：帧与缓冲一直滞留，直到进程退出";
        EXPECT_LT(writtenChunkCount.load(std::memory_order_relaxed), 64) << "对端已经断开，写侧却宣称 64 段全部成功";
    }

    TEST(HttpStreaming, ReleasesWriterParkedOnSweepClose)
    {
        // 钉住「关闭描述符必须自己唤醒等可写的协程」这条路径：客户端只停读、不关连接，
        // 内核不会回 RST，因此没有任何错误事件可用——写侧唯一的唤醒者就是清扫协程的
        // connection->close()（经 IoWatcher 析构把等待者投回调度器并以「未就绪」恢复）。
        // 少了这一步，卡在 writeChunk 上的处理器会一直挂着，帧与连接滞留到进程退出
        HttpServerLimits limits;
        limits.writeTimeout = std::chrono::milliseconds{200};

        std::atomic<bool> isHandlerFrameAlive{false};
        std::atomic<int>  writtenChunkCount{0};

        RunningHttpServerFixture fixture(limits, std::chrono::milliseconds{50}, {},
                                         [&isHandlerFrameAlive, &writtenChunkCount](Router &router, Core::EventLoop &)
                                         {
                                             router.get("/endless",
                                                        [&isHandlerFrameAlive, &writtenChunkCount](HttpRequest &, HttpResponse &response) -> Core::Task<>
                                                        {
                                                            const HandlerFrameGuard frameGuard(isHandlerFrameAlive);
                                                            response.startChunkedResponse(200);

                                                            // 一直写到对端读不动为止：这里不会有 RST，写侧只会落在等可写上，
                                                            // 直到写超时到期后清扫协程关掉连接
                                                            const std::string payload(64 * 1024, 'x');
                                                            for (int round = 0; round < 64; ++round)
                                                            {
                                                                if (!co_await response.writeChunk(payload))
                                                                {
                                                                    break;
                                                                }
                                                                writtenChunkCount.fetch_add(1, std::memory_order_relaxed);
                                                            }

                                                            co_return;
                                                        });
                                         });

        ASSERT_TRUE(fixture.awaitRunning(kWaitTimeout));
        const std::uint16_t listeningPort = fixture.listeningPort();
        ASSERT_NE(listeningPort, 0);
        LoopbackClient client(listeningPort, HttpTestSupport::kSlowReaderReceiveBufferBytes);
        ASSERT_TRUE(client.isValid()) << "回环连接失败";
        ASSERT_TRUE(client.sendText(makeRequestText("GET /endless HTTP/1.1"), kWaitTimeout));

        // 读一小段确认流已经开始，随后停读且不关连接：写侧因此只能等写超时
        std::string responseText;
        ASSERT_TRUE(client.waitForText(responseText, "10000\r\nx", kWaitTimeout)) << "第一段正文没发出来：" << responseText;

        // 写超时 200ms + 清扫节拍 50ms：清扫关连接必须把停在等可写上的处理器放出来
        EXPECT_TRUE(fixture.awaitConnectionsDrained(kDisconnectWaitTimeout)) << "慢消费者连接没有被清扫收口";
        EXPECT_FALSE(isHandlerFrameAlive.load(std::memory_order_acquire)) << "清扫关连接之后处理器协程仍挂在写等待上：关闭没有唤醒等可写的等待者";
        EXPECT_LT(writtenChunkCount.load(std::memory_order_relaxed), 64) << "对端早已停止读取，写侧却宣称 64 段全部成功";
        // 收口的归因也要落账：这类连接是「写不出去」而不是「没人来取」，缺了这一条，运维在
        // /metrics 上看到的仍是 timeout_closed 之外的沉默流失
        EXPECT_GE(fixture.server().stats().timeoutClosedCount, 1u) << "写超时把这条慢消费者收口了，却没记进 timeout_closed：观测口径漏了这一类";
        EXPECT_FALSE(fixture.startThrew()) << "把写侧卡住的连接收口时把服务器主协程带崩了";
    }

    TEST(HttpStreaming, LogsExactlyOneEntryPerFailedResponseWriteAndStaysSilentAfterwards)
    {
        // 钉住发送失败的口径：一次传输失败只留一条日志（异常与非正返回值不得各记一条），
        // 且本侧收口（连接被判死）之后的写出——业务重试与会话补终止块——一律短路返回 false
        // 且不再新增日志：false 与「没有新日志」合起来才是「本侧已收口」的可判据。
        // 失败用「对端带未读数据关闭 → 内核回 RST」真实构造，与上一条用例同一手法
        HttpServerLimits limits;
        limits.writeTimeout = std::chrono::milliseconds{200};

        const HttpTestSupport::LogCapture logCapture;

        std::atomic<bool> didHandlerObserveWriteFailure{false};
        std::atomic<bool> didRetryReturnFalse{false};
        std::atomic<int>  logCountAtFailure{-1};
        std::atomic<int>  logCountAfterRetry{-1};

        RunningHttpServerFixture fixture(
                limits, std::chrono::milliseconds{50}, {},
                [&logCapture, &didHandlerObserveWriteFailure, &didRetryReturnFalse, &logCountAtFailure, &logCountAfterRetry](Router &router, Core::EventLoop &)
                {
                    router.get("/abort-mid-stream",
                               [&logCapture, &didHandlerObserveWriteFailure, &didRetryReturnFalse, &logCountAtFailure, &logCountAfterRetry](HttpRequest &,
                                                                                                                                            HttpResponse &response) -> Core::Task<>
                               {
                                   response.startChunkedResponse(200);

                                   // 一直写到对端不再可用为止：对端停读让发送缓冲填满，处理器随即停在等可写上，
                                   // RST 到达时正是这次挂起的写把失败交回来
                                   const std::string payload(64 * 1024, 'x');
                                   for (int round = 0; round < 64; ++round)
                                   {
                                       if (!co_await response.writeChunk(payload))
                                       {
                                           // 失败那一刻：同一次失败只应留下一条日志（异常一条 + 非正值一条就该是 2）
                                           logCountAtFailure.store(static_cast<int>(logCapture.countContaining(kResponseWriteFailureFragment)), std::memory_order_release);
                                           didHandlerObserveWriteFailure.store(true, std::memory_order_release);

                                           // 本侧已收口：再次发送仍以 false 返回，且不得新增日志
                                           const bool isRetryChunkWritten = co_await response.writeChunk("retry-after-failure");
                                           logCountAfterRetry.store(static_cast<int>(logCapture.countContaining(kResponseWriteFailureFragment)), std::memory_order_release);
                                           didRetryReturnFalse.store(!isRetryChunkWritten, std::memory_order_release);
                                           co_return;
                                       }
                                   }
                                   co_return;
                               });
                });

        ASSERT_TRUE(fixture.awaitRunning(kWaitTimeout));
        const std::uint16_t listeningPort = fixture.listeningPort();
        ASSERT_NE(listeningPort, 0);
        LoopbackClient client(listeningPort);
        ASSERT_TRUE(client.isValid()) << "回环连接失败";
        ASSERT_TRUE(client.sendText(makeRequestText("GET /abort-mid-stream HTTP/1.1"), kWaitTimeout));

        // 读到第一段正文（64 KiB 段的十六进制长度就是 10000）即说明流已经开始：此刻客户端接收
        // 缓冲里还留着大量未读字节，直接关闭会让内核回 RST，而不是一条优雅的 EOF
        std::string responseText;
        ASSERT_TRUE(client.waitForText(responseText, "10000\r\nx", kWaitTimeout)) << "第一段正文没发出来：" << responseText;
        client.closeNow();

        ASSERT_TRUE(fixture.awaitConnectionsDrained(kDisconnectWaitTimeout)) << "会话在客户端断开后没有收口";
        ASSERT_TRUE(didHandlerObserveWriteFailure.load(std::memory_order_acquire)) << "处理器没有观察到 writeChunk 的 false";
        EXPECT_EQ(logCountAtFailure.load(std::memory_order_acquire), 1) << "同一次传输失败只应记一条日志，实际条数见上：异常路径与非正返回值路径各记一条就会是 2";
        EXPECT_TRUE(didRetryReturnFalse.load(std::memory_order_acquire)) << "本侧收口之后的再次发送仍应返回 false";
        EXPECT_EQ(logCountAfterRetry.load(std::memory_order_acquire), logCountAtFailure.load(std::memory_order_acquire)) << "本侧收口之后的短路返回不得新增日志";

        // 会话收尾补终止块同样走这条已判死的连接，因此整条断开连接只留一条日志
        EXPECT_EQ(logCapture.countContaining(kResponseWriteFailureFragment), 1u) << "会话收尾阶段把同一件事又记了一遍";
        EXPECT_EQ(logCapture.countContaining("请停止继续写并收口连接"), 1u) << "唯一那条日志必须是可操作的中文文案";
        // 连接计数与日志共用同一个翻转点：一次失败记一条，重试与会话收尾的短路返回都不再加。
        // 本用例只有一条连接，因此这个读数同时是「正常写出的连接不误计」的反向证据
        EXPECT_EQ(fixture.server().stats().writeAbortedConnectionCount, 1u) << "写出失败的连接计数与日志口径不一致：同一次失败被记了多次，或一次都没记上";
        EXPECT_FALSE(fixture.startThrew()) << "一条断开的流式连接把服务器主协程带崩了";
    }
    /**
     * @brief 钉住：流式派发之后 trailer 段才越限时，响应照常发出、连接收口，并留下一行原因
     * @details 上一笔给 h2 的同一条路径补了日志（`WithholdsTrailersAndWarnsWhenQuotaBreaksAfterDispatch`），
     *          h1 这一侧结构不同但毛病一样：流式路由在头部收齐那刻就派发了，trailer 段是在业务跑完之后
     *          的排空阶段才被解析器判出来（`HttpSession.h` 的排空循环）。那时响应已经按业务结果发出，
     *          不能再改成 431——本端实际做的事只是「收口这条连接」。此前这一支一行日志都不留，运维看到的
     *          是「连接莫名被关」。数字：请求头部两场是 `host` 与 `transfer-encoding`（2 条），
     *          上限取 3，于是 2+1 恰好放行（对照）、2+2 越限（判据）。
     * @note 前提要自己构造出来：整条报文一次写完时，解析器在同一趟 parse 里就报 Error，流式派发根本
     *       不发生，本端回的是 431（实测：一次写完只收到 `HTTP/1.1 431`，业务响应没发出来）。因此本用例
     *       分两次写，并在发尾块之前先等「处理器已拿到首批正文」这个条件成立——不靠调度运气。
     * @note 日志计数按增量判：`LogCapture` 在一个用例进程里累积，写绝对数会跟着块的先后次序变红，
     *       那是用例的毛病而不是实现的问题。
     */
    TEST(HttpStreaming, ExplainsWhyConnectionClosesWhenTrailerQuotaBreaksAfterDispatch)
    {
        HttpParserLimits parserLimits;
        parserLimits.maximumHeaderCount = 3;

        LogCapture        logCapture;
        std::atomic<bool> hasSeenFirstBatch{false};

        RunningHttpServerFixture fixture(
                HttpServerLimits{}, std::chrono::milliseconds{50}, {},
                [&hasSeenFirstBatch](Router &router, Core::EventLoop &)
                {
                    router.postStreaming("/upload",
                                         [&hasSeenFirstBatch](HttpRequest &request, HttpResponse &response) -> Core::Task<>
                                         {
                                             std::size_t            totalByteCount = 0;
                                             HttpRequestBody *const stream         = request.bodyStream();
                                             if (stream != nullptr)
                                             {
                                                 while (co_await stream->readNext())
                                                 {
                                                     totalByteCount += stream->chunk().size();
                                                     hasSeenFirstBatch.store(true, std::memory_order_release);
                                                 }
                                             }
                                             response.setStatus(200);
                                             response.setBody("n=" + std::to_string(totalByteCount));
                                             co_return;
                                         });
                },
                parserLimits);
        ASSERT_TRUE(fixture.awaitRunning(kWaitTimeout)) << "服务器未在时限内进入接受循环：上界 kWaitTimeout";


        const auto makeHead = [] { return std::string("POST /upload HTTP/1.1\r\nhost: test\r\ntransfer-encoding: chunked\r\n\r\n3\r\nabc\r\n"); };
        const auto makeTail = [](const std::size_t trailerCount)
        {
            std::string tail = "0\r\n";
            for (std::size_t index = 0; index < trailerCount; ++index)
            {
                tail += "x-t" + std::to_string(index) + ": v\r\n";
            }
            tail += "\r\n";
            return tail;
        };

        {
            // 判据：分两次写。第一次只写到正文一半，处理器必然已经派发（首批正文到手才继续），
            // 之后的终止块 + 两条尾字段才把整条报文的头部条数顶过上限——越限发生在派发之后，
            // 响应已经按业务结果发出，本端能做的只有收口连接，而这一支必须有原因可查
            hasSeenFirstBatch.store(false, std::memory_order_release);
            const LoopbackClient client(fixture.listeningPort());
            ASSERT_TRUE(client.isValid()) << "回环连接失败";
            ASSERT_TRUE(client.sendText(makeHead(), kWaitTimeout)) << "头部与首批正文没能写入";
            for (int spins = 0; spins < 400 && !hasSeenFirstBatch.load(std::memory_order_acquire); ++spins)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds{5});
            }
            ASSERT_TRUE(hasSeenFirstBatch.load(std::memory_order_acquire)) << "处理器没拿到首批正文：这条用例的前提（越限发生在派发之后）没构造起来";

            // 日志计数按增量判：LogCapture 在整个用例进程里累积，绝对数会跟着块的先后次序变
            const std::size_t warnCountBefore = logCapture.countContaining("排空正文时解析器报错");
            ASSERT_TRUE(client.sendText(makeTail(2U), kWaitTimeout)) << "终止块与两条尾字段没能写入";
            std::string responseText;
            ASSERT_TRUE(client.waitForText(responseText, "n=3", kWaitTimeout)) << "尾字段在派发后越限，业务响应却发不出来了：" << responseText;
            EXPECT_NE(responseText.find("HTTP/1.1 200"), std::string::npos) << responseText;
            EXPECT_EQ(logCapture.countContaining("排空正文时解析器报错") - warnCountBefore, 1U) << "这一支唯一的对外痕迹就是这行原因，缺了它等于「连接莫名被关」";
        }

        {
            // 对照：同样的分两次写，但只给一条尾字段（2+1 恰好等于上限 3）——照常收尾，
            // 不该出现「排空阶段报错」这一行
            hasSeenFirstBatch.store(false, std::memory_order_release);
            const LoopbackClient client(fixture.listeningPort());
            ASSERT_TRUE(client.isValid()) << "回环连接失败";
            ASSERT_TRUE(client.sendText(makeHead(), kWaitTimeout)) << "头部与首批正文没能写入";
            for (int spins = 0; spins < 400 && !hasSeenFirstBatch.load(std::memory_order_acquire); ++spins)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds{5});
            }
            ASSERT_TRUE(hasSeenFirstBatch.load(std::memory_order_acquire)) << "对照组没拿到首批正文";

            const std::size_t controlWarnCountBefore = logCapture.countContaining("排空正文时解析器报错");
            ASSERT_TRUE(client.sendText(makeTail(1U), kWaitTimeout)) << "终止块与一条尾字段没能写入";
            std::string responseText;
            ASSERT_TRUE(client.waitForText(responseText, "n=3", kWaitTimeout)) << "恰好等于上限的请求被误拒：" << responseText;
            EXPECT_NE(responseText.find("HTTP/1.1 200"), std::string::npos) << responseText;
            EXPECT_EQ(logCapture.countContaining("排空正文时解析器报错") - controlWarnCountBefore, 0U) << "没越限的连接不该被记成被收口";
        }
    }
} // namespace AsynGyanis::Net
