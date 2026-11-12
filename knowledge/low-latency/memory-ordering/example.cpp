// 内存序与原子操作（Memory Ordering & Atomics） — 可运行示例
// 编译: g++ -std=c++20 -O2 -Wall example.cpp -o example && ./example
//
// 本机: Apple M2 Pro / macOS 26.5.1 / arm64 / Apple clang 17 / hw.cachelinesize=128
// 约定:
//   1. 每个实验独立成函数, main 顺序调用, 打印中文标签与可观察的计数 / 耗时 / 数值;
//   2. 所有被并发读写的共享变量都是 std::atomic —— 避免数据竞争 UB;
//      只有"实验二 发布-订阅"里的 payload 故意用非原子, 靠 release/acquire 建立
//      happens-before 之后才安全;
//   3. 性能实验 warmup 1 次 + 程序内 5 次取中位数, 整体再跑 3 次取中位数(见 README §5);
//   4. 所有线程有限迭代并 join, 不死循环挂住(握手信号 -1 通知退出, 自旋有上限保护);
//   5. 自旋放松 / 平台说明用条件编译, x86 / Linux 分支本机(arm64/macOS)未验证。

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <iostream>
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

// 自旋放松: 平台差异用条件编译。x86 / Linux 分支本机(arm64/macOS)未验证。
inline void cpu_relax() {
#if defined(__x86_64__) || defined(__i386__)
    asm volatile("pause");
#elif defined(__aarch64__) || defined(__arm64__)
    asm volatile("yield");
#else
    std::this_thread::yield();
#endif
}

void platform_note() {
#if defined(__linux__)
    std::cout << "  (平台: Linux —— 本机未验证此分支)\n";
#elif defined(__aarch64__) || defined(__arm64__)
    std::cout << "  (平台: ARM64 弱内存序 —— 本机验证; hw.cachelinesize=128)\n";
#elif defined(__x86_64__)
    std::cout << "  (平台: x86-64 / TSO —— 本机未验证此分支)\n";
#else
    std::cout << "  (平台: 其它)\n";
#endif
}

// 每轮握手: go(release/acquire) 让 main 的重置对两个 worker 可见并近似同时起跑;
//           done(release/acquire) 让 main 知道本轮两个 worker 都已结束。
// 关键: 轮内两个 store / 两个 load 之间没有任何同步 —— 这正是观察 relaxed 语义的窗口。
struct Handshake {
    alignas(128) std::atomic<int> go{0};
    alignas(128) std::atomic<int> done{0};
};

constexpr int kLitmusIters = 200000;

// ---------- 实验一 A: message-passing litmus ----------
// producer: data.store(42); flag.store(1)
// observer: f = flag.load(); d = data.load(); 若 f==1 但 d!=42, 记为"读到旧数据"。
// 所有变量都是 atomic, 因此"读到旧值"是良定义的可见性结果, 而非数据竞争 UB。
template <std::memory_order StoreOrd, std::memory_order LoadOrd>
long run_mp_litmus(double& elapsed_ns) {
    alignas(128) std::atomic<int> data{0};
    alignas(128) std::atomic<int> flag{0};
    Handshake hs;
    std::atomic<long> bad{0};

    auto producer = [&] {
        int last = 0;
        for (;;) {
            int r;
            while ((r = hs.go.load(std::memory_order_acquire)) == last) cpu_relax();
            if (r < 0) break;
            data.store(42, StoreOrd);
            flag.store(1, StoreOrd);
            hs.done.fetch_add(1, std::memory_order_release);
            last = r;
        }
    };
    auto observer = [&] {
        int last = 0;
        for (;;) {
            int r;
            while ((r = hs.go.load(std::memory_order_acquire)) == last) cpu_relax();
            if (r < 0) break;
            int f = flag.load(LoadOrd);
            int d = data.load(LoadOrd);
            if (f == 1 && d != 42) bad.fetch_add(1, std::memory_order_relaxed);
            hs.done.fetch_add(1, std::memory_order_release);
            last = r;
        }
    };

    std::thread t1(producer), t2(observer);
    auto t0 = Clock::now();
    for (int r = 1; r <= kLitmusIters; ++r) {
        data.store(0, std::memory_order_relaxed);
        flag.store(0, std::memory_order_relaxed);
        hs.done.store(0, std::memory_order_relaxed);
        hs.go.store(r, std::memory_order_release);
        while (hs.done.load(std::memory_order_acquire) < 2) cpu_relax();
    }
    hs.go.store(-1, std::memory_order_release);
    t1.join();
    t2.join();
    elapsed_ns = ns_between(t0, Clock::now());
    return bad.load(std::memory_order_relaxed);
}

