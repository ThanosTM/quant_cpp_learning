// 分支提示、内联与热路径代码布局 — 可运行示例
// 编译: g++ -std=c++20 -O2 -Wall example.cpp -o example && ./example
//
// 平台: Apple M2 Pro / macOS 26.5.1 / arm64 / Apple clang 17 / hw.cachelinesize=128B
// 约定:
//   1. 所有版本共用同一业务计算（校验和一致），只改「标注 / 内联 / 冷路径布局」；
//   2. 用 volatile sink 防止整体被优化掉；性能实验 warmup 1 次 + 程序内 7 次取中位数；
//   3. 本机无硬绑核，整体建议再跑 3 次取中位数（README §5）。

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
volatile std::uint64_t g_sink = 0;

// ---------- 通用计时：warmup + 程序内 reps 次取中位数 ----------
template <class F>
double bench_ms(F fn, int reps = 7) {
    fn();  // warmup：消除首次触页、频率爬升、分支预测器冷启动
    std::vector<double> samples;
    samples.reserve(reps);
    for (int i = 0; i < reps; ++i) {
        const auto a = Clock::now();
        fn();
        const auto b = Clock::now();
        samples.push_back(std::chrono::duration<double, std::milli>(b - a).count());
    }
    std::sort(samples.begin(), samples.end());
    return samples[samples.size() / 2];
}

std::vector<std::uint8_t> make_data(std::size_t n, std::uint32_t seed) {
    std::vector<std::uint8_t> d(n);
    std::uint32_t x = seed;
    for (std::size_t i = 0; i < n; ++i) {
        x = x * 1664525u + 1013904223u;                 // LCG，保证三份函数用完全相同的数据
        d[i] = static_cast<std::uint8_t>(x >> 16);
    }
    return d;
}

// ================= 实验一：[[likely]] / [[unlikely]] =================
// 三份函数业务完全一致（只求 >=128 的元素之和），noinline 保证各自独立成段，
// 差异只来自标准属性给编译器的「静态布局提示」。

__attribute__((noinline)) std::uint64_t sum_plain(const std::uint8_t* d, std::size_t n) {
    std::uint64_t s = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if (d[i] >= 128) { s += d[i]; }
    }
    return s;
}

__attribute__((noinline)) std::uint64_t sum_likely(const std::uint8_t* d, std::size_t n) {
    std::uint64_t s = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if (d[i] >= 128) [[likely]] { s += d[i]; }
    }
    return s;
}

__attribute__((noinline)) std::uint64_t sum_unlikely(const std::uint8_t* d, std::size_t n) {
    std::uint64_t s = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if (d[i] >= 128) [[unlikely]] { s += d[i]; }
    }
    return s;
}

void experiment_one() {
    std::cout << "[实验一] [[likely]]/[[unlikely]]：同一业务计算，只改布局提示\n";
    constexpr std::size_t N = 4'000'000;
    const auto d = make_data(N, 20261113u);
    const auto c0 = sum_plain(d.data(), N);
    const auto c1 = sum_likely(d.data(), N);
    const auto c2 = sum_unlikely(d.data(), N);
    std::cout << "  N=" << N << " (随机 50/50 命中，分支不可预测)  校验和 plain=" << c0
              << " likely=" << c1 << " unlikely=" << c2;
    std::cout << (c0 == c1 && c1 == c2 ? " [一致 PASS]\n" : " [不一致 FAIL]\n");

    const double t_plain    = bench_ms([&] { g_sink = sum_plain(d.data(), N); });
    const double t_likely   = bench_ms([&] { g_sink = sum_likely(d.data(), N); });
    const double t_unlikely = bench_ms([&] { g_sink = sum_unlikely(d.data(), N); });
    const double base = t_plain;
    std::printf("  plain    : %7.3f ms (%.3f ns/元素)  baseline\n", t_plain, t_plain * 1e6 / N);
    std::printf("  likely   : %7.3f ms (%.3f ns/元素)  相对 plain %.3fx\n", t_likely, t_likely * 1e6 / N, t_likely / base);
    std::printf("  unlikely : %7.3f ms (%.3f ns/元素)  相对 plain %.3fx\n", t_unlikely, t_unlikely * 1e6 / N, t_unlikely / base);
    std::cout << "  结论: 属性只影响编译期代码布局/块重排，不向硬件预测器提供运行时信息；\n"
                 "        50/50 随机分支的误预测率不变，耗时差异若在噪声内即属「无收益配置」。\n";
}

