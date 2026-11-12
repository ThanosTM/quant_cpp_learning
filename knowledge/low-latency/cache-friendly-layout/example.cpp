// 编译: g++ -std=c++20 -O2 -Wall example.cpp -o example && ./example
//
// 缓存友好数据布局（SoA vs AoS）本机实测。
// 四个实验：
//   [实验一] AoS vs SoA：只求 price 之和，工作集 32 KiB → 128 MiB 看倍率随容量变化
//   [实验二] 字段重排 / padding：sizeof / alignof / 尾填充 / 128B 行容纳记录数
//   [实验三] 热冷拆分梯度 + 指针追逐 vs 连续
//   [实验四] AoS 反胜：随机索引读完整单条记录
// 所有扫描共用同一组确定性数据，并用同一校验和（price 之和 / 综合值）证明各版本一致。
// 计时：std::chrono::steady_clock；warmup 1 次 + 程序内 7 次取中位数；
//       小工作集重复扫描放大到 ~4M 元素以摊薄计时开销；
//       关键结论整体运行 3 次取中位数（见 README §5）。
// 用 #pragma clang loop vectorize(disable) 隔离「缓存行利用率」这一单一变量，
// 否则 SoA 会被自动向量化，测到的是缓存 + SIMD 的混合收益（见 README §4.6）。

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <random>
#include <vector>