// ---------- 实验一 B: store-buffering litmus ----------
// A: x.store(1); r1 = y.load();     B: y.store(1); r2 = x.load();
// 若 r1==0 && r2==0, 说明两个 store 都还停在各自的 store buffer / 被重排到 load 之后。
template <std::memory_order StoreOrd, std::memory_order LoadOrd>
long run_sb_litmus(double& elapsed_ns) {
    alignas(128) std::atomic<int> x{0};
    alignas(128) std::atomic<int> y{0};
    Handshake hs;
    std::atomic<int> res1{0}, res2{0};
    long both_zero = 0;

    auto wa = [&] {
        int last = 0;
        for (;;) {
            int r;
            while ((r = hs.go.load(std::memory_order_acquire)) == last) cpu_relax();
            if (r < 0) break;
            x.store(1, StoreOrd);
            int r1 = y.load(LoadOrd);
            res1.store(r1, std::memory_order_relaxed);
            hs.done.fetch_add(1, std::memory_order_release);
            last = r;
        }
    };
    auto wb = [&] {
        int last = 0;
        for (;;) {
            int r;
            while ((r = hs.go.load(std::memory_order_acquire)) == last) cpu_relax();
            if (r < 0) break;
            y.store(1, StoreOrd);
            int r2 = x.load(LoadOrd);
            res2.store(r2, std::memory_order_relaxed);
            hs.done.fetch_add(1, std::memory_order_release);
            last = r;
        }
    };

    std::thread t1(wa), t2(wb);
    auto t0 = Clock::now();
    for (int r = 1; r <= kLitmusIters; ++r) {
        x.store(0, std::memory_order_relaxed);
        y.store(0, std::memory_order_relaxed);
        hs.done.store(0, std::memory_order_relaxed);
        hs.go.store(r, std::memory_order_release);
        while (hs.done.load(std::memory_order_acquire) < 2) cpu_relax();
        int r1 = res1.load(std::memory_order_relaxed);
        int r2 = res2.load(std::memory_order_relaxed);
        if (r1 == 0 && r2 == 0) ++both_zero;
    }
    hs.go.store(-1, std::memory_order_release);
    t1.join();
    t2.join();
    elapsed_ns = ns_between(t0, Clock::now());
    return both_zero;
}

void experiment_one() {
    std::cout << "[实验一] store buffering / message-passing litmus test\n";
    platform_note();
    std::cout << "  每配置 " << kLitmusIters << " 轮; 共享变量全为 atomic, 不计数据竞争 UB\n";
    auto report = [](const char* tag, long anomaly, double ns) {
        std::cout << "    " << std::left << std::setw(22) << tag << std::right
                  << " 异常次数=" << anomaly
                  << ", 耗时=" << (ns / 1e6) << " ms\n";
    };
    double ns = 0.0;
    long b = 0;

    b = run_mp_litmus<std::memory_order_relaxed, std::memory_order_relaxed>(ns);
    report("MP / relaxed", b, ns);
    b = run_mp_litmus<std::memory_order_release, std::memory_order_acquire>(ns);
    report("MP / release-acquire", b, ns);
    b = run_mp_litmus<std::memory_order_seq_cst, std::memory_order_seq_cst>(ns);
    report("MP / seq_cst", b, ns);

    b = run_sb_litmus<std::memory_order_relaxed, std::memory_order_relaxed>(ns);
    report("SB / relaxed", b, ns);
    b = run_sb_litmus<std::memory_order_release, std::memory_order_acquire>(ns);
    report("SB / release-acquire", b, ns);
    b = run_sb_litmus<std::memory_order_seq_cst, std::memory_order_seq_cst>(ns);
    report("SB / seq_cst", b, ns);
    std::cout << "  说明: MP 异常 = 读到 flag=1 但 data 旧值; SB 异常 = 两个读者都读到 0。\n";
    std::cout << "        ARM 弱序'允许' relaxed 出现上述结果, 但能否观察取决于实现/时序, 见 §5。\n";
}

// ---------- 实验二: 正确的发布-订阅(非原子 payload + release/acquire) ----------
struct Payload {
    std::uint64_t a, b, c, d;
};

Payload make_payload(int r) {
    const std::uint64_t x = static_cast<std::uint64_t>(r);
    return Payload{x, x * 2 + 1, x * 3 + 7, x ^ 0x9e3779b97f4a7c15ULL};
}

