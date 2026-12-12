// Platform 层示例：套接字工具、描述符与管道、事件通知器、定时器描述符、内存映射文件、数据报往返、
// 进程起停、时间/编码/错误码/进程信息/控制台这些平台杂项
#include "Base/Log/LogMacros.h"
#include "Platform/IO/Console.h"
#include "Platform/IO/DatagramSocket.h"
#include "Platform/IO/EventNotifier.h"
#include "Platform/IO/FileDescriptor.h"
#include "Platform/IO/MemoryMappedFile.h"
#include "Platform/IO/Socket.h"
#include "Platform/IO/TimerFileDescriptor.h"
#include "Platform/System/PlatformError.h"
#include "Platform/System/PlatformTime.h"
#include "Platform/System/Process.h"
#include "Platform/System/ProcessInfo.h"
#include "Platform/System/TextEncoding.h"
#include "common/SampleSupport.h"

#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

using namespace AsynGyanis;

namespace
{
    /// @return Platform::SocketAddress 一个 IPv4 回环地址（port 为主机序，0 表示让内核挑）
    Platform::SocketAddress makeLoopbackAddress(const std::uint16_t port)
    {
        Platform::SocketAddress address{};
        auto                   &ipv4 = reinterpret_cast<sockaddr_in &>(address.storage);
        ipv4.sin_family              = AF_INET;
        ipv4.sin_port                = htons(port);
        ipv4.sin_addr.s_addr         = htonl(INADDR_LOOPBACK);
        address.length               = static_cast<socklen_t>(sizeof(sockaddr_in));
        return address;
    }

    /// @return std::uint16_t 一个 SocketAddress 里的端口（主机序）
    std::uint16_t portOf(const Platform::SocketAddress &address)
    {
        const auto &ipv4 = reinterpret_cast<const sockaddr_in &>(address.storage);
        return ntohs(ipv4.sin_port);
    }

