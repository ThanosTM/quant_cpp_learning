// 内核抢占、PREEMPT_RT 与抖动源（C-state / 频率） — 定量抖动测量示例
// 编译: g++ -std=c++20 -O2 -Wall -o /tmp/os_rt example.cpp && /tmp/os_rt
//
// 设计约定（与仓库既有知识点 example 保持一致）：
//   1. 四个实验各自独立成函数，main 顺序执行；关键结果每行形如
//      "EXP1 nanosleep_p99 511.2 us"，结尾 SUMMARY 区再原样打印一次；
//   2. 每个配置 warmup + 程序内 5 轮取中位数；固定迭代、不死等，
//      用全局 deadline 做超时兜底，单次完整运行控制在 20 秒内；
//   3. 核心是「定量抖动」：统一用绝对时间表 target_k = start + k*period，
//      overshoot = 实际到达时刻 - target_k（微秒），报告 p50/p99/p999/max，
//      并用 CLOCK_THREAD_CPUTIME_ID 估算该等待方式投入的 CPU 占比；
//   4. 为同时满足「N=2000」「5 轮取中位数」「总时长 <= 20s」，实验一每个配置
//      拆成 5 轮 x 每轮 400 样本 = 累计 2000 样本，报告 5 轮分位数的中位数；
//   5. Linux-only 特性用 #if defined(__linux__) 条件编译占位；
//      本机 macOS 运行时明确打印「PREEMPT_RT / cyclictest / cpuidle sysfs /
//      SCHED_FIFO / RT throttling 本机不可用、未验证」；
//   6. 本轮只做「编译 + 一次 smoke test 通过」，README 不写具体实测数字；
//      正式基准由主代理串行跑 3 次后统一回填。

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include <pthread.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif
#if defined(__linux__)
#include <fstream>
#include <sched.h>
#include <sys/utsname.h>
#endif

namespace {

// ----------------------------------------------------------------------------
// 基础设施：单调时钟、线程 CPU 时间、全局超时兜底、结果汇总
// ----------------------------------------------------------------------------

std::atomic<int64_t> g_deadline_ns{0};      // 全局截止时间（单调时钟 ns）
std::vector<std::string> g_summary;         // 关键结果行，结尾重复打印一次

int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// 当前线程的 CPU 时间（用户态 + 内核态），用于估算「投入/浪费的 CPU 占比」。
// 探测确认 macOS 26.5.1 支持 CLOCK_THREAD_CPUTIME_ID；其它平台给出 clock() 回退。
int64_t thread_cpu_ns() {
#if defined(CLOCK_THREAD_CPUTIME_ID)
    timespec ts{};
    if (::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0) {
        return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
    }
    return 0;
#else
    return static_cast<int64_t>(static_cast<double>(std::clock()) * 1e9 / CLOCKS_PER_SEC);
#endif
}

bool expired() {
    return now_ns() > g_deadline_ns.load(std::memory_order_relaxed);
}

void emit_line(const std::string& line) {
    std::cout << line << "\n";
    g_summary.push_back(line);
}

// 形如 "EXP1 nanosleep_p99 511.2 us"
std::string fmt(const char* tag, const std::string& key, double val, const char* unit) {
    char buf[256];
    std::snprintf(buf, sizeof(buf), "%s %s %.1f %s", tag, key.c_str(), val, unit);
    return std::string(buf);
}

double quantile(std::vector<double> v, double q) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    double pos = q * static_cast<double>(v.size() - 1);
    std::size_t lo = static_cast<std::size_t>(std::floor(pos));
    std::size_t hi = std::min(lo + 1, v.size() - 1);
    double frac = pos - static_cast<double>(lo);
    return v[lo] * (1.0 - frac) + v[hi] * frac;
}

double median(std::vector<double> v) { return quantile(std::move(v), 0.5); }

// 实验四的能力探测同样遵循「warmup + 程序内 5 次取中位数」口径：
// 对每个确定性数值项重复读 5 次取中位数，避免单次读数偶然抖动。
template <class F>
long probe_median(F f) {
    (void)f();                                  // warmup，丢弃
    std::vector<double> v;
    for (int i = 0; i < 5 && !expired(); ++i) v.push_back(static_cast<double>(f()));
    return static_cast<long>(median(v));
}

// ----------------------------------------------------------------------------
// 等待方式 / 干扰源 枚举与噪声线程
// ----------------------------------------------------------------------------