std::uint64_t checksum(const Payload& p) { return p.a ^ p.b ^ p.c ^ p.d; }

void experiment_two() {
    std::cout << "[实验二] 正确的发布-订阅模式: 非原子 payload + release/acquire\n";
    constexpr int kRounds = 2000;
    alignas(128) std::atomic<int> seq{0};       // 发布序号, 0 = 未发布
    alignas(128) std::atomic<int> consumed{0};  // 消费确认, 供发布者安全覆盖 payload
    Payload payload{};                          // 非原子! 靠 seq 的 release/acquire 才无数据竞争
    long failures = 0;
    std::uint64_t sum = 0;

    auto producer = [&] {
        for (int r = 1; r <= kRounds; ++r) {
            // 等上一轮消费完成, 才能覆盖非原子 payload
            while (consumed.load(std::memory_order_acquire) < r - 1) cpu_relax();
            payload = make_payload(r);
            seq.store(r, std::memory_order_release);  // 发布
        }
    };
    auto consumer = [&] {
        for (int r = 1; r <= kRounds; ++r) {
            while (seq.load(std::memory_order_acquire) < r) cpu_relax();
            Payload got = payload;  // acquire 之后读, 与 release 建立 happens-before
            Payload want = make_payload(r);
            if (got.a != want.a || got.b != want.b || got.c != want.c || got.d != want.d) {
                ++failures;
            }
            sum += checksum(got);
            consumed.store(r, std::memory_order_release);
        }
    };

    std::thread tp(producer), tc(consumer);
    tp.join();
    tc.join();

    std::uint64_t expected_sum = 0;
    for (int r = 1; r <= kRounds; ++r) expected_sum += checksum(make_payload(r));
    std::cout << "  轮数=" << kRounds << ", payload 完整性校验失败=" << failures << " 次\n";
    std::cout << "  checksum 累加=" << sum << ", 期望=" << expected_sum
              << " -> " << yn(sum == expected_sum) << "\n";
    std::cout << "  说明: 若把 seq 改成 relaxed, 非原子 payload 即构成数据竞争(UB), 本例不那样写。\n";
}

// ---------- 实验三: fetch_add 吞吐(relaxed / acq_rel / seq_cst × 1/2/4 线程) ----------
template <std::memory_order Ord>
double bench_once(int nthreads, int ops) {
    alignas(128) std::atomic<std::uint64_t> counter{0};
    std::atomic<int> start{0}, ready{0};
    std::vector<std::thread> ts;
    ts.reserve(static_cast<std::size_t>(nthreads));
    for (int t = 0; t < nthreads; ++t) {
        ts.emplace_back([&] {
            ready.fetch_add(1, std::memory_order_release);
            while (start.load(std::memory_order_acquire) == 0) cpu_relax();
            for (int i = 0; i < ops; ++i) counter.fetch_add(1, Ord);
        });
    }
    while (ready.load(std::memory_order_acquire) < nthreads) cpu_relax();
    auto t0 = Clock::now();
    start.store(1, std::memory_order_release);
    for (auto& th : ts) th.join();
    auto t1 = Clock::now();
    const std::uint64_t expect = static_cast<std::uint64_t>(nthreads) * ops;
    if (counter.load(std::memory_order_relaxed) != expect) {
        std::cerr << "  [warn] fetch_add 计数校验失败\n";
    }
    return ns_between(t0, t1) / (static_cast<double>(nthreads) * ops);
}

template <std::memory_order Ord>
double measure(int nthreads, int ops) {
    bench_once<Ord>(nthreads, ops / 10);  // warmup
    std::vector<double> samples;
    for (int k = 0; k < 5; ++k) samples.push_back(bench_once<Ord>(nthreads, ops));
    return median_of(samples);
}

void experiment_three() {
    std::cout << "[实验三] 原子 fetch_add 吞吐(ns/op), warmup 1 次 + 程序内 5 次取中位数\n";
    constexpr int kOps = 1000000;
    std::cout << "  每线程 " << kOps << " 次 fetch_add; RMW 的 release-acquire 档用 acq_rel\n";
    auto row = [](const char* name, double t1, double t2, double t4) {
        std::cout << "    " << std::left << std::setw(22) << name << std::right
                  << " 1线程=" << t1 << "  2线程=" << t2 << "  4线程=" << t4 << " ns/op\n";
    };
    row("relaxed",
        measure<std::memory_order_relaxed>(1, kOps),
        measure<std::memory_order_relaxed>(2, kOps),
        measure<std::memory_order_relaxed>(4, kOps));
    row("release-acquire",
        measure<std::memory_order_acq_rel>(1, kOps),
        measure<std::memory_order_acq_rel>(2, kOps),
        measure<std::memory_order_acq_rel>(4, kOps));
    row("seq_cst",
        measure<std::memory_order_seq_cst>(1, kOps),
        measure<std::memory_order_seq_cst>(2, kOps),
        measure<std::memory_order_seq_cst>(4, kOps));
}

