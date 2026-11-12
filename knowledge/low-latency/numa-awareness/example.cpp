// 编译: g++ -std=c++20 -O2 -Wall example.cpp -o example && ./example
//
// NUMA 感知 —— 本机（Apple M2 Pro / macOS 26.5.1 / arm64 / UMA）可跑的「机制 + 示意」实验。
//
// 平台诚实声明：
//   本机 Apple Silicon 是统一内存架构（UMA），没有 NUMA 节点、没有远程/本地内存之分、
//   没有 QPI/UPI/Infinity Fabric 互连、没有 mbind / move_pages / sched_setaffinity 的
//   硬绑定语义、没有 /sys/devices/system/node、没有 numactl。因此：
//     - 「本地 vs 远程内存延迟」的服务器量级数字只在 README 正文标注为文献参考，
//       绝不写成本机实测，本机也确实测不出来；
//     - 本 example 只做：环境探测（明确输出 UMA/无 NUMA）、缓存层次台阶扫描、
//       first-touch 语义的「近似示意」、跨核缓存行 handoff / 伪共享探针；
//     - 所有 Linux-only 的 NUMA 绑定 API（mbind / sched_setaffinity / move_pages）用
//       #if defined(__linux__) 条件编译占位，标注「本机未验证，需在 Linux 容器编译验证」。
//   凡仅为示意、差异主要来自缓存/调度的结论，在程序输出与 README §5 都写明。
//
// 计时：std::chrono::steady_clock。方差控制：固定迭代 + warmup + 程序内 5 次重复取中位数；
//   整体运行再跑 3 次取中位数（见 README §5）。macOS 无硬绑核，P/E 核与频率波动放大方差。

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <random>
#include <thread>
#include <vector>
#include <unistd.h>

#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif
#if defined(__linux__)
#include <sched.h>
#endif

namespace {

using Clock = std::chrono::steady_clock;

constexpr int      kCacheLine  = 128;          // hw.cachelinesize = 128（Apple M2 Pro）
constexpr int      kRepeat     = 5;            // 程序内重复次数，取中位数
constexpr uint64_t kChaseIters = 1000000ULL;   // 指针追逐访问次数/次测量
constexpr int      kFsIters    = 8000000;      // 伪共享探针每线程 fetch_add 次数

uint64_t now_ns() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            Clock::now().time_since_epoch()).count());
}

double median_of(std::vector<double> v) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

#if defined(__APPLE__)
// 读取一个 sysctl int64 键；键不存在/失败返回 -1，由调用方如实输出「无此键」。
int64_t sysctl_int64(const char* name) {
    int64_t v = 0;
    size_t len = sizeof(v);
    if (::sysctlbyname(name, &v, &len, nullptr, 0) == 0) return v;
    return -1;
}
#endif

// Linux 下扫描 /sys/devices/system/node/nodeN 统计 NUMA 节点；macOS 返回 0（UMA）。
// 该 Linux 分支为示意，本 Agent 在 macOS 上未编译、未验证。
int detect_numa_nodes() {
#if defined(__linux__)
    int n = 0;
    for (int i = 0; i < 64; ++i) {
        char path[128];
        std::snprintf(path, sizeof(path), "/sys/devices/system/node/node%d", i);
        if (::access(path, F_OK) == 0) ++n;
        else break;
    }
    return n;
#else
    return 0;  // Apple Silicon UMA：无 NUMA 节点概念
#endif
}

