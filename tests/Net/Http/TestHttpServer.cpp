// HttpServer 单元测试：静态目录配置的幂等语义、请求路径清洗的越权拦截、HEAD 收尾， 以及静态文件的条件请求（ETag / Last-Modified / 304）与单区间 Range（206/416）
#include "Net/Http/Server/HttpServer.h"
#include "Net/Tcp/PerIpConnectionLimiter.h"

#include "Core/EventLoop/EventLoop.h"
#include "Core/Socket/AsyncSocket.h"
#include "Core/Socket/Connection.h"
#include "Core/Socket/InetAddress.h"
#include "Net/Http/Message/HttpDate.h"
#include "Net/Http/Server/HttpSession.h"
#include "Net/Http/Routing/Router.h"

#include "ExpectedAssertions.h"
#include "Platform/FileSystem/FileSystem.h"
#include "Platform/Platform.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace AsynGyanis::Net
{
    namespace
    {
        /// 落在静态根目录之外的探针文件内容：任何响应里出现它，都说明路径清洗被绕过
        constexpr std::string_view kLeakedFileContent = "SECRET-OUTSIDE-ROOT-CONTENT";

        /// 静态根目录内的正常文件正文
        constexpr std::string_view kHelloFileContent = "hello-from-static-root";

        /// 备用目录（第二次配置用）里的文件正文
        constexpr std::string_view kAlternateFileContent = "alternate-root-index-page";

        /**
         * @brief 临时静态目录树夹具
         *
         * @details 在系统临时目录下建出一棵最小站点树：首选静态根目录（含子目录与多种扩展名）、第二次配置指向的目录
         *          （验证幂等更新）、以及根目录之外的探针文件（穿越成功就会被读到）。析构递归删除整个 base，用例失败退出也不留临时文件。
         */
        class TemporaryStaticTree
        {
        public:
            explicit TemporaryStaticTree(const std::string &namePrefix)
            {
                static std::atomic<unsigned int> sequenceCounter{0};

                // 三重盐值隔开同一秒内并发运行的多个测试进程（gtest_discover_tests 会按用例起进程）
                const std::string salt = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "_" + std::to_string(sequenceCounter.fetch_add(1)) + "_" +
                                         std::to_string(static_cast<unsigned int>(std::hash<std::thread::id>{}(std::this_thread::get_id())));
                m_baseDirectory        = std::filesystem::temp_directory_path() / ("AsynGyanis_Net_" + namePrefix + "_" + salt);

                m_staticRoot    = m_baseDirectory / "static";
                m_alternateRoot = m_baseDirectory / "alternate";

                std::error_code error;
                std::filesystem::create_directories(m_staticRoot / "sub", error);
                std::filesystem::create_directories(m_alternateRoot, error);

                writeTextFile(m_staticRoot / "hello.txt", kHelloFileContent);
                writeTextFile(m_staticRoot / "sub" / "page.html", "<html>sub-page</html>");
                writeTextFile(m_staticRoot / "sub" / "blob.bin", "binary-blob-contents");
                writeTextFile(m_staticRoot / "PAGE.HTML", "upper-case-extension-page");
                writeTextFile(m_alternateRoot / "index.html", kAlternateFileContent);
                writeTextFile(m_baseDirectory / "leak.txt", kLeakedFileContent);
            }

            /**
             * @brief 连同根外探针文件一起删掉整棵临时树
             * @details 用 remove_all 而不是逐个删：链接/连接点会让目录树形状与建树时不同，逐个枚举容易漏；
             *          error_code 版本吞掉失败——析构里抛异常会直接 terminate，残留目录交给系统临时区回收
             */
            ~TemporaryStaticTree()
            {
                std::error_code error;
                std::filesystem::remove_all(m_baseDirectory, error);
            }

            TemporaryStaticTree(const TemporaryStaticTree &)            = delete;
            TemporaryStaticTree &operator=(const TemporaryStaticTree &) = delete;

            /// 首选静态根目录
            [[nodiscard]] const std::filesystem::path &staticRoot() const noexcept
            {
                return m_staticRoot;
            }

            /// 第二次配置指向的目录
            [[nodiscard]] const std::filesystem::path &alternateRoot() const noexcept
            {
                return m_alternateRoot;
            }

            /**
             * @brief 用原子替换的方式换掉静态根目录里的一个文件
             * @details 先写同目录的临时文件再 rename 覆盖：被缓存映射着的文件在 Windows 上无法就地截断，
             *          而「写临时文件 + 替换」正是部署侧更新静态文件的常规做法，用例要按它来验。
             */
            void replaceStaticFile(const std::string &fileName, const std::string_view content) const
            {
                const std::filesystem::path target = m_staticRoot / fileName;
                writeTextFile(target.string() + ".incoming", content);
                std::error_code error;
                std::filesystem::rename(target.string() + ".incoming", target, error);
                if (error)
                {
                    throw std::runtime_error("替换静态夹具文件失败：" + error.message());
                }
            }

            /**
             * @brief 在静态根目录里建一条指向根外探针文件的链接，返回请求路径
             * @details 先试文件符号链接；Windows 没开开发者模式或没提权时改试目录连接点
             *          （mklink /J，普通用户可用），连接点指向基目录，请求路径再经它取根外文件。
             *          两种链接都代表「根内的名字最终落到根外」，包含判定必须同样拦下。
             * @param linkName 链接文件名（落在静态根目录之内）
             * @return std::optional<std::string> 能触发越界检查的请求路径；两种链接都建不出来时为空
             */
            [[nodiscard]] std::optional<std::string> createEscapeLink(const std::string &linkName) const
            {
                std::error_code error;
                std::filesystem::create_symlink(m_baseDirectory / "leak.txt", m_staticRoot / linkName, error);
                if (!error)
                {
                    return "/" + linkName;
                }
#if ASYN_PLATFORM_WIN32
                const std::filesystem::path junction = m_staticRoot / (linkName + "-dir");
                const std::string           command  = "mklink /J \"" + junction.string() + "\" \"" + m_baseDirectory.string() + "\" > nul 2>&1";
                if (std::system(command.c_str()) == 0 && std::filesystem::is_directory(junction, error))
                {
                    return "/" + junction.filename().string() + "/leak.txt";
                }
#endif
                return std::nullopt;
            }

            /**
             * @brief 目录是否真的建起来了
             * @return bool true 表示静态根是目录，且 hello.txt、根外 leak.txt 都是常规文件
             * @details 建不起来时用例应当立即失败，而不是把「404」误读成「拦截成功」——两种失败在响应上长得一样
             */
            [[nodiscard]] bool isReady() const
            {
                std::error_code error;
                return std::filesystem::is_directory(m_staticRoot, error) && std::filesystem::is_regular_file(m_staticRoot / "hello.txt", error) &&
                       std::filesystem::is_regular_file(m_baseDirectory / "leak.txt", error);
            }

            /// 目录路径文本（交给 staticFileDir 的入参形式）
            [[nodiscard]] std::string staticRootText() const
            {
                return m_staticRoot.string();
            }

            [[nodiscard]] std::string alternateRootText() const
            {
                return m_alternateRoot.string();
            }

        private:
            /// 以二进制写入一段文本，失败即抛：夹具建不起来时没有任何断言意义
            static void writeTextFile(const std::filesystem::path &filePath, const std::string_view content)
            {
                std::ofstream file(filePath, std::ios::out | std::ios::binary | std::ios::trunc);
                if (!file.is_open())
                {
                    throw std::runtime_error("临时静态站点夹具文件创建失败");
                }
                file.write(content.data(), static_cast<std::streamsize>(content.size()));
                if (!file.good())
                {
                    throw std::runtime_error("临时静态站点夹具文件写入失败");
                }
            }

            std::filesystem::path m_baseDirectory; ///< 本次用例独占的基目录
            std::filesystem::path m_staticRoot;    ///< 首选静态根目录 base/static
            std::filesystem::path m_alternateRoot; ///< 备用目录 base/alternate
        };

        /**
         * @brief 构造一条只填了方法、URI 与版本的请求
         * @param method 请求方法
         * @param uri 原始 URI（静态服务读的就是未解码的 path()）
         * @return HttpRequest 可直接交给 route() 的请求对象
         */
        HttpRequest makeRequest(const HttpMethod method, std::string uri)
        {
            HttpRequest request;
            request.setMethod(method);
            request.setUri(std::move(uri));
            request.setHttpVersion("HTTP/1.1");
            return request;
        }

        /**
         * @brief 同步跑完一次路由
         * @details 静态文件处理函数只做文件系统读写、不碰网络，因此协程必然在首次 resume()
         *          内跑完；若没跑完说明有人在测试链里偷偷挂起，直接判失败而不是把用例吊死。
         * @param router 被测路由器
         * @param request 请求对象
         * @param response 响应对象
         */
        void routeRequestSync(Router &router, HttpRequest &request, HttpResponse &response)
        {
            Core::Task<> routeTask = router.route(request, response);
            routeTask.handle().resume();
            ASSERT_TRUE(routeTask.isReady()) << "路由协程未在同步路径上跑完：静态处理不该真实挂起";
            routeTask.handle().promise().result();
        }

        /**
         * @brief 把请求打到服务器上跑一遍，返回已填充的响应
         * @param server 被测服务器（用其 router()）
         * @param method 请求方法
         * @param uri 原始 URI
         * @return HttpResponse 路由写完的响应
         */
        HttpResponse serveRequest(HttpServer &server, const HttpMethod method, std::string uri)
        {
            HttpRequest  request = makeRequest(method, std::move(uri));
            HttpResponse response;
            routeRequestSync(server.router(), request, response);
            return response;
        }

        /**
         * @brief 把带附加头部的请求打到服务器上跑一遍，返回已填充的响应
         * @param server 被测服务器（用其 router()）
         * @param method 请求方法
         * @param uri 原始 URI
         * @param headers 附加头部（名, 值）序列，用于构造条件请求与 Range 请求
         * @return HttpResponse 路由写完的响应
         */
        HttpResponse serveRequestWithHeaders(HttpServer &server, const HttpMethod method, std::string uri, const std::vector<std::pair<std::string, std::string>> &headers)
        {
            HttpRequest request = makeRequest(method, std::move(uri));
            for (const auto &[headerName, headerText]: headers)
            {
                request.addHeader(headerName, headerText);
            }
            HttpResponse response;
            routeRequestSync(server.router(), request, response);
            return response;
        }

        /// 响应头值（可重复头部取首条），不存在时返回空串
        std::string headerValueOf(const HttpResponse &response, const std::string &headerName)
        {
            const std::optional<std::string> value = response.getHeader(headerName);
            return value.value_or(std::string{});
        }

        /**
         * @brief 规范化后的路径文本，用于和 staticFileDir() 的返回值对账
         * @details 实现里配置落定前做过 weakly_canonical，比对必须走同一条归一化路径，
         *          否则会被 Windows 短文件名、/tmp 符号链接这类平台差异误伤。
         */
        std::string canonicalPathText(const std::filesystem::path &directoryPath)
        {
            std::error_code error;
            return std::filesystem::weakly_canonical(directoryPath, error).string();
        }
        /**
         * @brief 拼一份 multipart/byteranges 的正文（分隔符固定，见实现里的 kByterangesBoundary）
         * @param segments 每段的 (start, end, 正文)，按要上线的顺序给出
         * @param representationSize 表示总长，写进每段的 Content-Range
         * @param mimeType 每段带上的媒体类型
         * @return 完整正文文本
         */
        std::string makeByterangesBody(const std::vector<std::pair<std::string, std::string>> &segments, const std::size_t representationSize, const std::string_view mimeType)
        {
            std::string body;
            for (const std::pair<std::string, std::string> &segment: segments)
            {
                body += "--AsynGyanisByteranges\r\n";
                body += "content-type: ";
                body += mimeType;
                body += "\r\n";
                body += "content-range: bytes " + segment.first + "/" + std::to_string(representationSize) + "\r\n";
                body += "\r\n";
                body += segment.second;
                body += "\r\n";
            }
            body += "--AsynGyanisByteranges--\r\n";
            return body;
        }
    } // namespace

    TEST(HttpServer, CreatesHttpSessionForAcceptedSocket)
    {
        // HttpServer 必须已重写纯虚钩子才能被实例化；基类的拷贝/移动禁令同时传导到本类
        static_assert(!std::is_abstract_v<HttpServer>, "HttpServer 重写了 createConnection，应当可实例化");
        static_assert(!std::is_copy_constructible_v<HttpServer>, "HttpServer 禁止拷贝");
        static_assert(!std::is_move_constructible_v<HttpServer>, "HttpServer 禁止移动");

        Core::EventLoop loop;
        HttpServer      server(loop, Core::InetAddress::localhost(0));

        std::shared_ptr<Core::Connection> connection = server.createConnection(Core::AsyncSocket(loop, -1));

        // 契约是「永不返回空指针」：基类那条丢弃连接的分支在 HttpServer 这里不该被走到
        ASSERT_NE(connection, nullptr);
        EXPECT_NE(std::dynamic_pointer_cast<HttpSession>(connection), nullptr);
    }

    TEST(HttpServer, ServesNothingUntilStaticDirectoryIsConfigured)
    {
        Core::EventLoop loop;
        HttpServer      server(loop, Core::InetAddress::localhost(0));

        // 没调用过 staticFileDir() 就不该有兜底路由，也不该报告任何目录
        EXPECT_TRUE(server.staticFileDir().empty());
        const HttpResponse response = serveRequest(server, HttpMethod::GET, "/hello.txt");
        EXPECT_EQ(response.status(), 404);
    }

    TEST(HttpServer, RepeatedStaticFileDirOnlyUpdatesConfiguration)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticDirIdempotent");
        ASSERT_TRUE(tree.isReady()) << "临时静态目录树创建失败，后续断言没有意义";

        // 回归防护：首次调用注册一条 "*" 兜底路由，之后再调只更新配置。
        // 目录字符串必须被共享持有：按值捕获会让第二次调用改不动已注册的路由，还会多塞一条 "*"，
        // 表现为「新目录不生效、旧目录仍在服务」
        server.staticFileDir(tree.staticRootText());
        server.staticFileDir(tree.alternateRootText());

        EXPECT_EQ(server.staticFileDir(), canonicalPathText(tree.alternateRoot()));

        const HttpResponse oldDirectoryFile = serveRequest(server, HttpMethod::GET, "/hello.txt");
        EXPECT_EQ(oldDirectoryFile.status(), 404) << "旧目录仍被服务：说明第二次配置注册出了第二条兜底路由";

        const HttpResponse newDirectoryFile = serveRequest(server, HttpMethod::GET, "/index.html");
        EXPECT_EQ(newDirectoryFile.status(), 200);
        EXPECT_EQ(newDirectoryFile.body(), kAlternateFileContent);
    }

    TEST(HttpServer, EmptyDirectoryPathDisablesStaticService)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticDirDisable");
        ASSERT_TRUE(tree.isReady());

        server.staticFileDir(tree.staticRootText());
        ASSERT_EQ(serveRequest(server, HttpMethod::GET, "/hello.txt").status(), 200);

        // 空串按「关闭静态服务」处理：比让调用方传一个不存在的目录再等它规范化失败更直白
        server.staticFileDir("");
        EXPECT_TRUE(server.staticFileDir().empty());
        EXPECT_EQ(serveRequest(server, HttpMethod::GET, "/hello.txt").status(), 404);
    }

    /**
     * @brief 钉住：空文件是一条合法表示，不能因为「正文没打开、身份比不了」被判成服务端故障
     * @details 正文长度为 0 时读正文那一步压根不打开文件（省一次系统调用），因此也就拿不到「实际读到的
     *          那个对象」的身份。验证器与正文的一致性判定必须在缺这份证据时放行，否则每个空文件都回 500。
     */
    TEST(HttpServer, ServesEmptyStaticFileAsZeroLengthRepresentation)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticDirEmptyFile");
        ASSERT_TRUE(tree.isReady());

        {
            std::ofstream emptyFile(tree.staticRoot() / "empty.txt", std::ios::out | std::ios::binary | std::ios::trunc);
        }

        server.staticFileDir(tree.staticRootText());

        const HttpResponse response = serveRequest(server, HttpMethod::GET, "/empty.txt");
        EXPECT_EQ(response.status(), 200) << "空文件被误判成版本不一致：它没打开文件，也就没有可比的身份";
        EXPECT_TRUE(response.body().empty());
        EXPECT_TRUE(response.getHeader("etag").has_value()) << "空文件同样是一条可缓存的表示，验证器要给";
        EXPECT_EQ(headerValueOf(response, "content-type"), "text/plain");
    }

    TEST(HttpServer, ServesFileFromNestedSubdirectory)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticDirNested");
        ASSERT_TRUE(tree.isReady());

        server.staticFileDir(tree.staticRootText());

        const HttpResponse response = serveRequest(server, HttpMethod::GET, "/sub/page.html");
        EXPECT_EQ(response.status(), 200);
        EXPECT_EQ(response.body(), "<html>sub-page</html>");
        // 多级子目录要原样落到根目录之下，content-type 由扩展名给出
        EXPECT_EQ(headerValueOf(response, "content-type"), "text/html");
        // content-length 由响应序列化时按正文真实长度补齐（处理函数并不自设这一条）
        EXPECT_FALSE(response.getHeader("content-length").has_value());
        EXPECT_NE(response.toString().find("content-length: 21"), std::string::npos);

        const HttpResponse rootFile = serveRequest(server, HttpMethod::GET, "/hello.txt");
        EXPECT_EQ(rootFile.status(), 200);
        EXPECT_EQ(rootFile.body(), kHelloFileContent);
        EXPECT_EQ(headerValueOf(rootFile, "content-type"), "text/plain");
    }

    /**
     * @brief 钉住：URI 里百分号编码的非 ASCII 文件名要取得到，而不是 404
     * @details 静态服务把 URI 解码成 UTF-8 文本之后，直接把这段窄串交给 std::filesystem::path 会让
     *          Windows 按本地代码页解释这些字节，取到的是另一个（不存在的）目录项。名字取泰文而不取
     *          中文：中文在中文语境的 Windows 上能被代码页往返，那条路在这里测不出东西。
     */
    TEST(HttpServer, ServesPercentEncodedNonAsciiFileName)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticDirNonAsciiName");
        ASSERT_TRUE(tree.isReady());

        const std::string fileNameUtf8 = std::string("\xE0\xB8\x81\xE0\xB8\x82") + ".txt";
        const std::string fileContent  = "thai-file-name";
        {
            std::ofstream file(tree.staticRoot() / Platform::FileSystem::pathFromUtf8(fileNameUtf8), std::ios::out | std::ios::binary);
            file << fileContent;
        }

        server.staticFileDir(tree.staticRootText());

        const HttpResponse response = serveRequest(server, HttpMethod::GET, "/%E0%B8%81%E0%B8%82.txt");
        EXPECT_EQ(response.status(), 200) << "非 ASCII 的静态文件名取不到：URI 解码出的 UTF-8 字节又被按本地代码页解释了一次";
        EXPECT_EQ(response.body(), fileContent);
        EXPECT_EQ(headerValueOf(response, "content-type"), "text/plain") << "MIME 取自扩展名，路径换一套编码不该改掉它";
    }

    /**
     * @brief 钉住：非 ASCII 的静态根目录配得进、读得回，且其下的文件取得到
     * @details 配置口与查询口必须是同一刻度：Windows 上两侧原先各经一次本地代码页转换（配置时把窄串
     *          交给 path，查询时用 path::string() 出串），于是中文站点目录读回来是另一串字节，请求
     *          更是全落在一个不存在的目录上。
     */
    TEST(HttpServer, StaticRootWithNonAsciiNameIsEchoedAndServed)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticDirNonAsciiRoot");
        ASSERT_TRUE(tree.isReady());

        const std::string           rootNameUtf8 = std::string("\xE6\x96\x87") + "\xE4\xBB\xB6";
        const std::filesystem::path rootPath     = tree.staticRoot() / Platform::FileSystem::pathFromUtf8(rootNameUtf8);
        std::error_code             createError;
        std::filesystem::create_directories(rootPath, createError);
        ASSERT_FALSE(createError) << createError.message();
        {
            std::ofstream file(rootPath / "index.txt", std::ios::out | std::ios::binary);
            file << "under-a-unicode-root";
        }

        server.staticFileDir(Platform::FileSystem::utf8FromPath(rootPath));
        ASSERT_FALSE(server.staticFileDir().empty()) << "目录被判成规范化失败，静态服务根本没开起来";
        EXPECT_NE(server.staticFileDir().find(rootNameUtf8), std::string::npos) << "按 UTF-8 配进去的目录名读回来换了编码：两侧不同刻度就没法核对配置，也没法和 URI 里的名字比对";

        const HttpResponse response = serveRequest(server, HttpMethod::GET, "/index.txt");
        EXPECT_EQ(response.status(), 200);
        EXPECT_EQ(response.body(), "under-a-unicode-root");
    }

    TEST(HttpServer, FollowsExtensionCaseForContentType)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticDirMimeType");
        ASSERT_TRUE(tree.isReady());

        server.staticFileDir(tree.staticRootText());

        // 磁盘上是大写扩展名，浏览器仍要拿到 text/html，否则站点改名大小写就掉进下载
        const HttpResponse htmlResponse = serveRequest(server, HttpMethod::GET, "/PAGE.HTML");
        EXPECT_EQ(htmlResponse.status(), 200);
        EXPECT_EQ(headerValueOf(htmlResponse, "content-type"), "text/html");

        // 表内没有的扩展名按二进制流兜底
        const HttpResponse binaryResponse = serveRequest(server, HttpMethod::GET, "/sub/blob.bin");
        EXPECT_EQ(binaryResponse.status(), 200);
        EXPECT_EQ(headerValueOf(binaryResponse, "content-type"), "application/octet-stream");
    }

    TEST(HttpServer, AnswersHeadWithRealContentLengthAndWithoutBody)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticDirHead");
        ASSERT_TRUE(tree.isReady());

        server.staticFileDir(tree.staticRootText());

        const std::uintmax_t fileSize = std::filesystem::file_size(tree.staticRoot() / "hello.txt");
        ASSERT_GT(fileSize, 0u);

        // HEAD 只报「GET 会给出多大」：正文一个字节都不必读，但 content-length 必须是真实大小
        const HttpResponse response = serveRequest(server, HttpMethod::HEAD, "/hello.txt");
        EXPECT_EQ(response.status(), 200);
        EXPECT_TRUE(response.body().empty());
        EXPECT_EQ(headerValueOf(response, "content-length"), std::to_string(fileSize));
        EXPECT_EQ(headerValueOf(response, "content-type"), "text/plain");
    }

    TEST(HttpServer, RejectsMethodsOtherThanGetAndHeadWith405)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticDirMethod");
        ASSERT_TRUE(tree.isReady());

        server.staticFileDir(tree.staticRootText());

        const HttpResponse response = serveRequest(server, HttpMethod::POST, "/hello.txt");
        EXPECT_EQ(response.status(), 405);
        // 静态目录只读：405 必须如实交代支持的方法集合
        EXPECT_EQ(headerValueOf(response, "allow"), "GET, HEAD");
    }

    TEST(HttpServer, ReportsNotFoundForMissingFileAndForDirectoryItself)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticDirMissing");
        ASSERT_TRUE(tree.isReady());

        server.staticFileDir(tree.staticRootText());

        EXPECT_EQ(serveRequest(server, HttpMethod::GET, "/no-such-file.txt").status(), 404);
        // 本服务器不做目录索引：请求打到根目录或子目录本身都按「无此资源」处理
        EXPECT_EQ(serveRequest(server, HttpMethod::GET, "/").status(), 404);
        EXPECT_EQ(serveRequest(server, HttpMethod::GET, "/sub").status(), 404);
        EXPECT_EQ(serveRequest(server, HttpMethod::GET, "/.").status(), 404);
    }

    TEST(HttpServer, BlocksEncodedParentTraversalWith403)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticDirTraversal");
        ASSERT_TRUE(tree.isReady());

        server.staticFileDir(tree.staticRootText());

        // 三种写法指向同一件事：往上走一级去读根目录之外的 leak.txt。
        // 百分号解码之后才做分段判断，所以 %2e%2e 与 ..%2f 都骗不过清洗逻辑
        const std::vector<std::string> attackPaths{
                "/%2e%2e/leak.txt", "/%2E%2E/leak.txt", "/..%2fleak.txt", "/../leak.txt", "/static/..%2f..%2fetc", "/%2e%2e",
        };

        for (const std::string &attackPath: attackPaths)
        {
            const HttpResponse response = serveRequest(server, HttpMethod::GET, attackPath);
            EXPECT_EQ(response.status(), 403) << "攻击路径：" << attackPath;
            EXPECT_EQ(response.body().find(kLeakedFileContent), std::string_view::npos) << "攻击路径：" << attackPath;
        }
    }

    TEST(HttpServer, BlocksSymlinkEscapingTheRootWith403)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticDirSymlink");
        ASSERT_TRUE(tree.isReady());

        // 根之外的探针文件经链接进到根内：路径文本里没有任何「花样」，清洗一步看不出来；
        // 让它现形的是归一化之后的包含判定——weakly_canonical 会跟随符号链接与目录连接点，
        // 链到根外的文件因此落进「相对路径以 .. 开头」的那一支
        const std::optional<std::string> escapePath = tree.createEscapeLink("escape.txt");
        if (!escapePath.has_value())
        {
            GTEST_SKIP() << "本平台既不允许建符号链接，也建不出目录连接点";
        }

        server.staticFileDir(tree.staticRootText());

        const HttpResponse response = serveRequest(server, HttpMethod::GET, *escapePath);
        EXPECT_EQ(response.status(), 403) << "指向根外的链接没有被包含判定拦下";
        EXPECT_EQ(response.body().find(kLeakedFileContent), std::string_view::npos) << "链接把根目录之外的内容送出服务器了";
    }

    TEST(HttpServer, BlocksWindowsAndAbsoluteFormPathsWith403)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticDirAbsolute");
        ASSERT_TRUE(tree.isReady());

        server.staticFileDir(tree.staticRootText());

        // 反斜杠整体拒绝：Windows 下 '\' 与 '/' 同义，留着它就能绕过只管 '/' 的分段判断；
        // 冒号整体拒绝：挡住 "C:/Windows" 这类带盘符注入与 NTFS 交替数据流
        const std::vector<std::string> attackPaths{
                "/C:/Windows/win.ini", R"(/C:\Windows\win.ini)", "/%5cserver%5cshare", "//example.com/etc/passwd", "/hello.txt:c::$DATA",
        };

        for (const std::string &attackPath: attackPaths)
        {
            const HttpResponse response = serveRequest(server, HttpMethod::GET, attackPath);
            EXPECT_EQ(response.status(), 403) << "攻击路径：" << attackPath;
            EXPECT_EQ(response.body().find(kLeakedFileContent), std::string_view::npos) << "攻击路径：" << attackPath;
        }
    }

    TEST(HttpServer, BlocksMalformedPathEscapesWith400)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticDirMalformed");
        ASSERT_TRUE(tree.isReady());

        server.staticFileDir(tree.staticRootText());

        // 空字节会被 C 接口与部分文件系统当成字符串结尾，能截断文件名；
        // 残缺或非法的百分号序列只有客户端自己知道想表达什么，路径解码不容「半途而废」
        const std::vector<std::string> malformedPaths{
                "/a%00b.txt",
                "/%zz.txt",
                "/%2.txt",
                "/%",
        };

        for (const std::string &malformedPath: malformedPaths)
        {
            const HttpResponse response = serveRequest(server, HttpMethod::GET, malformedPath);
            EXPECT_EQ(response.status(), 400) << "畸形路径：" << malformedPath;
        }
    }

    TEST(HttpServer, SystemAbsolutePathsResolveToNotFoundInsideRoot)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticDirSystemPath");
        ASSERT_TRUE(tree.isReady());

        server.staticFileDir(tree.staticRootText());

        // "/etc/passwd" 形态上是合法的相对路径：清洗后被拼到根目录之内，
        // 于是它指向的是「根目录下的 etc/passwd」——不存在，按 404 收口而不是泄露目录结构
        const HttpResponse unixPasswd = serveRequest(server, HttpMethod::GET, "/etc/passwd");
        EXPECT_EQ(unixPasswd.status(), 404);
        EXPECT_EQ(unixPasswd.body().find(kLeakedFileContent), std::string_view::npos);

        // "C:\Windows" 连前导 '/' 都没有，压根进不了业务匹配，由路由器直接判 404
        const HttpResponse windowsDirectory = serveRequest(server, HttpMethod::GET, R"(C:\Windows)");
        EXPECT_EQ(windowsDirectory.status(), 404);
    }

    TEST(HttpServer, NormalizedRelativePathStillCannotEscapeRoot)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticDirLexical");
        ASSERT_TRUE(tree.isReady());

        server.staticFileDir(tree.staticRootText());

        // 不含 ".." 段但靠重复斜杠与点段堆出来的写法：清洗阶段会丢掉 '.' 与空段，
        // 拼出来的相对路径与原始语义一致，最终仍落在根目录之内 → 找不到就是 404
        const HttpResponse dotted = serveRequest(server, HttpMethod::GET, "/sub//./page.html");
        EXPECT_EQ(dotted.status(), 200);
        EXPECT_EQ(dotted.body(), "<html>sub-page</html>");

        const HttpResponse outsideLookalike = serveRequest(server, HttpMethod::GET, "/sub/../leak.txt");
        EXPECT_EQ(outsideLookalike.status(), 403);
    }

    TEST(HttpServer, ExplicitRouteStillWinsOverStaticFallback)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticDirPriority");
        ASSERT_TRUE(tree.isReady());

        // 兜底静态路由是 "*" 通配模式，精确路径永远优先于它，与注册先后无关
        server.router().get("/hello.txt",
                            [](HttpRequest &, HttpResponse &response) -> Core::Task<>
                            {
                                response.setBody("handler-wins");
                                co_return;
                            });
        server.staticFileDir(tree.staticRootText());

        const HttpResponse response = serveRequest(server, HttpMethod::GET, "/hello.txt");
        EXPECT_EQ(response.status(), 200);
        EXPECT_EQ(response.body(), "handler-wins");
    }

    TEST(HttpServer, ServesPatternGetRouteForBothGetAndHeadWhenRegisteredBeforeStaticCatchAll)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticDirHeadPattern");
        ASSERT_TRUE(tree.isReady());

        // 业务模式路由先入表，静态兜底 any("*") 由 staticFileDir() 后挂上：两者在 HEAD 的第二档
        // 同级按注册顺序竞争，HEAD 与同一 URL 的 GET 因此都落到业务路由，而不是去找一个
        // 不存在的静态文件
        server.router().get("/user/:id",
                            [](HttpRequest &request, HttpResponse &response) -> Core::Task<>
                            {
                                response.setBody("user-" + request.param("id").value_or(""));
                                co_return;
                            });
        server.staticFileDir(tree.staticRootText());

        const HttpResponse getResponse = serveRequest(server, HttpMethod::GET, "/user/42");
        EXPECT_EQ(getResponse.status(), 200);
        EXPECT_EQ(getResponse.body(), "user-42");

        const HttpResponse headResponse = serveRequest(server, HttpMethod::HEAD, "/user/42");
        EXPECT_EQ(headResponse.status(), 200);
        EXPECT_EQ(headResponse.body(), "user-42") << "HEAD 与同一注册顺序下的 GET 走了不同处理器";
    }