// ---------- 实验四: 原子属性 / compare_exchange 失败序 / weak 伪失败 ----------
struct Big {
    std::uint64_t a[4];
};

void experiment_four() {
    std::cout << "[实验四] 原子属性 / compare_exchange 失败序 / weak 伪失败\n";
    // 编译期属性: is_always_lock_free 是 constexpr(本机 arm64 编译通过即证明成立)。
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free,
                  "64 位平台上 uint64_t 原子预期 lock-free(本机 arm64 验证)");
    static_assert(std::is_trivially_copyable_v<Big>, "Big 须可平凡复制");

    std::atomic<int> ai{0};
    std::atomic<std::uint64_t> au{0};
    std::atomic<Big> abig{};
    std::cout << "  atomic<int>:       is_always_lock_free=" << std::atomic<int>::is_always_lock_free
              << ", is_lock_free()=" << ai.is_lock_free() << ", sizeof=" << sizeof(ai) << "\n";
    std::cout << "  atomic<uint64_t>:  is_always_lock_free="
              << std::atomic<std::uint64_t>::is_always_lock_free
              << ", is_lock_free()=" << au.is_lock_free() << ", sizeof=" << sizeof(au) << "\n";
    std::cout << "  atomic<Big(32B)>:  is_lock_free()=" << abig.is_lock_free()
              << ", sizeof=" << sizeof(abig) << " (非 lock-free 时库用内部锁实现)\n";

    // 合法失败序: failure 不能是 release/acq_rel, 且不能强于 success 的 acquire 部分。
    std::atomic<int> v{5};
    int e = 5;
    bool ok1 = v.compare_exchange_strong(e, 6, std::memory_order_release, std::memory_order_relaxed);
    e = 6;
    bool ok2 = v.compare_exchange_strong(e, 7, std::memory_order_acq_rel, std::memory_order_acquire);
    e = 7;
    bool ok3 = v.compare_exchange_strong(e, 8, std::memory_order_seq_cst, std::memory_order_seq_cst);
    std::cout << "  合法失败序组合: (release,relaxed)=" << yn(ok1)
              << "  (acq_rel,acquire)=" << yn(ok2)
              << "  (seq_cst,seq_cst)=" << yn(ok3) << "\n";
    std::cout << "  非法(UB,不执行): failure=release/acq_rel; 或 failure 强于 success"
                 " (如 success=relaxed, failure=seq_cst)\n";

    // weak 的 spurious failure: 单线程无其它写者, 任何一次失败都只能是伪失败。
    std::atomic<std::uint64_t> w{0};
    std::atomic<std::uint64_t> s{0};
    long weak_retries = 0, strong_retries = 0;
    constexpr int kCas = 100000;
    for (int i = 0; i < kCas; ++i) {
        std::uint64_t expect = w.load(std::memory_order_relaxed);
        while (!w.compare_exchange_weak(expect, expect + 1,
                                        std::memory_order_acq_rel,
                                        std::memory_order_relaxed)) {
            ++weak_retries;
        }
    }
    for (int i = 0; i < kCas; ++i) {
        std::uint64_t expect = s.load(std::memory_order_relaxed);
        while (!s.compare_exchange_strong(expect, expect + 1,
                                          std::memory_order_acq_rel,
                                          std::memory_order_relaxed)) {
            ++strong_retries;
        }
    }
    std::cout << "  CAS 循环 " << kCas << " 次: weak 重试(伪失败)=" << weak_retries
              << ", strong 重试=" << strong_retries
              << ", 终值 w=" << w.load() << " s=" << s.load() << "\n";
}

}  // namespace

int main() {
    std::cout << std::fixed << std::setprecision(2);

    std::cout << "== 内存序与原子操作（Memory Ordering & Atomics）==\n";
    experiment_one();
    experiment_two();
    experiment_three();
    experiment_four();
    return 0;
}
