// 编译: g++ -std=c++20 -O2 -Wall example.cpp -o example && ./example
//
// 内存池与热路径分配规避 — 可运行示例
//   实验一：手写固定容量对象池（free-list + placement new + 显式析构），演示地址复用、
//           缓存行对齐（over-aligned 类型）、容量耗尽行为。
//   实验二：new/delete vs 固定对象池 vs bump allocator 的「吞吐」与「尾延迟」对比。
//           逐次记录每次分配的 ns 样本，输出 p50/p99/p999/max；warmup + 程序内 5 轮取中位数。
//   实验三：预热差异 —— 首次触页（冷）与已驻留（热）的写入成本对比。
//   实验四：正确性校验 —— 构造/析构计数、checksum、地址复用、重复释放拦截、无泄漏。
//
// 说明：全程只用标准 C++20 + <chrono>，不依赖 x86/Linux 专有指令，跨平台可编译。
//       计时统一用 std::chrono::steady_clock；本机分辨率约 41 ns（见 arch/timing-counters）。
//       volatile 全局 sink 用于防止编译器把分配循环整体优化掉，且不落在计时区间内。

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <memory>
#include <new>
#include <set>
#include <utility>
#include <vector>

// POSIX mmap：macOS/Linux 共有，用于强制「运行期首次触页」。本机 macOS arm64 实测。
// 其它平台（如 Windows）回退到普通 operator new + 逐页写（该回退分支本机未验证）。
#if defined(__APPLE__) || defined(__linux__)
#include <sys/mman.h>
#define LL_HAS_MMAP 1
#endif

namespace {

// 防优化：volatile 全局累加器。所有"使用分配结果"的动作都发生在计时区间之外。
volatile std::uint64_t g_sink = 0;

inline std::uint64_t now_ns() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

double median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    const std::size_t n = v.size();
    return (n % 2) ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2.0;
}

// nearest-rank 分位数：q=99.9 且 N=200000 时取第 200 大的样本。
std::uint64_t percentile(const std::vector<std::uint64_t>& sorted, double q) {
    std::size_t idx = static_cast<std::size_t>(
        std::ceil(q / 100.0 * static_cast<double>(sorted.size())));
    if (idx == 0) idx = 1;
    if (idx > sorted.size()) idx = sorted.size();
    return sorted[idx - 1];
}

// ---------------------------------------------------------------------------
// 固定容量对象池：一整段按 T 对齐的存储 + 索引式 free-list + placement new
// ---------------------------------------------------------------------------
template <typename T, std::size_t Capacity>
class FixedPool {
public:
    FixedPool() {
        // 让第一次 allocate 拿到 slot 0，便于观察地址规律。
        for (std::size_t i = 0; i < Capacity; ++i) {
            free_list_[i] = Capacity - 1 - i;
            in_use_[i] = false;
        }
    }

    ~FixedPool() {
        // 安全兜底：池析构时补一遍仍在用对象的析构，避免「析构遗漏」泄漏资源。
        // 真实项目更推荐用 RAII 句柄自动归还，这里仅演示兜底。
        for (std::size_t i = 0; i < Capacity; ++i) {
            if (in_use_[i]) {
                slot_ptr(i)->~T();
                in_use_[i] = false;
            }
        }
    }

    FixedPool(const FixedPool&) = delete;
    FixedPool& operator=(const FixedPool&) = delete;

    template <class... Args>
    T* allocate(Args&&... args) {
        if (free_top_ == 0) return nullptr;  // 容量耗尽，绝不越界
        const std::size_t idx = free_list_[--free_top_];
        void* slot = static_cast<void*>(storage_ + idx * sizeof(T));
        T* p = ::new (slot) T(std::forward<Args>(args)...);  // placement new：只构造，不分配
        in_use_[idx] = true;
        ++used_;
        return p;
    }

    // 返回 true=成功释放；false=空指针 / 非槽位对齐 / 重复释放（被拦截，不 UB）。
    bool deallocate(T* p) noexcept {
        if (!p) return false;
        auto* raw = reinterpret_cast<std::byte*>(p);
        std::byte* base = storage_;
        if (raw < base || raw >= base + Capacity * sizeof(T)) return false;
        const std::size_t off = static_cast<std::size_t>(raw - base);
        if (off % sizeof(T) != 0) return false;            // 非槽位起点的野指针
        const std::size_t idx = off / sizeof(T);
        if (!in_use_[idx]) return false;                    // 重复释放
        p->~T();                                            // 显式析构（trivial 类型也照调）
        in_use_[idx] = false;
        free_list_[free_top_++] = idx;                      // 归还槽位，供下次复用
        --used_;
        return true;
    }