#if ASYN_PLATFORM_WIN32
    TEST(HttpServer, RejectsStaticCandidateResolvedToAnotherVolume)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticDirCrossVolume");
        ASSERT_TRUE(tree.isReady());

        // 找一块与静态根不同的卷：目录连接点（junction）普通用户即可创建，
        // 而目录符号链接在未提权的 Windows 上通常建不出来
        const std::string     uniqueSuffix = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        std::filesystem::path outsideDirectory;
        for (char driveLetter = 'A'; driveLetter <= 'Z' && outsideDirectory.empty(); ++driveLetter)
        {
            const std::filesystem::path driveRoot(std::string(1, driveLetter) + ":\\");
            std::error_code             probeError;
            if (!std::filesystem::is_directory(driveRoot, probeError) || driveRoot.root_name() == tree.staticRoot().root_name())
            {
                continue;
            }
            const std::filesystem::path candidateDirectory = driveRoot / ("AsynGyanis_Net_CrossVolume_" + uniqueSuffix);
            std::filesystem::create_directories(candidateDirectory, probeError);
            if (!probeError)
            {
                outsideDirectory = candidateDirectory;
            }
        }
        if (outsideDirectory.empty())
        {
            GTEST_SKIP() << "这台机器没有第二块可写卷，跨根候选构造不出来";
        }

        struct Cleanup
        {
            std::filesystem::path junctionPath;
            std::filesystem::path outsideDirectory;

            ~Cleanup()
            {
                std::error_code cleanupError;
                if (!junctionPath.empty())
                {
                    std::filesystem::remove(junctionPath, cleanupError);
                }
                std::filesystem::remove_all(outsideDirectory, cleanupError);
            }
        } cleanup{tree.staticRoot() / "escape", outsideDirectory};

        {
            std::ofstream leakFile(outsideDirectory / "leak.txt", std::ios::out | std::ios::binary | std::ios::trunc);
            leakFile << kLeakedFileContent;
        }

        // 连接点让 candidatePath 的根名变成另一块卷：weakly_canonical 会把它解析过去，
        // 而 lexically_relative 对「根名不同」返回空路径。空路径若被当成「在根目录之内」，
        // 根外文件就会被当成静态资源发出去
        const std::string linkCommand = "mklink /J \"" + cleanup.junctionPath.string() + "\" \"" + outsideDirectory.string() + "\" > nul 2>&1";
        std::error_code   linkError;
        if (std::system(linkCommand.c_str()) != 0 || !std::filesystem::is_directory(cleanup.junctionPath, linkError))
        {
            GTEST_SKIP() << "目录连接点建不出来，跨根候选构造不出来";
        }

        server.staticFileDir(tree.staticRootText());

        const HttpResponse response = serveRequest(server, HttpMethod::GET, "/escape/leak.txt");
        EXPECT_EQ(response.status(), 403);
        EXPECT_EQ(response.body().find(kLeakedFileContent), std::string_view::npos);
    }
