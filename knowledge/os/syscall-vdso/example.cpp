// 系统调用路径、用户态/内核态切换与 vDSO — 四个可运行实验（os/syscall-vdso）
// 编译: g++ -std=c++20 -O2 -Wall -o /tmp/os_vdso example.cpp && /tmp/os_vdso
//
// 平台约定（本机：Apple M2 Pro / macOS 26.5.1 / arm64 / Apple clang 17）：
//   - macOS 没有 Linux vDSO；等价机制是 commpage + mach_absolute_time，
//     clock_gettime 由 libSystem 走用户态快路径；arm64 可内联 CNTVCT_EL0（用户态可读）。
//   - x86 的 rdtsc / syscall 指令、getauxval(AT_SYSINFO_EHDR)、/proc/self/maps 的 vdso 行、
//     ::syscall(SYS_clock_gettime, ...) 强制真 syscall，都只在 #if defined(__linux__) 下编译，
//     运行时明确打印「本机 macOS 不可用、未验证」。
//   - 所有实验 warmup + 程序内 5 次取中位数；固定迭代、不死等；18s 全局超时兜底；
//     关键结果每行形如 "EXP1 clock_gettime 20.3 ns/op"，结尾汇总重印一次。

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE   // syscall() / getauxval() 声明需要
#endif

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#if defined(__linux__)
#include <elf.h>          // AT_SYSINFO_EHDR
#include <sys/auxv.h>     // getauxval()
#include <sys/syscall.h>  // SYS_clock_gettime / syscall()
#endif

#if defined(__APPLE__)
#include <mach/mach_time.h>  // mach_absolute_time / mach_timebase_info
#include <sys/sysctl.h>      // sysctlbyname()
#endif