enum class WaitMode { NanoSleep, SleepUntil, BusyWait };
enum class Interfere { None, BusyThread, MemBW, Signal, YieldHint };

Interfere g_itf = Interfere::None;           // 当前干预类型（主线程读）
std::atomic<bool> g_stop{false};             // 噪声线程停止标志
volatile uint64_t g_sink = 0;                // 防优化的全局汇点
volatile sig_atomic_t g_sig_hits = 0;        // 信号计数
pthread_t g_main_thread{};                   // 主线程 pthread id（信号注入用）

// 256 KiB 工作集（实验三固定计算），128B 缓存行友好对齐
constexpr std::size_t kBufElems = 256 * 1024 / sizeof(uint64_t);
alignas(128) uint64_t g_buf[kBufElems];
std::vector<uint64_t> g_big;                 // 实验二内存带宽压力的大数组

void on_signal(int) { g_sig_hits = g_sig_hits + 1; }

// (a) 一个持续忙等的噪声线程
void noise_busy() {
    volatile uint64_t x = 0;
    while (!g_stop.load(std::memory_order_relaxed) && !expired()) {
        x = x + 1;
    }
    g_sink = x;
}

// (b) 内存带宽压力：顺序反复扫大数组，步长 16 个 uint64_t = 128B（一个缓存行）
void noise_membw() {
    uint64_t s = 0;
    while (!g_stop.load(std::memory_order_relaxed) && !expired()) {
        for (std::size_t i = 0; i < g_big.size(); i += 16) s += g_big[i];
        g_sink = s;
    }
}

// (c) 周期性信号：对主线程发 SIGUSR1，handler 已在 main 安装
void noise_signal() {
    while (!g_stop.load(std::memory_order_relaxed) && !expired()) {
        ::pthread_kill(g_main_thread, SIGUSR1);
        timespec req{0, 200000L};           // 约 200 us 一次
        ::nanosleep(&req, nullptr);
    }
}

// 固定计算：256 KiB 数组多轮顺序扫描（实验三）。
// 注意：这只是「空闲后冷启动」的间接代理，测的是缓存/频率/调度的综合耗时，
// 不是、也不能说成 C-state 退出延迟。
uint64_t scan_256k() {
    uint64_t s = 0;
    for (int r = 0; r < 64; ++r) {
        for (std::size_t i = 0; i < kBufElems; ++i) s += g_buf[i];
    }
    g_sink = s;
    return s;
}

// ----------------------------------------------------------------------------
// 单轮周期采样：按绝对时间表等待，记录每次 overshoot 与本轮 CPU 占比
// ----------------------------------------------------------------------------

struct RawRound {
    std::vector<double> over_us;            // 每次采样的 overshoot（微秒）
    double cpu_pct = 0.0;                  // 本轮线程 CPU 时间 / wall
};

RawRound sample_round(WaitMode mode, int N, int period_us) {
    RawRound rr;
    rr.over_us.reserve(static_cast<std::size_t>(N));
    const int64_t period_ns = static_cast<int64_t>(period_us) * 1000LL;
    const int64_t start = now_ns();
    const int64_t cpu0 = thread_cpu_ns();
    int64_t spin_iters = 0;

    for (int k = 1; k <= N; ++k) {
        if (expired()) break;               // 全局超时兜底，不死等
        const int64_t target = start + static_cast<int64_t>(k) * period_ns;

        switch (mode) {
            case WaitMode::NanoSleep: {
                // (a) 相对 nanosleep：每次按「距目标时刻的剩余时间」睡，追同一绝对时间表
                int64_t rem = target - now_ns();
                if (rem > 0) {
                    timespec req{static_cast<time_t>(rem / 1000000000LL),
                                 static_cast<long>(rem % 1000000000LL)};
                    ::nanosleep(&req, nullptr);
                }
                break;
            }
            case WaitMode::SleepUntil: {
                // (b) 绝对时刻睡眠
                auto tp = std::chrono::steady_clock::time_point(
                    std::chrono::nanoseconds(target));
                std::this_thread::sleep_until(tp);
                break;
            }
            case WaitMode::BusyWait: {
                // (c) 自旋等目标时刻：不睡眠、不唤醒、不经调度器排队
                while (now_ns() < target) {
                    if (expired()) break;
                    // YieldHint 是「善意但通常负收益」的调优：自旋里周期性让出 CPU
                    if (g_itf == Interfere::YieldHint && (++spin_iters % 512 == 0)) {
                        std::this_thread::yield();
                    }
                }
                break;
            }
        }

        int64_t arrival = now_ns();
        rr.over_us.push_back(static_cast<double>(arrival - target) / 1000.0);
    }

    const int64_t wall = now_ns() - start;
    const int64_t cpu1 = thread_cpu_ns();
    rr.cpu_pct = wall > 0 ? 100.0 * static_cast<double>(cpu1 - cpu0) /
                                static_cast<double>(wall)
                          : 0.0;
    return rr;
}