    std::size_t used() const noexcept { return used_; }
    std::size_t free_count() const noexcept { return free_top_; }
    static constexpr std::size_t capacity() noexcept { return Capacity; }
    const std::byte* storage() const noexcept { return storage_; }

private:
    T* slot_ptr(std::size_t i) noexcept {
        return std::launder(reinterpret_cast<T*>(storage_ + i * sizeof(T)));
    }

    alignas(T) std::byte storage_[Capacity * sizeof(T)];
    std::size_t free_list_[Capacity];
    bool in_use_[Capacity];
    std::size_t free_top_ = Capacity;
    std::size_t used_ = 0;
};

// ---------------------------------------------------------------------------
// 订单对象（over-aligned，模拟订单/行情消息）。带构造/析构计数与 checksum。
// ---------------------------------------------------------------------------
struct alignas(64) Order {
    std::uint64_t id;
    std::uint64_t price;
    std::uint32_t qty;
    std::uint32_t side;
    std::uint64_t checksum;

    static inline std::size_t ctor_count = 0;
    static inline std::size_t dtor_count = 0;

    static std::uint64_t mix(std::uint64_t a, std::uint64_t b,
                             std::uint32_t c, std::uint32_t d) noexcept {
        std::uint64_t x = a * 0x9e3779b97f4a7c15ULL ^ (b << 7) ^
                          (static_cast<std::uint64_t>(c) * 2654435761u) ^ (d + 1);
        x ^= x >> 29;
        x *= 0xbf58476d1ce4e5b9ULL;
        x ^= x >> 32;
        return x;
    }

    Order(std::uint64_t i, std::uint64_t px, std::uint32_t q, std::uint32_t s)
        : id(i), price(px), qty(q), side(s), checksum(mix(i, px, q, s)) {
        ++ctor_count;
    }
    ~Order() { ++dtor_count; }
};

// 轻量事件（普通对齐），用于实验二的性能对比，避免构造/析构计数干扰。
struct Event {
    std::uint64_t ts = 0;
    std::uint64_t id = 0;
    std::uint64_t price = 0;
    std::uint64_t qty = 0;
};

inline void use_event(Event* p, std::uint64_t v) noexcept {
    if (!p) return;
    p->ts = v;
    g_sink += reinterpret_cast<std::uintptr_t>(p) ^ v;  // 计时区间之外
}

// ---------------------------------------------------------------------------
// 单调/线性分配器（bump allocator）：一整段预分配，指针 bump，rewind 批量释放
// ---------------------------------------------------------------------------
class BumpArena {
public:
    BumpArena(std::size_t total, std::size_t alignment)
        : mem_(static_cast<std::byte*>(
              ::operator new(total, std::align_val_t{alignment}))),
          total_(total), align_(alignment) {}
    ~BumpArena() { ::operator delete(mem_, std::align_val_t{align_}); }
    BumpArena(const BumpArena&) = delete;
    BumpArena& operator=(const BumpArena&) = delete;

    void* alloc(std::size_t size, std::size_t alignment) noexcept {
        const std::size_t cur =
            (offset_ + alignment - 1) & ~(alignment - 1);  // 向上取整到对齐边界
        if (cur + size > total_) return nullptr;
        offset_ = cur + size;
        return static_cast<void*>(mem_ + cur);
    }
    void rewind() noexcept { offset_ = 0; }  // 批量释放：不逐个回收

private:
    std::byte* mem_;
    std::size_t total_;
    std::size_t align_;
    std::size_t offset_ = 0;
};

constexpr std::size_t kIterations = 200000;   // 每次实验的分配次数
constexpr std::size_t kSlowEvery = 512;       // 每 N 次迭代注入一次「偶发大消息」
constexpr std::size_t kSlowBytes = 1u << 20;  // 大消息 1 MiB（触发 mmap + 首次触页）
constexpr int kReps = 5;                      // 程序内重复轮数（奇数，取中位数）