    /// 有界地等到某个描述符可读：读一次拿不到就歇一下再来，不依赖事件循环
    bool waitReadable(const int fileDescriptor, const std::chrono::milliseconds timeout)
    {
        std::uint8_t scratch[16]{};
        const auto   deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (Platform::FileDescriptor::read(fileDescriptor, scratch, sizeof(scratch)) > 0)
            {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        return false;
    }

    /**
     * @brief 演示描述符层：哨兵判活、管道写入读回、置非阻塞后空读立刻返回
     * @details 造一对描述符走一遍最短回路：写进去的字节必须原样读回来。末尾把读端置成非阻塞再
     *          空读一次——这是本层的核心约定，没数据时立刻返回而不是把调用方挂住。每一步都先判
     *          前置条件，造不出描述符时直接返回，免得拿 -1 继续跑出与结论无关的失败。
     */
    void demonstrateDescriptors()
    {
        Samples::checklist().check(!Platform::FileDescriptor::isValid(Platform::FileDescriptor::kInvalid) && Platform::FileDescriptor::isValid(0),
                                   "FileDescriptor::isValid 认得哨兵值");

        int        readDescriptor  = -1;
        int        writeDescriptor = -1;
        const bool isPairCreated   = Platform::FileDescriptor::createPair(readDescriptor, writeDescriptor);
        Samples::checklist().check(isPairCreated && Platform::FileDescriptor::isValid(readDescriptor), "createPair 造出一对可通讯的描述符");
        if (!isPairCreated)
        {
            return;
        }

        const char    payload[]        = "ping";
        const ssize_t writtenByteCount = Platform::FileDescriptor::write(writeDescriptor, payload, sizeof(payload) - 1);
        std::string   receivedText(static_cast<std::size_t>(writtenByteCount), '\0');
        const ssize_t readByteCount = Platform::FileDescriptor::read(readDescriptor, receivedText.data(), receivedText.size());
        Samples::checklist().check(writtenByteCount == 4 && readByteCount == 4 && receivedText == "ping", "管道写入的字节能原样读回来");

        // 置非阻塞之后，空管道上的读要立刻返回错误而不是把调用方挂住
        static_cast<void>(Platform::FileDescriptor::setNonBlocking(readDescriptor));
        std::uint8_t  scratch[4]{};
        const ssize_t wouldBlockRead = Platform::FileDescriptor::read(readDescriptor, scratch, sizeof(scratch));
        Samples::checklist().check(wouldBlockRead <= 0, "非阻塞的读在没数据时立刻返回而不停下");

        static_cast<void>(Platform::FileDescriptor::close(readDescriptor));
        static_cast<void>(Platform::FileDescriptor::close(writeDescriptor));
    }

    /**
     * @brief 演示跨线程唤醒通道与一次性定时器：通知可读、取走即不可读、到点即可读
     * @details 两个对象都只验「读端在预期时刻可读/不可读」，所以用本地有界轮询而不是事件循环。
     *          取走通知后再等 80 毫秒必须仍不可读——否则说明 drain 没真的把计数清掉，唤醒会自激。
     *          定时器的等待上限放宽到秒级：Windows 上它靠定时器队列桥接，到点时刻由内核决定，
     *          卡得太死只会测出调度抖动。
     */
    void demonstrateNotifierAndTimer()
    {
        Platform::EventNotifier notifier;
        Samples::checklist().check(notifier.isValid(), "EventNotifier 建出了可用的唤醒通道");
        notifier.notify();
        Samples::checklist().check(waitReadable(notifier.readDescriptor(), std::chrono::seconds{1}), "notify 之后读端立刻可读");
        notifier.drain();
        Samples::checklist().check(!waitReadable(notifier.readDescriptor(), std::chrono::milliseconds{80}), "drain 之后读端不再可读出通知");

        Platform::TimerFileDescriptor timer;
        Samples::checklist().check(timer.isValid(), "TimerFileDescriptor 可用（Windows 上走定时器队列桥接）");
        if (!timer.isValid())
        {
            return;
        }
        Samples::checklist().check(timer.arm(std::chrono::milliseconds{20}), "arm 一个 20 毫秒的一次性定时");
        Samples::checklist().check(waitReadable(timer.fileDescriptor(), std::chrono::seconds{2}), "到点之后读端拿到了到期通知");
        timer.drain();
        timer.cancel();
    }

    /**
     * @brief 演示内存映射：整份文件映射进来、首字节与文件一致、释放后不再持有区段、缺文件如实报错
     * @details 用一块 4096 字节的定长文件，读的是文件首字节与映射总长度。移动赋一个空对象即解除
     *          映射（析构同理），这里显式走一遍是为了让「释放后 isValid 转假」也能被看到。最后
     *          打开一个不存在的文件：本层不许崩，必须交出无效对象并带上错误信息。
     * @param directory 临时目录，映射文件建在这里
     */
    void demonstrateMemoryMapping(const std::filesystem::path &directory)
    {
        const auto path = directory / "mapped.bin";
        {
            std::ofstream output(path, std::ios::binary);
            output << std::string(4096, 'A');
        }
        auto mapped = Platform::MemoryMappedFile::open(path);
        Samples::checklist().check(mapped.isValid() && mapped.bytes().size() == 4096, "MemoryMappedFile 把整个文件映射进来了");
        if (mapped.isValid())
        {
            Samples::checklist().check(*mapped.bytes().begin() == std::byte{'A'}, "映射区的第一个字节就是文件内容");
        }
        mapped = Platform::MemoryMappedFile{}; // 移动赋值给空对象即解除映射（析构同理）
        Samples::checklist().check(!mapped.isValid(), "映射释放后本对象不再持有区段");

        const auto missing = Platform::MemoryMappedFile::open(directory / "absent.bin");
        Samples::checklist().check(!missing.isValid() && missing.lastError(), "打开不存在的文件如实报错而不是崩");
    }

    /**
     * @brief 演示数据报往返：绑内核分配的端口后自发自收，来源地址一并带回
     * @details 绑端口 0 让内核挑，避免示例与机器上已占用的端口撞车；随后把同一条套接字当收发两
     *          端，包发给自己再收回来。除了正文一致，还要确认 recvfrom 报回的来源端口就是本端端口：
     *          只比正文的话，收错来源也看不出来。上限常量顺手比一次，防止它被改成超过数据报理论
     *          上限的值。
     */
    void demonstrateDatagramRoundTrip()
    {
        auto socket = Platform::DatagramSocket::bindTo(makeLoopbackAddress(0));
        Samples::checklist().check(socket.isValid() && portOf(socket.localAddress()) != 0, "数据报套接字绑到内核分配的端口");
        if (!socket.isValid())
        {
            return;
        }
        const std::string       text          = "hello-datagram";
        const ssize_t           sentByteCount = socket.send(socket.localAddress(), text.data(), text.size());
        std::string             receivedText(text.size(), '\0');
        Platform::SocketAddress peerAddress{};
        const ssize_t           receivedByteCount = socket.receive(receivedText.data(), receivedText.size(), peerAddress);
        Samples::checklist().check(sentByteCount == static_cast<ssize_t>(text.size()) && receivedByteCount == sentByteCount && receivedText == text &&
                                           portOf(peerAddress) == portOf(socket.localAddress()),
                                   "同一条数据报套接字自发自收，来源地址也带回来了");
        Samples::checklist().check(Platform::DatagramSocket::kMaximumDatagramBytes <= 65535U, "数据报上限常量在合理范围内");
    }

    /**
     * @brief 演示套接字选项层：支持就设上，不支持就如实返回 false，绝不静默失败
     * @details 这批选项在两类平台上分三种结局（支持、平台不支持、只对流式套接字有意义），因此逐项
     *          断言会把平台差异写成失败。本层约定「不支持返回 false」，所以清单只钉两条硬结论：
     *          SO_REUSEADDR 必须能设上、收发缓冲能设大；其余选项调用一遍只为确认不崩。后半段在
     *          没有待决连接的套接字上取待决错误、调 accept、做聚合写，验的是「错误路径如实回话」
     *          而不是成功路径。零拷贝只在 POSIX 侧验：Windows 的 TransmitFile 在非阻塞套接字上
     *          会停线程，实测不可用。
     */
    void demonstrateSocketOptions()
    {
        auto socket = Platform::DatagramSocket::bindTo(makeLoopbackAddress(0));
        if (!socket.isValid())
        {
            Samples::checklist().check(false, "取样用的数据报套接字没建起来，选项检查跳过");
            return;
        }
        const int descriptor = socket.fileDescriptor();

        // 这些选项在两类平台上分三种结局：支持、平台不支持（返回 false）、以及该选项只适用于
        // 流式套接字。本层约定「不支持就返回 false」，因此断言只看「没有崩且语义自洽」
        Samples::checklist().check(Platform::Socket::setReuseAddress(descriptor), "SO_REUSEADDR 总能设上");
        static_cast<void>(Platform::Socket::setReusePort(descriptor));
        static_cast<void>(Platform::Socket::setNoDelay(descriptor));
        static_cast<void>(Platform::Socket::setDeferAccept(descriptor, 1));
        static_cast<void>(Platform::Socket::setFastOpen(descriptor, 3));
        static_cast<void>(Platform::Socket::setIpv6Only(descriptor, false));
        Samples::checklist().check(Platform::Socket::setSendBufferSize(descriptor, 64 * 1024) && Platform::Socket::setReceiveBufferSize(descriptor, 64 * 1024), "收发缓冲可以设大");

        // 未发生过错误的套接字上，待决错误应为 0；listening/UDP fd 上的 accept 直接失败
        Samples::checklist().check(Platform::Socket::takePendingError(descriptor) == 0, "takePendingError 报 0");
        sockaddr_storage peerStorage{};
        socklen_t        peerLength = sizeof(peerStorage);
        Samples::checklist().check(Platform::Socket::accept(descriptor, reinterpret_cast<sockaddr *>(&peerStorage), &peerLength) < 0,
                                   "在没有待决连接的套接字上 accept 立刻返回负值");

        const char                         *first     = "ab";
        const char                         *second    = "cd";
        const Platform::Socket::WriteBuffer buffers[] = {{first, 2}, {second, 2}};
        static_cast<void>(Platform::Socket::writeVectored(descriptor, buffers, 2));
        Samples::checklist().check(Platform::Socket::kMaximumVectorCount == 16U, "聚合写的向量上限就位");
#ifndef _WIN32
        // 零拷贝只在 POSIX 侧提供：Windows 上 TransmitFile 在非阻塞套接字上仍会停线程，实测不可用
        Samples::checklist().check(Platform::Socket::kMaximumSendFileChunk > 0U, "零拷贝的分块上限常量就位");
#endif

        int readDescriptor  = -1;
        int writeDescriptor = -1;
        if (Platform::FileDescriptor::createPair(readDescriptor, writeDescriptor))
        {
            const ssize_t vectoredByteCount = Platform::Socket::writeVectored(writeDescriptor, buffers, 2);
            Samples::checklist().check(vectoredByteCount == 4 || vectoredByteCount < 0, "聚合写在管道上要么全写要么如实报错（平台差异）");
#ifndef _WIN32
            // 把零拷贝用在不合适的目标上（源不是普通文件、目的不是流式套接字）必须如实返回负值，
            // 不能静默「成功 0 字节」
            Samples::checklist().check(Platform::Socket::sendFileChunk(readDescriptor, writeDescriptor, 0, 16) < 0, "把零拷贝用在不合适的套接字上被如实拒绝");
#endif
            static_cast<void>(Platform::FileDescriptor::close(readDescriptor));
            static_cast<void>(Platform::FileDescriptor::close(writeDescriptor));
        }
    }

    /**
     * @brief 演示进程起停：快进程按约定退出码结束、长驻进程强制结束才没、起不来的程序两端表现不同
     * @details 长驻进程先发一次终止请求再强制结束：请求终止是「请它自己收手」，子进程完全可能不
     *          理，所以这一步不断言；只有 forceTermination 之后才要求 isRunning 转假。最后启动一个
     *          不存在的程序，两端不同形正是本清单要记录的：Windows 上 CreateProcess 当场失败，拿
     *          不到句柄；POSIX 上是 fork 成功、exec 才失败，句柄有效而退出码按本层约定是 127。
     */
    void demonstrateProcess()
    {
#ifdef _WIN32
        Platform::Process::LaunchOptions quickOptions{"cmd.exe", {"/c", "exit", "0"}};
        // 子进程继承本控制台：把它自己的输出丢掉，否则示例的结论行会被刷屏
        Platform::Process::LaunchOptions longOptions{"cmd.exe", {"/c", "ping -n 30 127.0.0.1 >nul"}};
#else
        Platform::Process::LaunchOptions quickOptions{"/bin/sh", {"-c", "exit 0"}};
        Platform::Process::LaunchOptions longOptions{"/bin/sh", {"-c", "sleep 30"}};
#endif
        auto quickProcess = Platform::Process::spawn(quickOptions);
        Samples::checklist().check(quickProcess.isValid(), "spawn 起一个立刻退出的子进程");
        const bool isFinished = Samples::waitUntil([&quickProcess] { return Platform::Process::pollExitCode(quickProcess).value_or(-1) == 0; }, std::chrono::seconds{10});
        Samples::checklist().check(isFinished && !Platform::Process::isRunning(quickProcess), "子进程按约定的退出码 0 结束");

        auto longProcess = Platform::Process::spawn(longOptions);
        Samples::checklist().check(longProcess.isValid() && Platform::Process::isRunning(longProcess), "长驻子进程起来之后 isRunning 为真");
        static_cast<void>(Platform::Process::requestTermination(longProcess));
        // 请求终止是「请它自己收手」，子进程可以不理；这里只在它响应时确认，不响应则留给 forceTermination
        static_cast<void>(Samples::waitUntil([&longProcess] { return !Platform::Process::isRunning(longProcess); }, std::chrono::seconds{3}));
        static_cast<void>(Platform::Process::forceTermination(longProcess));
        const bool isGone = Samples::waitUntil([&longProcess] { return !Platform::Process::isRunning(longProcess); }, std::chrono::seconds{5});
        Samples::checklist().check(isGone, "forceTermination 之后长驻子进程确实没了");

        Platform::Process::LaunchOptions bogusOptions;
        bogusOptions.executablePath = "asyn-definitely-not-an-executable";
        const auto bogusProcess     = Platform::Process::spawn(bogusOptions);
#if ASYN_PLATFORM_WIN32
        // Windows 上 CreateProcess 当场失败：拿不到句柄，也不抛
        Samples::checklist().check(!bogusProcess.isValid(), "启动不存在的程序时给出无效句柄而不是抛异常");
#else
        // POSIX 上是 fork + exec：fork 会成功、exec 才失败，本层的约定是「子进程以 127 退出」，
        // 所以这里句柄有效、退出码才是结论。两端不同形这件事本身就是这份清单要记录的内容之一
        const bool               isBogusFinished = Samples::waitUntil([&bogusProcess] { return !Platform::Process::isRunning(bogusProcess); }, std::chrono::seconds{5});
        const std::optional<int> bogusExitCode   = Platform::Process::pollExitCode(bogusProcess);
        Samples::checklist().check(isBogusFinished && bogusExitCode.value_or(-1) == 127, "POSIX 上 fork 成功而 exec 失败：句柄有效，退出码按本层约定为 127");
#endif
    }

    /**
     * @brief 演示平台杂项：套接字全局初始化计数、编码往返、时间换算、错误码文本、进程信息与控制台
     * @details 初始化与收尾各调两次，验的是引用计数配对而不是「调到第二次就崩」。时间换算取 epoch 0，
     *          结论可以写死成 1970-01-01，不随运行机器的时区漂移；本地时间只验字段齐全，因为时区
     *          差异下具体值不可断言。环境变量那一组同时验「取得到」与「取不到时返回空、不编值」。
     *          控制台装配只执行不断言：它没有可查询的出口，留一条恒真断言等于把没测过的东西写成结论。
     */
    void demonstrateMisc()
    {
        Platform::Socket::initialize();
        static const bool isSecondInitialize = Platform::Socket::initialize();
        Platform::Socket::finalize();
        Platform::Socket::finalize();
        Samples::checklist().check(isSecondInitialize, "initialize/finalize 按引用计数配对，可重复调用");

        const std::string utf8Text  = "中文与 emoji 🙂";
        const std::string roundTrip = Platform::TextEncoding::toUtf8String(Platform::TextEncoding::toWideString(utf8Text));
        Samples::checklist().check(roundTrip == utf8Text, "UTF-8 与宽字符往返一致");

        const auto utcFields = Platform::PlatformTime::utcTime(0);
        Samples::checklist().check(utcFields.year == 1970 && utcFields.month == 1 && utcFields.day == 1, "epoch 0 换 UTC 是 1970-01-01");
        const auto localFields = Platform::PlatformTime::localTime(0);
        Samples::checklist().check(localFields.tm_year + 1900 >= 1970 && localFields.tm_mon >= 0 && localFields.tm_mday >= 1, "localTime 也能给出完整字段");

        Samples::checklist().check(!Platform::PlatformError::message(0).empty() && !Platform::PlatformError::message(Platform::PlatformError::kInvalidArgument).empty(),
                                   "错误码能翻成可读文本（含 0 与常见码）");

        Samples::checklist().check(Platform::ProcessInfo::currentProcessId() > 0 && !Platform::ProcessInfo::applicationDirectory().empty(), "进程号与程序目录都拿得到");
        Samples::checklist().check(Platform::ProcessInfo::environmentVariable("PATH").has_value() || Platform::ProcessInfo::environmentVariable("Path").has_value(),
                                   "环境变量按名字能取到（大小写随平台）");
        Samples::checklist().check(!Platform::ProcessInfo::environmentVariable("ASYN_DEFINITELY_UNSET").has_value(), "不存在的环境变量返回空而不是编出一个值");

        // 只装配、不断言：ensureUtf8Output() 返回 void，控制台输出代码页在进程内没有可查询的出口，
        // 而 supportsAnsiEscapeCodes() 的值由终端能力决定、不是这次装配的结果。留一条恒真断言等于
        // 把「测过了」写进结论里骗人，因此这一步从清单里去掉，只保留信息输出
        Platform::Console::ensureUtf8Output();
        LOG_INFO_FMT("终端是否支持 ANSI 颜色转义：{}", Platform::Console::supportsAnsiEscapeCodes() ? "支持" : "不支持");
    }
} // namespace