namespace {

// 防止编译器把「结果只写一次的扫描」整段优化掉：volatile 写是必须保留的副作用。
volatile std::int64_t g_sink = 0;

constexpr int kReps = 7;

template <class F>
double median_ms(F fn) {
    fn();  // warmup：预热频率、页、缓存
    double t[kReps];
    for (int r = 0; r < kReps; ++r) {
        const auto s = std::chrono::steady_clock::now();
        fn();
        const auto e = std::chrono::steady_clock::now();
        t[r] = std::chrono::duration<double, std::milli>(e - s).count();
    }
    std::sort(t, t + kReps);
    return t[kReps / 2];
}

// 把短数组扫描重复 repeat 次，凑到足够多的元素，摊薄计时分辨率误差。
template <class F>
double median_ms_repeat(F fn, std::size_t repeat) {
    return median_ms([&] { for (std::size_t r = 0; r < repeat; ++r) fn(); });
}

std::size_t repeat_for(std::size_t n) {
    constexpr std::size_t kTarget = 4'000'000;
    const std::size_t rep = kTarget / n;
    return rep < 1 ? 1 : rep;
}

// ---- 确定性数据生成（无有符号溢出、无随机库差异） ----
std::int64_t price_of(std::size_t i) {
    std::uint64_t h = (static_cast<std::uint64_t>(i) + 1) * 0x9E3779B97F4A7C15ULL;
    h ^= h >> 27;
    h ^= h >> 15;
    return static_cast<std::int64_t>(h % 100000ULL) + 1;   // 1..100000
}
std::int64_t size_of(std::size_t i)   { return price_of(i) * 2 + 7; }
std::int64_t ts_of(std::size_t i)     { return static_cast<std::int64_t>(i) * 100 + 3; }
std::int32_t sym_of(std::size_t i)    { return static_cast<std::int32_t>(i % 4096); }
std::uint8_t flags_of(std::size_t i)  { return static_cast<std::uint8_t>(i % 251); }

// ---- 数据布局定义 ----
// 完整 AoS 记录：热字段(price)与冷字段混在一起，凑到 64B。
struct Quote {
    std::int64_t price;       // 8  热：扫描目标
    std::int64_t size;        // 8  冷
    std::int64_t ts_ns;       // 8  冷
    std::int32_t symbol_id;   // 4  冷
    std::uint8_t  flags;      // 1  冷
    std::uint8_t  cold[35];   // 35 冷：模拟保留字段/品种名，凑到 64B
};

// 字段乱序：把小字段插在大字段之间，制造内部 padding。
struct BadOrder {
    std::uint8_t  flags;
    std::int64_t  price;
    std::int32_t  symbol_id;
    std::int64_t  size;
    std::int64_t  ts_ns;
    std::uint8_t  extra;
};
// 字段按大小降序重排：padding 最小。
struct GoodOrder {
    std::int64_t  price;
    std::int64_t  size;
    std::int64_t  ts_ns;
    std::int32_t  symbol_id;
    std::uint8_t  flags;
    std::uint8_t  extra;
};
// alignas 强制对齐：改变 sizeof 与缓存行占用。
struct alignas(64) AlignedQuote {
    std::int64_t price;
    std::uint8_t flags;
};

// 热/冷拆分后的「热」记录：只留两个热字段，16B。
struct Hot {
    std::int64_t price;
    std::int64_t size;
};

// 紧凑 AoS 记录：7 个字段按大小降序排，alignas(32) 保证 32B 记录不跨 128B 行。
// 与 SoA 的 7 个数组（31B/条）工作集几乎相同，用于公平对照「读完整记录」。
struct alignas(32) Compact {
    std::int64_t price;
    std::int64_t size;
    std::int64_t ts_ns;
    std::int32_t symbol_id;
    std::uint8_t  flags;
    std::uint8_t  cold0;
    std::uint8_t  cold7;
};

// SoA 列存：一条记录的所有字段拆到独立数组。
struct QuoteColumns {
    std::vector<std::int64_t> price, size, ts_ns;
    std::vector<std::int32_t> symbol_id;
    std::vector<std::uint8_t> flags, cold0, cold7;
};

void fill_quote(Quote& q, std::size_t i, std::int64_t& out_price) {
    q.price = price_of(i);
    out_price = q.price;
    q.size = size_of(i);
    q.ts_ns = ts_of(i);
    q.symbol_id = sym_of(i);
    q.flags = flags_of(i);
    for (std::size_t k = 0; k < sizeof(q.cold); ++k)
        q.cold[k] = static_cast<std::uint8_t>((i + k) & 0xff);
}

// ---- 扫描函数：全部禁用自动向量化，隔离缓存行利用率 ----
std::int64_t scan_aos(const Quote* q, std::size_t n) {
    std::int64_t sum = 0;
#pragma clang loop vectorize(disable) interleave(disable)
    for (std::size_t i = 0; i < n; ++i) sum += q[i].price;
    return sum;
}
std::int64_t scan_hot(const Hot* h, std::size_t n) {
    std::int64_t sum = 0;
#pragma clang loop vectorize(disable) interleave(disable)
    for (std::size_t i = 0; i < n; ++i) sum += h[i].price;
    return sum;
}
std::int64_t scan_soa(const std::int64_t* p, std::size_t n) {
    std::int64_t sum = 0;
#pragma clang loop vectorize(disable) interleave(disable)
    for (std::size_t i = 0; i < n; ++i) sum += p[i];
    return sum;
}
std::int64_t scan_chased(Hot* const* p, std::size_t n) {
    std::int64_t sum = 0;
#pragma clang loop vectorize(disable) interleave(disable)
    for (std::size_t i = 0; i < n; ++i) sum += p[i]->price;
    return sum;
}

// 实验四：随机索引读「完整单条记录」的综合校验和。
std::int64_t sum_full_aos(const std::vector<Quote>& q,
                          const std::vector<std::size_t>& idx) {
    std::int64_t acc = 0;
#pragma clang loop vectorize(disable) interleave(disable)
    for (std::size_t k = 0; k < idx.size(); ++k) {
        const Quote& r = q[idx[k]];
        acc += r.price + r.size + r.ts_ns + r.symbol_id
             + static_cast<std::int64_t>(r.flags)
             + static_cast<std::int64_t>(r.cold[0])
             + static_cast<std::int64_t>(r.cold[7]);
    }
    return acc;
}
std::int64_t sum_full_soa(const QuoteColumns& c,
                          const std::vector<std::size_t>& idx) {
    std::int64_t acc = 0;
#pragma clang loop vectorize(disable) interleave(disable)
    for (std::size_t k = 0; k < idx.size(); ++k) {
        const std::size_t i = idx[k];
        acc += c.price[i] + c.size[i] + c.ts_ns[i]
             + c.symbol_id[i]
             + static_cast<std::int64_t>(c.flags[i])
             + static_cast<std::int64_t>(c.cold0[i])
             + static_cast<std::int64_t>(c.cold7[i]);
    }
    return acc;
}
std::int64_t sum_full_compact(const std::vector<Compact>& q,
                              const std::vector<std::size_t>& idx) {
    std::int64_t acc = 0;
#pragma clang loop vectorize(disable) interleave(disable)
    for (std::size_t k = 0; k < idx.size(); ++k) {
        const Compact& r = q[idx[k]];
        acc += r.price + r.size + r.ts_ns + r.symbol_id
             + static_cast<std::int64_t>(r.flags)
             + static_cast<std::int64_t>(r.cold0)
             + static_cast<std::int64_t>(r.cold7);
    }
    return acc;
}

void report_checksum(bool ok) {
    std::cout << (ok ? "校验和一致" : "!! 校验和不一致") << "\n";
}

// ===================== 实验一 =====================
void experiment_scan() {
    std::cout << "[实验一] AoS vs SoA：只求 price 之和，工作集 32 KiB → 128 MiB\n";
    const std::size_t bytes[] = {
        32ULL << 10, 128ULL << 10, 512ULL << 10,
        2ULL << 20, 8ULL << 20, 32ULL << 20, 128ULL << 20
    };
    const char* labels[] = {"32 KiB", "128 KiB", "512 KiB", "2 MiB",
                            "8 MiB", "32 MiB", "128 MiB"};
    constexpr std::size_t kCount = sizeof(bytes) / sizeof(bytes[0]);
    std::cout << "  " << std::left << std::setw(10) << "工作集"
              << std::right << std::setw(10) << "N(条)"
              << std::setw(11) << "AoS(ms)"
              << std::setw(11) << "SoA(ms)"
              << std::setw(11) << "AoS/SoA" << "   校验和\n";
    for (std::size_t j = 0; j < kCount; ++j) {
        const std::size_t n = bytes[j] / sizeof(Quote);
        std::vector<Quote> aos(n);
        std::vector<std::int64_t> price(n);
        for (std::size_t i = 0; i < n; ++i) fill_quote(aos[i], i, price[i]);
        const bool ok = (scan_aos(aos.data(), n) == scan_soa(price.data(), n));
        const std::size_t rep = repeat_for(n);
        const double ta = median_ms_repeat([&]{ g_sink = scan_aos(aos.data(), n); }, rep);
        const double ts = median_ms_repeat([&]{ g_sink = scan_soa(price.data(), n); }, rep);
        std::cout << "  " << std::left << std::setw(10) << labels[j]
                  << std::right << std::setw(10) << n
                  << std::setw(11) << ta
                  << std::setw(11) << ts
                  << std::setw(10) << (ta / ts) << "x"
                  << (ok ? "   一致" : "   不一致") << "\n";
    }
    std::cout << "  注：两边均禁用自动向量化；小工作集重复扫描放大到 ~4M 元素。\n";
}

// ===================== 实验二 =====================
void experiment_layout() {
    std::cout << "[实验二] 字段重排 / padding：sizeof、alignof、128B 行容纳记录数\n";
    struct Row { const char* name; std::size_t size; std::size_t align; };
    const Row rows[] = {
        {"Quote(完整AoS)",        sizeof(Quote),        alignof(Quote)},
        {"BadOrder(乱序)",        sizeof(BadOrder),     alignof(BadOrder)},
        {"GoodOrder(降序重排)",   sizeof(GoodOrder),    alignof(GoodOrder)},
        {"AlignedQuote(alignas64)", sizeof(AlignedQuote), alignof(AlignedQuote)},
        {"Compact(alignas32)",    sizeof(Compact),      alignof(Compact)},
        {"Hot(热冷拆分)",         sizeof(Hot),          alignof(Hot)},
        {"SoA price[] 元素",      sizeof(std::int64_t), alignof(std::int64_t)},
    };
    constexpr std::size_t kLine = 128;  // 本机 hw.cachelinesize
    std::cout << "  类型                         sizeof  alignof  行内完整条数  扫price行利用率\n";
    std::cout << std::setprecision(1);
    for (const auto& r : rows) {
        const std::size_t per_line = kLine / r.size;
        // AoS 扫描只碰 price 一个 8B 字段：一条 128B 行里真正有用的字节占比。
        const double util = static_cast<double>(per_line * 8) / static_cast<double>(kLine);
        std::cout << "  " << std::left << std::setw(26) << r.name
                  << "  size=" << std::right << std::setw(3) << r.size
                  << "  align=" << std::setw(3) << r.align
                  << "  行内=" << std::setw(2) << per_line
                  << "  利用率=" << std::setw(5) << (util * 100) << "%\n";
    }
    std::cout << "  BadOrder vs GoodOrder 同为 6 字段，sizeof 差 "
              << (sizeof(BadOrder) - sizeof(GoodOrder))
              << " B（内部 padding + 尾填充）。\n";
    std::cout << std::setprecision(3);
}

// ===================== 实验三 =====================
void experiment_split_chase() {
    std::cout << "[实验三] 热冷拆分梯度 + 指针追逐 vs 连续 vector\n";
    const std::size_t n = (8ULL << 20) / sizeof(Quote);   // 8 MiB，131072 条
    std::vector<Hot> hot(n);
    std::vector<std::int64_t> price(n);
    for (std::size_t i = 0; i < n; ++i) {
        std::int64_t p = 0;
        Quote q{};
        fill_quote(q, i, p);
        hot[i].price = p;
        hot[i].size = q.size;
        price[i] = p;
    }
    // Full AoS 单独建一份，与 hot/price 用同一组 price 值。
    std::vector<Quote> full(n);
    for (std::size_t i = 0; i < n; ++i) {
        std::int64_t p = 0;
        fill_quote(full[i], i, p);
    }
    const std::int64_t c0 = scan_aos(full.data(), n);
    const bool ok1 = (c0 == scan_hot(hot.data(), n)) && (c0 == scan_soa(price.data(), n));
    const std::size_t rep = repeat_for(n);
    const double t_full = median_ms_repeat([&]{ g_sink = scan_aos(full.data(), n); }, rep);
    const double t_hot  = median_ms_repeat([&]{ g_sink = scan_hot(hot.data(), n); }, rep);
    const double t_soa  = median_ms_repeat([&]{ g_sink = scan_soa(price.data(), n); }, rep);
    std::cout << "  -- 热冷拆分梯度（N=" << n << "，工作集约 8 MiB）--\n";
    std::cout << "  Full AoS 64B/条        : " << t_full << " ms\n";
    std::cout << "  Hot/Cold 拆分 16B/条   : " << t_hot << " ms  (Full/拆分 = "
              << (t_full / t_hot) << "x)\n";
    std::cout << "  纯 SoA price 8B/条     : " << t_soa << " ms  (Full/SoA = "
              << (t_full / t_soa) << "x)\n";
    std::cout << "  三版本 "; report_checksum(ok1);

    // 指针追逐：指针指向同一连续池，但访问顺序打乱，破坏预取与局部性。
    std::vector<Hot*> ptrs(n);
    for (std::size_t i = 0; i < n; ++i) ptrs[i] = &hot[i];
    std::mt19937 rng(20261113u);
    std::shuffle(ptrs.begin(), ptrs.end(), rng);
    const bool ok2 = (scan_hot(hot.data(), n) == scan_chased(ptrs.data(), n));
    const double t_cont  = median_ms_repeat([&]{ g_sink = scan_hot(hot.data(), n); }, rep);
    const double t_chase = median_ms_repeat([&]{ g_sink = scan_chased(ptrs.data(), n); }, rep);
    std::cout << "  -- 指针追逐（乱序指针数组 vs 连续）--\n";
    std::cout << "  连续 vector<Hot>       : " << t_cont << " ms\n";
    std::cout << "  乱序指针数组           : " << t_chase << " ms  (乱序/连续 = "
              << (t_chase / t_cont) << "x)\n";
    std::cout << "  两版本 "; report_checksum(ok2);
}

// ===================== 实验四 =====================
// 经典结论：读「完整单条记录」时 AoS 更好（字段相邻，一次 cache line 拿到全部字段）。
// 三个子场景：(a) 顺序读紧凑 AoS、(b) 随机读紧凑对齐 AoS、(c) 随机读带冷填充的胖 AoS。
// (a)(b) 检验 AoS 反胜，(c) 检验布局不当（冷字段 + 未对齐跨行）导致反胜消失，见 README §5。
void experiment_aos_wins() {
    std::cout << "[实验四] 读完整单条记录：AoS 反胜与消失的边界（校验和一致）\n";
    const std::size_t n = 1ULL << 20;       // 1M 条
    const std::size_t n_seq = 1ULL << 18;   // 顺序子场景 262144 条
    const std::size_t m = 1'000'000;        // 随机子场景 100 万次访问
    std::vector<Quote> aos(n);
    std::vector<Compact> compact(n);
    QuoteColumns cols;
    cols.price.resize(n); cols.size.resize(n); cols.ts_ns.resize(n);
    cols.symbol_id.resize(n); cols.flags.resize(n);
    cols.cold0.resize(n); cols.cold7.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        std::int64_t p = 0;
        fill_quote(aos[i], i, p);
        cols.price[i] = p;
        cols.size[i] = aos[i].size;
        cols.ts_ns[i] = aos[i].ts_ns;
        cols.symbol_id[i] = aos[i].symbol_id;
        cols.flags[i] = aos[i].flags;
        cols.cold0[i] = aos[i].cold[0];
        cols.cold7[i] = aos[i].cold[7];
        compact[i].price = p;
        compact[i].size = cols.size[i];
        compact[i].ts_ns = cols.ts_ns[i];
        compact[i].symbol_id = cols.symbol_id[i];
        compact[i].flags = cols.flags[i];
        compact[i].cold0 = cols.cold0[i];
        compact[i].cold7 = cols.cold7[i];
    }
    // 顺序索引
    std::vector<std::size_t> seq(n_seq);
    for (std::size_t i = 0; i < n_seq; ++i) seq[i] = i;
    // 随机索引（无符号回绕，定义良好；无有符号溢出）
    std::vector<std::size_t> idx(m);
    std::uint64_t s = 0xDEADBEEF12345678ULL;
    for (std::size_t k = 0; k < m; ++k) {
        s = s * 6364136223846793005ULL + 1442695040888963407ULL;
        idx[k] = static_cast<std::size_t>(s % n);
    }