struct Stat {
    double p50 = 0, p99 = 0, p999 = 0, max = 0, cpu = 0;
    std::vector<double> p99_per_round;      // 5 轮各自的 p99（用于方向反转统计）
};

// warmup + 程序内 5 轮取中位数；噪声线程在本函数内起停一次。
Stat measure(WaitMode mode, int N, int period_us, Interfere itf, int rounds = 5) {
    g_itf = itf;
    g_stop.store(false, std::memory_order_relaxed);

    std::thread noise;
    if (itf == Interfere::BusyThread)      noise = std::thread(noise_busy);
    else if (itf == Interfere::MemBW)      noise = std::thread(noise_membw);
    else if (itf == Interfere::Signal)     noise = std::thread(noise_signal);
    // Interfere::None / YieldHint 不额外起线程

    (void)sample_round(mode, std::min(N, 100), period_us);   // warmup，丢弃

    std::vector<double> p50s, p99s, p999s, maxs, cpus;
    for (int r = 0; r < rounds && !expired(); ++r) {
        RawRound rr = sample_round(mode, N, period_us);
        p50s.push_back(quantile(rr.over_us, 0.50));
        p99s.push_back(quantile(rr.over_us, 0.99));
        p999s.push_back(quantile(rr.over_us, 0.999));
        maxs.push_back(rr.over_us.empty() ? 0.0
                        : *std::max_element(rr.over_us.begin(), rr.over_us.end()));
        cpus.push_back(rr.cpu_pct);
    }

    g_stop.store(true, std::memory_order_relaxed);
    if (noise.joinable()) noise.join();

    Stat s;
    s.p50 = median(p50s);
    s.p99 = median(p99s);
    s.p999 = median(p999s);
    s.max = median(maxs);
    s.cpu = median(cpus);
    s.p99_per_round = p99s;
    return s;
}

void dump_stat(const char* tag, const std::string& name, const Stat& s) {
    emit_line(fmt(tag, name + "_p50",  s.p50,  "us"));
    emit_line(fmt(tag, name + "_p99",  s.p99,  "us"));
    emit_line(fmt(tag, name + "_p999", s.p999, "us"));
    emit_line(fmt(tag, name + "_max",  s.max,  "us"));
    emit_line(fmt(tag, name + "_cpu",  s.cpu,  "pct"));
}

// ----------------------------------------------------------------------------
// 实验一：周期性唤醒抖动基线 —— nanosleep / sleep_until / busy-wait
// ----------------------------------------------------------------------------

void experiment_one() {
    std::cout << "\n[实验一] 周期性唤醒抖动基线（周期 1 ms，每配置累计 2000 样本 = 5 轮 x 400）\n";
    std::cout << "  口径: 绝对时间表 target_k = start + k*1ms; overshoot = 实际到达 - target_k (us)\n";

    // 2000 个 1ms = 2s/配置；拆 5 轮 x 400 样本以同时满足「5 轮取中位数」与总时长预算
    Stat a = measure(WaitMode::NanoSleep,  400, 1000, Interfere::None);
    Stat b = measure(WaitMode::SleepUntil, 400, 1000, Interfere::None);
    Stat c = measure(WaitMode::BusyWait,   400, 1000, Interfere::None);

    dump_stat("EXP1", "nanosleep",   a);
    dump_stat("EXP1", "sleep_until", b);
    dump_stat("EXP1", "busy_wait",   c);

    std::cout << "  读法: nanosleep / sleep_until 走「睡眠->唤醒->调度」, overshoot 含定时器与调度抖动且省 CPU;\n";
    std::cout << "        busy_wait 自旋到目标时刻, 抖动最小但线程 CPU 占比接近 100%, 即用一整颗核换尾延迟;\n";
    std::cout << "        单次 nanosleep(1ms) overshoot 的机制已在 context-switch-affinity 讲过, 这里只作三方式对照, 不重复其结论。\n";
    std::cout << "  注: 每轮 N=400, p999 的尾部样本偏少, 仅作相对比较; 累计 2000 样本/配置但分位数按 5 轮中位数报告。\n";
}