#endif

    TEST(HttpServer, MissingDirectoryStillAnswersNotFoundNotServerError)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticDirAbsent");
        ASSERT_TRUE(tree.isReady());

        // 指向一棵树里根本没建出来的目录：客户端视角只该看到「无此资源」，
        // 不该看到 5xx，也不该把「服务器配置有问题」告诉它
        const std::string absentDirectory = (tree.staticRoot() / "not-created").string();
        server.staticFileDir(absentDirectory);

        EXPECT_TRUE(server.staticFileDir().empty()) << "缺失目录被当成了已生效配置：读回来的目录仍是那条不存在的路径";
        const HttpResponse response = serveRequest(server, HttpMethod::GET, "/hello.txt");
        EXPECT_EQ(response.status(), 404);

        // 有效目录与缺失目录交替：每次失败都必须把上一份有效配置清掉，而不是保留旧目录继续服务
        server.staticFileDir(tree.staticRoot().string());
        EXPECT_FALSE(server.staticFileDir().empty());
        server.staticFileDir(absentDirectory);
        EXPECT_TRUE(server.staticFileDir().empty()) << "缺失目录没有清掉上一份有效目录";
    }

    // ============================================================================
    // 静态文件的缓存语义：验证器、条件请求与 Range
    // ============================================================================

    /**
     * @brief 200 响应必须带强 ETag、Last-Modified 与 accept-ranges
     */
    TEST(HttpServer, AdvertisesValidatorsAndRangeSupportOnStaticFile)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticCacheValidators");
        ASSERT_TRUE(tree.isReady());

        server.staticFileDir(tree.staticRootText());

        const HttpResponse response = serveRequest(server, HttpMethod::GET, "/hello.txt");
        ASSERT_EQ(response.status(), 200);
        EXPECT_EQ(response.body(), kHelloFileContent);

        // 强 ETag 带双引号，形如 "<size 十六进制>-<mtime 秒 十六进制>"
        const std::string etag = headerValueOf(response, "etag");
        ASSERT_GE(etag.size(), 5U);
        EXPECT_EQ(etag.front(), '"');
        EXPECT_EQ(etag.back(), '"');
        EXPECT_NE(etag.find('-'), std::string::npos);
        EXPECT_EQ(etag.find("W/"), std::string::npos) << "静态文件下发的是强 ETag";

        // Last-Modified 必须是 IMF-fixdate 并以 GMT 收尾
        const std::string lastModified = headerValueOf(response, "last-modified");
        EXPECT_TRUE(lastModified.ends_with(" GMT")) << "last-modified：「" << lastModified << "」";
        // 声明支持字节区间，客户端才敢发 Range
        EXPECT_EQ(headerValueOf(response, "accept-ranges"), "bytes");
        // 未配置时不发 Cache-Control
        EXPECT_FALSE(response.getHeader("cache-control").has_value());
    }

    /**
     * @brief 钉住两个验证器的线上形状：ETag 恰为 `"hex(字节数)-hex(修改秒)"`，Last-Modified 与它同源
     * @details 验证器要能被客户端与中间代理复现才有意义（弱匹配按不透明串比，但缓存键与脚本会按
     *          这份形状生成）。ETag 的拼装从「两段 to_chars 拼进 string」改成「写进调用方的栈缓冲」
     *          时，这条就是那堵字节等价的墙：期望值只取文件系统那两个事实自己算，不借服务端代码算，
     *          因此服务端换写法会红而换格式也会红。
     */
    TEST(HttpServer, StrongEtagIsHexSizeDashHexMtimeAndSharesItWithLastModified)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticEtagShape");
        ASSERT_TRUE(tree.isReady());

        server.staticFileDir(tree.staticRootText());

        const std::filesystem::path helloPath = tree.staticRoot() / "hello.txt";
        const std::uintmax_t        fileSize  = std::filesystem::file_size(helloPath);
        // file_time_type 的纪元两家不一样（MSVC 是 1601-01-01，libstdc++ 是 1970-01-01），只有
        // clock_cast 给出跨平台的 UTC 时刻；直接取 time_since_epoch 会把这个差值当成秒数算进期望值
        const std::int64_t writeSeconds =
                std::chrono::duration_cast<std::chrono::seconds>(std::chrono::clock_cast<std::chrono::system_clock>(std::filesystem::last_write_time(helloPath)).time_since_epoch())
                        .count();

        const HttpResponse response = serveRequest(server, HttpMethod::GET, "/hello.txt");
        ASSERT_EQ(response.status(), 200);
        EXPECT_EQ(headerValueOf(response, "etag"), std::format("\"{:x}-{:x}\"", fileSize, writeSeconds));
        EXPECT_EQ(headerValueOf(response, "last-modified"), formatHttpDate(std::chrono::system_clock::time_point(std::chrono::seconds(writeSeconds))))
                << "Last-Modified 与 ETag 里的修改秒不是同一个数";
    }

    /**
     * @brief If-None-Match 命中当前 ETag → 304、无正文，且不夹带表示本身的头部
     */
    TEST(HttpServer, AnswersNotModifiedWhenIfNoneMatchHitsEtag)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticCacheEtag");
        ASSERT_TRUE(tree.isReady());

        server.staticFileDir(tree.staticRootText());

        const HttpResponse baseline = serveRequest(server, HttpMethod::GET, "/hello.txt");
        const std::string  etag     = headerValueOf(baseline, "etag");
        ASSERT_FALSE(etag.empty());

        const HttpResponse response = serveRequestWithHeaders(server, HttpMethod::GET, "/hello.txt", {{"if-none-match", etag}});

        EXPECT_EQ(response.status(), 304);
        EXPECT_TRUE(response.body().empty()) << "304 不得携带正文";
        EXPECT_EQ(headerValueOf(response, "etag"), etag);
        EXPECT_FALSE(headerValueOf(response, "last-modified").empty());
        // 304 只带验证器：不再下发表示本身的头部
        EXPECT_FALSE(response.getHeader("content-type").has_value());
        EXPECT_FALSE(response.getHeader("accept-ranges").has_value());
        // 但 content-length 是个例外：RFC 9112 §6.2 允许 304 携带它，前提是取值等于「同一请求的
        // 200 会发出的正文长度」——静态文件路径正是唯一知道这个长度的位置，因此显式写出。
        // （200 那条的 content-length 是序列化时按正文长度补的，头部表里查不到，故直接对文件长度）
        EXPECT_EQ(headerValueOf(response, "content-length"), std::to_string(kHelloFileContent.size())) << "304 声明的长度必须与 200 会发出的正文长度一致";
    }

    /**
     * @brief If-None-Match 的值 "*" 对任何已有表示都应命中 → 304
     */
    TEST(HttpServer, AnswersNotModifiedForWildcardIfNoneMatch)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticCacheWildcard");
        ASSERT_TRUE(tree.isReady());

        server.staticFileDir(tree.staticRootText());

        const HttpResponse response = serveRequestWithHeaders(server, HttpMethod::GET, "/hello.txt", {{"if-none-match", "*"}});

        EXPECT_EQ(response.status(), 304);
        EXPECT_TRUE(response.body().empty());
    }

    /**
     * @brief If-Modified-Since 不早于 Last-Modified（整秒相等）→ 304
     */
    TEST(HttpServer, AnswersNotModifiedWhenIfModifiedSinceHitsLastModified)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticCacheModifiedSince");
        ASSERT_TRUE(tree.isReady());

        server.staticFileDir(tree.staticRootText());

        const HttpResponse baseline     = serveRequest(server, HttpMethod::GET, "/hello.txt");
        const std::string  lastModified = headerValueOf(baseline, "last-modified");
        ASSERT_FALSE(lastModified.empty());

        const HttpResponse response = serveRequestWithHeaders(server, HttpMethod::GET, "/hello.txt", {{"if-modified-since", lastModified}});

        EXPECT_EQ(response.status(), 304);
        EXPECT_TRUE(response.body().empty());
    }

    /**
     * @brief If-Modified-Since 早于 Last-Modified（纪元零点）→ 200 全量
     */
    TEST(HttpServer, ServesFullBodyWhenIfModifiedSinceIsStale)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticCacheStaleSince");
        ASSERT_TRUE(tree.isReady());

        server.staticFileDir(tree.staticRootText());

        const HttpResponse response = serveRequestWithHeaders(server, HttpMethod::GET, "/hello.txt", {{"if-modified-since", "Thu, 01 Jan 1970 00:00:00 GMT"}});

        EXPECT_EQ(response.status(), 200);
        EXPECT_EQ(response.body(), kHelloFileContent);
    }

    /**
     * @brief If-None-Match 在场且未命中时，按 RFC 9110 §13.1.3 忽略 If-Modified-Since
     */
    TEST(HttpServer, IfNoneMatchPresentSuppressesIfModifiedSince)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticCachePrecedence");
        ASSERT_TRUE(tree.isReady());

        server.staticFileDir(tree.staticRootText());

        const HttpResponse baseline     = serveRequest(server, HttpMethod::GET, "/hello.txt");
        const std::string  lastModified = headerValueOf(baseline, "last-modified");
        ASSERT_FALSE(lastModified.empty());

        const HttpResponse response =
                serveRequestWithHeaders(server, HttpMethod::GET, "/hello.txt", {{"if-none-match", "\"definitely-not-the-etag\""}, {"if-modified-since", lastModified}});

        EXPECT_EQ(response.status(), 200) << "If-None-Match 在场时不该再看 If-Modified-Since";
        EXPECT_EQ(response.body(), kHelloFileContent);
    }

    /**
     * @brief bytes=start-end、bytes=start-、bytes=-suffix 三种形态都按 206 + 正确区间正文下发
     */
    TEST(HttpServer, ServesSingleByteRangeInThreeForms)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticRangeForms");
        ASSERT_TRUE(tree.isReady());

        server.staticFileDir(tree.staticRootText());

        const std::string content(kHelloFileContent);
        const std::string totalText = std::to_string(content.size());

        const HttpResponse closedRange = serveRequestWithHeaders(server, HttpMethod::GET, "/hello.txt", {{"range", "bytes=0-4"}});
        ASSERT_EQ(closedRange.status(), 206);
        EXPECT_EQ(closedRange.body(), content.substr(0, 5)) << "区间正文必须逐字节等于切片";
        EXPECT_EQ(headerValueOf(closedRange, "content-range"), "bytes 0-4/" + totalText);
        EXPECT_EQ(headerValueOf(closedRange, "accept-ranges"), "bytes");

        const HttpResponse openEnded = serveRequestWithHeaders(server, HttpMethod::GET, "/hello.txt", {{"range", "bytes=5-"}});
        ASSERT_EQ(openEnded.status(), 206);
        EXPECT_EQ(openEnded.body(), content.substr(5));
        EXPECT_EQ(headerValueOf(openEnded, "content-range"), "bytes 5-21/" + totalText);

        const HttpResponse suffix = serveRequestWithHeaders(server, HttpMethod::GET, "/hello.txt", {{"range", "bytes=-4"}});
        ASSERT_EQ(suffix.status(), 206);
        EXPECT_EQ(suffix.body(), content.substr(content.size() - 4));
        EXPECT_EQ(headerValueOf(suffix, "content-range"), "bytes 18-21/" + totalText);
    }

    /**
     * @brief end 超过末尾时截到 size-1，而不是判 416
     */
    TEST(HttpServer, ClampsRangeEndToRepresentationEnd)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticRangeClamp");
        ASSERT_TRUE(tree.isReady());

        server.staticFileDir(tree.staticRootText());

        const std::string  content(kHelloFileContent);
        const HttpResponse response = serveRequestWithHeaders(server, HttpMethod::GET, "/hello.txt", {{"range", "bytes=0-9999"}});

        ASSERT_EQ(response.status(), 206);
        EXPECT_EQ(response.body(), content);
        EXPECT_EQ(headerValueOf(response, "content-range"), "bytes 0-21/" + std::to_string(content.size()));
    }

    /**
     * @brief 起点越界或后缀为 0 → 416，content-range 用星号占位总长度
     */
    TEST(HttpServer, AnswersRangeNotSatisfiableForOutOfBoundsRange)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticRangeUnsatisfiable");
        ASSERT_TRUE(tree.isReady());

        server.staticFileDir(tree.staticRootText());

        const HttpResponse beyondEnd = serveRequestWithHeaders(server, HttpMethod::GET, "/hello.txt", {{"range", "bytes=22-"}});
        EXPECT_EQ(beyondEnd.status(), 416);
        EXPECT_EQ(headerValueOf(beyondEnd, "content-range"), "bytes */22");
        EXPECT_NE(beyondEnd.body(), kHelloFileContent) << "416 不得回完整表示";

        const HttpResponse zeroSuffix = serveRequestWithHeaders(server, HttpMethod::GET, "/hello.txt", {{"range", "bytes=-0"}});
        EXPECT_EQ(zeroSuffix.status(), 416);
        EXPECT_EQ(headerValueOf(zeroSuffix, "content-range"), "bytes */22");
    }

    /**
     * @brief 钉住：空文件上「读不出区间」的 Range 必须忽略（200），只有合法的区间才判 416
     * @details 「表示大小为 0」原先直接短路成 Unsatisfiable，于是 bytes=abc 这类语法就不合法的请求头
     *          也拿到 416——RFC 9110 §14.2 要求收端无法解析的 Range 一律忽略、按 200 全量回。
     *          判序换过来之后，空表示上的合法区间仍判 416，且后缀形态不会先算出回绕的末端。
     */
    TEST(HttpServer, IgnoresMalformedRangeOnEmptyFileAndRejectsOnlyValidUnsatisfiableOne)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticRangeEmptyFile");
        ASSERT_TRUE(tree.isReady());
        // 空的表示：只在本用例里造，不动共用夹具的文件集合（别处有按目录列举的用例）
        std::ofstream emptyFile(tree.staticRoot() / "empty.txt", std::ios::out | std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(emptyFile.is_open());
        emptyFile.close();

        server.staticFileDir(tree.staticRootText());

        const HttpResponse malformed = serveRequestWithHeaders(server, HttpMethod::GET, "/empty.txt", {{"range", "bytes=abc"}});
        EXPECT_EQ(malformed.status(), 200) << "语法不合法的 Range 被当成了不可满足";
        EXPECT_TRUE(malformed.body().empty());
        EXPECT_FALSE(malformed.hasHeader("content-range"));

        const HttpResponse unsatisfiable = serveRequestWithHeaders(server, HttpMethod::GET, "/empty.txt", {{"range", "bytes=0-10"}});
        EXPECT_EQ(unsatisfiable.status(), 416);
        EXPECT_EQ(headerValueOf(unsatisfiable, "content-range"), "bytes */0");

        const HttpResponse suffix = serveRequestWithHeaders(server, HttpMethod::GET, "/empty.txt", {{"range", "bytes=-5"}});
        EXPECT_EQ(suffix.status(), 416) << "空表示上的后缀区间不得回绕成一个巨大的末端";
    }

    /**
     * @brief 钉住：一条 Range 里多个区间时回 206 + multipart/byteranges，正文逐段拼装
     * @details 旧行为是「整条忽略回 200 全量」——那对下载器与图片预览器意味着为了拿两段字节而
     *          重取整个文件。现在按 RFC 9110 §14.6 逐段带 content-type 与 content-range，
     *          顶层不再写 Content-Range（那是单区间的形状），并且正文逐字节钉住：
     *          分隔符、空行与顺序错一处，对端就切错段
     */
    TEST(HttpServer, ServesMultipleRangesAsMultipartByteranges)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticRangeMulti");
        ASSERT_TRUE(tree.isReady());

        server.staticFileDir(tree.staticRootText());

        const HttpResponse response = serveRequestWithHeaders(server, HttpMethod::GET, "/hello.txt", {{"range", "bytes=0-4,6-9"}});

        EXPECT_EQ(response.status(), 206);
        EXPECT_EQ(headerValueOf(response, "content-type"), "multipart/byteranges; boundary=AsynGyanisByteranges");
        EXPECT_FALSE(response.getHeader("content-range").has_value()) << "顶层 Content-Range 是单区间的形状，与分包正文互斥";
        EXPECT_EQ(headerValueOf(response, "accept-ranges"), "bytes");
        EXPECT_EQ(response.body(), makeByterangesBody({{"0-4", "hello"}, {"6-9", "from"}}, kHelloFileContent.size(), "text/plain"));
    }

    /**
     * @brief 重叠与紧邻的区间合成一段发：同一份字节不该出现在包里两次
     * @details RFC 9110 §14.2 明给「服务端可以把重叠或相邻的区间合并」；合并之后只剩一段，
     *          形状就回到单区间 206（带顶层 Content-Range、不带 multipart）
     */
    TEST(HttpServer, MergesOverlappingAndAdjacentRangesIntoOneSegment)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticRangeMerge");
        ASSERT_TRUE(tree.isReady());

        server.staticFileDir(tree.staticRootText());

        for (const std::string_view rangeValue: {"bytes=0-4,3-9", "bytes=0-4,5-9"})
        {
            const HttpResponse response = serveRequestWithHeaders(server, HttpMethod::GET, "/hello.txt", {{"range", std::string(rangeValue)}});
            EXPECT_EQ(response.status(), 206) << rangeValue;
            EXPECT_EQ(headerValueOf(response, "content-type"), "text/plain") << rangeValue << " 没合并成一段，走了分包";
            EXPECT_EQ(headerValueOf(response, "content-range"), "bytes 0-9/" + std::to_string(kHelloFileContent.size())) << rangeValue;
            EXPECT_EQ(response.body(), "hello-from") << rangeValue;
        }
    }

    /**
     * @brief 多区间里有一段越界：丢掉那一段，其余照发；全越界才是 416
     * @details 「全部区间都不可满足」才构得上一条 416（RFC 9110 §14.4），拿一段越界去否掉整条请求
     *          会让对端白重取一份文件
     */
    TEST(HttpServer, DropsUnsatisfiableSegmentsAndKeepsTheRest)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticRangePartial");
        ASSERT_TRUE(tree.isReady());

        server.staticFileDir(tree.staticRootText());

        const HttpResponse partial = serveRequestWithHeaders(server, HttpMethod::GET, "/hello.txt", {{"range", "bytes=0-3,9999-10000"}});
        EXPECT_EQ(partial.status(), 206);
        EXPECT_EQ(headerValueOf(partial, "content-range"), "bytes 0-3/" + std::to_string(kHelloFileContent.size())) << "越界那段被留下来拼进包里了";
        EXPECT_EQ(partial.body(), "hell");

        const HttpResponse none = serveRequestWithHeaders(server, HttpMethod::GET, "/hello.txt", {{"range", "bytes=9999-10000,20000-20001"}});
        EXPECT_EQ(none.status(), 416);
        EXPECT_EQ(headerValueOf(none, "content-range"), "bytes */" + std::to_string(kHelloFileContent.size()));
    }

    /**
     * @brief 多区间里出现写法不合法的段：整条 Range 按非法忽略，回 200 全量
     * @details 与单区间同一条判据（RFC 9110 §14.1 把一段坏掉的 byte-range-set 整体判非法），
     *          挑「能解的那几段」发出去等于替对端猜它原本想要什么
     */
    TEST(HttpServer, IgnoresWholeRangeWhenAnySegmentIsMalformed)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticRangeMalformedSegment");
        ASSERT_TRUE(tree.isReady());

        server.staticFileDir(tree.staticRootText());

        for (const std::string_view rangeValue: {"bytes=0-4,abc", "bytes=0-4,", "bytes=0-4,-"})
        {
            const HttpResponse response = serveRequestWithHeaders(server, HttpMethod::GET, "/hello.txt", {{"range", std::string(rangeValue)}});
            EXPECT_EQ(response.status(), 200) << rangeValue;
            EXPECT_EQ(response.body(), kHelloFileContent) << rangeValue;
            EXPECT_FALSE(response.getHeader("content-range").has_value()) << rangeValue;
        }
    }

    /**
     * @brief 段数或合并后的总字节越过上限时整条 Range 当没看见：一条请求不该换走数倍正文内存
     */
    TEST(HttpServer, IgnoresRangeWithTooManySegments)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticRangeTooMany");
        ASSERT_TRUE(tree.isReady());

        server.staticFileDir(tree.staticRootText());

        const HttpResponse response = serveRequestWithHeaders(server, HttpMethod::GET, "/hello.txt", {{"range", "bytes=0-0,2-2,4-4,6-6,8-8,10-10,12-12,14-14,16-16"}});
        EXPECT_EQ(response.status(), 200) << "9 段越过上限却照发，等于给对端开了一条内存放大通道";
        EXPECT_EQ(response.body(), kHelloFileContent);
    }

    /**
     * @brief 正文里撞上固定分隔符时回全量：发出去会被对端切错段，宁可不发这条 206
     * @details 分隔符是固定的（同一请求两次应答逐字一致），代价就是这里有这一道判据——
     *          换随机边界会让同一条请求给出两份不同报文，更难解释
     */
    TEST(HttpServer, IgnoresMultipleRangesWhenContentCollidesWithBoundary)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticRangeBoundaryCollision");
        ASSERT_TRUE(tree.isReady());

        const std::string collisionContent = std::string("0123456789") + "\r\n--AsynGyanisByteranges" + "tail-content";
        {
            std::ofstream collisionFile(tree.staticRoot() / "collide.txt", std::ios::out | std::ios::binary | std::ios::trunc);
            collisionFile << collisionContent;
        }
        ASSERT_TRUE(std::filesystem::exists(tree.staticRoot() / "collide.txt"));

        server.staticFileDir(tree.staticRootText());

        // 第一段就把整条分隔符（含前面的 CRLF）包进正文：判到就退回全量
        const HttpResponse response = serveRequestWithHeaders(server, HttpMethod::GET, "/collide.txt", {{"range", "bytes=0-33,36-40"}});
        EXPECT_EQ(response.status(), 200) << "正文里含分隔符还硬发 206，对端会按它切错段";
        EXPECT_EQ(response.body(), collisionContent);
    }

    /**
     * @brief HEAD 的多区间请求只报「GET 会发多大」：长度由拼包结构算出，不读一个正文字节
     * @details 这条钉的是「HEAD 的长度与 GET 的实际正文逐字节一致」——分包头部文本是算出来的，
     *          与真正写进正文的那份只有一份来源，两处漂移这里就会红
     */
    TEST(HttpServer, ReportsMultipartLengthOnHeadWithoutReadingSegments)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticRangeHeadMulti");
        ASSERT_TRUE(tree.isReady());

        server.staticFileDir(tree.staticRootText());

        const HttpResponse head = serveRequestWithHeaders(server, HttpMethod::HEAD, "/hello.txt", {{"range", "bytes=0-4,6-9"}});
        const HttpResponse get  = serveRequestWithHeaders(server, HttpMethod::GET, "/hello.txt", {{"range", "bytes=0-4,6-9"}});

        EXPECT_EQ(head.status(), 206);
        EXPECT_EQ(headerValueOf(head, "content-type"), "multipart/byteranges; boundary=AsynGyanisByteranges");
        EXPECT_EQ(headerValueOf(head, "content-length"), std::to_string(get.body().size())) << "HEAD 报的长度与 GET 实际发出去的正文不一致";
    }

    /**
     * @brief If-Range 与本资源验证器不一致时忽略 Range（回 200 全量），一致时才按 206 下发
     */
    TEST(HttpServer, AppliesRangeOnlyWhenIfRangeMatches)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticRangeIfRange");
        ASSERT_TRUE(tree.isReady());

        server.staticFileDir(tree.staticRootText());

        const HttpResponse baseline = serveRequest(server, HttpMethod::GET, "/hello.txt");
        const std::string  etag     = headerValueOf(baseline, "etag");
        ASSERT_FALSE(etag.empty());

        const HttpResponse mismatched = serveRequestWithHeaders(server, HttpMethod::GET, "/hello.txt", {{"range", "bytes=0-4"}, {"if-range", "\"stale-etag\""}});
        EXPECT_EQ(mismatched.status(), 200);
        EXPECT_EQ(mismatched.body(), kHelloFileContent);
        EXPECT_FALSE(mismatched.getHeader("content-range").has_value());

        const HttpResponse matched = serveRequestWithHeaders(server, HttpMethod::GET, "/hello.txt", {{"range", "bytes=0-4"}, {"if-range", etag}});
        ASSERT_EQ(matched.status(), 206);
        EXPECT_EQ(matched.body(), "hello");
    }

    /**
     * @brief If-Range 的日期验证器要的是「相等」：比 Last-Modified 更晚的日期也不放行
     * @details 对端拿这个日期问的是「你手上那份还是不是我现在这份」。文件被换回更早的版本（恢复备份、
     *          时钟回拨）时，对端的日期反而会比当前修改时间更晚，按「不晚于」放行就会把另一份表示的
     *          字节段拼进对端缓存——RFC 9110 §13.1.5 要求验证器不相等即忽略 Range、回 200 完整表示。
     */
    TEST(HttpServer, AppliesRangeOnlyWhenIfRangeDateEqualsLastModified)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticRangeIfRangeDate");
        ASSERT_TRUE(tree.isReady());

        server.staticFileDir(tree.staticRootText());

        const HttpResponse                                         baseline           = serveRequest(server, HttpMethod::GET, "/hello.txt");
        const std::optional<std::chrono::system_clock::time_point> lastWriteTimePoint = parseHttpDate(headerValueOf(baseline, "last-modified"));
        ASSERT_HAS_VALUE(lastWriteTimePoint) << "基线响应没给出可解析的 Last-Modified";
        const std::int64_t lastWriteSeconds = std::chrono::duration_cast<std::chrono::seconds>(lastWriteTimePoint->time_since_epoch()).count();
        const auto         dateOfSeconds    = [](const std::int64_t seconds) { return formatHttpDate(std::chrono::system_clock::time_point(std::chrono::seconds(seconds))); };

        const HttpResponse equalDate = serveRequestWithHeaders(server, HttpMethod::GET, "/hello.txt", {{"range", "bytes=0-4"}, {"if-range", dateOfSeconds(lastWriteSeconds)}});
        ASSERT_EQ(equalDate.status(), 206) << "日期与 Last-Modified 相等时必须按 Range 处理";
        EXPECT_EQ(equalDate.body(), "hello");

        // 晚一分钟、早一分钟都不算同一份表示：被换回旧版本时对端拿到的是「更晚」的那个日期，
        // 旧写法（不晚于即放行）正是在这一支上误把 Range 接了下来
        for (const std::string &ifRangeDate: {dateOfSeconds(lastWriteSeconds + 60), dateOfSeconds(lastWriteSeconds - 60)})
        {
            const HttpResponse ignored = serveRequestWithHeaders(server, HttpMethod::GET, "/hello.txt", {{"range", "bytes=0-4"}, {"if-range", ifRangeDate}});
            EXPECT_EQ(ignored.status(), 200) << "If-Range 日期与当前表示不相等，Range 必须被忽略";
            EXPECT_EQ(ignored.body(), kHelloFileContent);
            EXPECT_FALSE(ignored.getHeader("content-range").has_value());
        }
    }

    /**
     * @brief HEAD + Range：只报 206 的头部，content-length 为区间长度且无正文
     */
    TEST(HttpServer, AnswersHeadWithRangeHeadersAndWithoutBody)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticRangeHead");
        ASSERT_TRUE(tree.isReady());

        server.staticFileDir(tree.staticRootText());

        const HttpResponse response = serveRequestWithHeaders(server, HttpMethod::HEAD, "/hello.txt", {{"range", "bytes=0-4"}});

        ASSERT_EQ(response.status(), 206);
        EXPECT_TRUE(response.body().empty());
        EXPECT_EQ(headerValueOf(response, "content-length"), "5");
        EXPECT_EQ(headerValueOf(response, "content-range"), "bytes 0-4/22");
    }

    /**
     * @brief 文件被改过之后，下一次请求给出新正文：缓存的命中判据（大小 + 修改整秒）必须把它挡掉
     */
    TEST(HttpServer, ServesUpdatedStaticFileAfterTheFileChanges)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticCacheInvalidation");
        ASSERT_TRUE(tree.isReady());

        server.staticFileDir(tree.staticRootText());

        // 第一条请求把整份文件的映射建出来（POSIX 上还会登记进缓存）。
        // 这里刻意用临时量而不留具名对象：响应可能正持有那份映射，留着它会让 Windows 的替换被挡住
        ASSERT_EQ(serveRequest(server, HttpMethod::GET, "/hello.txt").body(), kHelloFileContent);

        // 换成一份等长的正文：大小不变，替换若落在同一秒内连修改秒都不变，
        // 只有「文件身份」这一维能挡住的旧映射就会被发出去——这正是身份标记存在的理由
        const std::string updatedContent = "hello_from_static_root";
        ASSERT_EQ(updatedContent.size(), kHelloFileContent.size());
        tree.replaceStaticFile("hello.txt", updatedContent);

        const HttpResponse rewritten = serveRequest(server, HttpMethod::GET, "/hello.txt");
        EXPECT_EQ(rewritten.body(), updatedContent);
        EXPECT_NE(rewritten.toString().find("content-length: " + std::to_string(updatedContent.size())), std::string::npos);
    }

    /**
     * @brief 全量请求把映射喂进缓存之后，区间请求要从同一份映射上切出正确的字节
     */
    TEST(HttpServer, ServesByteRangeFromTheCachedWholeFileMapping)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticCacheRange");
        ASSERT_TRUE(tree.isReady());

        server.staticFileDir(tree.staticRootText());

        ASSERT_EQ(serveRequest(server, HttpMethod::GET, "/hello.txt").body(), kHelloFileContent);

        const HttpResponse ranged = serveRequestWithHeaders(server, HttpMethod::GET, "/hello.txt", {{"range", "bytes=6-10"}});
        ASSERT_EQ(ranged.status(), 206);
        EXPECT_EQ(ranged.body(), "from-");
        EXPECT_EQ(headerValueOf(ranged, "content-range"), "bytes 6-10/22");
    }

    /**
     * @brief 缓存上限设为 0 即整条关闭：静态文件仍按原语义服务，改过的文件也照常跟上新内容
     */
    TEST(HttpServer, ServesStaticFileWithMappingCacheDisabled)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticCacheDisabled");
        ASSERT_TRUE(tree.isReady());

        // 上限要在 staticFileDir() 之前设：缓存条目数是在建立静态配置时按当时的限额定下的
        HttpServerLimits limits;
        limits.maximumMappedStaticFiles = 0;
        server.setLimits(limits);
        server.staticFileDir(tree.staticRootText());

        ASSERT_EQ(serveRequest(server, HttpMethod::GET, "/hello.txt").body(), kHelloFileContent);

        const std::string updatedContent = "uncached-path-still-sees-new-bytes";
        tree.replaceStaticFile("hello.txt", updatedContent);
        EXPECT_EQ(serveRequest(server, HttpMethod::GET, "/hello.txt").body(), updatedContent);
    }

    /**
     * @brief 配置的 Cache-Control 真的写进 200/206/304 响应；显式关闭后不再下发
     */
    TEST(HttpServer, EmitsConfiguredCacheControlOnStaticResponses)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticCacheControl");
        ASSERT_TRUE(tree.isReady());

        server.staticFileDir(tree.staticRootText());
        server.setStaticFileCacheControl(std::string("public, max-age=3600"));
        ASSERT_TRUE(server.staticFileCacheControl().has_value());

        const HttpResponse full = serveRequest(server, HttpMethod::GET, "/hello.txt");
        ASSERT_EQ(full.status(), 200);
        EXPECT_EQ(headerValueOf(full, "cache-control"), "public, max-age=3600");

        const HttpResponse ranged = serveRequestWithHeaders(server, HttpMethod::GET, "/hello.txt", {{"range", "bytes=0-4"}});
        ASSERT_EQ(ranged.status(), 206);
        EXPECT_EQ(headerValueOf(ranged, "cache-control"), "public, max-age=3600");

        const std::string  etag        = headerValueOf(full, "etag");
        const HttpResponse notModified = serveRequestWithHeaders(server, HttpMethod::GET, "/hello.txt", {{"if-none-match", etag}});
        ASSERT_EQ(notModified.status(), 304);
        EXPECT_EQ(headerValueOf(notModified, "cache-control"), "public, max-age=3600");

        // 含 CR/LF 的值会被拒（响应拆分），此时等同「不发这条头」
        server.setStaticFileCacheControl(std::string("public\r\nx-injected: 1"));
        EXPECT_FALSE(server.staticFileCacheControl().has_value());
        EXPECT_FALSE(serveRequest(server, HttpMethod::GET, "/hello.txt").getHeader("cache-control").has_value());

        // 显式清空后也不再下发
        server.setStaticFileCacheControl(std::string("no-store"));
        server.setStaticFileCacheControl(std::nullopt);
        EXPECT_FALSE(server.staticFileCacheControl().has_value());
        EXPECT_FALSE(serveRequest(server, HttpMethod::GET, "/hello.txt").getHeader("cache-control").has_value());
    }
    /**
     * @brief 钉住：`stats()` 交回的快照带着两个并发上限的分母
     * @details `/metrics` 上一直只有分子（在册数、拒过的条数）——采集端因此画不出「离上限还有多远」
     *          这类提前预警，满载要等到真拒了连接才看得见。这里刻意用与服务器默认值不同的两个数
     *          （5 与 2）：拿 `maximumConnections()` 自己当期望值是自我实现，什么都没钉住。
     *          没设按来源的限额时分母必须是 0——「闸门没装」与「装了但一条没挡」在面板上要分得开。
     */
    TEST(HttpServer, StatsCarryTheConnectionCapsAsDenominators)
    {
        Core::EventLoop loop;

        HttpServer limited(loop, Core::InetAddress::localhost(0));
        limited.setMaxConnections(5);
        limited.setPerIpConnectionLimiter(std::make_shared<PerIpConnectionLimiter>(2));

        const HttpServerStats withCaps = limited.stats();
        EXPECT_EQ(withCaps.maximumConnections, 5u) << "并发上限没进快照：/metrics 上只有分子，预警只能等拒过连接之后";
        EXPECT_EQ(withCaps.maximumConnectionsPerIp, 2u) << "单来源上限没进快照：抓到的拒绝数没法判断是按什么挡的";

        HttpServer            withoutCaps(loop, Core::InetAddress::localhost(0));
        const HttpServerStats bare = withoutCaps.stats();
        EXPECT_EQ(bare.maximumConnectionsPerIp, 0u) << "没装闸门时分母要如实报 0，不能留一个看着像装了的数";
    }
    /**
     * @brief 钉住：If-Match 不成立时静态文件通路回 412，而不是把资源照常交出去
     * @details RFC 9110 §13.2.2 是 MUST。此前整个 `src/` 里没有任何 If-Match 的处理点（只有
     *          HPACK 静态表里有这个名字），412 因此永远不会产生——客户端以为自己在做乐观并发
     *          控制，实际前提被静默忽略。顺带钉住三条相邻语义：整值 `*` 表示「只要资源还在」、
     *          弱标签永不强匹配、两个条件同时在场时前提判定排在前面（§13.2.2 要求同时成立）。
     */
    TEST(HttpServer, RejectsStaleIfMatchWith412)
    {
        Core::EventLoop     loop;
        HttpServer          server(loop, Core::InetAddress::localhost(0));
        TemporaryStaticTree tree("StaticIfMatch");
        ASSERT_TRUE(tree.isReady());

        server.staticFileDir(tree.staticRootText());

        const HttpResponse baseline = serveRequest(server, HttpMethod::GET, "/hello.txt");
        const std::string  etag     = headerValueOf(baseline, "etag");
        ASSERT_FALSE(etag.empty());

        EXPECT_EQ(serveRequestWithHeaders(server, HttpMethod::GET, "/hello.txt", {{"if-match", "\"stale\""}}).status(), 412) << "If-Match 的验证器与当前表示不符，前提就不成立";
        EXPECT_EQ(serveRequestWithHeaders(server, HttpMethod::GET, "/hello.txt", {{"if-match", etag}}).status(), 200) << "验证器相符就照常下发";
        EXPECT_EQ(serveRequestWithHeaders(server, HttpMethod::GET, "/hello.txt", {{"if-match", "*"}}).status(), 200) << "整值 * 表达的是「只要资源还在」";
        EXPECT_EQ(serveRequestWithHeaders(server, HttpMethod::GET, "/hello.txt", {{"if-match", "W/" + etag}}).status(), 412)
                << "弱标签永不强匹配（§8.8.3.2）：拿弱比较糊过去等于放宽前提";
        EXPECT_EQ(serveRequestWithHeaders(server, HttpMethod::GET, "/hello.txt", {{"if-match", "W/" + etag}, {"if-none-match", etag}}).status(), 412)
                << "两个条件同时在场时要同时成立，前提不成立就不能回 304";
    }

    /**
     * @brief 钉住：经真实循环跑一次路由后，服务循环上带着命中模式的占用归因
     * @details handler 在循环线程上读 currentEventLoop() 的标注——与「慢段报警点名谁占住」用的是同一条读数
     */
    TEST(HttpServer, ServingLoopIsLabeledWithTheMatchedPattern)
    {
        Core::EventLoop loop;
        HttpServer      server(loop, Core::InetAddress::localhost(0));

        std::atomic<bool> labeledInsideHandler{false};
        server.router().get("/labeled/:id",
                            [&labeledInsideHandler](HttpRequest &request, HttpResponse &response) -> Core::Task<>
                            {
                                const Core::EventLoop *loopNow = Core::EventLoop::currentEventLoop();
                                labeledInsideHandler.store(loopNow != nullptr && loopNow->activeWorkload() == "/labeled/:id");
                                EXPECT_EQ(request.matchedRoute(), "/labeled/:id");
                                response.setStatus(200);
                                co_return;
                            });

        std::thread loopThread([&loop] { loop.run(); });
        const auto  runDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{3000};
        while (!loop.snapshot().isRunning && std::chrono::steady_clock::now() < runDeadline)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        ASSERT_TRUE(loop.snapshot().isRunning) << "承载循环的线程没起来";

        std::atomic<bool> served{false};
        loop.scheduler().postRemote(
                [&server, &served]
                {
                    HttpRequest  request = makeRequest(HttpMethod::GET, "/labeled/42");
                    HttpResponse response;
                    routeRequestSync(server.router(), request, response);
                    served.store(response.status() == 200);
                });
        const auto servedDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{3000};
        while (!served.load() && std::chrono::steady_clock::now() < servedDeadline)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        loop.stop();
        loopThread.join();
        ASSERT_TRUE(served.load()) << "投递到循环上的那条路由没有跑完";
        EXPECT_TRUE(labeledInsideHandler.load()) << "handler 执行期间循环上应标注着命中的模式原文";
    }
} // namespace AsynGyanis::Net
