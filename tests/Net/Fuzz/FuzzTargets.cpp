// libFuzzer 入口：把同一个内核交给覆盖引导的模糊器跑。仅在 -DASYN_BUILD_FUZZ_TARGETS=ON 时构建。
//
// 工具链现状（2026-09-24 实查，别再重走）：
//   · llvm.org 官方包（本机 G:\Tools\LLVM，clang 23.1.1 / x86_64-pc-windows-msvc）带 fuzzer 运行时
//     （lib/clang/23/lib/windows/clang_rt.fuzzer*.lib），这条路能跑——scripts/fuzz-net.sh 就是它：
//     实测 61 秒 266 万次执行、新增 3263 个覆盖单元、峰值常驻 33 MB，各档解码器零违例。
//     唯一的坑：那份运行时按静态 CRT 编，整产物必须 /MT，混不上项目里 /MD 的 Net.lib，
//     所以脚本只编「内核 + 四个解码器 + 依赖闭包」，不链项目现成的库。
//   · Qt 附带的 llvm-mingw clang 22.1.7（x86_64-w64-windows-gnu）对 -fsanitize=fuzzer 与
//     -fsanitize=fuzzer-no-link 都是 unsupported option——这条路在本机不存在。
//   · 常用容器里没装 clang，Linux 侧要跑得自己 apt 装。
//
// 与 gtest 那套的分工：gtest 用例是常驻防线（固定种子、每次全量跑、判同一批不变量），
// 这里是持续探索（输入由模糊器按覆盖率反馈生成，撞出来的语料落盘后可回填进 gtest 的种子用例）。
//
// 每类解码器要单独预算时设 `ASYN_FUZZ_TARGET=<targetName>`（名字与 `targetName()` 一一对应：
// Http3Frame / HpackBlock / QpackBlock / QuicPacket / QuicFrameSequence / QuicParameters /
// PerMessageDeflate / HttpResponse 等）：本进程只喂那一个目标，语料目录也各自一份。不设就是全部轮转共享一次运行。
// 退出前打一行 `FUZZ-TARGET-CALLS 名字=次数 …`，CI 用它判「是不是每一档都在推进」——光看总执行次数，
// 某一类根本没被走到是看不出来的。
#include "Fuzz/ProtocolFuzzKernel.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>

namespace
{
    using AsynGyanis::Net::Fuzz::Target;

    /// libFuzzer 每次给出的字节按 256 种取值轮转分配给各档解码器，一次运行即可同时推进全部目标
    constexpr std::size_t kTargetCount = static_cast<std::size_t>(Target::Count);

    /**
     * @brief 本轮只打某一个目标（`ASYN_FUZZ_TARGET=Http2Frame`），用来给每类解码器单独预算
     * @details 名字取自 `targetName`，拼错时当场退出而不是静默回到轮转模式——静默退化会让人以为
     *          「每档各跑了 300 秒」，实际是几个进程都在轮转、每档只分到几分之一的量
     */
    [[nodiscard]] std::optional<std::size_t> forcedTargetIndex()
    {
        static const std::optional<std::size_t> resolved = []() -> std::optional<std::size_t>
        {
            const char *const requested = std::getenv("ASYN_FUZZ_TARGET");
            if (requested == nullptr || *requested == '\0')
            {
                return std::nullopt;
            }
            for (std::size_t index = 0; index < kTargetCount; ++index)
            {
                if (AsynGyanis::Net::Fuzz::targetName(static_cast<Target>(index)) == requested)
                {
                    return index;
                }
            }
            std::fprintf(stderr, "ASYN_FUZZ_TARGET=「%s」不是已知的目标名\n", requested);
            std::fflush(stderr);
            std::abort();
        }();
        return resolved;
    }

    /// 退出时打一行机器可读的分目标调用数，供 CI 判「每一档是不是都在推进」
    void printTargetCallCounts()
    {
        std::string line   = "FUZZ-TARGET-CALLS";
        const auto  counts = AsynGyanis::Net::Fuzz::targetCallCounts();
        for (std::size_t index = 0; index < counts.size(); ++index)
        {
            line += " ";
            line += AsynGyanis::Net::Fuzz::targetName(static_cast<Target>(index));
            line += "=";
            line += std::to_string(counts[index]);
        }
        std::fprintf(stdout, "%s\n", line.c_str());
        std::fflush(stdout);
    }

    /**
     * @brief 进程退出时自动打印分目标调用数的卫兵：构造那一刻就把回调挂到 atexit 上
     * @details 分目标计数只有走到退出点才完整，而用例里没有「最后一条」可挂，所以把打印点钉在进程收尾；
     *          全局实例让这层挂载在任何用例开跑之前就已经完成，不依赖谁先谁后
     */
    struct TargetCallReporter
    {
        TargetCallReporter()
        {
            std::atexit(&printTargetCallCounts);
        }
    };

    TargetCallReporter g_targetCallReporter;
} // namespace

    /**
     * @brief libFuzzer 的单输入入口：按输入首字节选一档解码器，喂进去并校验不变量
     * @details 首字节用来选目标而不是「整输入就是正文」：语料最小化时每档都会各自留一份代表输入，
     *          选目标的那一字节不会参与解析。超过 4096 字节的输入直接放过——模糊器要在这条路径上跑百万次，
     *          单次输入越长越难覆盖到深分支。判出违例时主动 abort 而不是 return：模糊器只对崩溃做最小化与存证，
     *          「返回了但没通过」在它那里是看不见的，abort 出来的 crash 用例回填进 gtest 种子即可常驻。
     * @param data 本次喂入的字节；为空时按「无事可做」放过
     * @param size data 的字节数；为 0 或超过 4096 时放过
     * @return int 恒为 0：返回值只表示「没崩」，违例一律走 abort 这条通道
     */
extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (data == nullptr || size == 0U || size > 4096U)
    {
        return 0;
    }

    // 用输入自身的第一字节选目标：语料最小化时每个目标都会各自被保留一份代表输入。
    // 注意规模差异——模糊器一次运行能跑到百万级输入，正是 gtest 那套在插桩构建里跑不动的量
    const std::size_t targetIndex = forcedTargetIndex().value_or(static_cast<std::size_t>(data[0]) % kTargetCount);
    const std::string input(reinterpret_cast<const char *>(data) + 1U, size - 1U);

    // 违例就主动 abort：模糊器只对崩溃/异常做最小化与存证，把它当「返回了但没通过」是看不见的。
    // abort 之后 libFuzzer 会把这份输入写成 crash 用例，回填进 gtest 侧的种子即可常驻
    if (const std::string violation = AsynGyanis::Net::Fuzz::checkInvariants(static_cast<Target>(targetIndex), input); !violation.empty())
    {
        std::abort();
    }
    return 0;
}