    /**
     * @brief 示例入口：建本次运行独占的临时目录，按依赖顺序跑七段演示，最后交出自检结论
     * @details 临时目录名带上进程号，同一台机器上并发跑两份示例也不会互相清目录。目录先删后建、
     *          收尾再删一次，是为了让上一轮中途被杀留下的残留不影响这一轮。套接字的全局初始化在
     *          第一段演示之前完成、之后配对收尾，因此演示函数内部可以放心直接用套接字。
     * @return 自检清单的结论换算出的进程退出码：任何一项失败都非零
     */
int main()
{
    Samples::setupConsoleLogging();

    const auto directory = std::filesystem::temp_directory_path() / ("asyn-sample-PlatformPrimitives-orm-" + std::to_string(Platform::ProcessInfo::currentProcessId()));
    std::filesystem::remove_all(directory);
    std::filesystem::create_directories(directory);

    static_cast<void>(Platform::Socket::initialize());
    LOG_INFO("=== Platform 层示例开始 ===");
    demonstrateMisc();
    demonstrateDescriptors();
    demonstrateNotifierAndTimer();
    demonstrateMemoryMapping(directory);
    demonstrateDatagramRoundTrip();
    demonstrateSocketOptions();
    demonstrateProcess();
    static_cast<void>(Platform::Socket::finalize());

    std::filesystem::remove_all(directory);
    return Samples::finishSample("PlatformPrimitives");
}