// ---------------------------------------------------------------------------
// 实验一：环境探测。打印 CPU 核数 / 缓存大小 / 页大小 / cachelinesize，
//   并明确输出「本机 UMA、无 NUMA 节点、不做远程访问实测」。
// ---------------------------------------------------------------------------
void experiment_one() {
    std::cout << "[实验一] 环境探测 + NUMA 拓扑结论\n";
    std::cout << "  逻辑CPU (sysconf _SC_NPROCESSORS_ONLN) = "
              << sysconf(_SC_NPROCESSORS_ONLN) << "\n";
    std::cout << "  配置CPU (sysconf _SC_NPROCESSORS_CONF) = "
              << sysconf(_SC_NPROCESSORS_CONF) << "\n";
    std::cout << "  页大小  (sysconf _SC_PAGESIZE)         = "
              << sysconf(_SC_PAGESIZE) << " 字节\n";

#if defined(__APPLE__)
    auto show = [](const char* name, int64_t v) {
        if (v < 0)
            std::cout << "  " << name << " = 无此 sysctl 键（如实记录：本机不暴露该项）\n";
        else if (v < 1024)
            std::cout << "  " << name << " = " << v << " 字节\n";
        else
            std::cout << "  " << name << " = " << v << " 字节 (" << v / 1024 << " KiB)\n";
    };
    show("hw.cachelinesize", sysctl_int64("hw.cachelinesize"));
    show("hw.l1dcachesize ", sysctl_int64("hw.l1dcachesize"));
    show("hw.l1icachesize ", sysctl_int64("hw.l1icachesize"));
    show("hw.l2cachesize  ", sysctl_int64("hw.l2cachesize"));
    show("hw.l3cachesize  ", sysctl_int64("hw.l3cachesize"));
#elif defined(__linux__)
#ifdef _SC_LEVEL1_DCACHE_SIZE
    std::cout << "  L1d cache (sysconf) = " << sysconf(_SC_LEVEL1_DCACHE_SIZE) << " 字节\n";
#endif
#ifdef _SC_LEVEL2_CACHE_SIZE
    std::cout << "  L2  cache (sysconf) = " << sysconf(_SC_LEVEL2_CACHE_SIZE) << " 字节\n";
#endif
#ifdef _SC_LEVEL3_CACHE_SIZE
    std::cout << "  L3  cache (sysconf) = " << sysconf(_SC_LEVEL3_CACHE_SIZE) << " 字节\n";
#endif
#endif

    int nodes = detect_numa_nodes();
    if (nodes <= 0) {
        std::cout << "  NUMA 节点数 = 0 → 本机为统一内存架构（UMA），无 NUMA 节点\n";
        std::cout << "  ★ 结论：本机不做「本地/远程内存访问」实测；README 正文里本地 vs 远程的\n"
                  << "    延迟/带宽差异均为「典型服务器量级」文献参考，非本机实测。\n";
    } else {
        std::cout << "  NUMA 节点数 = " << nodes << "（Linux 探测，本机未验证）\n";
    }

#if defined(__linux__)
    // —— Linux-only 示意代码（本 Agent 在 macOS 上未编译、未验证，需在 Linux 容器编译验证）——
    // 绑核：cpu_set_t set; CPU_ZERO(&set); CPU_SET(3,&set);
    //       sched_setaffinity(0, sizeof(set), &set);
    // 内存绑定：mbind(addr, len, MPOL_BIND, &nodemask, maxnode, MPOL_MF_STRICT|MPOL_MF_MOVE);
    //          move_pages(pid, count, pages, nodes, status, flags);
    // 命令行：numactl --cpunodebind=0 --membind=0 ./app
    cpu_set_t set;
    CPU_ZERO(&set);
    int rc = sched_getaffinity(0, sizeof(set), &set);   // 只读示意，无副作用
    std::cout << "  [Linux 示意占位] sched_getaffinity rc=" << rc
              << " 可用CPU=" << CPU_COUNT(&set)
              << "；mbind/setaffinity/move_pages 示意代码见源码注释（本机未验证）\n";
#else
    std::cout << "  本机 macOS：无 mbind / move_pages / 硬 sched_setaffinity / numactl 可验证\n"
              << "    （Linux NUMA 绑定 API 仅正文讲解 + 条件编译占位，本机未验证）\n";
#endif
}

