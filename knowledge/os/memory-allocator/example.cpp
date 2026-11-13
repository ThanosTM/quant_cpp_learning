// 内存分配器：malloc 底层与 glibc / tcmalloc / jemalloc — 可运行示例
// 编译: g++ -std=c++20 -O2 -Wall -o /tmp/os_malloc example.cpp && /tmp/os_malloc
//
// 平台说明：本机 macOS 使用 libmalloc（malloc_zone），没有 glibc 的
// malloc_usable_size / mallopt(M_MMAP_THRESHOLD) / M_ARENA_MAX / malloc_trim，
// 也没有 /proc、无硬绑核、无 perf/PMU、统一内存无 NUMA。Linux-only 特性用
// #if defined(__linux__) 条件编译占位，运行时明确打印「本机 macOS 不可用、未验证」。
//
// 方差控制：性能实验（二/三/四）均 warmup 1 轮 + 程序内 5 次取中位数；
// 实验一是确定性元数据探测，对 usable 读数做 5 次取中位数以消除偶然性。
// 全部固定迭代、不死等，并设 18s 全局超时兜底；单次完整运行 <= 20 秒。

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include <sys/resource.h>   // getrusage（macOS / Linux 均有）
#include <unistd.h>         // sysconf

#if defined(__APPLE__)
#include <malloc/malloc.h>  // malloc_size / malloc_zone_from_ptr
#endif
#if defined(__linux__)
#include <malloc.h>         // malloc_usable_size / mallopt / M_MMAP_THRESHOLD
#endif