// ----------------------------------------------------------------------------
// 实验二：干扰源注入（含方向反转 / 负收益配置，如实打印不剔除）
// ----------------------------------------------------------------------------

void experiment_two() {
    std::cout << "\n[实验二] 干扰源注入（基线 = busy_wait 自旋，周期 1 ms，每配置 5 轮 x 200 样本）\n";
    std::cout << "  叠加: (a) 持续忙等噪声线程  (b) 内存带宽压力  (c) 周期性信号  (d) 自旋中周期性 yield 的善意调优\n";

    Stat base = measure(WaitMode::BusyWait, 200, 1000, Interfere::None);
    emit_line(fmt("EXP2", "base_p99", base.p99, "us"));
    emit_line(fmt("EXP2", "base_max", base.max, "us"));

    struct Cfg { Interfere itf; const char* name; };
    const Cfg cfgs[] = {
        {Interfere::BusyThread, "noise_busy"},
        {Interfere::MemBW,      "membw"},
        {Interfere::Signal,     "signal"},
        {Interfere::YieldHint,  "yield_hint"},
    };

    double min_delta = 1e300;
    std::string unstable_name = "none";
    int flagged = 0;

    for (const auto& c : cfgs) {
        Stat s = measure(WaitMode::BusyWait, 200, 1000, c.itf);
        double delta = s.p99 - base.p99;
        if (std::fabs(delta) < 0.05) delta = 0.0;   // 归一量化噪声导致的 -0.0
        int reversed = 0;
        for (double v : s.p99_per_round) if (v < base.p99) ++reversed;

        emit_line(fmt("EXP2", std::string(c.name) + "_p99", s.p99, "us"));
        emit_line(fmt("EXP2", std::string(c.name) + "_max", s.max, "us"));
        emit_line(fmt("EXP2", std::string(c.name) + "_p99_delta", delta, "us"));
        emit_line("EXP2 " + std::string(c.name) + "_reversed_rounds " +
                  std::to_string(reversed) + "/5");

        if (delta < min_delta) { min_delta = delta; unstable_name = c.name; }
        if (delta <= 0.0 || reversed > 0) {
            ++flagged;
            std::cout << "  [负收益/方向不稳定] " << c.name
                      << ": p99 相对基线未变差, 或部分轮次方向反转; 如实保留, 不剔除不利结果\n";
        }
    }

    emit_line("EXP2 unstable_or_negative_config " + unstable_name);
    emit_line("EXP2 flagged_configs " + std::to_string(flagged));

    std::cout << "  [负收益配置] yield_hint: 自旋里周期性 yield() 本意「降低同核争抢」, 实际每次让出都引入\n";
    std::cout << "        一次调度/系统调用开销, 常使 p99/max 反而变差 —— 善意但负收益的调优, 必须如实记录。\n";
    std::cout << "  读法: 核数充足时, 单个忙等/带宽噪声线程未必打到关键路径(被调度到别的核), p99 可能几乎不变;\n";
    std::cout << "        只有真正打断关键路径的干扰(信号中断、自旋里的调度让出)才倾向稳定推高 p99。\n";
    std::cout << "  说明: 本机 P/E 异构核 + 频率波动 + 无硬绑核, 噪声线程可能把主线程挤到 E 核或触发升频,\n";
    std::cout << "        某些对照方向会反转（干扰配置反而更稳）。上面逐配置打印 delta 与反转轮数, 不省略不利结果。\n";
}

// ----------------------------------------------------------------------------
// 实验三：空闲 -> 冷启动代理（C-state / 频率的间接观测，绝非退出延迟）
// ----------------------------------------------------------------------------