// ---------------------------------------------------------------------------
// 预分配 + 启动时 pre-fault 的大缓冲：把「大消息 / 首次触页」的缺页成本
// 从运行期挪到启动期。这是低延迟系统的标准做法（配合 mlock 更稳）。
// ---------------------------------------------------------------------------
class PreFaultedBuffer {
public:
    PreFaultedBuffer(std::size_t total, std::size_t alignment)
        : mem_(static_cast<std::byte*>(
              ::operator new(total, std::align_val_t{alignment}))),
          total_(total), align_(alignment) {
        for (std::size_t off = 0; off < total_; off += 4096)
            mem_[off] = static_cast<std::byte>(0);  // 启动期逐页 pre-fault
    }
    ~PreFaultedBuffer() { ::operator delete(mem_, std::align_val_t{align_}); }
    PreFaultedBuffer(const PreFaultedBuffer&) = delete;
    PreFaultedBuffer& operator=(const PreFaultedBuffer&) = delete;

    // 与 heap 慢事件相同的写入次数，但内存已驻留：无分配、无缺页。
    void touch_pages(std::size_t i) noexcept {
        for (std::size_t off = 0; off < kSlowBytes; off += 4096)
            mem_[off] = static_cast<std::byte>(i & 0xff);
    }

private:
    std::byte* mem_;
    std::size_t total_;
    std::size_t align_;
};

// 统一分配源接口，便于同一套测量函数对比三种方式。
struct HeapSource {
    Event* get() { return new Event{}; }
    void put(Event* p) { delete p; }
    void reset() {}
    // 模拟「偶发大行情包 / 连接建立」：运行期向 OS 要 1 MiB 并首次触页。
    void slow_touch(std::size_t i) {
#if defined(LL_HAS_MMAP)
        // mmap + 首次写必然触发缺页，munmap 立即归还：每次都是全新页。
        void* p = mmap(nullptr, kSlowBytes, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) return;
        auto* b = static_cast<std::byte*>(p);
        for (std::size_t off = 0; off < kSlowBytes; off += 4096)
            b[off] = static_cast<std::byte>(i & 0xff);
        g_sink += reinterpret_cast<std::uintptr_t>(p);
        (void)munmap(p, kSlowBytes);
#else
        void* p = ::operator new(kSlowBytes);
        auto* b = static_cast<std::byte*>(p);
        for (std::size_t off = 0; off < kSlowBytes; off += 4096)
            b[off] = static_cast<std::byte>(i & 0xff);
        g_sink += reinterpret_cast<std::uintptr_t>(p);
        ::operator delete(p);
#endif
    }
};
struct BumpSource {
    BumpArena* arena = nullptr;
    PreFaultedBuffer* big = nullptr;
    Event* get() {
        void* m = arena->alloc(sizeof(Event), alignof(Event));
        return m ? ::new (m) Event{} : nullptr;
    }
    void put(Event* p) {
        if (p) p->~Event();  // 显式析构；内存不单独归还
    }
    void reset() { arena->rewind(); }
    void slow_touch(std::size_t i) { big->touch_pages(i); }
};

// 用模板擦除具体池类型，避免为不同 Capacity 写重复代码。
template <std::size_t Capacity>
struct PoolSourceT {
    FixedPool<Event, Capacity>* pool = nullptr;
    PreFaultedBuffer* big = nullptr;
    Event* get() { return pool->allocate(); }
    void put(Event* p) {
        if (p) pool->deallocate(p);
    }
    void reset() {}
    void slow_touch(std::size_t i) { big->touch_pages(i); }
};

template <class Source>
void warmup(Source& src) {
    src.reset();
    for (std::size_t i = 0; i < kIterations; ++i) {
        Event* p = src.get();
        if (i % kSlowEvery == 0) src.slow_touch(i);  // 注入偶发大消息
        use_event(p, static_cast<std::uint64_t>(i));
        src.put(p);
    }
    src.reset();
}

// 吞吐：外层只包两次时钟读，循环内不含逐次计时 → ns/op 干净。
template <class Source>
double throughput_median(Source& src) {
    warmup(src);
    std::vector<double> runs;
    runs.reserve(kReps);
    for (int r = 0; r < kReps; ++r) {
        src.reset();
        const std::uint64_t t0 = now_ns();
        for (std::size_t i = 0; i < kIterations; ++i) {
            Event* p = src.get();
            if (i % kSlowEvery == 0) src.slow_touch(i);
            use_event(p, static_cast<std::uint64_t>(i));
            src.put(p);
        }
        const std::uint64_t t1 = now_ns();
        runs.push_back(static_cast<double>(t1 - t0) / kIterations);
    }
    return median(std::move(runs));
}

struct Tail {
    double p50, p99, p999, max, over_10us;
};

