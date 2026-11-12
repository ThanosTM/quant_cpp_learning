// 无锁结构：SPSC 队列、CAS 与 ABA — 可运行示例
// 编译: g++ -std=c++20 -O2 -Wall example.cpp -o example && ./example
//
// 本机: Apple M2 Pro / macOS 26.5.1 / arm64 / Apple clang 17 / hw.cachelinesize=128
// 约定:
//   1. 每个实验独立成函数, main 顺序调用, 打印中文标签与可观察的计数 / 耗时 / 数值;
//   2. SPSC 队列的 head/tail 各自 alignas(128) 分线(本机缓存行 128B), 避免伪共享;
//   3. 性能实验 warmup 1 次 + 程序内 5 次取中位数, 整体再跑 3 次取中位数(见 README §5);
//   4. 所有线程有限迭代并 join, 自旋有上限保护, 无死循环挂住;
//   5. ABA 演示用预分配节点池 + 索引(非裸指针), 避免 UB 与悬挂指针;
//   6. 自旋放松 / 平台说明用条件编译, x86 / Linux 分支本机(arm64/macOS)未验证。

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <thread>
#include <type_traits>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

double ns_between(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double, std::nano>(b - a).count();
}

double median_of(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

const char* yn(bool b) { return b ? "OK" : "FAIL"; }

inline void cpu_relax() {
#if defined(__x86_64__) || defined(__i386__)
    asm volatile("pause");
#elif defined(__aarch64__) || defined(__arm64__)
    asm volatile("yield");
#else
    std::this_thread::yield();
#endif
}

// splitmix64 的 finalizer: 生成可校验的 payload, 便于 checksum 判重/判损。
std::uint64_t mix(std::uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

// ---------- SPSC 环形缓冲区 ----------
// 单生产者独占 tail, 单消费者独占 head; 两者各自 alignas(128) 分线。
// head/tail 单调递增(不回绕), 用 tail-head 判满、head==tail 判空 -> 不浪费槽位;
// 另一种「回绕索引 + (tail+1)&mask==head 判满」方案会浪费一个槽位(见 README §4.2)。
template <typename T, std::size_t CapacityPow2>
class SPSCQueue {
    static_assert(CapacityPow2 >= 2 && (CapacityPow2 & (CapacityPow2 - 1)) == 0,
                  "容量必须是 2 的幂且 >= 2");
    static constexpr std::size_t kMask = CapacityPow2 - 1;

    struct Slot {
        T value{};
    };

    alignas(128) std::atomic<std::size_t> head_{0};  // 消费者写, 生产者读(acquire)
    alignas(128) std::atomic<std::size_t> tail_{0};  // 生产者写, 消费者读(acquire)
    alignas(128) Slot slots_[CapacityPow2];

public:
    bool push(const T& v) {
        const std::size_t t = tail_.load(std::memory_order_relaxed);  // 自己独占, relaxed 读
        if (t - head_.load(std::memory_order_acquire) >= CapacityPow2) {
            return false;  // 满: acquire 看到消费者已归还槽位
        }
        slots_[t & kMask].value = v;             // 写数据(非原子)
        tail_.store(t + 1, std::memory_order_release);  // 发布数据
        return true;
    }

    bool pop(T& out) {
        const std::size_t h = head_.load(std::memory_order_relaxed);  // 自己独占
        if (h == tail_.load(std::memory_order_acquire)) {
            return false;  // 空: acquire 看到生产者发布的数据
        }
        out = slots_[h & kMask].value;           // 读数据
        head_.store(h + 1, std::memory_order_release);  // 归还槽位
        return true;
    }
};

// ---------- 对照: std::mutex + std::deque 有界队列 ----------
template <typename T, std::size_t Cap>
class MutexQueue {
    std::mutex m_;
    std::deque<T> q_;

public:
    bool push(const T& v) {
        std::lock_guard<std::mutex> lk(m_);
        if (q_.size() >= Cap) return false;
        q_.push_back(v);
        return true;
    }
    bool pop(T& out) {
        std::lock_guard<std::mutex> lk(m_);
        if (q_.empty()) return false;
        out = q_.front();
        q_.pop_front();
        return true;
    }
};

struct Msg {
    std::uint64_t seq;
    std::uint64_t sum;
};

struct TransferResult {
    double ns_per_msg = 0.0;
    std::uint64_t received = 0;
    long disorder = 0;   // 顺序错乱
    long corrupt = 0;    // payload 损坏
    std::uint64_t chk = 0;
};

std::uint64_t expected_chk(std::uint64_t n) {
    std::uint64_t c = 0;
    for (std::uint64_t i = 0; i < n; ++i) c += i ^ mix(i);
    return c;
}

// 生产者/消费者两线程传 n 条消息; 用顺序 + checksum 校验无丢失无重复。
// Q 由调用方以模板参数指定, 函数内每次新建队列(索引归零)。
template <typename Q>
TransferResult run_transfer(std::uint64_t n) {
    constexpr std::uint64_t kMaxSpins = 400000000ULL;  // 自旋上限, 防止挂死
    Q q;
    TransferResult res;

    auto producer = [&] {
        std::uint64_t full_spins = 0;
        for (std::uint64_t i = 0; i < n; ++i) {
            Msg m{i, mix(i)};
            while (!q.push(m)) {
                if (++full_spins > kMaxSpins) return;
                cpu_relax();
            }
        }
    };
    auto consumer = [&] {
        std::uint64_t empty_spins = 0;
        std::uint64_t expected = 0;
        while (res.received < n) {
            Msg m;
            if (q.pop(m)) {
                if (m.seq != expected) ++res.disorder;
                if (m.sum != mix(expected)) ++res.corrupt;
                res.chk += m.seq ^ m.sum;
                ++expected;
                ++res.received;
            } else {
                if (++empty_spins > kMaxSpins) break;
                cpu_relax();
            }
        }
    };

    auto t0 = Clock::now();
    std::thread tp(producer), tc(consumer);
    tp.join();
    tc.join();
    auto t1 = Clock::now();
    res.ns_per_msg = ns_between(t0, t1) / static_cast<double>(n);
    return res;
}

template <typename Q>
double measure_transfer(std::uint64_t n) {
    run_transfer<Q>(n / 10);  // warmup
    std::vector<double> samples;
    for (int k = 0; k < 5; ++k) samples.push_back(run_transfer<Q>(n).ns_per_msg);
    return median_of(samples);
}

// ---------- 实验一: SPSC 正确性 + 吞吐 ----------
void experiment_one() {
    std::cout << "[实验一] SPSC 环形队列: 容量 2 的幂 + acquire/release + head/tail 分线\n";
    constexpr std::uint64_t kMessages = 2000000;
    using Q = SPSCQueue<Msg, 1024>;
    TransferResult r = run_transfer<Q>(kMessages);
    const bool ok = (r.received == kMessages) && (r.disorder == 0) &&
                    (r.corrupt == 0) && (r.chk == expected_chk(kMessages));
    std::cout << "  消息数=" << kMessages << ", 收到=" << r.received
              << ", 丢失=" << (kMessages - r.received)
              << ", 乱序=" << r.disorder << ", 损坏=" << r.corrupt << "\n";
    std::cout << "  checksum=" << r.chk << ", 期望=" << expected_chk(kMessages)
              << " -> " << yn(ok) << "\n";
    std::cout << "  吞吐=" << (1e9 / r.ns_per_msg / 1e6) << " M msg/s"
              << ", 平均每消息=" << r.ns_per_msg << " ns\n";
    std::cout << "  head/tail 各 alignas(128), 本机 hw.cachelinesize=128 -> 不同缓存行\n";
}

// ---------- 实验二: SPSC vs std::mutex + deque 吞吐对比 ----------
void experiment_two() {
    std::cout << "[实验二] SPSC vs std::mutex+deque: 吞吐 / 每消息延迟对比\n";
    constexpr std::uint64_t kMessages = 500000;
    std::cout << "  每配置 " << kMessages << " 条, warmup 1 次 + 程序内 5 次取中位数\n";
    const double spsc = measure_transfer<SPSCQueue<Msg, 1024>>(kMessages);
    const double mutex = measure_transfer<MutexQueue<Msg, 1024>>(kMessages);
    std::cout << "    SPSCQueue<Msg,1024>        : " << spsc << " ns/消息\n";
    std::cout << "    MutexQueue<Msg,1024>       : " << mutex << " ns/消息\n";
    std::cout << "    mutex / SPSC 耗时比        : " << (mutex / spsc) << " x\n";
    std::cout << "  注明: macOS 无硬绑核、P/E 核与频率波动放大方差, 整体再跑 3 次取中位数(§5)。\n";
}

// ---------- 实验三: CAS 循环 vs fetch_add(多生产者) ----------
template <bool UseCas>
double bench_counter_once(int nthreads, int ops) {
    alignas(128) std::atomic<std::uint64_t> counter{0};
    std::atomic<int> start{0}, ready{0};
    std::vector<std::thread> ts;
    ts.reserve(static_cast<std::size_t>(nthreads));
    for (int t = 0; t < nthreads; ++t) {
        ts.emplace_back([&] {
            ready.fetch_add(1, std::memory_order_release);
            while (start.load(std::memory_order_acquire) == 0) cpu_relax();
            for (int i = 0; i < ops; ++i) {
                if constexpr (UseCas) {
                    std::uint64_t cur = counter.load(std::memory_order_relaxed);
                    while (!counter.compare_exchange_weak(cur, cur + 1,
                                                          std::memory_order_relaxed,
                                                          std::memory_order_relaxed)) {
                    }
                } else {
                    counter.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    while (ready.load(std::memory_order_acquire) < nthreads) cpu_relax();
    auto t0 = Clock::now();
    start.store(1, std::memory_order_release);
    for (auto& th : ts) th.join();
    auto t1 = Clock::now();
    const std::uint64_t expect = static_cast<std::uint64_t>(nthreads) * ops;
    if (counter.load(std::memory_order_relaxed) != expect) {
        std::cerr << "  [warn] 计数器终值校验失败\n";
    }
    return ns_between(t0, t1) / (static_cast<double>(nthreads) * ops);
}

template <bool UseCas>
double measure_counter(int nthreads, int ops) {
    bench_counter_once<UseCas>(nthreads, ops / 10);
    std::vector<double> samples;
    for (int k = 0; k < 5; ++k) samples.push_back(bench_counter_once<UseCas>(nthreads, ops));
    return median_of(samples);
}

void experiment_three() {
    std::cout << "[实验三] 4 生产者计数器: CAS 循环 vs fetch_add(均 relaxed)\n";
    constexpr int kOps = 200000;
    const double fa = measure_counter<false>(4, kOps);
    const double cas = measure_counter<true>(4, kOps);
    std::cout << "    fetch_add(relaxed) : " << fa << " ns/op\n";
    std::cout << "    CAS 循环(relaxed)  : " << cas << " ns/op\n";
    std::cout << "    CAS / fetch_add    : " << (cas / fa) << " x (竞争下 LL/SC 重试放大开销)\n";
}

// ---------- 实验四: ABA 演示(tagged pointer / 版本号) ----------
// 用「预分配节点池 + 索引」代替裸指针: 节点永不释放/重分配, 无悬挂指针、无 UB。
// 把并发交错展开成确定性顺序步骤, 以稳定复现「指针(索引)没变但语义已变」。
void experiment_four() {
    std::cout << "[实验四] ABA 演示: tagged pointer(版本号|索引) 检测「指针没变但语义已变」\n";
    struct Node {
        int value;
    };
    std::vector<Node> pool(4);  // 索引 0..3, 预分配且不再扩容 -> 索引恒有效
    auto pack = [](std::uint32_t ver, std::uint32_t idx) -> std::uint64_t {
        return (static_cast<std::uint64_t>(ver) << 32) | idx;
    };
    auto idx_of = [](std::uint64_t h) -> std::uint32_t {
        return static_cast<std::uint32_t>(h & 0xffffffffULL);
    };
    auto ver_of = [](std::uint64_t h) -> std::uint32_t {
        return static_cast<std::uint32_t>(h >> 32);
    };

    // --- 朴素 head: 只有索引, 无版本号 ---
    pool[1].value = 10;
    std::atomic<std::uint32_t> plain{1};             // 栈顶 = 索引 1
    const std::uint32_t snap = plain.load(std::memory_order_relaxed);  // T1 快照 = 1
    const int snap_value = pool[snap].value;         // T1 记下 value = 10
    std::cout << "  T1 快照: index=" << snap << ", value=" << snap_value << "\n";

    // 干扰序列(模拟另一线程: pop -> 复用同一节点 -> push 回栈顶)
    plain.store(2, std::memory_order_relaxed);       // pop: 栈顶换到索引 2
    pool[1].value = 99;                              // 同一索引被复用, 内容变了
    plain.store(1, std::memory_order_relaxed);       // push: 索引 1 又回到栈顶 -> 位模式与快照相同
    std::cout << "  干扰后:   index=" << plain.load(std::memory_order_relaxed)
              << ", value=" << pool[1].value << " (索引没变, 内容已变)\n";

    std::uint32_t e_plain = snap;
    const bool naive_ok = plain.compare_exchange_strong(
        e_plain, 2, std::memory_order_acq_rel, std::memory_order_relaxed);
    std::cout << "  朴素 CAS(只比 index): 结果="
              << (naive_ok ? "成功 -> 踩中 ABA" : "失败")
              << " (value 已是 " << pool[1].value << " 而非 " << snap_value << ")\n";

    // --- tagged head: 高 32 位版本号 + 低 32 位索引 ---
    pool[1].value = 10;
    std::atomic<std::uint64_t> tagged{pack(0, 1)};
    const std::uint64_t tsnap = tagged.load(std::memory_order_relaxed);  // = pack(0,1)
    tagged.store(pack(1, 2), std::memory_order_relaxed);  // pop: version 0->1
    pool[1].value = 77;                                    // 复用: 内容变了
    tagged.store(pack(2, 1), std::memory_order_relaxed);  // push 回索引 1, version 0->2
    std::cout << "  tagged 干扰后: index=" << idx_of(tagged.load(std::memory_order_relaxed))
              << ", version=" << ver_of(tagged.load(std::memory_order_relaxed))
              << " (原快照 version=0)\n";
    std::uint64_t e_tagged = tsnap;
    const bool tagged_ok = tagged.compare_exchange_strong(
        e_tagged, pack(3, 2), std::memory_order_acq_rel, std::memory_order_relaxed);
    std::cout << "  tagged CAS(比 version|index): 结果="
              << (tagged_ok ? "成功 -> 漏检" : "失败 -> 正确检测到 ABA") << "\n";
    std::cout << "  说明: 单线程顺序展开仅为稳定复现现象; 真实无锁栈中 T1 的 load 与 CAS"
                 " 之间会被其它线程插入。\n";
}

}  // namespace

int main() {
    std::cout << std::fixed << std::setprecision(2);

    std::cout << "== 无锁结构：SPSC 队列、CAS 与 ABA ==\n";
    experiment_one();
    experiment_two();
    experiment_three();
    experiment_four();
    return 0;
}