void experiment_three() {
    std::cout << "\n[实验三] 空闲 -> 冷启动代理（间接观测, 不是 C-state 退出延迟）\n";
    std::cout << "  声明: 本机 macOS 无 cpuidle sysfs / 硬件频率计数器, 只能先空闲不同时长,\n";
    std::cout << "        再测一段固定计算(256 KiB 多轮扫描)的耗时, 作为 C-state/DVFS 的间接代理。\n";
    std::cout << "        不得把结果说成 C-state 退出延迟; 若趋势不稳定, 结论为「无收益/无法判定」。\n";

    const int idle_ms[] = {0, 1, 10, 100};
    std::vector<double> med(4, 0.0);

    for (int i = 0; i < 4; ++i) {
        std::vector<double> rounds;
        for (int r = 0; r < 5 && !expired(); ++r) {
            if (idle_ms[i] > 0) {
                timespec req{static_cast<time_t>(idle_ms[i] / 1000),
                             static_cast<long>(idle_ms[i] % 1000) * 1000000L};
                ::nanosleep(&req, nullptr);
            }
            int64_t t0 = now_ns();
            uint64_t s = scan_256k();
            int64_t t1 = now_ns();
            (void)s;
            rounds.push_back(static_cast<double>(t1 - t0) / 1000.0);
        }
        med[i] = median(rounds);
        emit_line(fmt("EXP3", std::string("cold_idle_") +
                      std::to_string(idle_ms[i]) + "ms_compute", med[i], "us"));
    }

    double rel = med[0] > 0.0 ? 100.0 * (med[3] - med[0]) / med[0] : 0.0;
    emit_line(fmt("EXP3", "idle100ms_vs_0ms_rel", rel, "pct"));
    if (rel > 5.0) {
        emit_line("EXP3 cold_trend OBSERVED_SLOWDOWN (间接代理, 非 C-state 退出延迟)");
        std::cout << "  注意: 即使观察到随空闲时长变慢, 也只是「冷启动综合耗时」的间接代理; 工作集 256 KiB\n";
        std::cout << "        常驻缓存, 无法区分 C-state 唤醒 / DVFS 降频 / 核迁移 / 后台噪声各自的贡献。\n";
        std::cout << "        本机无 cpuidle sysfs 与频率计数器, 严禁把该数字外推为 C-state 退出延迟。\n";
    } else {
        emit_line("EXP3 cold_trend UNSTABLE_NO_GAIN (无收益/无法判定, 不得外推为 C-state 退出延迟)");
        std::cout << "  解释: 未观察到随空闲时长单调变慢。工作集 256 KiB 常驻缓存, 且 P/E 核迁移、\n";
        std::cout << "        DVFS 频率波动、其它后台进程噪声共同主导, 本机无法读 C-state/频率计数器,\n";
        std::cout << "        故结论为「趋势不稳定 / 无收益 / 无法判定」, 仅记录现象不作机制断言。\n";
    }
}

// ----------------------------------------------------------------------------
// 实验四：平台能力探测 + Linux-only 条件编译占位
// ----------------------------------------------------------------------------

#if defined(__linux__)
std::string first_line(const char* path) {
    std::ifstream f(path);
    std::string line;
    if (f && std::getline(f, line)) return line;
    return std::string("<unavailable>");
}

void probe_linux() {
    emit_line(std::string("EXP4 linux sched_rt_runtime_us ") +
              first_line("/proc/sys/kernel/sched_rt_runtime_us"));
    emit_line(std::string("EXP4 linux scaling_governor ") +
              first_line("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor"));

    for (int i = 0; i < 10; ++i) {
        std::string base = "/sys/devices/system/cpu/cpu0/cpuidle/state" +
                           std::to_string(i) + "/";
        std::string name = first_line((base + "name").c_str());
        if (name == "<unavailable>") break;
        emit_line("EXP4 linux cpuidle_state" + std::to_string(i) + "_name " + name);
        emit_line("EXP4 linux cpuidle_state" + std::to_string(i) +
                  "_latency_us " + first_line((base + "latency").c_str()));
    }

    utsname u{};
    if (::uname(&u) == 0) {
        std::ifstream f(std::string("/boot/config-") + u.release);
        std::string line;
        while (std::getline(f, line)) {
            if (line.rfind("CONFIG_PREEMPT", 0) == 0) {
                emit_line("EXP4 linux preempt_config " + line);
            }
        }
    }

    // SCHED_FIFO 设置探测：打印当前策略与优先级范围，尝试设置后立即恢复原策略。
    int old_policy = ::sched_getscheduler(0);
    sched_param old_param{};
    (void)::sched_getparam(0, &old_param);
    int fifo_max = ::sched_get_priority_max(SCHED_FIFO);
    emit_line(std::string("EXP4 linux SCHED_FIFO_prio_max ") +
              std::to_string(fifo_max) + " current_policy " +
              std::to_string(old_policy));
    sched_param sp{};
    sp.sched_priority = 1;
    int rc = ::sched_setscheduler(0, SCHED_FIFO, &sp);
    emit_line(std::string("EXP4 linux sched_setscheduler_SCHED_FIFO_rc ") +
              std::to_string(rc));
    if (rc == 0) {
        (void)::sched_setscheduler(0, old_policy, &old_param);   // 立即恢复
        emit_line("EXP4 linux sched_restored 1");
    }
}
#endif