namespace {

using Clock = std::chrono::steady_clock;

// ===== 全局状态 =====
Clock::time_point g_start;
constexpr double kBudgetSec = 18.0;   // 全局超时兜底，保证单次完整运行 <= 20s
bool g_budget_hit = false;
int g_nullfd = -1;                    // /dev/null（O_RDWR，供 fcntl / write / writev）
int g_pipefd[2] = {-1, -1};           // 管道，供一字节 write+read 往返
std::vector<std::string> g_summary;   // 关键结果行，结尾汇总重印

bool within_budget() {
    return std::chrono::duration<double>(Clock::now() - g_start).count() < kBudgetSec;
}

// 编译器屏障：把值「用掉」，阻止编译器把整段循环折叠成常量。
// 这是编译器级屏障（volatile asm + memory clobber），不是硬件内存屏障，不改变内存序。
// 实验一「如何识别基线被折叠」：若 baseline 掉到 < 0.05 ns/op，且 g++ -S 里看不到调用循环，
// 说明循环被折叠，整条阶梯的比值失去意义；此处用 doNotOptimize + noinline 空函数来防折叠。
inline void doNotOptimize(std::uint64_t v) {
    asm volatile("" : "+r"(v) : : "memory");
}

// 用户态空函数基线：noinline 保证每次真的发生一次函数调用
__attribute__((noinline)) std::uint64_t empty_user_fn(std::uint64_t x) {
    return x;
}

// arm64 用户态直接读 CNTVCT_EL0；其它平台退回 steady_clock 作为「用户态快路径」
[[maybe_unused]] inline std::uint64_t fast_counter_ticks() {
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    std::uint64_t v = 0;
    asm volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
#else
    return static_cast<std::uint64_t>(Clock::now().time_since_epoch().count());
#endif
}

// 固定工作集内存扫描：noinline + 每轮 memory 屏障，保证每次迭代都真实遍历整个缓冲区
__attribute__((noinline)) std::uint64_t scan_sum(const std::uint8_t* buf, std::size_t n) {
    std::uint64_t s = 0;
    for (std::size_t i = 0; i < n; ++i) s += buf[i];
    return s;
}

// ===== 输出工具 =====
void kv(const std::string& s) {
    std::printf("%s\n", s.c_str());
    g_summary.push_back(s);
}

template <typename... Ts>
std::string cat(Ts... ts) {
    std::ostringstream os;
    (os << ... << ts);
    return os.str();
}

// 关键结果行：<tag> <name> <value> <unit>，value 保留 1 位小数
void kv1(const char* tag, const char* name, double value, const char* unit) {
    char buf[256];
    std::snprintf(buf, sizeof(buf), "%s %s %.1f %s", tag, name, value, unit);
    kv(std::string(buf));
}

void kv_ratio(const char* tag, const char* name, double ratio) {
    char buf[256];
    std::snprintf(buf, sizeof(buf), "%s %s %.2f x", tag, name, ratio);
    kv(std::string(buf));
}

// ===== 计时核心：warmup + 程序内 5 次取中位数 =====
// op(i) 执行一次被测操作并返回 uint64_t 结果（由 doNotOptimize 消费）。
// units_per_iter：一次 op 产生多少「逻辑条」，用于把 writev 这类批处理折算成 ns/条。
template <typename F>
double bench_ns(std::uint64_t iters, double units_per_iter, F op) {
    const std::uint64_t warm = iters / 8 + 1;
    for (std::uint64_t i = 0; i < warm; ++i) doNotOptimize(op(std::uint64_t{0}));

    std::vector<double> s;
    s.reserve(5);
    for (int r = 0; r < 5; ++r) {
        if (!within_budget()) { g_budget_hit = true; break; }
        const auto t0 = Clock::now();
        for (std::uint64_t i = 0; i < iters; ++i) doNotOptimize(op(i));
        const double ns = std::chrono::duration<double, std::nano>(Clock::now() - t0).count();
        s.push_back(ns / (static_cast<double>(iters) * units_per_iter));
    }
    if (s.empty()) s.push_back(0.0);  // 正常不会触发（超时兜底）
    std::sort(s.begin(), s.end());
    return s[s.size() / 2];
}

// ===== 实验一：调用阶梯 =====
void exp1() {
    std::puts("\n[实验一] 调用阶梯：用户态空函数 -> 快路径读时钟 -> 最小真 syscall -> 一字节往返");
    std::puts("  用 doNotOptimize + noinline 空函数阻止空循环被折叠；若基线被折叠，见头部注释的识别方法。\n");

    constexpr std::uint64_t kCheap = 200000;
    constexpr std::uint64_t kRoundtrip = 30000;

    kv1("EXP1", "baseline_empty_fn",
        bench_ns(kCheap, 1.0, [](std::uint64_t i) { return empty_user_fn(i); }), "ns/op");

    kv1("EXP1", "clock_gettime",
        bench_ns(kCheap, 1.0, [](std::uint64_t) {
            timespec ts{};
            int rc = ::clock_gettime(CLOCK_MONOTONIC, &ts);
            return static_cast<std::uint64_t>(ts.tv_nsec) ^ static_cast<std::uint64_t>(rc);
        }), "ns/op");

    kv1("EXP1", "gettimeofday",
        bench_ns(kCheap, 1.0, [](std::uint64_t) {
            timeval tv{};
            int rc = ::gettimeofday(&tv, nullptr);
            return static_cast<std::uint64_t>(tv.tv_usec) ^ static_cast<std::uint64_t>(rc);
        }), "ns/op");

    kv1("EXP1", "fcntl_F_GETFD",
        bench_ns(kCheap, 1.0, [](std::uint64_t) {
            return static_cast<std::uint64_t>(::fcntl(g_nullfd, F_GETFD));
        }), "ns/op");

    kv1("EXP1", "write_read_1byte",
        bench_ns(kRoundtrip, 1.0, [](std::uint64_t) {
            char c = 'x';
            std::int64_t n = 0;
            n += ::write(g_pipefd[1], &c, 1);
            n += ::read(g_pipefd[0], &c, 1);
            return static_cast<std::uint64_t>(n) +
                   static_cast<std::uint64_t>(static_cast<unsigned char>(c));
        }), "ns/op");

    // 一致性检查：读取的时钟单调不减
    bool mono = true;
    std::int64_t prev = 0;
    for (int i = 0; i < 2000; ++i) {
        timespec ts{};
        if (::clock_gettime(CLOCK_MONOTONIC, &ts) != 0) { mono = false; break; }
        const std::int64_t cur =
            static_cast<std::int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
        if (cur < prev) { mono = false; break; }
        prev = cur;
    }
    kv(cat("EXP1 clock_monotonic ", mono ? "PASS" : "FAIL"));

    std::puts("  观察点：baseline << 快路径读时钟 << 最小真 syscall << 一字节往返，逐级约差一个数量级");
    std::puts("  （预期/文献量级，非本机实测；正式基准由主代理串行跑 3 次后统一回填）。");
}

// ===== 实验二：强制真 syscall vs vDSO 快路径（负收益配置）=====
void exp2() {
    std::puts("\n[实验二] 强制真 syscall vs vDSO 快路径（负收益配置）");
    constexpr std::uint64_t kIters = 200000;

#if defined(__linux__)
    const double fast = bench_ns(kIters, 1.0, [](std::uint64_t) {
        timespec ts{};
        int rc = ::clock_gettime(CLOCK_MONOTONIC, &ts);
        return static_cast<std::uint64_t>(ts.tv_nsec) ^ static_cast<std::uint64_t>(rc);
    });
    double forced = 0.0;
#ifdef SYS_clock_gettime
    forced = bench_ns(kIters, 1.0, [](std::uint64_t) {
        timespec ts{};
        long rc = ::syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &ts);
        return static_cast<std::uint64_t>(ts.tv_nsec) ^ static_cast<std::uint64_t>(rc);
    });
    kv_ratio("EXP2", "forced_over_vdso", fast > 0 ? forced / fast : 0.0);
#else
    kv(std::string("EXP2 SYS_clock_gettime 未定义，强制真 syscall 分支跳过"));
#endif
    kv1("EXP2", "vdso_clock_gettime", fast, "ns/op");
    kv1("EXP2", "forced_syscall_clock_gettime", forced, "ns/op");
    // 一致性检查：两条路径读到的 CLOCK_MONOTONIC 都不倒退
    timespec a{}, b{};
    ::clock_gettime(CLOCK_MONOTONIC, &a);
#ifdef SYS_clock_gettime
    ::syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &b);