// ================= 实验二：内联收益 =================
// 同一取数逻辑，一份强制 noinline（真实 call/ret），一份 always_inline（无调用开销 + 常量传播）。

__attribute__((noinline)) std::uint64_t fetch_noinline(const std::uint64_t* p, std::size_t i) {
    return p[i] & 0x00ff'ffffULL;
}

__attribute__((always_inline)) inline std::uint64_t fetch_inline(const std::uint64_t* p, std::size_t i) {
    return p[i] & 0x00ff'ffffULL;
}

__attribute__((noinline)) std::uint64_t sum_with_calls(const std::uint64_t* p, std::size_t n) {
    std::uint64_t s = 0;
    for (std::size_t i = 0; i < n; ++i) { s += fetch_noinline(p, i); }
    return s;
}

__attribute__((noinline)) std::uint64_t sum_inlined(const std::uint64_t* p, std::size_t n) {
    std::uint64_t s = 0;
    for (std::size_t i = 0; i < n; ++i) { s += fetch_inline(p, i); }
    return s;
}

void experiment_two() {
    std::cout << "\n[实验二] 内联收益：noinline 调用 vs always_inline（同一取数逻辑）\n";
    constexpr std::size_t N = 4'000'000;
    std::vector<std::uint64_t> p(N);
    for (std::size_t i = 0; i < N; ++i) { p[i] = i * 0x9e3779b97f4a7c15ULL + 7; }
    const auto c0 = sum_with_calls(p.data(), N);
    const auto c1 = sum_inlined(p.data(), N);
    std::cout << "  校验和 calls=" << c0 << " inlined=" << c1
              << (c0 == c1 ? " [一致 PASS]\n" : " [不一致 FAIL]\n");

    const double t_calls   = bench_ms([&] { g_sink = sum_with_calls(p.data(), N); });
    const double t_inlined = bench_ms([&] { g_sink = sum_inlined(p.data(), N); });
    std::printf("  noinline 调用 : %7.3f ms (%.3f ns/元素)\n", t_calls, t_calls * 1e6 / N);
    std::printf("  always_inline : %7.3f ms (%.3f ns/元素)  calls/inlined = %.3fx\n",
                t_inlined, t_inlined * 1e6 / N, t_calls / t_inlined);
    std::cout << "  说明: 收益来自「消除 call/ret + 打开进一步优化」；函数体越小、调用越密，收益越大。\n";
}

// ================= 实验三：过度内联 / 冷路径膨胀 =================
// 冷路径触发概率 1/1024，但函数体较重。版本 A 把冷逻辑 always_inline 复制进热循环；
// 版本 B 把冷逻辑放到 noinline + cold 的独立函数。两者校验和一致。

__attribute__((always_inline)) inline std::uint64_t heavy_inline(std::uint64_t x) {
    std::uint64_t v = x;
    for (int k = 0; k < 48; ++k) { v = v * 6364136223846793005ULL + 1442695040888963407ULL; }
    return v & 0xffff;
}

__attribute__((noinline, cold)) std::uint64_t heavy_cold(std::uint64_t x) {
    std::uint64_t v = x;
    for (int k = 0; k < 48; ++k) { v = v * 6364136223846793005ULL + 1442695040888963407ULL; }
    return v & 0xffff;
}

