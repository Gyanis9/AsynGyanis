// HttpSession 单元测试：保持活跃判定、跨次读取的缓冲与流水线残留、定界超限应答、 HEAD 只发头部（与 GET 逐字节一致），以及取消转发
#include "Net/Http/Server/HttpSession.h"

#include "Base/Exception/Exception.h"
#include "Base/Exception/SystemException.h"
#include "Core/Coroutine/AsyncExecutor.h"
#include "Core/Coroutine/Cancelable.h"
#include "Core/EventLoop/EventLoop.h"
#include "Core/EventLoop/Timer.h"
#include "Core/Socket/AsyncSocket.h"
#include "Core/Socket/Connection.h"
#include "Net/Http/Message/HttpRequest.h"
#include "Net/Http/Message/HttpResponse.h"
#include "Net/Http/Routing/Router.h"
#include "Platform/IO/FileDescriptor.h"

#include "HttpTestSupport.h"

#include "CoreTestSupport.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace AsynGyanis::Net
{
    namespace
    {
        /// 一般等待上限：描述符对上的本机读写与一次路由都在毫秒级完成；超时即判失败，不允许无界等待
        constexpr std::chrono::milliseconds kWaitTimeout{2000};

        /// 大报文（数 KB 以上）写入的等待上限，留足内核缓冲被会话排空的余量
        constexpr std::chrono::milliseconds kLargePayloadWaitTimeout{6000};

        /// 「断言某事不发生」时用的观察窗口
        constexpr std::chrono::milliseconds kNegativeCheckTimeout{200};

        /// 从对端逐次读取时用的切片缓冲大小
        constexpr std::size_t kPeerChunkLength = 4096;

        /// 会话协程的退出方式
        enum class FailureKind
        {
            None,            ///< 正常收口
            SystemException, ///< 抛出 Base::SystemException
            BaseException,   ///< 抛出其它 Base::Exception
            UnknownException ///< 抛出框架外的异常
        };

        /**
         * @brief 会话协程的结果槽
         * @details finished 以 release 语义发布，failure 只在 finished 为 true 后可读。
         */
        struct SessionOutcome
        {
            std::atomic<bool> finished{false};            ///< start() 协程是否已结束
            FailureKind       failure{FailureKind::None}; ///< 结束方式
        };

        /**
         * @brief 在超时上限内逐毫秒轮询等待条件成立（定义见 CoreTestSupport.h，各调用点自带超时）
         */
        using AsynGyanis::Core::TestSupport::waitForCondition;

        /**
         * @brief 全双工描述符对夹具
         * @details 一端交给 HttpSession（所有权随 AsyncSocket 转移，本对象不再关闭它），
         *          另一端由测试自己读写原始字节：不占端口、跨平台，而且能把一个「TCP 包」
         *          精确切成两次 write 来验证 NeedMore 与流水线残留字节。
         */
        class LoopbackDescriptorPair
        {
        public:
            /**
             * @brief 造一对全双工描述符；失败时把两端都置成无效句柄
             * @details 失败也把两端写成 kInvalid，析构里就能无条件下 close：把一个「可能未被赋值」
             *          的句柄交给 close 正是这类夹具最容易踩的坑。
             */
            LoopbackDescriptorPair()
            {
                m_creationSucceeded = Platform::FileDescriptor::createPair(m_sessionSide, m_peerSide);
                if (!m_creationSucceeded)
                {
                    m_sessionSide = Platform::FileDescriptor::kInvalid;
                    m_peerSide    = Platform::FileDescriptor::kInvalid;
                }
            }

            /**
             * @brief 关掉两端；已被 takeSessionSide() 交出去的那端早已是无效句柄，close 会忽略
             */
            ~LoopbackDescriptorPair()
            {
                Platform::FileDescriptor::close(m_sessionSide);
                Platform::FileDescriptor::close(m_peerSide);
            }

            LoopbackDescriptorPair(const LoopbackDescriptorPair &)            = delete;
            LoopbackDescriptorPair &operator=(const LoopbackDescriptorPair &) = delete;

            /**
             * @brief 描述符对是否创建成功
             * @return bool true 表示两端都已就绪
             */
            [[nodiscard]] bool isValid() const noexcept
            {
                return m_creationSucceeded;
            }

            /**
             * @brief 测试自己那一端：写请求字节、读响应字节
             * @return int 描述符编号
             */
            [[nodiscard]] int peerSide() const noexcept
            {
                return m_peerSide;
            }

            /**
             * @brief 取走交给会话的一端，并放弃本夹具对它的关闭责任
             * @return int 描述符编号
             */
            int takeSessionSide() noexcept
            {
                return std::exchange(m_sessionSide, Platform::FileDescriptor::kInvalid);
            }

            /// 关闭测试自己那一端，用来模拟「客户端先断开」
            void closePeerSide() noexcept
            {
                Platform::FileDescriptor::close(m_peerSide);
                m_peerSide = Platform::FileDescriptor::kInvalid;
            }

        private:
            bool m_creationSucceeded{false};                        ///< 配对是否成功
            int  m_sessionSide{Platform::FileDescriptor::kInvalid}; ///< 交给会话的一端
            int  m_peerSide{Platform::FileDescriptor::kInvalid};    ///< 测试自己持有的一端
        };

        /**
         * @brief 把整段字节写入描述符
         * @details 描述符对是非阻塞的，一次 write 可能短写或返回 EAGAIN，故按截止时间重试；
         *          超时返回 false 让用例干净失败，绝不把测试线程挂死。
         * @return true 全部字节已被内核接收
         */
        bool writeFully(const int descriptor, const std::string_view payload, const std::chrono::milliseconds timeout)
        {
            const auto  deadline      = std::chrono::steady_clock::now() + timeout;
            std::size_t writtenLength = 0;

            while (writtenLength < payload.size())
            {
                const ssize_t writeLength = Platform::FileDescriptor::write(descriptor, payload.data() + writtenLength, payload.size() - writtenLength);
                if (writeLength > 0)
                {
                    writtenLength += static_cast<std::size_t>(writeLength);
                    continue;
                }
                if (std::chrono::steady_clock::now() >= deadline)
                {
                    return false;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            return true;
        }

        /**
         * @brief 轮询读取描述符，直到谓词满足或超时
         * @param descriptor 测试自己持有的那一端
         * @param received 输出：累计读到的字节
         * @param predicate 判定是否可以停止读取
         * @param timeout 等待上限
         * @return true 谓词在时限内成立
         */
        bool readUntilPredicate(const int descriptor, std::string &received, const std::function<bool(const std::string &)> &predicate, const std::chrono::milliseconds timeout)
        {
            const auto                         deadline = std::chrono::steady_clock::now() + timeout;
            std::array<char, kPeerChunkLength> chunkStorage{};

            while (!predicate(received))
            {
                const ssize_t readLength = Platform::FileDescriptor::read(descriptor, chunkStorage.data(), chunkStorage.size());
                if (readLength > 0)
                {
                    received.append(chunkStorage.data(), static_cast<std::size_t>(readLength));
                    continue;
                }
                if (std::chrono::steady_clock::now() >= deadline)
                {
                    break;
                }
                // 0 表示对端已关闭、-1 表示暂无数据或出错：让出时间片后继续轮询，直到超时
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            return predicate(received);
        }

        /**
         * @brief 读干净描述符直到对端关闭，把读到的字节累计下来
         * @details 非阻塞读返回 0 才算「对端已 FIN」，返回 -1 只是暂时没数据，两者必须分开。
         *          「读到 EOF」是这里最确定的「响应已经结束」信号：此后客户端缓冲里不会再
         *          冒出新字节，据此断言「某段文本之后什么都没有」才是确定的，而不是靠等待。
         * @param descriptor 测试自己持有的那一端
         * @param received 输入输出：累计读到的字节（EOF 之前到达的字节全在这里）
         * @param timeout 等待上限
         * @return true 在时限内观察到对端关闭
         */
        bool readUntilPeerClosed(const int descriptor, std::string &received, const std::chrono::milliseconds timeout)
        {
            const auto                         deadline = std::chrono::steady_clock::now() + timeout;
            std::array<char, kPeerChunkLength> chunkStorage{};

            while (std::chrono::steady_clock::now() < deadline)
            {
                const ssize_t readLength = Platform::FileDescriptor::read(descriptor, chunkStorage.data(), chunkStorage.size());
                if (readLength > 0)
                {
                    received.append(chunkStorage.data(), static_cast<std::size_t>(readLength));
                    continue;
                }
                if (readLength == 0)
                {
                    return true;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            return false;
        }

        /**
         * @brief 统计响应文本里的状态行数
         * @details 只认行首的 "HTTP/1."，避免正文里出现同样字面量时被误计。
         * @param responseText 已收到的全部字节
         * @return std::size_t 状态行条数
         */
        std::size_t countStatusLines(const std::string &responseText)
        {
            // 不能按「行首」判定：响应正文不以 CRLF 收尾，流水线里第二条状态行会紧跟在上一条的
            // 正文之后（形如 served-firstHTTP/1.1 200 OK），既不在行首也不在 0 位置。
            // 这里直接统计状态行前缀的出现次数，前提是测试用的正文里不含该字面量
            constexpr std::string_view statusLinePrefix = "HTTP/1.";
            std::size_t                statusLineCount  = 0;

            for (std::size_t foundPosition = responseText.find(statusLinePrefix); foundPosition != std::string::npos;
                 foundPosition             = responseText.find(statusLinePrefix, foundPosition + statusLinePrefix.size()))
            {
                ++statusLineCount;
            }
            return statusLineCount;
        }

        /**
         * @brief 判断响应文本是否含指定状态行（按行首匹配）
         * @param responseText 已收到的全部字节
         * @param statusLine 例如 "HTTP/1.1 431"
         * @return true 命中
         */
        bool containsStatusLine(const std::string &responseText, const std::string_view statusLine)
        {
            if (responseText.starts_with(statusLine))
            {
                return true;
            }
            const std::string linePrefixed = std::string("\r\n").append(statusLine);
            return responseText.find(linePrefixed) != std::string::npos;
        }

        /**
         * @brief 组装一条请求报文
         * @param requestLine 请求行原文，不含行尾 CRLF
         * @param headerLines 头部行原文，每项不含行尾 CRLF
         * @return std::string 以空行收尾的完整报文
         */
        std::string makeRequestText(const std::string_view requestLine, const std::vector<std::string> &headerLines)
        {
            std::string request(requestLine);
            request.append("\r\n");
            for (const std::string &headerLine: headerLines)
            {
                request.append(headerLine);
                request.append("\r\n");
            }
            request.append("\r\n");
            return request;
        }

        /**
         * @brief 在独立线程上驱动 EventLoop 的夹具（定义见 CoreTestSupport.h，借用模式）
         * @note 必须晚于会话协程任务构造：析构顺序保证「先 join 循环线程，再销毁协程帧与会话」，
         *       否则循环线程可能恢复一个已被销毁的句柄
         */
        using AsynGyanis::Core::TestSupport::EventLoopThread;

        /**
         * @brief 跑一条 HTTP 会话直到收口，并记录退出方式
         * @param session 被测会话
         * @param outcome 结果槽
         * @return Core::Task<> 协程，start() 返回后置位 finished
         */
        Core::Task<> runSession(HttpSession &session, SessionOutcome &outcome)
        {
            try
            {
                co_await session.start();
            } catch (const Base::SystemException &)
            {
                outcome.failure = FailureKind::SystemException;
            } catch (const Base::Exception &)
            {
                outcome.failure = FailureKind::BaseException;
            } catch (...)
            {
                outcome.failure = FailureKind::UnknownException;
            }
            outcome.finished.store(true, std::memory_order_release);
            co_return;
        }

        /**
         * @brief 描述符对 + 路由器 + 会话 + 事件循环的用例夹具
         *
         * @details 成员声明顺序即生命周期顺序：循环 → 描述符对 → 路由器 → 会话 → 结果槽 →
         *       会话协程任务 → 循环线程。循环线程最后构造、最先析构，保证「先 join 线程、
         *       后销毁协程帧」；没调用过 start() 时它根本不存在。
         */
        class HttpSessionFixture
        {
        public:
            HttpSessionFixture() :
                m_loop(), m_descriptors(), m_session(Core::AsyncSocket(m_loop, m_descriptors.takeSessionSide()), m_router), m_startTask(runSession(m_session, m_outcome))
            {
            }

            HttpSessionFixture(const HttpSessionFixture &)            = delete;
            HttpSessionFixture &operator=(const HttpSessionFixture &) = delete;

            /**
             * @brief 描述符对是否创建成功（失败时用例立即失败，而不是拿无效描述符去跑）
             * @return bool true 表示两端都已就绪
             */
            [[nodiscard]] bool isValid() const noexcept
            {
                return m_descriptors.isValid();
            }

            /**
             * @brief 路由器：必须在 start() 之前注册完毕
             * @return Router & 夹具持有的路由器引用
             */
            [[nodiscard]] Router &router() noexcept
            {
                return m_router;
            }

            /**
             * @brief 测试自己那一端描述符
             * @return int 描述符编号
             */
            [[nodiscard]] int peerDescriptor() const noexcept
            {
                return m_descriptors.peerSide();
            }

            /**
             * @brief 被测会话本体，供需要直接取 Cancelable 的用例使用
             * @return HttpSession & 夹具持有的会话
             */
            [[nodiscard]] HttpSession &session() noexcept
            {
                return m_session;
            }

            /// 所属事件循环，供 handler 内建定时器
            [[nodiscard]] Core::EventLoop &loop() noexcept
            {
                return m_loop;
            }

            /**
             * @brief 把请求字节写进会话的接收方向
             * @details 在 start() 之前调用时字节全躺在内核缓冲里，会话第一次读取必然同步拿到，
             *          完全不依赖 epoll 唤醒；载荷大于内核缓冲时必须先 start() 再写。
             */
            bool writeRequest(const std::string_view payload)
            {
                return writeFully(m_descriptors.peerSide(), payload, kLargePayloadWaitTimeout);
            }

            /// 启动事件循环线程并投递会话协程
            void start()
            {
                m_loopThread.emplace(m_loop);
                m_loopThread->schedule(m_startTask);
            }

            /// 会话协程是否已结束
            bool awaitFinished(const std::chrono::milliseconds timeout)
            {
                return waitForCondition([this] { return m_outcome.finished.load(std::memory_order_acquire); }, timeout);
            }

            /**
             * @brief 会话协程当前是否已结束
             * @return bool true 表示已完成或已失败退出
             */
            [[nodiscard]] bool isFinished() const
            {
                return m_outcome.finished.load(std::memory_order_acquire);
            }

            /**
             * @brief 会话协程的退出方式
             * @return FailureKind 正常收口或具体失败分类
             */
            [[nodiscard]] FailureKind failure() const
            {
                return m_outcome.failure;
            }

            /**
             * @brief 关闭测试端并等待会话收口：保证用例退出时没有还挂在 epoll 上的协程
             * @return bool true 表示会话在时限内收口
             */
            bool closePeerAndAwaitFinished()
            {
                m_descriptors.closePeerSide();
                return awaitFinished(kWaitTimeout);
            }

        private:
            Core::EventLoop                m_loop;        ///< 事件循环本体
            LoopbackDescriptorPair         m_descriptors; ///< 全双工描述符对
            Router                         m_router;      ///< 路由器，会话持有其引用
            HttpSession                    m_session;     ///< 被测会话
            SessionOutcome                 m_outcome;     ///< 会话协程结果槽
            Core::Task<>                   m_startTask;   ///< 会话主协程任务
            std::optional<EventLoopThread> m_loopThread;  ///< 循环线程，最后构造、最先析构
        };

        /**
         * @brief 注册一条「把路径回写进正文」的 GET 路由，便于分辨到底哪条请求被处理了
         * @param router 目标路由器
         * @param path 路径，同时也是期望的响应正文标记
         */
        void addPathEchoingRoute(Router &router, const std::string &path)
        {
            // 按值捕获 path：handler 会存活到用例结束，绑引用就是悬垂
            router.get(path,
                       [path](HttpRequest &, HttpResponse &response) -> Core::Task<>
                       {
                           response.setBody("served-" + path.substr(1));
                           co_return;
                       });
        }

        /**
         * @brief 等待指定条数的响应状态行
         * @param fixture 会话夹具
         * @param responseText 输入输出：已累计读到的字节
         * @param expectedStatusLines 期望出现的状态行条数
         * @param timeout 等待上限
         * @return true 在时限内出现
         */
        bool awaitResponseLines(HttpSessionFixture &fixture, std::string &responseText, const std::size_t expectedStatusLines, const std::chrono::milliseconds timeout)
        {
            return readUntilPredicate(
                    fixture.peerDescriptor(), responseText, [expectedStatusLines](const std::string &accumulated) { return countStatusLines(accumulated) >= expectedStatusLines; },
                    timeout);
        }
    } // namespace

    TEST(HttpSession, ConstructorTakesSocketAndRouterOnly)
    {
        // 构造函数已去掉从未使用的 Core::EventLoop& 形参：事件循环由 AsyncSocket 内部持有
        static_assert(std::is_constructible_v<HttpSession, Core::AsyncSocket, Router &>, "HttpSession 应能以 (AsyncSocket, Router&) 构造");
        static_assert(!std::is_constructible_v<HttpSession, Core::EventLoop &, Core::AsyncSocket, Router &>, "多余的 EventLoop& 形参应已删除");
        static_assert(std::is_base_of_v<Core::Connection, HttpSession>, "HttpSession 必须是一种 Connection");
        static_assert(std::is_polymorphic_v<HttpSession>, "start() 是虚函数，会话必须可多态销毁");
        SUCCEED() << "以上均为编译期断言";
    }

    TEST(HttpSession, RequestCloseHeaderForcesDisconnect)
    {
        HttpRequest request;
        request.setHttpVersion("HTTP/1.1");
        request.addHeader("connection", "close");
        const HttpResponse response;

        EXPECT_FALSE(HttpSession::shouldKeepAlive(request, response));
    }

    TEST(HttpSession, ResponseCloseHeaderForcesDisconnect)
    {
        // 服务器侧主动收口（例如中间件降级）同样必须断开
        HttpRequest request;
        request.setHttpVersion("HTTP/1.1");
        HttpResponse response;
        response.setHeader("connection", "close");

        EXPECT_FALSE(HttpSession::shouldKeepAlive(request, response));
    }

    TEST(HttpSession, RequestCloseIsNotReversedByResponseKeepAlive)
    {
        // 客户端指令优先：判定顺序若把「响应 keep-alive」放在最后，
        // 「请求 close」就会被反转成保活，而客户端的显式指令不可被反转
        HttpRequest request;
        request.setHttpVersion("HTTP/1.1");
        request.addHeader("connection", "close");

        HttpResponse response;
        response.setHeader("connection", "keep-alive");

        EXPECT_FALSE(HttpSession::shouldKeepAlive(request, response));
    }

    TEST(HttpSession, RequestKeepAliveOverridesHttp10Default)
    {
        // HTTP/1.0 默认逐请求断连，客户端显式要求保活时才保活（也是它唯一有实际意义的场合）
        HttpRequest request;
        request.setHttpVersion("HTTP/1.0");
        request.addHeader("connection", "keep-alive");
        const HttpResponse response;

        EXPECT_TRUE(HttpSession::shouldKeepAlive(request, response));
    }

    TEST(HttpSession, ProtocolVersionDecidesWhenNoConnectionHeaderPresent)
    {
        const HttpResponse response;

        HttpRequest httpOneZero;
        httpOneZero.setHttpVersion("HTTP/1.0");
        EXPECT_FALSE(HttpSession::shouldKeepAlive(httpOneZero, response));

        HttpRequest httpZeroNine;
        httpZeroNine.setHttpVersion("HTTP/0.9");
        EXPECT_FALSE(HttpSession::shouldKeepAlive(httpZeroNine, response));

        HttpRequest httpOneOne;
        httpOneOne.setHttpVersion("HTTP/1.1");
        EXPECT_TRUE(HttpSession::shouldKeepAlive(httpOneOne, response));

        // 版本为空（未经解析器填充）按「老协议」处理：宁可多断一次连接，也不误留半死连接
        const HttpRequest withoutVersion;
        EXPECT_FALSE(HttpSession::shouldKeepAlive(withoutVersion, response));
    }

    TEST(HttpSession, ConnectionTokensMatchCaseInsensitivelyAcrossCommaList)
    {
        // 同名头部的多个值按逗号拆分后逐 token 比对，大小写与两侧空白都不敏感
        HttpRequest mixedCaseKeepAlive;
        mixedCaseKeepAlive.setHttpVersion("HTTP/1.0");
        mixedCaseKeepAlive.addHeader("Connection", "  KEEP-ALIVE  ");
        EXPECT_TRUE(HttpSession::shouldKeepAlive(mixedCaseKeepAlive, HttpResponse{}));

        HttpRequest closeInList;
        closeInList.setHttpVersion("HTTP/1.1");
        closeInList.addHeader("connection", "keep-alive, close");
        EXPECT_FALSE(HttpSession::shouldKeepAlive(closeInList, HttpResponse{}));

        // 前缀相同但不是同一个 token：不能被当成 close 而误断连接
        HttpRequest unrelatedToken;
        unrelatedToken.setHttpVersion("HTTP/1.1");
        unrelatedToken.addHeader("connection", "close-but-not-really");
        EXPECT_TRUE(HttpSession::shouldKeepAlive(unrelatedToken, HttpResponse{}));
    }

    TEST(HttpSession, RespondsToSingleGetRequest)
    {
        HttpSessionFixture fixture;
        ASSERT_TRUE(fixture.isValid()) << "全双工描述符对创建失败";
        addPathEchoingRoute(fixture.router(), "/hello");

        ASSERT_TRUE(fixture.writeRequest(makeRequestText("GET /hello HTTP/1.1", {"host: test"})));
        fixture.start();

        std::string responseText;
        ASSERT_TRUE(awaitResponseLines(fixture, responseText, 1, kWaitTimeout)) << "未在时限内拿到响应：上界 kWaitTimeout";

        EXPECT_TRUE(containsStatusLine(responseText, "HTTP/1.1 200"));
        EXPECT_NE(responseText.find("served-hello"), std::string::npos);
        EXPECT_NE(responseText.find("content-length: 12"), std::string::npos);
        // HTTP/1.1 默认保活：既不该补 close，也不必显式宣告 keep-alive
        EXPECT_EQ(responseText.find("connection:"), std::string::npos);

        EXPECT_TRUE(fixture.closePeerAndAwaitFinished());
        // 注意：这里刻意不断言收口方式。测试端只数到状态行就可能关闭，响应正文尚未读干净时
        // closesocket 会改发 RST，会话于是以传输层错误收口——那是用例读取粒度造成的，不是契约
    }

    TEST(HttpSession, AnswersBothRequestsDeliveredInOnePacket)
    {
        HttpSessionFixture fixture;
        ASSERT_TRUE(fixture.isValid());
        addPathEchoingRoute(fixture.router(), "/first");
        addPathEchoingRoute(fixture.router(), "/second");

        // 回归防护：一个包里粘着两条请求时，第一条应答完剩下的字节必须留在接收缓冲里，
        // 下一轮先喂进解析器；每次都从缓冲区开头读会把第二条请求静默丢掉
        const std::string packet = makeRequestText("GET /first HTTP/1.1", {"host: test"}) + makeRequestText("GET /second HTTP/1.1", {"host: test"});
        ASSERT_TRUE(fixture.writeRequest(packet));
        fixture.start();

        std::string responseText;
        ASSERT_TRUE(awaitResponseLines(fixture, responseText, 2, kWaitTimeout)) << "流水线里的第二条请求没得到响应：上界 kWaitTimeout";

        EXPECT_EQ(countStatusLines(responseText), 2u);
        EXPECT_TRUE(containsStatusLine(responseText, "HTTP/1.1 200"));
        const std::size_t firstMarkerPosition  = responseText.find("served-first");
        const std::size_t secondMarkerPosition = responseText.find("served-second");
        ASSERT_NE(firstMarkerPosition, std::string::npos);
        ASSERT_NE(secondMarkerPosition, std::string::npos);
        // 第二条的应答必须排在第一条之后：顺序不对说明两条报文被喂错了批次
        EXPECT_LT(firstMarkerPosition, secondMarkerPosition);

        EXPECT_TRUE(fixture.closePeerAndAwaitFinished());
    }

    /**
     * @brief 处理函数自设的 content-length 与正文不符时，线上给的是真实字节数，流水线里的第二条不错位
     * @details 这条钉的是报文边界，不是「哪一条头部更礼貌」：按声明切包的对端会把第一条少报的那段
     *          字节当成第二条响应的开头，同一条 keep-alive 连接上后面的每一条都被污染
     *          （RFC 9112 §6.2 要求这个字段等于正文长度）。序列化层的判据见
     *          `HttpResponse::declaredContentLengthDisposition()`
     */
    TEST(HttpSession, RealignsLyingContentLengthSoPipelinedResponsesStayFramed)
    {
        HttpSessionFixture fixture;
        ASSERT_TRUE(fixture.isValid());
        fixture.router().get("/lying",
                             [](HttpRequest &, HttpResponse &response) -> Core::Task<>
                             {
                                 response.setHeader("content-length", "3");
                                 response.setBody("0123456789");
                                 co_return;
                             });

        const std::string packet = makeRequestText("GET /lying HTTP/1.1", {"host: test"}) + makeRequestText("GET /lying HTTP/1.1", {"host: test"});
        ASSERT_TRUE(fixture.writeRequest(packet));
        fixture.start();

        std::string responseText;
        ASSERT_TRUE(awaitResponseLines(fixture, responseText, 2, kWaitTimeout)) << "第二条没得到响应：上界 kWaitTimeout";

        const std::size_t firstHeadEnd = responseText.find("\r\n\r\n");
        ASSERT_NE(firstHeadEnd, std::string::npos);
        const std::string firstHead = responseText.substr(0, firstHeadEnd);
        EXPECT_NE(firstHead.find("content-length: 10\r\n"), std::string::npos) << "声明没按真实正文改写：" << firstHead;

        // 按对端的切法走一遍：正文从声明长度取，取完之后必须正好是第二条的状态行。
        // 只看「两条状态行都到了」不算证据——服务器把两份报文连着写完，字节本来都在那里，
        // 错位发生在读的那一侧，所以这里替收端切一次包
        constexpr std::string_view lengthMarker = "content-length: ";
        const std::size_t          lengthBegin  = firstHead.find(lengthMarker) + lengthMarker.size();
        const std::size_t          lengthEnd    = firstHead.find("\r\n", lengthBegin);
        ASSERT_NE(lengthEnd, std::string::npos);
        std::size_t declaredLength = 0;
        ASSERT_TRUE(std::from_chars(firstHead.data() + lengthBegin, firstHead.data() + lengthEnd, declaredLength).ec == std::errc{});

        const std::size_t firstBodyBegin = firstHeadEnd + 4;
        EXPECT_EQ(responseText.compare(firstBodyBegin, 10, "0123456789"), 0) << "第一条的正文不是那 10 个字节";
        EXPECT_EQ(responseText.compare(firstBodyBegin + declaredLength, 9, "HTTP/1.1 "), 0) << "收端按声明的 " << declaredLength << " 字节切包后，下一条报文的开头被错位";

        EXPECT_TRUE(fixture.closePeerAndAwaitFinished());
    }

    TEST(HttpSession, KeepsReceivingBodyAcrossSeparateWrites)
    {
        HttpSessionFixture fixture;
        ASSERT_TRUE(fixture.isValid());
        addPathEchoingRoute(fixture.router(), "/ping");
        fixture.router().post("/upload",
                              [](HttpRequest &request, HttpResponse &response) -> Core::Task<>
                              {
                                  response.setBody("received-" + std::to_string(request.body().size()));
                                  co_return;
                              });

        // 第一条请求完整、第二条请求只写到头部块中间（连结尾空行都没给）：
        // 会话答完第一条后必然在「继续收第二条」的路上挂起，等下一次 write 把剩余字节补上。
        // 时序说明：第二段字节是在「看到第一条响应」之后才写的，此时挂起确实已发生；
        // 唯一的风险窗口是「会话刚返回 EAGAIN、还没把描述符登记进 epoll」那一瞬，
        // 故给出 kWaitTimeout（2 秒）上界，超时只判失败不挂用例。
        const std::string firstPart = makeRequestText("GET /ping HTTP/1.1", {"host: test"}) + "POST /upload HTTP/1.1\r\nhost: test\r\ncontent-length: 5\r\n";
        ASSERT_TRUE(fixture.writeRequest(firstPart));
        fixture.start();

        std::string responseText;
        ASSERT_TRUE(awaitResponseLines(fixture, responseText, 1, kWaitTimeout)) << "第一条请求未答：上界 kWaitTimeout";

        // 空行 + 正文补齐第二条请求：这些字节要靠跨次读取存续的接收缓冲继续喂给解析器
        ASSERT_TRUE(fixture.writeRequest("\r\n12345"));
        EXPECT_TRUE(awaitResponseLines(fixture, responseText, 2, kWaitTimeout)) << "分包送达的第二条请求未答：上界 kWaitTimeout";
        EXPECT_NE(responseText.find("received-5"), std::string::npos);

        EXPECT_TRUE(fixture.closePeerAndAwaitFinished());
    }

    /**
     * @brief 钉住：头部块大于接收窗口时，跨多趟读取要完整解析出最后一个头部
     * @details 窗口从 2 KiB 起步、读满才翻倍（每连接内存的大头），于是一坨 7 KiB 的头部要跨三趟读取。
     *          改动前只有超过 8 KiB 的头部块才走得到「窗口被读满」这条路，现在两 KiB 就走到——
     *          任何「按 8 KiB 固定档写死」的假设都会在这里露出来。哨兵取最后一个头部：
     *          中途定界错了就答不出它
     */
    TEST(HttpSession, AnswersRequestWhoseHeaderBlockExceedsTheInitialReceiveWindow)
    {
        HttpSessionFixture fixture;
        ASSERT_TRUE(fixture.isValid());
        fixture.router().get("/big",
                             [](HttpRequest &request, HttpResponse &response) -> Core::Task<>
                             {
                                 response.setBody(request.getHeader("x-tail").value_or("<缺失>"));
                                 co_return;
                             });

        std::vector<std::string> headerLines{"host: test"};
        headerLines.reserve(62);
        for (int index = 0; index < 60; ++index)
        {
            headerLines.push_back("x-pad-" + std::to_string(index) + ": " + std::string(120, 'p'));
        }
        headerLines.emplace_back("x-tail: tail-survived-window-growth");

        const std::string request = makeRequestText("GET /big HTTP/1.1", headerLines);
        ASSERT_GT(request.size(), 4096U) << "用例前提没成立：头部块要超过起步档翻倍后的 4 KiB，否则测不到跨多趟读取";

        ASSERT_TRUE(fixture.writeRequest(request));
        fixture.start();

        std::string responseText;
        ASSERT_TRUE(awaitResponseLines(fixture, responseText, 1, kWaitTimeout)) << "大头部请求未答：上界 kWaitTimeout";
        EXPECT_TRUE(containsStatusLine(responseText, "HTTP/1.1 200"));
        EXPECT_NE(responseText.find("tail-survived-window-growth"), std::string::npos) << "跨多趟读取的头部块没拼完整：最后一位头部丢了";

        EXPECT_TRUE(fixture.closePeerAndAwaitFinished());
    }

    /**
     * @brief 钉住：对端声明 Expect: 100-continue 时，本端在读到正文之前先回 100（RFC 9110 §10.1.1）
     * @details 客户端（curl 等）会在头部之后停下等这个 100；本端若等正文才应答，对端只能白等到自己的
     *          超时（curl 默认 1 秒）再发正文——这条用例把「100 先于正文」钉成契约
     */
    TEST(HttpSession, AnswersContinueBeforeTheBodyArrives)
    {
        HttpSessionFixture fixture;
        ASSERT_TRUE(fixture.isValid());
        fixture.router().post("/upload",
                              [](HttpRequest &request, HttpResponse &response) -> Core::Task<>
                              {
                                  response.setBody("received-" + std::to_string(request.body().size()));
                                  co_return;
                              });

        // 只发头部（含 expect），正文留到看到 100 之后再发——这正是真实客户端的行为
        ASSERT_TRUE(fixture.writeRequest("POST /upload HTTP/1.1\r\nhost: test\r\ncontent-length: 5\r\nexpect: 100-continue\r\n\r\n"));
        fixture.start();

        std::string responseText;
        ASSERT_TRUE(awaitResponseLines(fixture, responseText, 1, kWaitTimeout)) << "没有在读到正文之前回 100：上界 kWaitTimeout";
        EXPECT_NE(responseText.find("100 Continue"), std::string::npos) << responseText;

        // 补上正文：本端随后照常路由并应答
        ASSERT_TRUE(fixture.writeRequest("12345"));
        EXPECT_TRUE(awaitResponseLines(fixture, responseText, 2, kWaitTimeout)) << "补正文之后没有拿到最终应答";
        EXPECT_NE(responseText.find("received-5"), std::string::npos) << responseText;

        EXPECT_TRUE(fixture.closePeerAndAwaitFinished());
    }

    /**
     * @brief 钉住：处理函数可以在最终响应之前先写一条 103 Early Hints（RFC 8297）
     * @details 中间响应是同一条连接上的另一份报文：它不带正文，也不该被写成一份可缓存的答复
     *          （不补 Date、不补 content-length），最终响应照常跟在后面。这条用例同时钉住
     *          「两条报文在同一连接上按先后顺序上线」——顺序反了对端会把 103 当最终响应收掉
     */
    TEST(HttpSession, SendsEarlyHintsBeforeTheFinalResponse)
    {
        HttpSessionFixture fixture;
        ASSERT_TRUE(fixture.isValid());
        fixture.router().get("/page",
                             [](HttpRequest &, HttpResponse &response) -> Core::Task<>
                             {
                                 // GCC 13 在「co_await 的参数直接用花括号初始化一个 vector」上会内部编译错误
                                 // （build_special_member_call），故先落成具名对象再交出：语义相同
                                 const std::vector<HttpResponse::InformationalHeaderField> hintFields{{"link", "</style.css>; rel=preload; as=style"}};
                                 const bool                                                isHintsSent = co_await response.sendInformational(103, hintFields);
                                 if (!isHintsSent)
                                 {
                                     co_return;
                                 }
                                 response.setBody("page-body");
                                 co_return;
                             });

        ASSERT_TRUE(fixture.writeRequest(makeRequestText("GET /page HTTP/1.1", {"host: test"})));
        fixture.start();

        std::string responseText;
        ASSERT_TRUE(awaitResponseLines(fixture, responseText, 2, kWaitTimeout)) << "103 与最终响应没都上线：已收到「" << responseText << "」";

        const std::size_t hintsPosition = responseText.find("HTTP/1.1 103 Early Hints\r\n");
        const std::size_t finalPosition = responseText.find("HTTP/1.1 200");
        ASSERT_NE(hintsPosition, std::string::npos) << responseText;
        ASSERT_NE(finalPosition, std::string::npos) << responseText;
        EXPECT_LT(hintsPosition, finalPosition) << "中间响应必须早于最终响应，否则对端把 103 当成答复收掉";

        const std::string hintText = responseText.substr(hintsPosition, finalPosition - hintsPosition);
        EXPECT_NE(hintText.find("link: </style.css>; rel=preload; as=style"), std::string::npos) << hintText;
        EXPECT_EQ(hintText.find("content-length"), std::string::npos) << "中间响应带长度就是把没发的正文算进去了：" << hintText;
        EXPECT_EQ(hintText.find("date:"), std::string::npos) << "1xx 不该被写成一份可缓存的答复：" << hintText;
        EXPECT_NE(responseText.find("page-body", finalPosition), std::string::npos) << "最终响应缺正文";
        EXPECT_EQ(responseText.substr(finalPosition).find("103"), std::string::npos) << "最终响应的状态码被中间响应污染";

        EXPECT_TRUE(fixture.closePeerAndAwaitFinished());
    }

    TEST(HttpSession, AnswersTwoRoundsOnOneKeptAliveConnection)
    {
        HttpSessionFixture fixture;
        ASSERT_TRUE(fixture.isValid());
        addPathEchoingRoute(fixture.router(), "/round");

        ASSERT_TRUE(fixture.writeRequest(makeRequestText("GET /round HTTP/1.1", {"host: test"})));
        fixture.start();

        std::string responseText;
        ASSERT_TRUE(awaitResponseLines(fixture, responseText, 1, kWaitTimeout));
        EXPECT_FALSE(fixture.isFinished()) << "第一轮答完就把连接收了：HTTP/1.1 默认应当保活";

        // 第二轮：同一条连接继续服务，证明保持活跃循环真的回到了读取状态
        ASSERT_TRUE(fixture.writeRequest(makeRequestText("GET /round HTTP/1.1", {"host: test", "x-round: two"})));
        EXPECT_TRUE(awaitResponseLines(fixture, responseText, 2, kWaitTimeout)) << "第二轮请求未答：上界 kWaitTimeout";
        EXPECT_EQ(countStatusLines(responseText), 2u);

        EXPECT_TRUE(fixture.closePeerAndAwaitFinished());
    }

    TEST(HttpSession, StopsAfterAnsweringRequestThatAskedToClose)
    {
        HttpSessionFixture fixture;
        ASSERT_TRUE(fixture.isValid());
        addPathEchoingRoute(fixture.router(), "/leave");
        addPathEchoingRoute(fixture.router(), "/never");

        // 请求显式 close：答完这条就必须收口，同一包里紧随其后的那条不再处理
        const std::string packet = makeRequestText("GET /leave HTTP/1.1", {"host: test", "connection: close"}) + makeRequestText("GET /never HTTP/1.1", {"host: test"});
        ASSERT_TRUE(fixture.writeRequest(packet));
        fixture.start();

        std::string responseText;
        ASSERT_TRUE(awaitResponseLines(fixture, responseText, 1, kWaitTimeout));
        EXPECT_TRUE(containsStatusLine(responseText, "HTTP/1.1 200"));
        EXPECT_NE(responseText.find("connection: close"), std::string::npos);
        EXPECT_TRUE(fixture.awaitFinished(kWaitTimeout)) << "close 之后会话未收口：上界 kWaitTimeout";
        EXPECT_EQ(responseText.find("served-never"), std::string::npos) << "已经决定断开的连接上还继续跑了下一条请求";
        EXPECT_EQ(countStatusLines(responseText), 1u);
        // 这条路径是会话自己判定「答完就收口」，既不该再读也不该因写失败而抛
        EXPECT_EQ(fixture.failure(), FailureKind::None);
    }

    TEST(HttpSession, Returns431ForOversizedHeaderFields)
    {
        HttpSessionFixture fixture;
        ASSERT_TRUE(fixture.isValid());
        addPathEchoingRoute(fixture.router(), "/wide");

        // 单个头部值超过解析器的 8 KiB 上限：形态合法但体量越界，必须回 431 而不是 400。
        // 报文大于内核缓冲，必须先让会话跑起来边读边写；等待上界 kLargePayloadWaitTimeout。
        fixture.start();
        const std::string oversizedValue(9000, 'a');
        const std::string request = makeRequestText("GET /wide HTTP/1.1", {"host: test", "x-blob: " + oversizedValue});
        ASSERT_TRUE(fixture.writeRequest(request)) << "超限头部未能全部写入：上界 kLargePayloadWaitTimeout";

        std::string responseText;
        ASSERT_TRUE(awaitResponseLines(fixture, responseText, 1, kLargePayloadWaitTimeout)) << "超限头部未在时限内被判 431：上界 kLargePayloadWaitTimeout";
        EXPECT_TRUE(containsStatusLine(responseText, "HTTP/1.1 431"));
        EXPECT_NE(responseText.find("Request Header Fields Too Large"), std::string::npos);
        // 媒体类型也进判据：三条通道对同一件事该发同一个取值，各自硬写一份就会漂（h1 曾漏掉 charset）
        EXPECT_NE(responseText.find(std::string("content-type: ") + std::string(kPlainTextContentType)), std::string::npos)
                << "h1 的拒绝响应没有用共享的那个媒体类型取值：上界 kLargePayloadWaitTimeout";
        EXPECT_NE(responseText.find("connection: close"), std::string::npos);
        EXPECT_TRUE(fixture.awaitFinished(kWaitTimeout)) << "回完 431 没有收口：上界 kWaitTimeout";
    }

    TEST(HttpSession, Returns413ForDeclaredBodyOverLimit)
    {
        HttpSessionFixture fixture;
        ASSERT_TRUE(fixture.isValid());
        addPathEchoingRoute(fixture.router(), "/huge");

        // 声明正文超过 8 MiB 上限：定界器现在就拦，一个正文字节都不必收进内存
        const std::string request = makeRequestText("POST /huge HTTP/1.1", {"host: test", "content-length: 9000000000", "content-type: text/plain"});
        ASSERT_TRUE(fixture.writeRequest(request));
        fixture.start();

        std::string responseText;
        ASSERT_TRUE(awaitResponseLines(fixture, responseText, 1, kWaitTimeout)) << "超限声明未在时限内被判 413：上界 kWaitTimeout";
        EXPECT_TRUE(containsStatusLine(responseText, "HTTP/1.1 413"));
        EXPECT_NE(responseText.find("Payload Too Large"), std::string::npos);
        EXPECT_NE(responseText.find("connection: close"), std::string::npos);
        EXPECT_TRUE(fixture.awaitFinished(kWaitTimeout));
    }

    TEST(HttpSession, Returns400ForMalformedRequestLine)
    {
        HttpSessionFixture fixture;
        ASSERT_TRUE(fixture.isValid());
        addPathEchoingRoute(fixture.router(), "/later");

        // 报文根本读不懂（协议版本号非法）：回 400，且收口前不复用这条连接
        const std::string packet = makeRequestText("GET /broken HTTP/9.9", {"host: test"}) + makeRequestText("GET /later HTTP/1.1", {"host: test"});
        ASSERT_TRUE(fixture.writeRequest(packet));
        fixture.start();

        std::string responseText;
        ASSERT_TRUE(awaitResponseLines(fixture, responseText, 1, kWaitTimeout)) << "畸形报文未在时限内被判 400：上界 kWaitTimeout";
        EXPECT_TRUE(containsStatusLine(responseText, "HTTP/1.1 400"));
        EXPECT_NE(responseText.find("Bad Request"), std::string::npos);
        EXPECT_TRUE(fixture.awaitFinished(kWaitTimeout));
        // 出错即断连：脏请求不能留在同一条连接上继续跑，粘在后面的那条也不该被应答
        EXPECT_EQ(responseText.find("served-later"), std::string::npos);
        EXPECT_EQ(countStatusLines(responseText), 1u);
    }

    /**
     * @brief 分块请求体被解码后交给路由，正文是解码后的字节而不是编码后的原始形态
     */
    TEST(HttpSession, PassesDecodedChunkedBodyToRoute)
    {
        HttpSessionFixture fixture;
        ASSERT_TRUE(fixture.isValid());

        // 路由把收到的正文原样回写：断言的是「解码后的字节进了 request.body()」。
        // body() 是 string_view，拼串前显式转成 string（string_view 没有 operator+）
        fixture.router().post("/stream",
                              [](HttpRequest &request, HttpResponse &response) -> Core::Task<>
                              {
                                  response.setBody("received-" + std::string(request.body()));
                                  co_return;
                              });

        const std::string request =
                makeRequestText("POST /stream HTTP/1.1", {"host: test", "transfer-encoding: chunked"}) + "5\r\nhello\r\n6\r\n world\r\n0\r\nX-Trailer: v\r\n\r\n";
        ASSERT_TRUE(fixture.writeRequest(request));
        fixture.start();

        std::string responseText;
        ASSERT_TRUE(awaitResponseLines(fixture, responseText, 1, kWaitTimeout)) << "分块请求体未在时限内被处理：上界 kWaitTimeout";
        EXPECT_TRUE(containsStatusLine(responseText, "HTTP/1.1 200"));
        EXPECT_NE(responseText.find("received-hello world"), std::string::npos);

        EXPECT_TRUE(fixture.closePeerAndAwaitFinished());
    }

    /**
     * @brief Content-Length 与 Transfer-Encoding 并存时按请求走私面拒绝，回 400
     */
    TEST(HttpSession, Returns400WhenContentLengthAndTransferEncodingCoexist)
    {
        HttpSessionFixture fixture;
        ASSERT_TRUE(fixture.isValid());
        addPathEchoingRoute(fixture.router(), "/smuggle");

        // 同一份报文有两个正文边界解释：会话按解析器给出的 Malformed 回 400 并收口
        const std::string request = makeRequestText("POST /smuggle HTTP/1.1", {"host: test", "content-length: 5", "transfer-encoding: chunked"}) + "5\r\nhello\r\n0\r\n\r\n";
        ASSERT_TRUE(fixture.writeRequest(request));
        fixture.start();

        std::string responseText;
        ASSERT_TRUE(awaitResponseLines(fixture, responseText, 1, kWaitTimeout)) << "CL 与 TE 并存未在时限内被判 400：上界 kWaitTimeout";
        EXPECT_TRUE(containsStatusLine(responseText, "HTTP/1.1 400"));
        EXPECT_NE(responseText.find("Bad Request"), std::string::npos);
        EXPECT_TRUE(fixture.awaitFinished(kWaitTimeout));
    }

    /**
     * @brief 钉住多于一条 Host 在会话层回 400（RFC 9112 §3.2 要求服务端按 400 处理）
     * @details 与 CL/TE 并存同一类：两份说法各走各的才是走私面。这里量的是「解析器的判定真的落到
     *          对端可见的响应上」，只在解析器层钉一条不足以证明会话没有把畸形请求交给业务。
     */
    TEST(HttpSession, Returns400WhenRequestCarriesTwoHostFields)
    {
        HttpSessionFixture fixture;
        ASSERT_TRUE(fixture.isValid());
        addPathEchoingRoute(fixture.router(), "/smuggle");

        const std::string request = makeRequestText("GET /smuggle HTTP/1.1", {"host: a.example", "host: b.example"});
        ASSERT_TRUE(fixture.writeRequest(request));
        fixture.start();

        std::string responseText;
        ASSERT_TRUE(awaitResponseLines(fixture, responseText, 1, kWaitTimeout)) << "两条 Host 未在时限内被判 400：上界 kWaitTimeout";
        EXPECT_TRUE(containsStatusLine(responseText, "HTTP/1.1 400"));
        EXPECT_NE(responseText.find("Bad Request"), std::string::npos);
        EXPECT_TRUE(fixture.awaitFinished(kWaitTimeout));
    }

    TEST(HttpSession, Returns500AfterResettingResponseWhenHandlerThrows)
    {
        // 挂在根日志器上：会话跑在事件循环线程里，被测代码走的是全局根日志器
        const HttpTestSupport::LogCapture logCapture;

        HttpSessionFixture fixture;
        ASSERT_TRUE(fixture.isValid());
        fixture.router().get("/boom",
                             [](HttpRequest &, HttpResponse &response) -> Core::Task<>
                             {
                                 // handler 已经写了一半头部与正文：会话必须先整体 reset 再填 500，
                                 // 否则半成品连同错的 content-length 会一起发出去
                                 response.setHeader("x-partial", "half-written-marker");
                                 response.setBody("half-written-body");
                                 throw Base::Exception("测试用：业务处理函数抛出异常");
                                 co_return;
                             });

        // 带一条合法的 traceparent：出错那一行要把 trace id 一起记出来，运维才能从
        // 「/metrics 上多出来的那个 500」翻回这条链路
        ASSERT_TRUE(fixture.writeRequest(makeRequestText("GET /boom HTTP/1.1", {"host: test", "traceparent: 00-12345678901234567890123456789012-1234567890123456-01"})));
        fixture.start();

        std::string responseText;
        ASSERT_TRUE(awaitResponseLines(fixture, responseText, 1, kWaitTimeout)) << "handler 抛异常后未拿到响应：上界 kWaitTimeout";
        EXPECT_TRUE(containsStatusLine(responseText, "HTTP/1.1 500"));
        EXPECT_NE(responseText.find("Internal Server Error"), std::string::npos);
        EXPECT_NE(responseText.find("content-length: 21"), std::string::npos);
        EXPECT_EQ(responseText.find("half-written-marker"), std::string::npos);
        EXPECT_EQ(responseText.find("half-written-body"), std::string::npos);
        // 500 之后仍按 keep-alive 判定：HTTP/1.1 且没人要求 close，连接可以继续用
        EXPECT_FALSE(fixture.isFinished());

        // 成因必须落到服务端日志：响应里只回 500 是对的（不外泄内部原因），但这边一句都不记
        // 就等于这次故障凭空消失——此前最常走的这条路径恰恰没有日志
        EXPECT_EQ(logCapture.countContaining("测试用：业务处理函数抛出异常"), 1U) << "业务异常的成因没记进日志";
        EXPECT_EQ(logCapture.countContaining("已整体重置响应并按 500 收口"), 1U) << "500 收口这条没有可定位的日志";
        // 关联标识：trace id 要出现在同一行，否则这条日志与那条链路之间没有桥
        EXPECT_EQ(logCapture.countContaining("12345678901234567890123456789012"), 1U) << "trace id 没进这条错误日志";
        EXPECT_EQ(logCapture.countContaining("路径 /boom"), 1U) << "出错的路径没进这条错误日志";

        EXPECT_TRUE(fixture.closePeerAndAwaitFinished());
    }

    /**
     * @brief 钉住：执行器排队已满（过载）回的是 503 + Retry-After，而不是和业务缺陷共用的 500
     * @details 这一格的由来：饱和在 Core 侧本来是返回值（`SubmissionResult::RejectedBySaturatedQueue`），
     *          文档写着「调用方应显式失败而不是挂起」，可 Net 侧此前一处都不认它——过载与「代码有 bug」
     *          在客户端看着是同一个 500，也没有退避提示。RFC 9110 §15.6.1 对「暂时接不住」给的是 503。
     * @details 饱和是真的造出来的而不是替身：一台只有 1 个工作线程的执行器，门闩任务占住那个线程，
     *          再按上限 `kMaximumPendingTasksPerWorker` 灌满队列，handler 里那次提交必被拒。
     *          上限取自常量而不是写死的数字，改上限不必改用例
     */
    TEST(HttpSession, Answers503WithRetryAfterWhenTheBlockingExecutorIsSaturated)
    {
        const HttpTestSupport::LogCapture logCapture;

        HttpSessionFixture fixture;
        ASSERT_TRUE(fixture.isValid());

        // 声明顺序有讲究：执行器与那批 Task 都必须在 fixture 之前析构——完成动作是投回
        // fixture.loop() 的，循环还活着时拆执行器才安全（见 AsyncExecutor 的 @warning）
        Core::AsyncExecutor executor(1);
        // 基线：收尾等的是「本次这一批」跑完，不是从零开始的绝对数
        const std::size_t            completedBefore = executor.completedTaskCount();
        std::atomic<bool>            isGateOpen{false};
        std::atomic<bool>            isGateKeeperRunning{false};
        std::vector<Core::Task<int>> heldTasks;
        heldTasks.reserve(Core::AsyncExecutor::kMaximumPendingTasksPerWorker);

        Core::Task<int> gateKeeper = executor.submit<int>(fixture.loop(),
                                                          [&isGateOpen, &isGateKeeperRunning]()
                                                          {
                                                              isGateKeeperRunning.store(true, std::memory_order_release);
                                                              while (!isGateOpen.load(std::memory_order_acquire))
                                                              {
                                                                  std::this_thread::sleep_for(std::chrono::milliseconds{1});
                                                              }
                                                              return 0;
                                                          });
        gateKeeper.handle().resume();
        ASSERT_TRUE(waitForCondition([&isGateKeeperRunning] { return isGateKeeperRunning.load(std::memory_order_acquire); }, kWaitTimeout))
                << "门闩任务没被那唯一的工作线程取走，队列里排着的就说不清是谁占的";

        for (std::size_t index = 0; index < Core::AsyncExecutor::kMaximumPendingTasksPerWorker; ++index)
        {
            heldTasks.push_back(executor.submit<int>(fixture.loop(), []() { return 1; }));
            heldTasks.back().handle().resume();
        }
        ASSERT_EQ(executor.pendingTaskCount(), Core::AsyncExecutor::kMaximumPendingTasksPerWorker) << "用例前提：队列没被灌满，handler 里那次提交不会被拒";

        fixture.router().get("/offload",
                             [&executor, &fixture](HttpRequest &, HttpResponse &response) -> Core::Task<>
                             {
                                 // 排队已满：这一次提交在 await_suspend 里就不挂起，await_resume 当场抛出
                                 const int value = co_await executor.submit<int>(fixture.loop(), []() { return 42; });
                                 response.setStatus(200);
                                 response.setBody(std::to_string(value));
                                 co_return;
                             });

        ASSERT_TRUE(fixture.writeRequest(makeRequestText("GET /offload HTTP/1.1", {"host: test"})));
        fixture.start();

        std::string responseText;
        ASSERT_TRUE(awaitResponseLines(fixture, responseText, 1, kWaitTimeout)) << "过载的那条请求没有拿到响应：上界 kWaitTimeout";
        EXPECT_TRUE(containsStatusLine(responseText, "HTTP/1.1 503")) << "过载没按 503 回，实际响应：" + responseText;
        EXPECT_NE(responseText.find("retry-after: 1"), std::string::npos) << "503 没带 Retry-After：客户端会把「该退避」读成「别重试」";
        EXPECT_EQ(responseText.find("Internal Server Error"), std::string::npos) << "过载的正文还留着 500 那句";

        // 日志要点名「排队已满」：运维查容量时不该被淹没在「业务处理函数抛出异常」那一句里，
        // 而那一句这次必须不出现——两类不许混
        EXPECT_EQ(logCapture.countContaining("因执行器排队已满而被拒（过载）"), 1U) << "过载没有在自己的日志里点名原因";
        EXPECT_EQ(logCapture.countContaining("已整体重置响应并按 500 收口"), 0U) << "过载被记成了业务缺陷那一本账";

        // 收尾：放行门闩并等这批积压真的做完，再让它们出作用域。判据只用两个原子计数，
        // 刻意不 poll Task::isReady()——那读的是协程帧，而帧只能由它自己的循环线程碰：
        // CI 的 ThreadSanitizer 报的就是这个形状（测试线程在 poll done()，循环线程同时在写同一份帧）
        isGateOpen.store(true, std::memory_order_release);
        const std::size_t expectedCompleted = completedBefore + 1U + Core::AsyncExecutor::kMaximumPendingTasksPerWorker;
        const auto        drainFinished     = [&executor, &fixture, expectedCompleted]
        {
            // 完成计数对齐只说明「恢复动作已投回循环」，还要等循环把那批投掷消化完：
            // 否则 heldTasks 出作用域时，队列里还有一条句柄指着即将释放的帧
            return executor.completedTaskCount() >= expectedCompleted && fixture.loop().scheduler().remotePendingCount() == 0;
        };
        ASSERT_TRUE(waitForCondition(drainFinished, kWaitTimeout)) << "放行后积压没有排空：完成计数 " << executor.completedTaskCount() << " / 期望 " << expectedCompleted
                                                                   << "，循环在途投掷 " << fixture.loop().scheduler().remotePendingCount();

        EXPECT_TRUE(fixture.closePeerAndAwaitFinished());
    }

    /**
     * @brief 钉住：真缺陷（`std::logic_error`）仍然归 500，不带 Retry-After
     * @details 上面那条把过载挪去 503 之后，这条守住另一半：两类挤在一个状态码里就等于哪类都没说清。
     *          判据刻意用标准库的 logic_error 而不是框架异常——它就是「代码写错了」那一族的形状
     */
    TEST(HttpSession, StillAnswers500WithoutRetryAfterWhenTheHandlerThrowsLogicError)
    {
        HttpSessionFixture fixture;
        ASSERT_TRUE(fixture.isValid());
        fixture.router().get("/defect",
                             [](HttpRequest &, HttpResponse &) -> Core::Task<>
                             {
                                 throw std::logic_error("测试用：业务代码的真缺陷");
                                 co_return;
                             });

        ASSERT_TRUE(fixture.writeRequest(makeRequestText("GET /defect HTTP/1.1", {"host: test"})));
        fixture.start();

        std::string responseText;
        ASSERT_TRUE(awaitResponseLines(fixture, responseText, 1, kWaitTimeout)) << "抛 logic_error 后没有拿到响应：上界 kWaitTimeout";
        EXPECT_TRUE(containsStatusLine(responseText, "HTTP/1.1 500")) << "真缺陷没归 500，实际响应：" + responseText;
        EXPECT_EQ(responseText.find("retry-after"), std::string::npos) << "代码缺陷被当成可退避的过载：重试一百次它还是错";

        EXPECT_TRUE(fixture.closePeerAndAwaitFinished());
    }

    TEST(HttpSession, PropagatesConnectionStopToRequestCancelToken)
    {
        HttpSessionFixture fixture;
        ASSERT_TRUE(fixture.isValid());

        // 连接的停止请求要经 Detail::ConnectionCancelForwarder 转成本次请求的协作式取消，
        // 业务侧只认 request.cancelToken() 一处出口
        std::atomic<bool> handlerEntered{false};
        std::atomic<bool> cancelObserved{false};
        Core::EventLoop  &loop = fixture.loop();
        fixture.router().get("/slow",
                             [&loop, &handlerEntered, &cancelObserved](HttpRequest &request, HttpResponse &response) -> Core::Task<>
                             {
                                 Core::Timer timer(loop);
                                 handlerEntered.store(true, std::memory_order_release);
                                 // 最多轮询 1 秒；用例在 handler 进入循环后立刻发出停止请求，余量足够
                                 for (int pollRound = 0; pollRound < 200 && !request.cancelToken().stop_requested(); ++pollRound)
                                 {
                                     co_await timer.waitFor(std::chrono::milliseconds(5));
                                 }
                                 cancelObserved.store(request.cancelToken().stop_requested(), std::memory_order_release);
                                 response.setBody("slow-finished");
                                 co_return;
                             });

        ASSERT_TRUE(fixture.writeRequest(makeRequestText("GET /slow HTTP/1.1", {"host: test"})));
        fixture.start();

        // 时序说明：两个等待都是 2 秒上界。第一步证明 handler 已在跑（才会命中转发器），
        // 第二步要求它在同一轮事务里观察到取消信号；handler 内部的自轮询上限是 1 秒。
        ASSERT_TRUE(waitForCondition([&handlerEntered] { return handlerEntered.load(std::memory_order_acquire); }, kWaitTimeout)) << "handler 未进入：上界 kWaitTimeout";
        EXPECT_TRUE(fixture.session().cancelable().requestStop());
        EXPECT_TRUE(waitForCondition([&cancelObserved] { return cancelObserved.load(std::memory_order_acquire); }, kWaitTimeout)) << "连接停止没转成请求取消：上界 kWaitTimeout";

        EXPECT_TRUE(fixture.closePeerAndAwaitFinished());
    }

    TEST(HttpSession, ClosesSocketWhenKeepAliveRoundEnds)
    {
        HttpSessionFixture fixture;
        ASSERT_TRUE(fixture.isValid());
        addPathEchoingRoute(fixture.router(), "/done");

        // HTTP/1.0 且没有显式 keep-alive：答完就必须断连，且会话要自己把 socket 关掉
        ASSERT_TRUE(fixture.writeRequest(makeRequestText("GET /done HTTP/1.0", {"host: test"})));
        fixture.start();

        std::string responseText;
        ASSERT_TRUE(awaitResponseLines(fixture, responseText, 1, kWaitTimeout));
        // 状态行版本跟随请求，不硬编码 1.1
        EXPECT_TRUE(containsStatusLine(responseText, "HTTP/1.0 200"));
        EXPECT_NE(responseText.find("connection: close"), std::string::npos);
        EXPECT_EQ(responseText.find("connection: keep-alive"), std::string::npos) << "1.0 判定为断开时不该同时宣告保活";

        EXPECT_TRUE(fixture.awaitFinished(kWaitTimeout)) << "1.0 事务结束后会话未收口：上界 kWaitTimeout";
        // 会话收口即关闭它那一端：测试端随后必然读到 EOF（返回 0），而不是「暂时没数据」
        std::string drainedText;
        EXPECT_TRUE(readUntilPeerClosed(fixture.peerDescriptor(), drainedText, kWaitTimeout)) << "会话退出后描述符没有关掉：上界 kWaitTimeout";
    }

    TEST(HttpSession, EchoesKeepAliveHeaderForHttp10Request)
    {
        HttpSessionFixture fixture;
        ASSERT_TRUE(fixture.isValid());
        addPathEchoingRoute(fixture.router(), "/legacy");

        // HTTP/1.0 显式要求保活时，服务端必须把 keep-alive 显式回给对方，
        // 否则两端各按自己的默认值理解这条连接，出现「一端留着、一端关掉」的错位
        ASSERT_TRUE(fixture.writeRequest(makeRequestText("GET /legacy HTTP/1.0", {"host: test", "connection: keep-alive"})));
        fixture.start();

        std::string responseText;
        ASSERT_TRUE(awaitResponseLines(fixture, responseText, 1, kWaitTimeout));
        EXPECT_TRUE(containsStatusLine(responseText, "HTTP/1.0 200"));
        EXPECT_NE(responseText.find("connection: keep-alive"), std::string::npos);
        EXPECT_FALSE(fixture.isFinished()) << "1.0 显式保活的连接被提前收口";

        EXPECT_TRUE(fixture.closePeerAndAwaitFinished());
    }

    // ============================================================================
    // HEAD：复用 GET 的处理器，头部逐字节一致但不发正文
    // ============================================================================

    TEST(HttpSession, ReusesGetHandlerForHeadRequestWithIdenticalHeadAndNoBody)
    {
        // RFC 9110 §9.1：只注册了 get() 的路径也必须应答 HEAD。头部要与 GET 逐字节一致，
        // 正文一个字节都不发。请求一律带 connection: close：会话答完即收口，
        // 「读到 EOF」因此是本用例手里最确定的「响应已经结束」信号
        const auto registerDocumentRoute = [](Router &router)
        {
            router.get("/document",
                       [](HttpRequest &, HttpResponse &response) -> Core::Task<>
                       {
                           // date 由用例钉死：默认由序列化层按当前时刻生成，两次请求跨秒会让
                           // 「逐字节一致」偶发失败，而那与被测契约无关
                           response.setHeader("date", "Mon, 01 Jan 2024 00:00:00 GMT");
                           response.setBody("1234567");
                           co_return;
                       });
        };

        std::string getResponseText;
        {
            HttpSessionFixture getFixture;
            ASSERT_TRUE(getFixture.isValid()) << "全双工描述符对创建失败";
            registerDocumentRoute(getFixture.router());
            ASSERT_TRUE(getFixture.writeRequest(makeRequestText("GET /document HTTP/1.1", {"host: test", "connection: close"})));
            getFixture.start();
            ASSERT_TRUE(readUntilPeerClosed(getFixture.peerDescriptor(), getResponseText, kWaitTimeout)) << "GET 请求未在时限内收口：上界 kWaitTimeout";
        }

        std::string headResponseText;
        {
            HttpSessionFixture headFixture;
            ASSERT_TRUE(headFixture.isValid()) << "全双工描述符对创建失败";
            registerDocumentRoute(headFixture.router());
            ASSERT_TRUE(headFixture.writeRequest(makeRequestText("HEAD /document HTTP/1.1", {"host: test", "connection: close"})));
            headFixture.start();
            ASSERT_TRUE(readUntilPeerClosed(headFixture.peerDescriptor(), headResponseText, kWaitTimeout)) << "HEAD 请求未在时限内收口：上界 kWaitTimeout";
        }

        const std::size_t headTerminatorPosition = getResponseText.find("\r\n\r\n");
        ASSERT_NE(headTerminatorPosition, std::string::npos) << "GET 响应里没有头部块终止空行";
        const std::string getHead = getResponseText.substr(0, headTerminatorPosition + 4);
        ASSERT_EQ(getResponseText.size(), getHead.size() + 7U) << "GET 响应应当是头部加 7 字节正文";
        EXPECT_NE(getHead.find("content-length: 7"), std::string::npos) << getHead;

        // HEAD 回的正是同一份头部（状态行、content-length 与其余头部逐字节相同）
        EXPECT_EQ(headResponseText, getHead) << "HEAD 的头部与 GET 不一致：" << headResponseText;
        // 逐字节相等已经涵盖一切，这里把状态行与 content-length 再各钉一次：失败信息更好读
        EXPECT_TRUE(headResponseText.starts_with("HTTP/1.1 200 OK\r\n")) << headResponseText;
        EXPECT_NE(headResponseText.find("content-length: 7"), std::string::npos) << headResponseText;
        // 且没有正文：响应字节数正好等于头部长度，末尾就是头部块终止空行
        EXPECT_EQ(headResponseText.size(), getHead.size()) << "HEAD 响应多出了正文字节：" << headResponseText.substr(getHead.size());
        EXPECT_TRUE(headResponseText.ends_with("\r\n\r\n")) << headResponseText;
    }

    TEST(HttpSession, RunsExplicitlyRegisteredHeadHandlerInsteadOfGetHandler)
    {
        HttpSessionFixture fixture;
        ASSERT_TRUE(fixture.isValid()) << "全双工描述符对创建失败";

        // 两个处理器给出不同长度的正文：线上出现哪条 content-length，就是谁被选中
        fixture.router().get("/probe",
                             [](HttpRequest &, HttpResponse &response) -> Core::Task<>
                             {
                                 response.setBody("from-get-handler");
                                 co_return;
                             });
        fixture.router().head("/probe",
                              [](HttpRequest &, HttpResponse &response) -> Core::Task<>
                              {
                                  response.setBody("head");
                                  co_return;
                              });

        ASSERT_TRUE(fixture.writeRequest(makeRequestText("HEAD /probe HTTP/1.1", {"host: test", "connection: close"})));
        fixture.start();

        std::string responseText;
        ASSERT_TRUE(readUntilPeerClosed(fixture.peerDescriptor(), responseText, kWaitTimeout)) << "HEAD 请求未在时限内收口：上界 kWaitTimeout";

        EXPECT_TRUE(containsStatusLine(responseText, "HTTP/1.1 200")) << responseText;
        EXPECT_NE(responseText.find("content-length: 4"), std::string::npos) << "显式注册的 head() 没有优先于 GET 复用：" << responseText;
        EXPECT_EQ(responseText.find("content-length: 16"), std::string::npos) << "被选中的是 GET 处理器：" << responseText;
        EXPECT_EQ(responseText.find("from-get-handler"), std::string::npos) << "GET 处理器被跑到：" << responseText;

        const std::size_t headTerminatorPosition = responseText.find("\r\n\r\n");
        ASSERT_NE(headTerminatorPosition, std::string::npos);
        EXPECT_EQ(responseText.size(), headTerminatorPosition + 4) << "HEAD 响应多出了正文字节";
    }

    TEST(HttpSession, Reports405WithAllowWithoutHeadForHeadRequestOnPostOnlyPath)
    {
        HttpSessionFixture fixture;
        ASSERT_TRUE(fixture.isValid()) << "全双工描述符对创建失败";

        fixture.router().post("/submit",
                              [](HttpRequest &, HttpResponse &response) -> Core::Task<>
                              {
                                  response.setBody("created");
                                  co_return;
                              });

        ASSERT_TRUE(fixture.writeRequest(makeRequestText("HEAD /submit HTTP/1.1", {"host: test", "connection: close"})));
        fixture.start();

        std::string responseText;
        ASSERT_TRUE(readUntilPeerClosed(fixture.peerDescriptor(), responseText, kWaitTimeout)) << "HEAD 请求未在时限内收口：上界 kWaitTimeout";

        // 路径上只有 POST：HEAD 复用 GET 无从谈起，Allow 如实列出 POST
        // （GET 存在时才会按 RFC 9110 §9.3.2/§15.5.6 补上隐含可用的 HEAD）
        EXPECT_TRUE(containsStatusLine(responseText, "HTTP/1.1 405")) << responseText;
        constexpr std::string_view allowHeaderName = "allow: ";
        const std::size_t          allowPosition   = responseText.find(allowHeaderName);
        ASSERT_NE(allowPosition, std::string::npos) << responseText;
        const std::size_t allowEnd = responseText.find("\r\n", allowPosition);
        ASSERT_NE(allowEnd, std::string::npos) << responseText;
        EXPECT_EQ(responseText.substr(allowPosition + allowHeaderName.size(), allowEnd - allowPosition - allowHeaderName.size()), "POST");

        const std::size_t headTerminatorPosition = responseText.find("\r\n\r\n");
        ASSERT_NE(headTerminatorPosition, std::string::npos);
        EXPECT_EQ(responseText.size(), headTerminatorPosition + 4) << "405 的正文也不该发给 HEAD";
    }
} // namespace AsynGyanis::Net