void experiment_four() {
    std::cout << "\n[实验四] 平台能力探测 + Linux 占位\n";
    std::cout << "  能力探测为确定性读取; 数值项同样遵循 warmup + 程序内 5 次取中位数口径。\n";

    long pagesize = probe_median([]() -> long { return ::sysconf(_SC_PAGESIZE); });
    emit_line("EXP4 pagesize " + std::to_string(pagesize) + " bytes");

    long nivcsw = probe_median([]() -> long {
        rusage ru{};
        (void)::getrusage(RUSAGE_SELF, &ru);
        return static_cast<long>(ru.ru_nivcsw);
    });
    long nvcsw = probe_median([]() -> long {
        rusage ru{};
        (void)::getrusage(RUSAGE_SELF, &ru);
        return static_cast<long>(ru.ru_nvcsw);
    });
    emit_line("EXP4 ru_nivcsw " + std::to_string(nivcsw));
    emit_line("EXP4 ru_nvcsw " + std::to_string(nvcsw));

#if defined(__APPLE__)
    long ncpu = probe_median([]() -> long {
        int v = 0;
        std::size_t len = sizeof(v);
        return ::sysctlbyname("hw.ncpu", &v, &len, nullptr, 0) == 0 ? v : -1;
    });
    if (ncpu >= 0) emit_line("EXP4 hw_ncpu " + std::to_string(ncpu));
    long arm64 = probe_median([]() -> long {
        int v = 0;
        std::size_t len = sizeof(v);
        return ::sysctlbyname("hw.optional.arm64", &v, &len, nullptr, 0) == 0 ? v : -1;
    });
    if (arm64 >= 0) emit_line("EXP4 hw_optional_arm64 " + std::to_string(arm64));
    else emit_line("EXP4 hw_optional_arm64 <unavailable>");
    emit_line("EXP4 platform_note PREEMPT_RT/cyclictest/cpuidle_sysfs/SCHED_FIFO/RT_throttling unavailable_on_macOS_NOT_verified");
    emit_line("EXP4 macos_realtime_note THREAD_TIME_CONSTRAINT_POLICY is_hint_only_NOT_verified");
    std::cout << "  本机 macOS: PREEMPT_RT / cyclictest / cpuidle sysfs / SCHED_FIFO / RT throttling\n";
    std::cout << "        均不可用、未验证; 实时策略 THREAD_TIME_CONSTRAINT_POLICY 仅为调度提示, 无硬实时语义。\n";
#elif defined(__linux__)
    probe_linux();
#else
    emit_line("EXP4 platform_note unrecognized_platform");
#endif
}

}  // namespace

int main() {
    // 全局超时兜底：18 秒，留余量给 20 秒上限
    g_deadline_ns.store(now_ns() + 18000000000LL, std::memory_order_relaxed);

    std::signal(SIGUSR1, on_signal);        // 先装 handler，避免 SIGUSR1 默认终止进程
    g_main_thread = ::pthread_self();
    for (std::size_t i = 0; i < kBufElems; ++i) {
        g_buf[i] = 0x9e3779b97f4a7c15ULL ^ i;
    }
    g_big.assign(2 * 1024 * 1024, 0x9e3779b97f4a7c15ULL);   // 16 MiB，实验二带宽压力

    std::cout << "== 内核抢占、PREEMPT_RT 与抖动源: 定量抖动测量 ==\n";
    std::cout << "环境: Apple M2 Pro / macOS 26.5.1 (Darwin 25.5.0) / arm64 / Apple clang 17 / P-E 12 核\n";
    std::cout << "口径: warmup + 程序内 5 轮取中位数; 固定迭代、不死等、全局 18s 超时兜底; 单次运行 <= 20s\n";

    experiment_one();
    experiment_two();
    experiment_three();
    experiment_four();

    std::cout << "\n=== SUMMARY (repeat of key result lines) ===\n";
    for (const auto& l : g_summary) std::cout << l << "\n";
    std::cout << "GUARD expired " << (expired() ? 1 : 0) << "\n";
    return 0;
}
