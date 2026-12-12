// 消费方冒烟测试：像外部工程那样用这个包
//
// 判据挑的是「只有包才知道的事」：头文件路径对不对、模块间的链接关系对不对、外部依赖
// （这里用 zlib 走一次压缩）有没有被 find_dependency 带进来。协议行为由仓库自己的测试
// 覆盖，不在这里重复；也不碰事件循环——起服务器要跨线程驱动协程，那是集成测试的事，
// 放在冒烟测试里只会让它因为与本任务无关的原因变红。

#include "AsynGyanisFeatures.h"
#include "Base/Exception/StackTrace.h"
#include "Base/Log/Formatters/DefaultFormatter.h"
#include "Base/Log/Sinks/RollingFileSink.h"
#include "Core/Tls/TlsContext.h"
#include "Core/Tls/TlsPolicy.h"
#include "Database/MySql/MySqlConnection.h"
#include "Database/Redis/RedisConnection.h"
#include "Net/Http/Features/Gzip.h"
#include "Net/Http/Message/HttpResponse.h"
#include "Platform/IO/NetworkInterface.h"

#include <cstdio>
#include <optional>
#include <string>
#include <string_view>

/**
 * @brief 消费方冒烟测试的入口：只判「只有包才知道的事」
 * @details 每条判据都先红在编译或链接期，而不是等到线上第一次调用：响应头序列化验 Net 模块是否链上，
 *          gzip 走一次真实压缩验外部依赖（zlib）是否随包带出，interfaceIndexOfName 逼链接器去拉
 *          iphlpapi/libc 里那个实现（少声明一个系统库就在这里报未解析符号），TLS 头与上下文构造验
 *          公开依赖的包含目录与库是否交给消费方。不碰事件循环：起服务器要跨线程驱动协程，
 *          那是集成测试的事，放在冒烟测试里只会让它因为与本包无关的原因变红。
 * @return int 0 表示每条判据都过；1 表示任一条不过（打印的那行写清是哪条）
 */