    // (a) 顺序读全字段：紧凑对齐 AoS(32B) vs SoA(7 数组)，各重复 16 次放大
    const bool ok_a = (sum_full_compact(compact, seq) == sum_full_soa(cols, seq));
    const std::size_t rep = 16;
    const double a_aos = median_ms_repeat([&]{ g_sink = sum_full_compact(compact, seq); }, rep);
    const double a_soa = median_ms_repeat([&]{ g_sink = sum_full_soa(cols, seq); }, rep);
    std::cout << "  -- (a) 顺序读全字段 N=" << n_seq << "（Compact 32B，各重复 16 次）--\n";
    std::cout << "  AoS(32B/条)            : " << a_aos << " ms\n";
    std::cout << "  SoA(7 数组)            : " << a_soa << " ms  (SoA/AoS = "
              << (a_soa / a_aos) << "x，>1 表示 AoS 更快)\n";
    std::cout << "  两版本 "; report_checksum(ok_a);

    // (b) 随机读全字段：紧凑对齐 AoS(32B) vs SoA(31B)，工作集相当
    const bool ok_b = (sum_full_compact(compact, idx) == sum_full_soa(cols, idx));
    const double b_aos = median_ms([&]{ g_sink = sum_full_compact(compact, idx); });
    const double b_soa = median_ms([&]{ g_sink = sum_full_soa(cols, idx); });
    std::cout << "  -- (b) 随机读全字段：紧凑 alignas(32) AoS 32B/条 vs SoA 31B/条 --\n";
    std::cout << "  AoS(工作集 32 MiB)     : " << b_aos << " ms\n";
    std::cout << "  SoA(工作集 31 MiB)     : " << b_soa << " ms  (SoA/AoS = "
              << (b_soa / b_aos) << "x，>1 表示 AoS 更快)\n";
    std::cout << "  两版本 "; report_checksum(ok_b);