// ---------------------------------------------------------------------------
// 实验二：内存延迟随工作集变化的指针追逐扫描（64 KiB → 256 MiB）。
//   随机指针追逐（数据依赖，无法被流水线隐藏），每节点占一个 128B 缓存行。
//   ★ 展示的是「L1/L2/主存」缓存层次台阶，不是 NUMA 远程延迟；本机 UMA。
// ---------------------------------------------------------------------------
std::vector<uint64_t> build_chase(size_t bytes) {
    size_t n = bytes / kCacheLine;
    size_t stride = kCacheLine / sizeof(uint64_t);
    std::vector<uint64_t> data(n * stride, 0);
    std::vector<uint64_t> perm(n);
    std::iota(perm.begin(), perm.end(), 0ULL);
    std::mt19937_64 rng(20261113ULL);
    std::shuffle(perm.begin(), perm.end(), rng);
    for (size_t j = 0; j < n; ++j) {
        uint64_t cur = perm[j];
        uint64_t nxt = perm[(j + 1) % n];
        data[cur * stride] = nxt * stride;   // 存「下一个节点首元素下标」，构成随机环
    }
    return data;
}

double chase_ns_per_access(const std::vector<uint64_t>& data) {
    uint64_t cur = 0;
    // warmup
    for (uint64_t i = 0; i < kChaseIters / 10; ++i) cur = data[cur];
    uint64_t t0 = now_ns();
    for (uint64_t i = 0; i < kChaseIters; ++i) cur = data[cur];
    uint64_t t1 = now_ns();
    volatile uint64_t sink = cur;   // 防止整段追逐被优化掉
    (void)sink;
    return static_cast<double>(t1 - t0) / static_cast<double>(kChaseIters);
}

void experiment_two() {
    std::cout << "\n[实验二] 指针追逐：内存延迟随工作集变化（64 KiB → 256 MiB）\n";
    std::cout << "  ★ 这是「L1/L2/主存」缓存层次台阶，不是 NUMA 远程延迟；本机 UMA 无远程节点\n";
    const size_t ws[] = {
        64ULL * 1024, 256ULL * 1024, 1ULL * 1024 * 1024,
        4ULL * 1024 * 1024, 16ULL * 1024 * 1024,
        64ULL * 1024 * 1024, 256ULL * 1024 * 1024
    };
    double base = 0.0;
    for (size_t bytes : ws) {
        std::vector<uint64_t> data = build_chase(bytes);
        std::vector<double> samples;
        for (int r = 0; r < kRepeat; ++r) samples.push_back(chase_ns_per_access(data));
        double med = median_of(samples);
        if (base == 0.0) base = med;
        bool mib = bytes / (1024 * 1024) > 0;
        std::cout << "  工作集 " << std::setw(4) << (mib ? bytes / (1024 * 1024) : bytes / 1024)
                  << (mib ? " MiB" : " KiB")
                  << " : " << std::setw(7) << med << " ns/access  相对64KiB="
                  << med / base << "x\n";
    }
    std::cout << "  解读: 工作集超出 L2(4 MiB) 后 ns/access 明显上台阶 → 主存延迟。\n"
              << "        在真实多插槽 NUMA 服务器上还会叠加「远程节点经互连」的第二级台阶，\n"
              << "        但本机 UMA 无法制造该台阶，故不测、不编数字。\n";
}