int main()
{
    constexpr std::string_view kBody = "hello from a conan consumer";

    AsynGyanis::Net::HttpResponse response;
    response.setStatus(200);
    response.setBody(std::string(kBody));
    const std::string head = response.serializeHead();
    if (!head.starts_with("HTTP/1.1 200"))
    {
        std::printf("consumer_smoke: 响应头不对：%s\n", head.c_str());
        return 1;
    }

    // 走一次 zlib：这条链路能通，说明包把外部依赖一并带给了消费方
    const std::optional<std::string> compressed = AsynGyanis::Net::gzipCompress(kBody);
    if (!compressed.has_value() || compressed->empty())
    {
        std::printf("consumer_smoke: gzip 压缩不可用（外部依赖没链上）\n");
        return 1;
    }

    // 平台模块的这条入口在 Windows SDK 里由 iphlpapi.lib 实现（if_nametoindex），在 Linux 侧在 libc。
    // 引用它不是为了测出什么取值——静态库要把实现该符号的那个目标文件拉进最终可执行体，
    // 少声明一个系统库就是在这里链接期报未解析外部符号；少了这一步，「包漏了 iphlpapi」这种缺陷
    // 在本冒烟里根本走不到链接器
    const unsigned interfaceIndex = AsynGyanis::Platform::interfaceIndexOfName("lo");
    static_cast<void>(interfaceIndex); // 有没有这块网卡随机器而定，判据是「链得上、跑得掉」

    // 调用栈那条能力的形状：包按 cpp_info 交出的宏，必须与库体里编进去的那一份是同一个答案。
    // 宏说有栈而库给的是空栈，就是两边按 #if 分了叉（CapturedStackTrace 在两种形状下是不同类型）
#if defined(ASYN_HAS_STACKTRACE)
    if (AsynGyanis::Base::captureStackTrace(0, 8).empty())
    {
        std::printf("consumer_smoke: 宏声明有调用栈，库却交出空栈（包与库体的形状不一致）\n");
        return 1;
    }
#endif

    // 走一遍刚从安装清单里收紧的那几处的「上层头」：RollingFileSink.h / DefaultFormatter.h 背后
    // 是 Detail/RollingPeriod.h 与 Detail/PlainTextLogLine.h，MySql/Redis 那两个公开头的兄弟
    // （MySqlValueConversion.h、RedisReplyText.h）已经不再随包发出。仓库外的工程能把这几份头
    // 包含干净，才说明「排除的是实现侧的头」而不是「切断了使用方要走的链」
    volatile auto formatterProbe = &AsynGyanis::Base::DefaultFormatter::format;
    static_cast<void>(formatterProbe);

    // 能力清单的读数必须每项都是 0/1 的现量：这份表与库体形状分叉时，使用方要么去用一项根本没编
    // 进来的能力，要么把有的当成没有。先按形状判死，再把读数打出来证明「包含得到、也取到值」
    static_assert(ASYN_HAS_IO_URING == 0 || ASYN_HAS_IO_URING == 1, "io_uring 的读数不是 0/1");
    static_assert(ASYN_HAS_MIMALLOC == 0 || ASYN_HAS_MIMALLOC == 1, "mimalloc 的读数不是 0/1");
    static_assert(ASYN_IS_SANITIZED == 0 || ASYN_IS_SANITIZED == 1, "sanitizer 的读数不是 0/1");
    static_assert(ASYN_IS_SHARED_BUILD == 0 || ASYN_IS_SHARED_BUILD == 1, "共享形态的读数不是 0/1");

    // 上面四条只判形状，判不出「宏与库体分叉」（取值翻转它们照样绿）。这三条拿另一处真源对：
    // 模块按现场探测发出去的 PUBLIC 宏，与清单里那一项必须同解——配方复述一遍条件、或者清单漏接一项，
    // 红的是编译而不是线上第一次调用
#if (defined(ASYN_HAS_STACKTRACE) ? 1 : 0) != ASYN_HAS_STACKTRACE_SUPPORT
#error "调用栈形状两处不同解：模块宏与能力清单给出了相反答案"
#endif
#if (defined(DATABASE_HAS_MYSQL) ? 1 : 0) != ASYN_HAS_MYSQL_DRIVER
#error "MySQL 驱动两处不同解：模块宏与能力清单给出了相反答案"
#endif
#if (defined(DATABASE_HAS_POSTGRES) ? 1 : 0) != ASYN_HAS_POSTGRES_DRIVER
#error "PostgreSQL 驱动两处不同解：模块宏与能力清单给出了相反答案"
#endif
#if (defined(DATABASE_HAS_REDIS) ? 1 : 0) != ASYN_HAS_REDIS_DRIVER
#error "Redis 驱动两处不同解：模块宏与能力清单给出了相反答案"
#endif

    // 公开的 TLS 头直接 include <openssl/types.h>，构造上下文还要链上 OpenSSL：
    // 这一条把「包是否把公开依赖的包含目录与库一并交给消费方」钉在冒烟里，
    // 而不是等消费方 include 到 TLS 头时才在编译期缺 openssl/types.h
    const AsynGyanis::Core::TlsContext tlsContext(AsynGyanis::Core::TlsPolicy{}, AsynGyanis::Core::TlsContext::Role::Client);
    static_cast<void>(tlsContext);

    std::printf(
            "consumer_smoke: AsynGyanis::Net 可用，响应头 %zu 字节，压缩后 %zu 字节；库版本 %s，io_uring=%d mimalloc=%d 共享形态=%d 调用栈=%d MySQL=%d PostgreSQL=%d Redis=%d\n",
            head.size(), compressed->size(), ASYN_VERSION_STRING, ASYN_HAS_IO_URING, ASYN_HAS_MIMALLOC, ASYN_IS_SHARED_BUILD, ASYN_HAS_STACKTRACE_SUPPORT, ASYN_HAS_MYSQL_DRIVER,
            ASYN_HAS_POSTGRES_DRIVER, ASYN_HAS_REDIS_DRIVER);
    std::printf("consumer_smoke: 公开 TLS 头可包含、OpenSSL 上下文可构造\n");
    return 0;
}