// 尾延迟：每次分配做「单次包围」记录 ns 样本，输出分位数。
template <class Source>
Tail tail_median(Source& src) {
    warmup(src);
    std::vector<double> a50, a99, a999, amax, a_over;
    a50.reserve(kReps);
    a99.reserve(kReps);
    a999.reserve(kReps);
    amax.reserve(kReps);
    a_over.reserve(kReps);
    for (int r = 0; r < kReps; ++r) {
        src.reset();
        std::vector<std::uint64_t> s;
        s.reserve(kIterations);
        for (std::size_t i = 0; i < kIterations; ++i) {
            const std::uint64_t t0 = now_ns();
            Event* p = src.get();
            if (i % kSlowEvery == 0) src.slow_touch(i);  // 慢事件计入本次样本
            const std::uint64_t t1 = now_ns();
            s.push_back(t1 - t0);           // 单次包围样本
            use_event(p, static_cast<std::uint64_t>(i));
            src.put(p);
        }
        std::sort(s.begin(), s.end());
        a50.push_back(static_cast<double>(percentile(s, 50.0)));
        a99.push_back(static_cast<double>(percentile(s, 99.0)));
        a999.push_back(static_cast<double>(percentile(s, 99.9)));
        amax.push_back(static_cast<double>(s.back()));
        auto lb = std::lower_bound(s.begin(), s.end(), std::uint64_t{10000});
        a_over.push_back(static_cast<double>(s.end() - lb));  // >=10µs 尾刺样本数
    }
    return {median(std::move(a50)), median(std::move(a99)),
            median(std::move(a999)), median(std::move(amax)),
            median(std::move(a_over))};
}

// ------------------------------- 实验一 -----------------------------------
void experiment_one() {
    std::cout << "[实验一] 固定容量对象池：free-list + placement new + 显式析构\n";
    FixedPool<Order, 8> pool;
    std::cout << "  sizeof(Order)=" << sizeof(Order)
              << "  alignof(Order)=" << alignof(Order)
              << "  Capacity=8  storage=" << 8 * sizeof(Order) << " 字节\n";
    std::cout << "  storage 起始地址 %64 = "
              << (reinterpret_cast<std::uintptr_t>(pool.storage()) % 64) << "\n";

    Order* a = pool.allocate(1, 100, 10, 0);
    Order* b = pool.allocate(2, 101, 20, 1);
    Order* c = pool.allocate(3, 102, 30, 0);
    std::cout << "  三个对象 addr%64 = "
              << (reinterpret_cast<std::uintptr_t>(a) % 64) << ","
              << (reinterpret_cast<std::uintptr_t>(b) % 64) << ","
              << (reinterpret_cast<std::uintptr_t>(c) % 64)
              << "  相邻间距=" << (reinterpret_cast<std::uintptr_t>(b) -
                                  reinterpret_cast<std::uintptr_t>(a))
              << " 字节\n";

    pool.deallocate(b);                       // 释放中间槽
    Order* d = pool.allocate(4, 103, 40, 1);  // 立即复用同一槽
    std::cout << "  释放 b 再 allocate：复用同一地址=" << (d == b)
              << "  新 id=" << d->id << "\n";
    pool.deallocate(a);
    pool.deallocate(c);
    pool.deallocate(d);

    int ok = 0;
    std::vector<Order*> all;
    for (int i = 0; i < 10; ++i) {
        Order* p = pool.allocate(100 + i, 200 + i, 1, 0);
        if (!p) break;
        ++ok;
        all.push_back(p);
    }
    std::cout << "  容量耗尽：成功 allocate=" << ok
              << "（期望 8）  第 9 次返回 nullptr=" << (ok == 8) << "\n";
    for (Order* p : all) pool.deallocate(p);
    std::cout << "  释放后 used()=" << pool.used()
              << "  free_count()=" << pool.free_count() << "\n\n";
}