#else
    b = a;
#endif
    kv(cat("EXP2 linux_fast_vs_forced_clock ",
           (a.tv_sec > 0 && b.tv_sec >= a.tv_sec) ? "PASS" : "FAIL"));
    std::puts("  Linux 分支：真 syscall 明显慢于 vDSO 快路径；本机 macOS 未编译、未验证。");
#else
    std::puts("  本机 macOS 无 Linux vDSO、无 SYS_clock_gettime 语义；Linux 强制真 syscall 分支本机不可用、未验证。");

    // 用户态快路径：内联 CNTVCT_EL0（arm64 用户态可读）/ 否则退回 steady_clock
    const double fast = bench_ns(kIters, 1.0, [](std::uint64_t) {
        return fast_counter_ticks();
    });
    kv1("EXP2", "cntvct_or_steady_fast", fast, "ns/op");

    kv1("EXP2", "steady_clock_now",
        bench_ns(kIters, 1.0, [](std::uint64_t) {
            return static_cast<std::uint64_t>(Clock::now().time_since_epoch().count());
        }), "ns/op");

    // 负收益 A：mach_absolute_time() + 每次重算 mach_timebase_info() 并做 ticks->ns 换算。
    // timebase 是常量，每次重算纯属多余；「看似等价」，实则更慢。
    const double recompute = bench_ns(kIters, 1.0, [](std::uint64_t) {
        mach_timebase_info_data_t tb{};
        (void)::mach_timebase_info(&tb);
        const std::uint64_t ticks = static_cast<std::uint64_t>(::mach_absolute_time());
        const std::uint64_t den = tb.denom ? static_cast<std::uint64_t>(tb.denom) : 1u;
        return ticks * static_cast<std::uint64_t>(tb.numer) / den;
    });
    kv1("EXP2", "mach_recompute_timebase_NEG", recompute, "ns/op");

    // 负收益 B：把「本可缓存的结果」改成每次真陷入内核取（fcntl syscall 风格），
    // 对照「强制真 syscall」的代价。
    const double forced = bench_ns(kIters, 1.0, [](std::uint64_t) {
        return static_cast<std::uint64_t>(::fcntl(g_nullfd, F_GETFD));
    });
    kv1("EXP2", "forced_syscall_fcntl_NEG", forced, "ns/op");

    kv_ratio("EXP2", "neg_ratio_recompute_over_fast", fast > 0 ? recompute / fast : 0.0);
    kv_ratio("EXP2", "neg_ratio_syscall_over_fast", fast > 0 ? forced / fast : 0.0);
    std::puts("  负收益解释：timebase 恒定、FD 标志可缓存，却每次重算或每次真陷入内核；");
    std::puts("  用户态快路径（commpage / CNTVCT_EL0）把读操作留在用户态，正是 vDSO 的等价思想。");

    // 一致性检查：timebase numer/denom 非零
    mach_timebase_info_data_t tb{};
    (void)::mach_timebase_info(&tb);
    kv(cat("EXP2 timebase_nonzero ", (tb.numer != 0 && tb.denom != 0) ? "PASS" : "FAIL"));
#endif
}

