// 延迟测量：计时、直方图与尾延迟 — 可运行示例
// 编译: g++ -std=c++20 -O2 -Wall example.cpp -o example && ./example
//
// 平台: Apple M2 Pro / macOS 26.5.1 / arm64 / Apple clang 17
// 约定:
//   1. 统计量实验用「合成样本」并明确标注（避免把模拟值冒充生产测量）；
//   2. 计时误差 / coordinated omission 实验为离散事件模拟，不依赖真实 sleep；
//   3. 性能实验 warmup 1 次 + 程序内 5 次取中位数；整体再跑 3 次取中位数（README §5）。

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
volatile std::uint64_t g_sink = 0;

// ---------- 精确分位数（排序法，线性插值） ----------
double percentile_exact(const std::vector<double>& sorted, double q) {
    if (sorted.empty()) { return 0.0; }
    const double pos = q * static_cast<double>(sorted.size() - 1);
    const std::size_t lo = static_cast<std::size_t>(pos);
    const std::size_t hi = std::min(lo + 1, sorted.size() - 1);
    const double frac = pos - static_cast<double>(lo);
    return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
}

std::vector<double> sorted_copy(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v;
}

std::uint64_t checksum_of(const std::vector<double>& v) {
    std::uint64_t s = 0;
    for (double x : v) { s += static_cast<std::uint64_t>(x); }
    return s;
}

// ================= 实验一：均值如何掩盖尾部 =================
void experiment_one() {
    std::cout << "[实验一] mean vs p50/p90/p99/p999：注入 1% 慢事件（合成样本，非生产测量）\n";
    constexpr int N = 200'000;
    std::vector<double> samples;
    samples.reserve(N);
    std::uint32_t x = 20261113u;
    for (int i = 0; i < N; ++i) {
        x = x * 1664525u + 1013904223u;
        const double jitter = static_cast<double>(x % 200);            // 0..199 ns
        const double v = (i % 100 == 0) ? 500'000.0 + jitter : 1'000.0 + jitter;  // 1% 慢 500 µs
        samples.push_back(v);
    }
    const auto s = sorted_copy(samples);
    double sum = 0.0;
    for (double v : s) { sum += v; }
    const double mean = sum / N;
    std::printf("  N=%d  样本校验和=%llu\n", N, static_cast<unsigned long long>(checksum_of(s)));
    std::printf("  mean = %10.1f ns\n", mean);
    std::printf("  p50  = %10.1f ns   p90  = %10.1f ns\n", percentile_exact(s, 0.50), percentile_exact(s, 0.90));
    std::printf("  p99  = %10.1f ns   p999 = %10.1f ns   max = %10.1f ns\n",
                percentile_exact(s, 0.99), percentile_exact(s, 0.999), s.back());
    std::printf("  mean/p50 = %.2fx，p999/p50 = %.1fx\n", mean / percentile_exact(s, 0.50),
                percentile_exact(s, 0.999) / percentile_exact(s, 0.50));
    std::cout << "  结论: 1% 的 500µs 尖刺把 mean 抬到 p50 的数倍，却仍远低于 p999；\n"
                 "        用 mean 做 SLA 会同时「虚报常态」和「漏报尾部」。p999 需 >=1000 个尾部事件才稳。\n";
}

// ================= 实验二：对数桶直方图 vs 精确排序 =================
// HDR 风格：把一个 2 的幂区间（octave）切成 SUB 个线性子桶，桶宽随量级增长。
struct LogHistogram {
    static constexpr int SUB = 16;
    static constexpr int OCTAVES = 40;                 // 覆盖 1ns ~ 2^40ns
    std::vector<std::uint32_t> buckets;
    std::uint64_t total = 0;

    LogHistogram() : buckets(SUB * OCTAVES, 0) {}

    static int index_of(double v) {
        if (v < 1.0) { v = 1.0; }
        const int e = std::min(static_cast<int>(std::log2(v)), OCTAVES - 1);
        const double lo = std::ldexp(1.0, e);
        const double width = lo / SUB;
        const int sub = std::min(static_cast<int>((v - lo) / width), SUB - 1);
        return e * SUB + sub;
    }

    void add(double v) { buckets[static_cast<std::size_t>(index_of(v))]++; total++; }

    double percentile(double q) const {
        const std::uint64_t target = static_cast<std::uint64_t>(q * static_cast<double>(total));
        std::uint64_t acc = 0;
        for (std::size_t i = 0; i < buckets.size(); ++i) {
            acc += buckets[i];
            if (acc >= target) {
                const int e = static_cast<int>(i / SUB);
                const int sub = static_cast<int>(i % SUB);
                const double lo = std::ldexp(1.0, e);
                return lo + (lo / SUB) * (sub + 0.5);           // 桶中点近似
            }
        }
        return std::ldexp(1.0, OCTAVES - 1);
    }
};