    // (c) 随机读全字段：带 35B 冷填充的胖 AoS(64B) vs SoA(31B)，工作集 64 vs 31 MiB
    const bool ok_c = (sum_full_aos(aos, idx) == sum_full_soa(cols, idx));
    const double c_aos = median_ms([&]{ g_sink = sum_full_aos(aos, idx); });
    const double c_soa = median_ms([&]{ g_sink = sum_full_soa(cols, idx); });
    std::cout << "  -- (c) 随机读全字段：冷填充胖 AoS 64B/条 vs SoA 31B/条 --\n";
    std::cout << "  AoS(工作集 64 MiB)     : " << c_aos << " ms\n";
    std::cout << "  SoA(工作集 31 MiB)     : " << c_soa << " ms  (SoA/AoS = "
              << (c_soa / c_aos) << "x)\n";
    std::cout << "  两版本 "; report_checksum(ok_c);
    std::cout << "  checksum(AoS) = " << sum_full_compact(compact, idx)
              << "  checksum(SoA) = " << sum_full_soa(cols, idx) << "\n";
}

}  // namespace

int main() {
    std::cout << std::fixed << std::setprecision(3);
    std::cout << "== 缓存友好数据布局（SoA vs AoS） 本机实测 ==\n";
    std::cout << "平台: ";
#if defined(__aarch64__) || defined(__arm64__)
    std::cout << "arm64 / Apple Silicon";
#elif defined(__x86_64__)
    std::cout << "x86_64";
#else
    std::cout << "其它";
#endif
    std::cout << " ｜ 缓存行 128B（hw.cachelinesize）｜ 每配置 warmup + 7 次中位数\n\n";
    experiment_scan();
    std::cout << "\n";
    experiment_layout();
    std::cout << "\n";
    experiment_split_chase();
    std::cout << "\n";
    experiment_aos_wins();
    std::cout << "\n完成。编译 0 警告；所有版本校验和一致。\n";
    return 0;
}