// ===== 实验三：间接成本——内核态切换后的缓存/流水线冷启动 =====
void exp3() {
    std::puts("\n[实验三] 间接成本：内核态切换后的缓存/流水线冷启动（固定工作集内存扫描）");
    std::puts("  对比「纯扫描」与「每次先做一次 syscall 再扫描」，两档工作集：32 KiB 与 4 MiB。\n");

    const std::size_t sizes[2] = {32u * 1024u, 4u * 1024u * 1024u};
    const std::uint64_t iters[2] = {2000, 60};
    const char* tags[2] = {"EXP3 WS=32KiB", "EXP3 WS=4MiB"};

    for (int w = 0; w < 2; ++w) {
        const std::size_t ws = sizes[w];
        const std::uint64_t it = iters[w];
        const char* tag = tags[w];

        std::vector<std::uint8_t> buf(ws);
        for (std::size_t i = 0; i < ws; ++i)
            buf[i] = static_cast<std::uint8_t>((i * 31u + 7u) & 0xFFu);
        const std::uint64_t expected = scan_sum(buf.data(), ws);

        // (a) 不做 syscall 的纯扫描
        const double scan_only = bench_ns(it, 1.0, [&](std::uint64_t) {
            return scan_sum(buf.data(), ws);
        });

        // (b) 每次先做一次真 syscall（fcntl），再扫描；用分号强制「先 syscall 后扫描」的顺序
        const double sys_then_scan = bench_ns(it, 1.0, [&](std::uint64_t) {
            const std::uint64_t r = static_cast<std::uint64_t>(::fcntl(g_nullfd, F_GETFD));
            const std::uint64_t s = scan_sum(buf.data(), ws);
            return r ^ s;
        });

        // 单独测一次 syscall 的直接成本，用于把「扰动」从额外开销里剥离
        const double sys_alone = bench_ns(it * 4, 1.0, [](std::uint64_t) {
            return static_cast<std::uint64_t>(::fcntl(g_nullfd, F_GETFD));
        });

        const double extra_total = sys_then_scan - scan_only;  // 加 syscall 后的每次额外开销
        const double perturbation = extra_total - sys_alone;   // 推测的缓存/流水线扰动

        kv1(tag, "scan_only", scan_only, "ns/op");
        kv1(tag, "sys_then_scan", sys_then_scan, "ns/op");
        kv1(tag, "extra_total", extra_total, "ns/op");
        kv1(tag, "syscall_alone", sys_alone, "ns/op");
        kv1(tag, "perturbation", perturbation, "ns/op");

        // 完整性检查：缓冲区未被改写，扫描校验和不变
        const std::uint64_t after = scan_sum(buf.data(), ws);
        kv(cat(tag, " scan_checksum ", (after == expected) ? "PASS" : "FAIL"));

        // 方向不稳定必须如实打印并解释，不得隐藏
        if (perturbation > 0.5) {
            std::puts("  判定：扰动为正，符合预期——陷入内核返回用户态后，缓存/流水线被扰动，扫描变慢。");
        } else {
            std::puts("  判定：方向不稳定 / 差异落在噪声内（如实说明，不得隐藏）：");
            std::puts("        本机 macOS 无 PMU、无硬绑核，P/E 核与频率波动放大方差；");
            std::puts("        单次 syscall 的间接成本很小，可能被扫描本身的缓存/预取效应淹没，");
            std::puts("        故不能据本实验对「间接成本」下定量结论，只验证测量方法与相对关系。");
        }
    }
    std::puts("  量级预期：工作集越大、越超缓存，间接成本越明显（预期/文献量级，非本机实测）。");
}