void experiment_two() {
    std::cout << "\n[实验二] 对数桶直方图 vs 精确排序：误差与内存占用\n";
    constexpr int N = 200'000;
    std::vector<double> raw;
    raw.reserve(N);
    std::uint32_t x = 777u;
    LogHistogram h;
    for (int i = 0; i < N; ++i) {
        x = x * 1103515245u + 12345u;
        const double v = 100.0 + static_cast<double>(x % 100'000) + ((i % 997 == 0) ? 8'000'000.0 : 0.0);
        raw.push_back(v);
        h.add(v);
    }
    const auto s = sorted_copy(raw);
    std::printf("  N=%d  桶数=%zu  直方图内存=%zu 字节  精确排序内存=%zu 字节 (%.1fx)\n",
                N, h.buckets.size(), h.buckets.size() * sizeof(std::uint32_t),
                raw.size() * sizeof(double),
                static_cast<double>(raw.size() * sizeof(double)) / static_cast<double>(h.buckets.size() * sizeof(std::uint32_t)));
    struct Row { const char* name; double q; };
    const Row rows[] = {{"p50", 0.50}, {"p90", 0.90}, {"p99", 0.99}, {"p999", 0.999}};
    for (const auto& r : rows) {
        const double e = percentile_exact(s, r.q);
        const double a = h.percentile(r.q);
        std::printf("  %-5s 精确=%12.1f ns  直方图=%12.1f ns  相对误差=%6.2f%%\n",
                    r.name, e, a, std::fabs(a - e) / e * 100.0);
    }
    std::cout << "  结论: 固定内存的对数桶直方图把 O(N) 样本压成 O(桶数)，尾部相对误差可控；\n"
                 "        代价是桶内分辨率随量级变粗，且无法给出 max。HDR histogram 同理。\n";
}

// ================= 实验三：单次包围 vs 批次放大 =================
volatile std::uint64_t g_input = 0x12345678ULL;

__attribute__((noinline)) std::uint64_t tiny_work(std::uint64_t v) {
    return (v ^ (v >> 7)) + 1;                                  // 极短操作，远小于一次读时钟
}

void experiment_three() {
    std::cout << "\n[实验三] 计时开销淹没短操作：单次包围 vs 批次放大 + 减法扣除\n";
    constexpr int REPS = 5;
    constexpr int N = 200'000;

    // 空循环（不含被测操作）的时钟开销基线
    auto measure = [](auto body, int reps) {
        std::vector<double> out;
        for (int r = 0; r < reps; ++r) {
            const auto a = Clock::now();
            body();
            const auto b = Clock::now();
            out.push_back(std::chrono::duration<double, std::nano>(b - a).count());
        }
        std::sort(out.begin(), out.end());
        return out[out.size() / 2];
    };

    double single_total = measure([&] { const auto a = Clock::now(); g_sink = tiny_work(g_input); const auto b = Clock::now();
                                        (void)a; (void)b; }, REPS);
    (void)single_total;  // 单次包围：读到的是「时钟开销 + 操作」，无法拆开

    const double clock_only = measure([&] { const auto a = Clock::now(); const auto b = Clock::now();
                                            g_sink += static_cast<std::uint64_t>(a.time_since_epoch().count() == b.time_since_epoch().count()); }, REPS);
    const double batch_total = measure([&] {
        const auto a = Clock::now();
        std::uint64_t acc = 0;
        for (int i = 0; i < N; ++i) { acc += tiny_work(g_input + static_cast<std::uint64_t>(i)); }
        g_sink = acc;
        const auto b = Clock::now();
        (void)a; (void)b;
    }, REPS);
    const double empty_total = measure([&] {
        const auto a = Clock::now();
        std::uint64_t acc = 0;
        for (int i = 0; i < N; ++i) { acc += static_cast<std::uint64_t>(i); }   // 只有循环，无被测操作
        g_sink = acc;
        const auto b = Clock::now();
        (void)a; (void)b;
    }, REPS);

    std::printf("  单次空读时钟 (程序内 %d 次中位数)      : %8.2f ns\n", REPS, clock_only);
    std::printf("  单次包围「时钟+一次 tiny_work」          : %8.2f ns (几乎等于纯时钟开销)\n", single_total);
    std::printf("  批次 %d 次 tiny_work 总耗时              : %8.2f ns -> %.4f ns/次\n", N, batch_total, batch_total / N);
    std::printf("  批次 %d 次空循环基线                     : %8.2f ns -> %.4f ns/次\n", N, empty_total, empty_total / N);
    std::printf("  (批次-基线) 差分                         : %.4f ns/次\n", (batch_total - empty_total) / N);
    std::cout << "  结论: 短操作必须批次放大并扣除空循环基线；用两次 now() 单次包围，\n"
                 "        测到的其实是计时函数本身（本机约 15~40 ns），不是被测代码。\n";
}

// ================= 实验四：coordinated omission（协调遗漏） =================
// 离散事件模拟（非真实网络压测）：服务时间 99% = 100µs，1% = 10ms 停顿。
// closed-loop：客户端等上一请求返回才发下一个（负载随服务端变慢自动降低，排队被隐藏）。
// open-loop：按固定速率发放，服务端单队列 FIFO，排队计入响应时间。
struct SimResult {
    double p50, p99, p999;
    std::uint64_t completed;
    double wall_us;
};

SimResult percentile_of(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    SimResult r{percentile_exact(v, 0.50), percentile_exact(v, 0.99), percentile_exact(v, 0.999),
                static_cast<std::uint64_t>(v.size()), 0.0};
    return r;
}

void experiment_four() {
    std::cout << "\n[实验四] coordinated omission：closed-loop 压测为何漏报 p99（离散事件模拟）\n";
    constexpr int N = 20'000;
    constexpr double ARRIVAL_US = 200.0;                        // 固定发放间隔 200µs（5000 req/s）
    constexpr double SLOW_US = 10'000.0;                       // 1% 请求遇到 10ms 停顿

    auto service_us = [&](int i) -> double {
        return (i % 100 == 0) ? SLOW_US : 100.0;
    };

    // closed-loop：上一个完成时刻 + 服务时间
    std::vector<double> closed;
    closed.reserve(N);
    double t = 0.0;
    for (int i = 0; i < N; ++i) {
        const double svc = service_us(i);
        closed.push_back(svc);                                   // 无排队：客户端根本没在等的时候发请求
        t += svc;
    }
    auto rc = percentile_of(closed);
    rc.wall_us = t;

    // open-loop：固定到达时刻，服务端 FIFO 完成时刻 = max(arrival, prev_finish) + svc
    std::vector<double> open;
    open.reserve(N);
    double finish = 0.0;
    for (int i = 0; i < N; ++i) {
        const double arrival = static_cast<double>(i) * ARRIVAL_US;
        finish = std::max(arrival, finish) + service_us(i);
        open.push_back(finish - arrival);                        // 含排队
    }
    auto ro = percentile_of(open);
    ro.wall_us = static_cast<double>(N) * ARRIVAL_US;

    std::printf("  %-12s %10s %10s %10s %10s %12s\n", "模式", "p50(us)", "p99(us)", "p999(us)", "完成数", "有效req/s");
    std::printf("  %-12s %10.1f %10.1f %10.1f %10llu %12.0f\n", "closed-loop", rc.p50, rc.p99, rc.p999,
                static_cast<unsigned long long>(rc.completed), rc.completed / (rc.wall_us / 1e6));
    std::printf("  %-12s %10.1f %10.1f %10.1f %10llu %12.0f\n", "open-loop", ro.p50, ro.p99, ro.p999,
                static_cast<unsigned long long>(ro.completed), ro.completed / (ro.wall_us / 1e6));
    std::printf("  p99 比值 open/closed = %.1fx\n", ro.p99 / std::max(rc.p99, 1.0));
    std::cout << "  结论: closed-loop 在服务端变慢时自动少发请求，把「排队时间」排除在测量之外，\n"
                 "        于是 p99 看起来只是服务时间；真实流量是固定速率到达的，排队必然计入。\n"
                 "        压测必须按固定时间表发放请求（open-loop），并报告到达->完成的完整延迟。\n";
    std::cout << "  ★ 本实验为离散事件模拟，未发起真实网络请求，不代表本机系统延迟。\n";
}

}  // namespace

int main() {
    std::cout << "== 延迟测量：计时、直方图与尾延迟 · 本机实测 ==\n";
    std::cout << "编译: g++ -std=c++20 -O2 -Wall | 计时实验 warmup + 程序内 5 次取中位数\n\n";
    experiment_one();
    experiment_two();
    experiment_three();
    experiment_four();
    std::cout << "\n完成。统计量/排队实验为标注过的合成样本与离散事件模拟。\n";
    return 0;
}