// ------------------------------- 实验二 -----------------------------------
void experiment_two() {
    std::cout << "[实验二] new/delete vs 固定对象池 vs bump allocator（吞吐 + 尾延迟）\n";
    std::cout << "  样本 N=" << kIterations
              << "，程序内 warmup 1 轮 + " << kReps
              << " 轮取中位数；§5 数字为整体运行 3 次再取中位数\n";

    auto pool = std::make_unique<FixedPool<Event, kIterations>>();
    BumpArena arena(kIterations * sizeof(Event) + 64, alignof(Event));
    PreFaultedBuffer big(kSlowBytes + 4096, alignof(std::max_align_t));

    HeapSource heap;
    PoolSourceT<kIterations> poolsrc{pool.get(), &big};
    BumpSource bumpsrc{&arena, &big};

    const double th_heap = throughput_median(heap);
    const Tail ta_heap = tail_median(heap);
    const double th_pool = throughput_median(poolsrc);
    const Tail ta_pool = tail_median(poolsrc);
    const double th_bump = throughput_median(bumpsrc);
    const Tail ta_bump = tail_median(bumpsrc);

    auto print_row = [](const char* name, double th, const Tail& t) {
        std::cout << "  " << std::left << std::setw(16) << name
                  << std::right << std::fixed << std::setprecision(1)
                  << std::setw(12) << th
                  << std::setprecision(0) << std::setw(9) << t.p50
                  << std::setw(9) << t.p99 << std::setw(10) << t.p999
                  << std::setw(10) << t.max << std::setw(14) << t.over_10us
                  << "\n";
    };

    std::cout << "  " << std::left << std::setw(16) << "source"
              << std::right << std::setw(12) << "thr(ns/op)"
              << std::setw(9) << "p50" << std::setw(9) << "p99"
              << std::setw(10) << "p999" << std::setw(10) << "max(ns)"
              << std::setw(14) << ">=10us_count" << "\n";
    print_row("new/delete", th_heap, ta_heap);
    print_row("fixed_pool", th_pool, ta_pool);
    print_row("bump_arena", th_bump, ta_bump);
    std::cout << "  （fixed_pool=固定对象池，bump_arena=单调分配器；"
                 "标签用 ASCII 只为表格对齐）\n";
    std::cout << "  说明：p50=0 是 steady_clock 41ns 量化（两次读落在同一 tick），"
                 "单次包围无法分辨三者快路径；看吞吐、p999 与 >=10us 尾刺计数。\n";
    std::cout << "  注入说明：每 " << kSlowEvery
              << " 次迭代注入一次 1 MiB 大消息【模拟】，heap 走运行期 mmap + 首次触页，"
                 "池/bump 走启动期 pre-fault 的预分配缓冲。\n";
    std::cout << "  malloc 尾刺来源：运行期大块 mmap/页错误（本实验注入）、OS 调度、"
                 "P/E 核频率波动、多线程 allocator 锁竞争（本机未验证）。\n\n";
}

// ------------------------------- 实验三 -----------------------------------
void experiment_three() {
    std::cout << "[实验三] 预热差异：首次触页（冷）vs 已驻留（热）\n";
    constexpr std::size_t kBytes = 8u << 20;     // 8 MiB
    constexpr std::size_t kStep = 4096;          // 触碰步长
    constexpr std::size_t kPoints = kBytes / kStep;
    constexpr int kRounds = 5;                   // 程序内多轮取中位数，压住系统噪声
    auto value_at = [](std::size_t off) -> std::uint64_t {
        return 0x9e3779b97f4a7c15ULL ^ (static_cast<std::uint64_t>(off) * 2654435761u);
    };

    std::uint64_t expected = 0;
    for (std::size_t off = 0; off < kBytes; off += kStep) expected += value_at(off);

    std::vector<double> cold_runs, warm_runs;
    cold_runs.reserve(kRounds);
    warm_runs.reserve(kRounds);
    bool checksum_ok = true;
    for (int r = 0; r < kRounds; ++r) {
#if defined(LL_HAS_MMAP)
        // 每轮全新匿名页：保证「cold」是真的首次触页，而不是复用已驻留页。
        void* mem = mmap(nullptr, kBytes, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mem == MAP_FAILED) return;
#else
        void* mem = ::operator new(kBytes);
#endif
        auto* words = static_cast<std::uint64_t*>(mem);
        const std::uint64_t c0 = now_ns();
        for (std::size_t off = 0; off < kBytes; off += kStep)
            words[off / sizeof(std::uint64_t)] = value_at(off);  // 首次写：cold
        const std::uint64_t c1 = now_ns();

        const std::uint64_t w0 = now_ns();
        for (std::size_t off = 0; off < kBytes; off += kStep)
            words[off / sizeof(std::uint64_t)] = value_at(off);  // 重复写：warm
        const std::uint64_t w1 = now_ns();

        std::uint64_t sum = 0;
        for (std::size_t off = 0; off < kBytes; off += kStep)
            sum += words[off / sizeof(std::uint64_t)];
        checksum_ok &= (sum == expected);
        g_sink += sum;  // 防止优化掉写入
        cold_runs.push_back(static_cast<double>(c1 - c0));
        warm_runs.push_back(static_cast<double>(w1 - w0));
#if defined(LL_HAS_MMAP)
        (void)munmap(mem, kBytes);
#else
        ::operator delete(mem);
#endif
    }

    const double cold_total = median(std::move(cold_runs));
    const double warm_total = median(std::move(warm_runs));
    std::cout << std::fixed << std::setprecision(1);
    std::cout << "  buffer=" << (kBytes >> 20) << " MiB，步长=" << kStep
              << " 字节，触碰点=" << kPoints << "；程序内 " << kRounds
              << " 轮取中位数\n";
    std::cout << "  cold 首次触页：总 " << cold_total / 1000.0 << " µs，每点 "
              << cold_total / kPoints << " ns\n";
    std::cout << "  warm 已驻留：总 " << warm_total / 1000.0 << " µs，每点 "
              << warm_total / kPoints << " ns\n";
    std::cout << "  cold/warm = " << (warm_total > 0 ? cold_total / warm_total : 0.0)
              << " 倍\n";
    std::cout << "  checksum 一致=" << checksum_ok
              << "（expected=" << expected % 1000000007ULL << "）\n\n";
}