// ===== 实验四：批处理摊薄 + 平台能力探测 =====
void exp4() {
    std::puts("\n[实验四] 批处理摊薄 + 平台能力探测");

    // (a) 1 字节 write × N 次  vs  一次 writev 写 N 个 iovec
    constexpr int kN = 64;
    constexpr std::uint64_t kBatches = 2000;
    const std::uint64_t many_iters = kBatches * static_cast<std::uint64_t>(kN);

    std::vector<char> data(static_cast<std::size_t>(kN), 'x');
    std::vector<iovec> iov(static_cast<std::size_t>(kN));
    for (int i = 0; i < kN; ++i) {
        iov[static_cast<std::size_t>(i)].iov_base = &data[static_cast<std::size_t>(i)];
        iov[static_cast<std::size_t>(i)].iov_len = 1;
    }

    const double per_write = bench_ns(many_iters, 1.0, [&](std::uint64_t) {
        return static_cast<std::uint64_t>(::write(g_nullfd, &data[0], 1));
    });
    const double per_writev_item = bench_ns(kBatches, static_cast<double>(kN), [&](std::uint64_t) {
        return static_cast<std::uint64_t>(::writev(g_nullfd, iov.data(), kN));
    });

    kv1("EXP4", "write_1byte_per_item", per_write, "ns/op");
    kv1("EXP4", "writev_N_items_per_item", per_writev_item, "ns/op");
    kv_ratio("EXP4", "amortize_ratio", per_writev_item > 0 ? per_write / per_writev_item : 0.0);

    // 完整性检查：writev 与逐条 write 的字节数一致
    const long wrotev = ::writev(g_nullfd, iov.data(), kN);
    long wsum = 0;
    for (int i = 0; i < kN; ++i)
        wsum += (::write(g_nullfd, &data[0], 1) == 1) ? 1 : 0;
    kv(cat("EXP4 write_bytes ", (wrotev == kN && wsum == kN) ? "PASS" : "FAIL"));
    std::puts("  观察点：writev 把一次 syscall 的固定成本摊到 N 条上，ns/条 明显下降（预期/文献量级）。");

    // (b) 平台能力探测
    std::puts("\n  -- 平台探测 --");
#if defined(__linux__)
    const unsigned long ehdr = ::getauxval(AT_SYSINFO_EHDR);
    char b2[160];
    std::snprintf(b2, sizeof(b2), "EXP4 AT_SYSINFO_EHDR 0x%lx %s",
                  ehdr, ehdr ? "(vDSO present)" : "(absent)");
    kv(std::string(b2));
    std::FILE* f = std::fopen("/proc/self/maps", "r");
    if (f) {
        char ln[512];
        bool found = false;
        while (std::fgets(ln, sizeof(ln), f)) {
            if (std::strstr(ln, "vdso")) {
                ln[std::strcspn(ln, "\n")] = '\0';
                kv(cat("EXP4 maps ", ln));
                found = true;
            }
        }
        if (!found) kv(std::string("EXP4 maps vdso-line NOT FOUND"));
        std::fclose(f);
    } else {
        kv(std::string("EXP4 /proc/self/maps unavailable"));
    }
    std::puts("  Linux 分支本机 macOS 未编译、未验证。");
#else
    kv(std::string("EXP4 Linux vDSO / AT_SYSINFO_EHDR 本机不可用、未验证"));
    mach_timebase_info_data_t tb{};
    (void)::mach_timebase_info(&tb);
    kv(cat("EXP4 mach_timebase numer/denom ", tb.numer, "/", tb.denom));
    kv(cat("EXP4 sysconf(_SC_PAGESIZE) ", ::sysconf(_SC_PAGESIZE)));
    int arm64 = 0;
    std::size_t len = sizeof(arm64);
    if (::sysctlbyname("hw.optional.arm64", &arm64, &len, nullptr, 0) == 0)
        kv(cat("EXP4 sysctl hw.optional.arm64 ", arm64));
    else
        kv(std::string("EXP4 sysctl hw.optional.arm64 不可用"));
    std::puts("  macOS 等价机制：commpage + mach_absolute_time；clock_gettime 由 libSystem 走用户态快路径；");
    std::puts("  arm64 可直接内联 CNTVCT_EL0（用户态可读）。这些不是 Linux vDSO 本身，本机无法验证 vDSO。");
#endif
}

}  // namespace

int main() {
    g_start = Clock::now();
    std::puts("== 系统调用路径、用户态/内核态切换与 vDSO（example）==");
    std::puts("本机：Apple M2 Pro / macOS 26.5.1 (Darwin 25.5.0) / arm64 / Apple clang 17 / 12 核 / 16 KB 页 / 128 B 缓存行。");
    std::puts("约定：固定迭代 + warmup + 程序内 5 次中位数 + 18s 全局超时兜底；关键行结尾汇总重印。");

    g_nullfd = ::open("/dev/null", O_RDWR);
    if (g_nullfd < 0) std::puts("警告：/dev/null 打开失败，fcntl/write/writev 探针可能异常");
    if (::pipe(g_pipefd) != 0) std::puts("警告：pipe 创建失败，write+read 往返探针可能异常");

    exp1();
    exp2();
    exp3();
    exp4();

    std::puts("\n== 汇总（关键结果重印）==");
    for (const auto& l : g_summary) std::printf("%s\n", l.c_str());

    if (g_nullfd >= 0) ::close(g_nullfd);
    if (g_pipefd[0] >= 0) ::close(g_pipefd[0]);
    if (g_pipefd[1] >= 0) ::close(g_pipefd[1]);

    std::printf("\n全局超时兜底触发：%s\n", g_budget_hit ? "是" : "否（在 18s 内完成）");
    return 0;
}