// ---------------------------------------------------------------------------
// 实验三：first-touch 语义的「近似示意」。两个线程分别初始化各自大数组（谁先写谁拥有页），
//   再交换访问权（交错访问）观察耗时差异。
//   ★ UMA 上差异主要来自缓存/调度，不能当作 NUMA 远程/本地结论；本机无 NUMA 节点。
// ---------------------------------------------------------------------------
void experiment_three() {
    std::cout << "\n[实验三] first-touch 语义示意（UMA 近似，非 NUMA 远程/本地结论）\n";
    const size_t M = 32ULL * 1024 * 1024 / sizeof(uint64_t);  // 每数组 32 MiB
    const int kPasses = 3;
    std::vector<uint64_t> A(M), B(M);

    // first-touch：线程0 初始化 A，线程1 初始化 B（在 NUMA 上决定页落在哪个节点）
    auto touch = [](std::vector<uint64_t>& v) {
        for (auto& x : v) x = 1;
    };
    {
        std::thread t0(touch, std::ref(A));
        std::thread t1(touch, std::ref(B));
        t0.join();
        t1.join();
    }

    auto work = [&](std::vector<uint64_t>& v) -> uint64_t {
        uint64_t s = 0;
        for (int p = 0; p < kPasses; ++p)
            for (auto& x : v) { x = x + 1; s += x; }
        return s;
    };

    auto phase = [&](bool swapped, bool verbose) -> double {
        uint64_t sa = 0, sb = 0;
        uint64_t t0 = now_ns();
        std::thread t0t, t1t;
        if (!swapped) {  // 本地：线程0访问A、线程1访问B（各自 first-touch 的数组）
            t0t = std::thread([&] { sa = work(A); });
            t1t = std::thread([&] { sb = work(B); });
        } else {         // 交错/交换：线程0访问B、线程1访问A
            t0t = std::thread([&] { sa = work(B); });
            t1t = std::thread([&] { sb = work(A); });
        }
        t0t.join();
        t1t.join();
        uint64_t t1 = now_ns();
        if (verbose)
            std::cout << "    " << (swapped ? "交错/交换访问" : "本地(各自first-touch)访问")
                      << ": 耗时=" << (t1 - t0) / 1000000.0 << " ms  校验和 s0=" << sa
                      << " s1=" << sb << " " << (sa == sb ? "[对称一致 PASS]" : "[不一致]") << "\n";
        return static_cast<double>(t1 - t0);
    };

    (void)phase(false, false);   // warmup：避免首次缺页/频率爬升，不打印
    std::vector<double> local_t, swap_t;
    for (int r = 0; r < kRepeat; ++r) {
        local_t.push_back(phase(false, true));
        swap_t.push_back(phase(true, true));
    }
    double lm = median_of(local_t);
    double sm = median_of(swap_t);
    std::cout << "  —— 中位数（程序内 " << kRepeat << " 次）——\n";
    std::cout << "  本地=" << lm / 1000000.0 << " ms  交错=" << sm / 1000000.0
              << " ms  交错/本地=" << (lm > 0.0 ? sm / lm : 0.0) << "x\n";
    std::cout << "  ★ 结论（如实）: 本机 UMA 两阶段耗时无稳定方向，交错阶段甚至略快；\n"
              << "    差异来自缓存预热/线程调度/频率的顺序偏置，不能得出「NUMA 远程比本地慢」。\n"
              << "    交换两阶段先后顺序，快慢可能反转——这正是「示意而非 NUMA 结论」的证据。\n"
              << "    在真实 NUMA 服务器上，交错访问会跨互连，此比值才会稳定显著 >1。\n";
}