// ------------------------------- 实验四 -----------------------------------
void experiment_four() {
    std::cout << "[实验四] 正确性校验：构造/析构计数、checksum、地址复用、无泄漏\n";
    Order::ctor_count = 0;
    Order::dtor_count = 0;
    constexpr std::size_t kCap = 1024;
    constexpr int kTake = 1000;
    FixedPool<Order, kCap> pool;

    auto fill_one_round = [&](std::vector<Order*>& ptrs,
                              std::set<const void*>& addrs) -> bool {
        bool ok = true;
        for (int i = 0; i < kTake; ++i) {
            Order* p = pool.allocate(static_cast<std::uint64_t>(i),
                                     100 + static_cast<std::uint64_t>(i), 10,
                                     static_cast<std::uint32_t>(i % 2));
            if (!p) { ok = false; break; }
            ok &= (p->checksum ==
                   Order::mix(i, 100 + i, 10, static_cast<std::uint32_t>(i % 2)));
            ptrs.push_back(p);
            addrs.insert(static_cast<const void*>(p));
        }
        return ok;
    };

    std::vector<Order*> r1;
    std::set<const void*> s1;
    const bool round1_checksum_ok = fill_one_round(r1, s1);
    bool released_ok = true;
    for (Order* p : r1) released_ok &= pool.deallocate(p);

    // 重复释放应被拦截（返回 false），且不会二次调用析构。
    const bool dup_rejected = !pool.deallocate(r1[0]);

    std::vector<Order*> r2;
    std::set<const void*> s2;
    const bool round2_checksum_ok = fill_one_round(r2, s2);
    for (Order* p : r2) released_ok &= pool.deallocate(p);

    const bool reused = (s1 == s2);
    const std::size_t live = Order::ctor_count - Order::dtor_count;
    const bool no_leak = (live == 0) && (pool.used() == 0) &&
                         (pool.free_count() == kCap);
    const bool counts_ok = (Order::ctor_count == 2ull * kTake) &&
                           (Order::dtor_count == 2ull * kTake);

    std::cout << "  两轮各分配/释放 " << kTake << " 个对象（容量 " << kCap << "）\n";
    std::cout << "  ctor_count=" << Order::ctor_count
              << "  dtor_count=" << Order::dtor_count
              << "  live=" << live << "  used()=" << pool.used()
              << "  free_count()=" << pool.free_count() << "\n";
    std::cout << "  checksum 两轮一致=" << (round1_checksum_ok && round2_checksum_ok)
              << "  全部释放成功=" << released_ok << "\n";
    std::cout << "  重复释放被拦截=" << dup_rejected
              << "  地址集合复用(s1==s2)=" << reused
              << "（|s1|=" << s1.size() << "）\n";
    std::cout << "  计数正确=" << counts_ok << "  无泄漏=" << no_leak
              << "  => 校验 " << ((round1_checksum_ok && round2_checksum_ok &&
                                   released_ok && dup_rejected && reused &&
                                   counts_ok && no_leak)
                                      ? "通过"
                                      : "失败")
              << "\n\n";
}

}  // namespace

int main() {
    std::cout << "== 内存池与热路径分配规避 ==\n\n";
    experiment_one();
    experiment_two();
    experiment_three();
    experiment_four();
    std::cout << "== 全部实验结束（g_sink=" << g_sink
              << "，仅用于防优化）==\n";
    return 0;
}