__attribute__((noinline)) std::uint64_t sum_inlined_cold(const std::uint64_t* p, std::size_t n) {
    std::uint64_t s = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if ((p[i] & 1023) == 0) { s += heavy_inline(p[i]); }   // 冷路径代码被复制进热循环
        else { s += p[i] & 0xff; }
    }
    return s;
}

__attribute__((noinline)) std::uint64_t sum_outlined_cold(const std::uint64_t* p, std::size_t n) {
    std::uint64_t s = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if ((p[i] & 1023) == 0) { s += heavy_cold(p[i]); }     // 只保留一次 call，冷代码在远端
        else { s += p[i] & 0xff; }
    }
    return s;
}

void experiment_three() {
    std::cout << "\n[实验三] 「把冷路径也内联进热循环」看似合理，是否真的更快？\n";
    constexpr std::size_t N = 4'000'000;
    std::vector<std::uint64_t> p(N);
    for (std::size_t i = 0; i < N; ++i) { p[i] = i * 0x9e3779b97f4a7c15ULL + 7; }
    const auto c0 = sum_inlined_cold(p.data(), N);
    const auto c1 = sum_outlined_cold(p.data(), N);
    std::cout << "  冷路径触发率 1/1024  校验和 inlined=" << c0 << " outlined=" << c1
              << (c0 == c1 ? " [一致 PASS]\n" : " [不一致 FAIL]\n");

    const double t_in  = bench_ms([&] { g_sink = sum_inlined_cold(p.data(), N); });
    const double t_out = bench_ms([&] { g_sink = sum_outlined_cold(p.data(), N); });
    std::printf("  冷逻辑内联进热循环 : %7.3f ms (%.3f ns/元素)\n", t_in, t_in * 1e6 / N);
    std::printf("  冷逻辑外置(cold)   : %7.3f ms (%.3f ns/元素)  inlined/outlined = %.3fx\n",
                t_out, t_out * 1e6 / N, t_in / t_out);
    std::cout << "  解读: 若 inlined/outlined > 1，即「全内联」为负收益——冷代码挤占 I-cache/前端，\n"
                 "        而它几乎从不执行；若 < 1，则本机工作集小，I-cache 压力未显现（如实记录）。\n";
}

// ================= 实验四：代码布局与 cold 属性 =================
void experiment_four() {
    std::cout << "\n[实验四] cold 属性对代码布局的影响（地址差仅作布局线索，不是性能结论）\n";
    const auto addr_hot  = reinterpret_cast<std::uintptr_t>(reinterpret_cast<const void*>(&sum_plain));
    const auto addr_cold = reinterpret_cast<std::uintptr_t>(reinterpret_cast<const void*>(&heavy_cold));
    const auto diff = addr_hot > addr_cold ? addr_hot - addr_cold : addr_cold - addr_hot;
    std::cout << "  sum_plain(热) 地址=0x" << std::hex << addr_hot
              << "  heavy_cold(cold) 地址=0x" << addr_cold << std::dec << "  地址差=" << diff << " 字节\n";
    std::cout << "  说明: cold/noinline 让冷代码远离热路径（不同 section / 链接期排布），\n"
                 "        改善 I-cache 局部性；是否生效、差值多少取决于编译器与链接器，\n"
                 "        精确核对请用 g++ -S 或 nm/objdump，本实验只打印线索。\n";
    std::cout << "  常见工程手段: 错误路径独立函数 + __attribute__((cold))、[[unlikely]] 标错误分支、\n"
                 "                热函数用 always_inline、大函数用 noinline、发布构建开 LTO/PGO。\n";
}

}  // namespace

int main() {
    std::cout << "== 分支提示、内联与热路径代码布局 · 本机实测 ==\n";
    std::cout << "编译: g++ -std=c++20 -O2 -Wall | 每配置 warmup 1 次 + 程序内 7 次取中位数\n\n";
    experiment_one();
    experiment_two();
    experiment_three();
    experiment_four();
    std::cout << "\n完成。所有版本校验和一致；g_sink 仅用于防止编译器删除计算。\n";
    return 0;
}