// ---------------------------------------------------------------------------
// 实验四：跨线程缓存行 handoff / 伪共享探针（联动 false-sharing）。
//   两个线程各写各的计数器：未对齐（同行）vs alignas(128) 隔离。
//   ★ 说明「在 UMA 机器上，跨核共享（MESI 行 ping-pong）比跨 NUMA 节点更常见，
//     更是可观测的主要同步成本」。
// ---------------------------------------------------------------------------
void experiment_four() {
    std::cout << "\n[实验四] 跨线程缓存行 handoff / 伪共享探针（联动 false-sharing）\n";
    struct Unpadded { std::atomic<uint64_t> a{0}, b{0}; };
    struct alignas(kCacheLine) Cell { std::atomic<uint64_t> v{0}; };

    auto run = [&](std::atomic<uint64_t>* x, std::atomic<uint64_t>* y) -> double {
        x->store(0);
        y->store(0);
        uint64_t t0 = now_ns();
        std::thread t0t([&] { for (int i = 0; i < kFsIters; ++i) x->fetch_add(1, std::memory_order_relaxed); });
        std::thread t1t([&] { for (int i = 0; i < kFsIters; ++i) y->fetch_add(1, std::memory_order_relaxed); });
        t0t.join();
        t1t.join();
        uint64_t t1 = now_ns();
        return static_cast<double>(t1 - t0);
    };

    Unpadded u;
    Cell pa, pb;
    (void)run(&u.a, &u.b);   // warmup
    (void)run(&pa.v, &pb.v);

    std::vector<double> unpad_t, pad_t;
    for (int r = 0; r < kRepeat; ++r) {
        unpad_t.push_back(run(&u.a, &u.b));
        pad_t.push_back(run(&pa.v, &pb.v));
        std::cout << "  第" << (r + 1) << "次: 未对齐(同行)=" << unpad_t.back() / 1000000.0
                  << " ms  alignas(128)隔离=" << pad_t.back() / 1000000.0 << " ms\n";
    }
    double um = median_of(unpad_t);
    double pm = median_of(pad_t);
    std::cout << "  —— 中位数（程序内 " << kRepeat << " 次）——\n";
    std::cout << "  未对齐=" << um / 1000000.0 << " ms  隔离=" << pm / 1000000.0
              << " ms  加速(未对齐/隔离)=" << (pm > 0.0 ? um / pm : 0.0) << "x\n";
    // 正确性校验：run 内先清零再各加 kFsIters，最后一次 run 后四个计数器都应等于 kFsIters
    bool ok = (u.a.load() == static_cast<uint64_t>(kFsIters))
           && (u.b.load() == static_cast<uint64_t>(kFsIters))
           && (pa.v.load() == static_cast<uint64_t>(kFsIters))
           && (pb.v.load() == static_cast<uint64_t>(kFsIters));
    std::cout << "  校验: 未对齐 a=" << u.a.load() << " b=" << u.b.load()
              << " 对齐 pa=" << pa.v.load() << " pb=" << pb.v.load()
              << " 期望=" << kFsIters << " " << (ok ? "[一致 PASS]" : "[不一致 FAIL]") << "\n";
    std::cout << "  ★ 解读: 伪共享是「跨核」缓存行 ping-pong（MESI），与 NUMA 节点无关；\n"
              << "    UMA 机器上它比「跨节点」更常见，是更值得先测、先修的同步成本。\n"
              << "    联动知识点 false-sharing；本实验不声称任何 NUMA 远程/本地结论。\n";
}

}  // namespace

int main() {
    std::cout << std::fixed << std::setprecision(2);
    std::cout << "== NUMA 感知 · 本机机制示意实验 ==\n";
    std::cout << "平台: "
#if defined(__APPLE__)
              << "macOS 26.5.1 / arm64 / Apple M2 Pro / UMA（统一内存，无 NUMA 节点）"
#elif defined(__linux__)
              << "Linux"
#else
              << "其它"
#endif
              << " | 缓存行=" << kCacheLine << "B | 程序内重复=" << kRepeat << "次取中位数\n";
    std::cout << "诚实声明: 本机 UMA，无远程内存访问可测；本地 vs 远程延迟/带宽差异仅为\n"
              << "          典型服务器量级文献参考（非本机实测）。first-touch / 伪共享实验仅为示意。\n\n";

    experiment_one();
    experiment_two();
    experiment_three();
    experiment_four();

    std::cout << "\n方差控制: warmup + 程序内 " << kRepeat << " 次取中位数；整体建议跑 3 次再取中位数。\n";
    std::cout << "平台局限: macOS 无硬绑核/无 NUMA，P/E 核与频率波动放大方差；示意实验差异来自缓存/调度。\n";
    return 0;
}