namespace {

// ---------------------------------------------------------------------------
// 平台适配层：usable_size / zone_name / 平台名
// ---------------------------------------------------------------------------
std::size_t usable_size(void* p) {
#if defined(__APPLE__)
    return malloc_size(p);                 // macOS libmalloc
#elif defined(__linux__)
    return malloc_usable_size(p);          // glibc
#else
    (void)p;
    return 0;
#endif
}

const char* zone_name(void* p) {
#if defined(__APPLE__)
    malloc_zone_t* z = malloc_zone_from_ptr(p);
    if (!z) return "(no zone)";
    return "libmalloc zone (nano/magazine)";
#elif defined(__linux__)
    (void)p;
    return "glibc ptmalloc (Linux)";
#else
    (void)p;
    return "(unknown)";
#endif
}

const char* platform_str() {
#if defined(__APPLE__)
    return "macOS / Apple Silicon / libmalloc (malloc_zone)";
#elif defined(__linux__)
    return "Linux / glibc ptmalloc";
#else
    return "other";
#endif
}

long minor_faults() {
    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
    return static_cast<long>(ru.ru_minflt);
}

// ---------------------------------------------------------------------------
// 计时 / 超时 / 中位数
// ---------------------------------------------------------------------------
using Clock = std::chrono::steady_clock;
Clock::time_point g_t0;

bool time_up() {
    return std::chrono::duration<double>(Clock::now() - g_t0).count() > 18.0;
}

double ns_between(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double, std::nano>(b - a).count();
}

double median(std::vector<double> v) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

// ---------------------------------------------------------------------------
// 关键结果行：实时打印一次 + 结尾汇总再打印一次（供基准回填识别格式）
// ---------------------------------------------------------------------------
std::vector<std::string> g_key;

void emit(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    std::cout << buf << "\n";
    g_key.emplace_back(buf);
}

volatile uint64_t g_sink = 0;      // 防止编译器把触页写入优化掉
void* volatile g_escape = nullptr; // 让分配指针逃逸，阻止 malloc/free 对被优化消除
std::size_t g_page = 4096;         // 运行时由 sysconf 覆盖

// ---------------------------------------------------------------------------
// 业务数据：实验四所有路径都处理同一种订单对象，checksum 必须一致
// ---------------------------------------------------------------------------
struct Order {
    uint64_t id;
    uint64_t price;
    int32_t  qty;
    int32_t  side;
    uint64_t ts;
};

inline Order make_order(int i) {
    Order o;
    o.id    = static_cast<uint64_t>(i) + 1;
    o.price = 100000ULL + static_cast<uint64_t>(i) * 7ULL;
    o.qty   = static_cast<int32_t>((i % 100) + 1);
    o.side  = (i & 1) ? 1 : -1;
    o.ts    = 1700000000ULL + static_cast<uint64_t>(i);
    return o;
}

inline uint64_t mix(const Order& o, uint64_t acc) {
    return acc + o.id * 1315423911ULL + o.price
           + static_cast<uint64_t>(o.qty)
           + static_cast<uint64_t>(o.side) + o.ts;
}

// ---------------------------------------------------------------------------
// 实验一：size class / 内部碎片（requested / usable / 对齐）
// ---------------------------------------------------------------------------
void exp1() {
    std::cout << "\n=== 实验一：size class / 内部碎片（requested vs usable） ===\n";
    const std::size_t sizes[] = {1, 8, 16, 24, 32, 48, 64, 96, 128,
                                 256, 512, 1024, 4096, 1024u * 1024u};
    for (std::size_t req : sizes) {
        std::vector<double> usable_v;
        std::size_t addr_mod = 0;
        const char* zname = "(unknown)";
        for (int r = 0; r < 6 && !time_up(); ++r) {
            void* p = std::malloc(req);
            if (!p) continue;
            std::size_t usable = usable_size(p);
            addr_mod = static_cast<std::size_t>(
                reinterpret_cast<uintptr_t>(p) % 16u);
            zname = zone_name(p);
            std::free(p);
            if (r == 0) continue;   // warmup
            usable_v.push_back(static_cast<double>(usable));
        }
        std::size_t usable = usable_v.empty()
            ? 0 : static_cast<std::size_t>(median(usable_v));
        long long frag = static_cast<long long>(usable)
                       - static_cast<long long>(req);
        emit("EXP1 req=%zu usable=%zu internal_frag=%lld addr_mod16=%zu zone=%s",
             req, usable, frag, addr_mod, zname);
    }
    std::cout << "平台差异：macOS libmalloc 的 nano / magazine zone 对小对象按固定粒度取整，"
                 "与 glibc ptmalloc 的 size class / tcache 不同；本表是本机 libmalloc 行为，"
                 "不代表 glibc。usable 来自 malloc_size()（Linux 为 malloc_usable_size）。\n";
}

// ---------------------------------------------------------------------------
// 实验二：小块 vs 大块 / 阈值行为（首次逐页写入 + minor fault 增量）
// ---------------------------------------------------------------------------
void exp2() {
    std::cout << "\n=== 实验二：小块 vs 大块 / 阈值行为（首次逐页写入） ===\n";
    const std::size_t sizes[] = {1u << 10, 128u << 10, 1u << 20, 8u << 20};
    const char* names[] = {"1KiB", "128KiB", "1MiB", "8MiB"};
    for (int s = 0; s < 4; ++s) {
        std::vector<double> touch_ns;
        std::vector<double> mf_v;
        std::vector<void*> blocks;             // 本轮先不释放，保证每轮拿到新内存
        blocks.reserve(6);
        for (int r = 0; r < 6 && !time_up(); ++r) {
            void* p = std::malloc(sizes[s]);
            if (!p) continue;
            long mf0 = minor_faults();
            auto a = Clock::now();
            volatile unsigned char* b = static_cast<volatile unsigned char*>(p);
            for (std::size_t off = 0; off < sizes[s]; off += g_page) b[off] = 1;
            auto c = Clock::now();
            long mf1 = minor_faults();
            g_sink = b[0];
            blocks.push_back(p);               // 立即 free 会被分配器复用，测不到首次触页
            if (r == 0) continue;             // warmup
            touch_ns.push_back(ns_between(a, c));
            mf_v.push_back(static_cast<double>(mf1 - mf0));
        }
        for (void* p : blocks) std::free(p);  // 统一释放
        emit("EXP2 size=%s minflt_delta=%.0f touch=%.0f ns (median/5, page=%zu B)",
             names[s], median(mf_v), median(touch_ns), g_page);
    }

#if defined(__linux__)
    // Linux-only 占位：调整 mmap 阈值 + 读取 /proc/self/maps。本机 macOS 不运行此分支。
    mallopt(M_MMAP_THRESHOLD, 256 * 1024);
    FILE* f = std::fopen("/proc/self/maps", "r");
    int lines = 0;
    char line[256];
    if (f) {
        while (std::fgets(line, sizeof(line), f)) ++lines;
        std::fclose(f);
    }
    emit("EXP2 linux mallopt(M_MMAP_THRESHOLD)=262144 /proc/self/maps_lines=%d (Linux)",
         lines);
#else
    emit("EXP2 linux_feature=mallopt(M_MMAP_THRESHOLD)/proc/self/maps 本机 macOS 不可用、未验证");
#endif
    std::cout << "观察点：大块在本机 libmalloc 下通常走独立映射，首次逐页写入触发 minor fault；"
                 "glibc 的 128 KiB mmap 阈值与动态阈值调整（M_MMAP_THRESHOLD）"
                 "无法在本机复现，条件编译占位。\n";
}

// ---------------------------------------------------------------------------
// 实验三：多线程竞争（1/2/4/8 线程小对象 malloc/free 的伸缩曲线）
// ---------------------------------------------------------------------------
struct alignas(128) PerThread {   // 每个线程独占缓存行，避免共享计数器伪共享
    uint64_t count    = 0;
    uint64_t checksum = 0;
};

void worker(PerThread* s, int iters, int tid) {
    for (int i = 0; i < iters; ++i) {
        void* p = std::malloc(32);
        if (!p) return;
        // volatile 写让这块分配真实发生，编译器不能把 malloc/free 对消除
        *static_cast<volatile uint64_t*>(p) =
            static_cast<uint64_t>(i) + s->count
            + static_cast<uint64_t>(tid) * 1000003ULL;
        s->checksum += *static_cast<const uint64_t*>(p) ^ s->count;
        s->count++;
        std::free(p);
    }
}

void exp3() {
    std::cout << "\n=== 实验三：多线程竞争（1/2/4/8 线程，每线程 200k 次小对象 malloc/free） ===\n";
    const int kIter = 200000;
    const int nt_list[] = {1, 2, 4, 8};
    double base = 0.0;
    for (int nt : nt_list) {
        std::vector<double> nsop_v;
        std::vector<double> total_v;
        uint64_t cs = 0;
        for (int r = 0; r < 6 && !time_up(); ++r) {
            std::vector<PerThread> slots(static_cast<std::size_t>(nt));
            std::vector<std::thread> th;
            th.reserve(static_cast<std::size_t>(nt));
            auto a = Clock::now();
            for (int k = 0; k < nt; ++k)
                th.emplace_back(worker, &slots[static_cast<std::size_t>(k)], kIter, k);
            for (auto& t : th) t.join();
            auto b = Clock::now();
            if (r == 0) continue;   // warmup
            double total = ns_between(a, b);
            // ns/op = 墙钟总耗时 / 单线程迭代数：多线程理想并行时该值应持平，
            // 若随线程数上升即代表 zone/arena 锁竞争、调度与 cache 失效的额外开销。
            nsop_v.push_back(total / static_cast<double>(kIter));
            total_v.push_back(total);
            uint64_t acc = 0;
            for (auto& s : slots) acc += s.checksum;
            cs = acc;
        }
        double nsop = median(nsop_v);
        double total_ms = median(total_v) / 1e6;
        if (nt == 1) base = nsop;
        double rel = base > 0.0 ? nsop / base : 0.0;
        emit("EXP3 threads=%d %.1f ns/op  total=%.1f ms  rel_to_1=%.2f  checksum=%llu",
             nt, nsop, total_ms, rel, static_cast<unsigned long long>(cs));
    }
    std::cout << "说明：计数器按 alignas(128) 独占缓存行，避免伪共享；ns/op = 墙钟总耗时 / "
                 "单线程迭代数（不除线程数），rel_to_1 为其相对单线程的伸缩，上升即代表 "
                 "zone/arena 锁竞争、调度与 cache 失效的开销。本实验不跨线程释放"
                 "（不做 remote free），故不等价于真实跨线程归还。\n";
}

// ---------------------------------------------------------------------------
// 实验四：对照 + 负收益配置（四种路径处理同样业务数据，checksum 必须一致）
// ---------------------------------------------------------------------------
class OrderPool {
    static constexpr int kCap = 32;
    alignas(Order) unsigned char storage_[sizeof(Order) * kCap];
    std::size_t free_idx_[kCap];
    int top_ = kCap;
public:
    OrderPool() {
        for (int i = 0; i < kCap; ++i)
            free_idx_[i] = static_cast<std::size_t>(i);
    }
    Order* get() {
        if (top_ == 0) return nullptr;
        std::size_t idx = free_idx_[--top_];
        return reinterpret_cast<Order*>(storage_ + idx * sizeof(Order));
    }
    void put(Order* p) {
        std::size_t idx = static_cast<std::size_t>(
            reinterpret_cast<unsigned char*>(p) - storage_) / sizeof(Order);
        free_idx_[top_++] = idx;
    }
};

// 注意：C++ 允许编译器把「malloc + 立即 free 且指针不逃逸」这一对消除，
// 那样测到的是空循环而非分配器开销。下面每轮把指针写进 volatile 全局 g_escape，
// 强制分配真实发生；free 也从该 volatile 读回值执行，保证配对开销不被优化掉。
uint64_t run_malloc(int iters) {
    uint64_t acc = 0;
    for (int i = 0; i < iters; ++i) {
        void* p = std::malloc(sizeof(Order));
        if (!p) return acc;
        g_escape = p;
        Order* o = new (p) Order(make_order(i));
        acc = mix(*o, acc);
        o->~Order();
        std::free(g_escape);
    }
    return acc;
}

uint64_t run_pool(int iters) {
    OrderPool pool;
    uint64_t acc = 0;
    for (int i = 0; i < iters; ++i) {
        Order* o = new (pool.get()) Order(make_order(i));
        g_escape = o;                       // 每轮 volatile 写，阻止循环被优化成闭式
        acc = mix(*o, acc);
        o->~Order();
        pool.put(o);
    }
    return acc;
}

uint64_t run_posix(int iters) {
    uint64_t acc = 0;
    for (int i = 0; i < iters; ++i) {
        void* p = nullptr;
        if (posix_memalign(&p, 128, sizeof(Order)) != 0) return acc;
        g_escape = p;
        Order* o = new (p) Order(make_order(i));
        acc = mix(*o, acc);
        o->~Order();
        std::free(g_escape);
    }
    return acc;
}

uint64_t run_memset(int iters) {
    uint64_t acc = 0;
    for (int i = 0; i < iters; ++i) {
        void* p = std::malloc(sizeof(Order));
        if (!p) return acc;
        g_escape = p;
        std::memset(p, 0, sizeof(Order));   // 防御性清零，非必需
        Order* o = new (p) Order(make_order(i));
        acc = mix(*o, acc);
        o->~Order();
        std::free(g_escape);
    }
    return acc;
}

void exp4() {
    std::cout << "\n=== 实验四：对照与负收益配置（checksum 必须一致） ===\n";
    const int kIter = 200000;
    using Fn = uint64_t (*)(int);
    struct Case { const char* name; Fn fn; };
    Case cases[] = {
        {"malloc_free",   run_malloc},   // (a) 每次 malloc/free 基线
        {"pool_freelist", run_pool},     // (b) 固定容量 free-list 对象池（热路径规避）
        {"posix128",      run_posix},    // (c) 强制 128B 对齐，看似合理但常负收益
        {"memset_zero",   run_memset},   // (d) 分配后清零，防御性但非必需
    };
    std::vector<double> nsop[4];
    uint64_t cs[4] = {0, 0, 0, 0};
    for (int c = 0; c < 4; ++c) {
        for (int r = 0; r < 6 && !time_up(); ++r) {
            auto a = Clock::now();
            uint64_t v = cases[c].fn(kIter);
            auto b = Clock::now();
            if (r == 0) continue;   // warmup
            nsop[c].push_back(ns_between(a, b) / kIter);
            cs[c] = v;
        }
    }
    double m = median(nsop[0]);
    for (int c = 0; c < 4; ++c) {
        double v = median(nsop[c]);
        emit("EXP4 variant=%-14s %.1f ns/op  ratio_to_malloc=%.2f  checksum=%llu",
             cases[c].name, v, m > 0.0 ? v / m : 0.0,
             static_cast<unsigned long long>(cs[c]));
    }
    bool ok = cs[0] == cs[1] && cs[1] == cs[2] && cs[2] == cs[3];
    emit("EXP4 checksum_all_equal=%s", ok ? "PASS" : "FAIL");
    std::cout << "解释：posix_memalign(128) 强制缓存行对齐会引入额外元数据/取整与内部碎片，"
                 "单线程小对象上常常比普通 malloc 更慢；memset 清零对「马上被覆盖」的"
                 "订单对象是多余写。对齐只在能避免伪共享时才划算，清零只在安全/复用场景"
                 "才必要——两者都不是默认正收益。倍率 ratio_to_malloc 以 (a) 为分母，"
                 ">1 表示更慢（负收益）。\n";
}

}  // namespace

int main() {
    g_t0 = Clock::now();
    long p = sysconf(_SC_PAGESIZE);
    g_page = p > 0 ? static_cast<std::size_t>(p) : 4096u;
    std::cout << "== 内存分配器：malloc 底层 / glibc / tcmalloc / jemalloc ==\n";
    std::cout << "平台: " << platform_str() << " | 页=" << g_page
              << " B | 超时兜底=18s | 性能实验 warmup+5 次取中位数\n";

    exp1();
    exp2();
    exp3();
    exp4();

    std::cout << "\n=== 关键结果汇总（KEY LINES，结尾再打印一次） ===\n";
    for (const auto& s : g_key) std::cout << s << "\n";

    if (time_up())
        std::cout << "[WARN] 触发 18s 全局超时兜底，部分实验轮次被截断\n";
    else
        std::cout << "完成：未触发超时兜底，单次完整运行 <= 20s\n";
    return 0;
}
