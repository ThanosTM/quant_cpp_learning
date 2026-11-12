// 编译: g++ -std=c++20 -O2 -Wall example.cpp -o example && ./example
//
// 内核旁路与网卡调优 —— 本机（Apple M2 Pro / macOS 26.5.1 / arm64 / UMA）可跑的「机制对照」实验。
//
// 平台诚实声明：
//   本机没有 NUMA 节点、没有硬 CPU 亲和性、没有 DPDK / Solarflare Onload / AF_XDP /
//   PACKET_MMAP / SO_BUSY_POLL / /proc / IRQ 亲和性可调接口。所有 Linux/生产专属特性
//   只在正文讲解 + 条件编译占位（见实验四），明确标注「本机未验证」，绝不冒充实测。
//   本 example 只用跨平台的 socketpair / pipe / std::thread / std::atomic 做「机制对照」：
//     实验一：内核 socket 路径里的「阻塞 recv(唤醒)」 vs 「非阻塞 recv + 用户态忙轮询」；
//     实验二：共享内存 + release/acquire 原子标志，模拟 bypass 的用户态 polling 数据面；
//     实验三：系统调用/唤醒成本的下限探针，量化「内核路径固定开销」；
//     实验四：本机 socket 选项探测（如实输出成功/失败）+ Linux 生产特性占位。
//
// 计时：std::chrono::steady_clock 测延迟；clock_gettime(CLOCK_THREAD_CPUTIME_ID) 测线程 CPU 时间。
// 方差控制：固定迭代次数（绝不死等，含 30s 全局超时兜底）+ warmup + 程序内 5 次重复取中位数；
//   整体运行再跑 3 次取中位数（见 README §5）。macOS 无硬绑核，P/E 核与频率波动会放大方差。

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <iomanip>
#include <iostream>
#include <thread>
#include <vector>
#include <sys/socket.h>
#include <unistd.h>

namespace {

using Clock = std::chrono::steady_clock;

constexpr int      kCacheLine       = 128;                 // hw.cachelinesize = 128（Apple M2 Pro）
constexpr int      kNMsg            = 8000;                // 每轮 ping-pong 消息数（固定迭代，不死等）
constexpr int      kRepeat          = 5;                   // 程序内重复次数，取中位数
constexpr uint64_t kGlobalTimeoutNs = 30000000000ULL;     // 30s 全局兜底，绝对防止死等
constexpr uint64_t kPayloadXor      = 0x9E3779B97F4A7C15ULL;

uint64_t now_ns() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            Clock::now().time_since_epoch()).count());
}

// 线程 CPU 时间（POSIX；macOS 10.12+ / Linux 均支持），用于量化 busy-poll 的 CPU 占用。
// 某些平台若无该 clock id，回退到进程级 clock()（精度较低，仅保证可编译）。
uint64_t cpu_time_ns() {
#if defined(CLOCK_THREAD_CPUTIME_ID)
    struct timespec ts{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0) {
        return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL
             + static_cast<uint64_t>(ts.tv_nsec);
    }
#endif
    return static_cast<uint64_t>(static_cast<double>(clock()) / CLOCKS_PER_SEC * 1e9);
}

double percentile(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    double idx = p / 100.0 * static_cast<double>(v.size() - 1);
    std::size_t lo = static_cast<std::size_t>(idx);
    std::size_t hi = std::min(lo + 1, v.size() - 1);
    double frac = idx - static_cast<double>(lo);
    return v[lo] * (1.0 - frac) + v[hi] * frac;
}

double median_of(std::vector<double> v) {
    return percentile(std::move(v), 50.0);
}

uint64_t expect_checksum(int nmsg) {
    uint64_t s = 0;
    for (int i = 1; i <= nmsg; ++i) {
        s += (kPayloadXor ^ static_cast<uint64_t>(i));
    }
    return s;
}

struct Msg {
    uint64_t t0;       // producer 发送时刻（ns）
    uint64_t seq;      // 序号
    uint64_t payload;  // 校验用确定性数据
};

struct Result {
    double   p50_ns   = 0.0;
    double   p99_ns   = 0.0;
    double   cpu_ratio = 0.0;   // consumer 线程 CPU 时间 / wall 时间（1.0 ≈ 占满一核）
    uint64_t spin_count = 0;    // 忙轮询无效探测次数（EAGAIN）
    uint64_t fallback  = 0;     // 超时/兜底触发次数（正常应为 0）
    uint64_t checksum  = 0;     // 收到的 payload 累加，用于正确性校验
};

Result median_result(const std::vector<Result>& rs) {
    Result m{};
    if (rs.empty()) return m;
    std::vector<double> p50, p99, cpu;
    for (const auto& r : rs) {
        p50.push_back(r.p50_ns);
        p99.push_back(r.p99_ns);
        cpu.push_back(r.cpu_ratio);
    }
    m.p50_ns    = median_of(p50);
    m.p99_ns    = median_of(p99);
    m.cpu_ratio = median_of(cpu);
    m.spin_count = 0;
    m.fallback   = 0;
    for (const auto& r : rs) { m.spin_count += r.spin_count; m.fallback += r.fallback; }
    m.checksum   = rs.back().checksum;
    return m;
}

enum class WaitMode { Blocking, BusyPoll };

// ---------------------------------------------------------------------------
// 实验一：同一 socketpair 上，consumer 用「阻塞 recv（内核唤醒）」或
//         「非阻塞 recv + 用户态忙轮询」接收，逐条测单程延迟与 CPU 占用。
// socketpair(AF_UNIX, SOCK_DGRAM) 仍走内核 socket 缓冲区 + 系统调用，但本机可跑，
// 用来对照「是否睡眠等待唤醒」这一内核关键路径差异。
// ---------------------------------------------------------------------------
Result run_socket_path(WaitMode mode) {
    int sp[2];
    if (::socketpair(AF_UNIX, SOCK_DGRAM, 0, sp) != 0) {
        std::cerr << "  socketpair 失败: " << std::strerror(errno) << "\n";
        return {};
    }

    std::vector<double> lat;
    lat.reserve(kNMsg);
    std::atomic<uint64_t> spin_total{0};
    std::atomic<uint64_t> fallback_total{0};
    uint64_t checksum = 0;
    uint64_t c_cpu_begin = 0, c_cpu_end = 0, c_wall_begin = 0, c_wall_end = 0;
    uint64_t deadline = now_ns() + kGlobalTimeoutNs;

    std::thread consumer([&] {
        c_wall_begin = now_ns();
        c_cpu_begin  = cpu_time_ns();
        uint64_t spin = 0;
        for (int i = 1; i <= kNMsg; ++i) {
            Msg m{};
            if (mode == WaitMode::Blocking) {
                // 阻塞：线程进入内核睡眠，数据到达后被唤醒、重新被调度
                ssize_t r = ::recv(sp[1], &m, sizeof(m), 0);
                if (r != static_cast<ssize_t>(sizeof(m))) break;
            } else {
                // 忙轮询：不睡眠，纯用户态反复 recv(MSG_DONTWAIT) 探测
                for (;;) {
                    ssize_t r = ::recv(sp[1], &m, sizeof(m), MSG_DONTWAIT);
                    if (r == static_cast<ssize_t>(sizeof(m))) break;
                    spin_total.fetch_add(1, std::memory_order_relaxed);
                    // 每 1024 次探测检查一次全局超时，绝对防止死等
                    if ((++spin & 1023ULL) == 0 && now_ns() > deadline) {
                        fallback_total.fetch_add(1, std::memory_order_relaxed);
                        // 退化为一次阻塞 recv 拿数据，保证本轮收尾
                        if (::recv(sp[1], &m, sizeof(m), 0) != static_cast<ssize_t>(sizeof(m))) break;
                        break;
                    }
                }
            }
            uint64_t t1 = now_ns();
            lat.push_back(static_cast<double>(t1 - m.t0));
            checksum += m.payload;
            uint64_t ack = static_cast<uint64_t>(i);
            (void)::send(sp[1], &ack, sizeof(ack), 0);
        }
        c_cpu_end  = cpu_time_ns();
        c_wall_end = now_ns();
    });

    for (int i = 1; i <= kNMsg; ++i) {
        Msg m{};
        m.t0      = now_ns();
        m.seq     = static_cast<uint64_t>(i);
        m.payload = kPayloadXor ^ static_cast<uint64_t>(i);
        (void)::send(sp[0], &m, sizeof(m), 0);
        uint64_t ack = 0;
        (void)::recv(sp[0], &ack, sizeof(ack), 0);  // 等 ack，保证「一次只有一条在飞」
    }

    consumer.join();
    ::close(sp[0]);
    ::close(sp[1]);

    Result res{};
    res.p50_ns    = percentile(lat, 50.0);
    res.p99_ns    = percentile(lat, 99.0);
    double wall   = static_cast<double>(c_wall_end - c_wall_begin);
    res.cpu_ratio = wall > 0.0 ? static_cast<double>(c_cpu_end - c_cpu_begin) / wall : 0.0;
    res.spin_count = spin_total.load();
    res.fallback   = fallback_total.load();
    res.checksum   = checksum;
    return res;
}

Result experiment_one() {
    std::cout << "[实验一] 内核 socket 路径：阻塞 recv（唤醒） vs 非阻塞 recv + 用户态忙轮询\n";
    std::cout << "  每条消息一次 ping-pong；单程延迟 = consumer 收到时刻 - producer 发送时刻\n";
    std::cout << "  CPU占用 = consumer 线程CPU时间 / wall（1.0≈占满一核），延迟单位 µs\n";

    // warmup：预热 socket/调度/频率，不记录
    (void)run_socket_path(WaitMode::Blocking);
    (void)run_socket_path(WaitMode::BusyPoll);

    std::vector<Result> bs, ps;
    for (int r = 0; r < kRepeat; ++r) {
        Result b = run_socket_path(WaitMode::Blocking);
        Result p = run_socket_path(WaitMode::BusyPoll);
        bs.push_back(b);
        ps.push_back(p);
        std::cout << "  第" << (r + 1) << "次: 阻塞 p50=" << b.p50_ns / 1000.0
                  << " p99=" << b.p99_ns / 1000.0 << "µs cpu=" << b.cpu_ratio * 100.0
                  << "% | 忙轮询 p50=" << p.p50_ns / 1000.0
                  << " p99=" << p.p99_ns / 1000.0 << "µs cpu=" << p.cpu_ratio * 100.0 << "%\n";
    }

    Result bm = median_result(bs);
    Result pm = median_result(ps);
    std::cout << "  —— 中位数（程序内 " << kRepeat << " 次）——\n";
    std::cout << "  阻塞   : p50=" << bm.p50_ns / 1000.0 << "µs p99=" << bm.p99_ns / 1000.0
              << "µs cpu=" << bm.cpu_ratio * 100.0 << "%\n";
    std::cout << "  忙轮询 : p50=" << pm.p50_ns / 1000.0 << "µs p99=" << pm.p99_ns / 1000.0
              << "µs cpu=" << pm.cpu_ratio * 100.0 << "% spin探测=" << pm.spin_count
              << " 兜底=" << pm.fallback << "\n";
    std::cout << "  p50 延迟比(阻塞/忙轮询) = "
              << (pm.p50_ns > 0.0 ? bm.p50_ns / pm.p50_ns : 0.0) << "x\n";

    uint64_t exp = expect_checksum(kNMsg);
    std::cout << "  校验和: 阻塞=" << bm.checksum << " 忙轮询=" << pm.checksum
              << " 期望=" << exp << " "
              << ((bm.checksum == exp && pm.checksum == exp) ? "[一致 PASS]" : "[不一致 FAIL]")
              << "\n";
    return bm;  // 返回阻塞路径中位数，供实验二对比
}

// ---------------------------------------------------------------------------
// 实验二：共享内存 + release/acquire 原子标志，模拟 bypass 的用户态 polling 数据面。
//   没有 socket、没有系统调用、没有内核唤醒：producer 写数据后置 flag(release)，
//   consumer 忙轮询 flag(acquire) 读到即取。两个 flag 各 alignas(128) 独占缓存行，
//   联动 false-sharing 知识点。这是「用户态驱动 + 轮询」的核心机制示意。
// ---------------------------------------------------------------------------
struct alignas(kCacheLine) Flag {
    std::atomic<uint64_t> v{0};
};

struct SharedChannel {
    Flag     req;       // producer -> consumer：置位表示数据就绪
    Flag     ack;       // consumer -> producer：置位表示已取走
    uint64_t t0      = 0;   // 由 req/ack 的 release/acquire 保护，无锁但无数据竞争
    uint64_t payload = 0;
};

Result run_sharedmem_path() {
    SharedChannel ch;
    std::vector<double> lat;
    lat.reserve(kNMsg);
    std::atomic<uint64_t> spin_total{0};
    std::atomic<uint64_t> timeout_total{0};
    uint64_t checksum = 0;
    uint64_t c_cpu_begin = 0, c_cpu_end = 0, c_wall_begin = 0, c_wall_end = 0;
    uint64_t deadline = now_ns() + kGlobalTimeoutNs;

    std::thread consumer([&] {
        c_wall_begin = now_ns();
        c_cpu_begin  = cpu_time_ns();
        uint64_t spin = 0;
        for (int i = 1; i <= kNMsg; ++i) {
            uint64_t want = static_cast<uint64_t>(i);
            bool timed_out = false;
            // 纯用户态忙轮询：原子 load，不进内核、不睡眠、不被唤醒
            while (ch.req.v.load(std::memory_order_acquire) != want) {
                spin_total.fetch_add(1, std::memory_order_relaxed);
                if ((++spin & 1023ULL) == 0 && now_ns() > deadline) { timed_out = true; break; }
            }
            if (timed_out) { timeout_total.fetch_add(1, std::memory_order_relaxed); break; }
            uint64_t t1 = now_ns();
            lat.push_back(static_cast<double>(t1 - ch.t0));
            checksum += ch.payload;
            ch.ack.v.store(want, std::memory_order_release);
        }
        c_cpu_end  = cpu_time_ns();
        c_wall_end = now_ns();
    });

    for (int i = 1; i <= kNMsg; ++i) {
        uint64_t want = static_cast<uint64_t>(i);
        ch.t0      = now_ns();
        ch.payload = kPayloadXor ^ want;
        ch.req.v.store(want, std::memory_order_release);
        uint64_t spin = 0;
        bool timed_out = false;
        while (ch.ack.v.load(std::memory_order_acquire) != want) {
            if ((++spin & 1023ULL) == 0 && now_ns() > deadline) { timed_out = true; break; }
        }
        if (timed_out) { timeout_total.fetch_add(1, std::memory_order_relaxed); break; }
    }

    consumer.join();
    Result res{};
    res.p50_ns    = percentile(lat, 50.0);
    res.p99_ns    = percentile(lat, 99.0);
    double wall   = static_cast<double>(c_wall_end - c_wall_begin);
    res.cpu_ratio = wall > 0.0 ? static_cast<double>(c_cpu_end - c_cpu_begin) / wall : 0.0;
    res.spin_count = spin_total.load();
    res.fallback   = timeout_total.load();
    res.checksum   = checksum;
    return res;
}

void experiment_two(const Result& blocking_med) {
    std::cout << "\n[实验二] 共享内存 + release/acquire 原子标志 = 用户态 polling 数据面（bypass 核心机制）\n";
    std::cout << "  无 socket / 无系统调用 / 无内核唤醒；两 flag 各 alignas(128) 独占缓存行\n";

    (void)run_sharedmem_path();  // warmup
    std::vector<Result> rs;
    for (int r = 0; r < kRepeat; ++r) {
        Result s = run_sharedmem_path();
        rs.push_back(s);
        std::cout << "  第" << (r + 1) << "次: p50=" << s.p50_ns / 1000.0
                  << "µs p99=" << s.p99_ns / 1000.0 << "µs cpu=" << s.cpu_ratio * 100.0
                  << "% spin=" << s.spin_count << " 超时=" << s.fallback << "\n";
    }
    Result sm = median_result(rs);
    std::cout << "  —— 中位数（程序内 " << kRepeat << " 次）——\n";
    std::cout << "  共享内存 polling : p50=" << sm.p50_ns / 1000.0 << "µs p99="
              << sm.p99_ns / 1000.0 << "µs cpu=" << sm.cpu_ratio * 100.0 << "%\n";
    std::cout << "  对比实验一「阻塞 socket 路径」: p50=" << blocking_med.p50_ns / 1000.0
              << "µs → 共享内存 p50=" << sm.p50_ns / 1000.0 << "µs，加速 "
              << (sm.p50_ns > 0.0 ? blocking_med.p50_ns / sm.p50_ns : 0.0) << "x\n";
    std::cout << "  （注意：共享内存 polling 同样吃满 CPU，cpu≈"
              << sm.cpu_ratio * 100.0 << "%，这就是 bypass「用 CPU 换延迟」）\n";
    uint64_t exp = expect_checksum(kNMsg);
    std::cout << "  校验和: 收到=" << sm.checksum << " 期望=" << exp << " "
              << (sm.checksum == exp ? "[一致 PASS]" : "[不一致 FAIL]") << "\n";
}

// ---------------------------------------------------------------------------
// 实验三：内核路径固定开销下限探针（ns/op）。
//   用户态读时钟 → clock_gettime → 最小系统调用 fcntl → write+read 往返，
//   逐级靠近内核，量化「进一次内核 / 一次唤醒往返」的固定开销。
// ---------------------------------------------------------------------------
void experiment_three() {
    std::cout << "\n[实验三] 内核路径固定开销下限探针（ns/op；固定迭代 + warmup + 5 次取中位数）\n";
    const int N = 100000;
    int pipefd[2];
    if (::pipe(pipefd) != 0) {
        std::cerr << "  pipe 失败: " << std::strerror(errno) << "\n";
        return;
    }
    struct timespec ts{};

    auto bench = [&](auto fn) -> double {
        volatile uint64_t sink = 0;
        for (int i = 0; i < N / 10; ++i) sink += fn();  // warmup
        std::vector<double> samples;
        for (int r = 0; r < kRepeat; ++r) {
            uint64_t t0 = now_ns();
            uint64_t s  = 0;
            for (int i = 0; i < N; ++i) s += fn();
            uint64_t t1 = now_ns();
            volatile uint64_t dummy = s;  // 防止整段循环被优化掉
            (void)dummy;
            samples.push_back(static_cast<double>(t1 - t0) / static_cast<double>(N));
        }
        return median_of(samples);
    };

    double p1 = bench([&]() -> uint64_t { return now_ns(); });  // 用户态 steady_clock
    double p2 = bench([&]() -> uint64_t {                        // clock_gettime
        (void)clock_gettime(CLOCK_MONOTONIC, &ts);
        return static_cast<uint64_t>(ts.tv_nsec);
    });
    double p3 = bench([&]() -> uint64_t {                        // 最小真实系统调用
        return static_cast<uint64_t>(::fcntl(0, F_GETFD));
    });
    double p4 = bench([&]() -> uint64_t {                        // write+read 一字节往返
        char c = 'x';
        (void)::write(pipefd[1], &c, 1);
        (void)::read(pipefd[0], &c, 1);
        return static_cast<uint64_t>(static_cast<unsigned char>(c));
    });
    ::close(pipefd[0]);
    ::close(pipefd[1]);

    std::cout << "  用户态 steady_clock::now()   : " << p1 << " ns/op\n";
    std::cout << "  clock_gettime(MONOTONIC)     : " << p2 << " ns/op\n";
    std::cout << "  fcntl(F_GETFD) 最小系统调用  : " << p3 << " ns/op\n";
    std::cout << "  write+read 一字节往返        : " << p4 << " ns/op\n";
    std::cout << "  解读: 用户态读时钟 << 系统调用 << 一次往返；收包内核路径的固定开销主要来自\n"
              << "        「系统调用 + 缓冲区 + 唤醒/调度」，bypass 正是要移走这一段。\n";
}

// ---------------------------------------------------------------------------
// 实验四：本机 socket 选项探测（如实输出成功/失败）+ Linux 生产特性占位。
// ---------------------------------------------------------------------------
void experiment_four() {
    std::cout << "\n[实验四] 本机 socket 选项探测 & Linux 生产特性占位\n";
    int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        std::cout << "  socket 创建失败: " << std::strerror(errno) << "\n";
    } else {
        int val = 0;
        socklen_t len = sizeof(val);
        if (::getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &val, &len) == 0)
            std::cout << "  SO_RCVBUF  = " << val << " 字节（本机探测成功）\n";
        else
            std::cout << "  SO_RCVBUF 探测失败（如实记录）: " << std::strerror(errno) << "\n";
        val = 0; len = sizeof(val);
        if (::getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &val, &len) == 0)
            std::cout << "  SO_SNDBUF  = " << val << " 字节（本机探测成功）\n";
        else
            std::cout << "  SO_SNDBUF 探测失败（如实记录）: " << std::strerror(errno) << "\n";
#ifdef SO_TIMESTAMP
        val = 0; len = sizeof(val);
        if (::getsockopt(fd, SOL_SOCKET, SO_TIMESTAMP, &val, &len) == 0)
            std::cout << "  SO_TIMESTAMP 已定义且可读，值 = " << val << "（本机探测成功）\n";
        else
            std::cout << "  SO_TIMESTAMP 已定义但探测失败（如实记录）: "
                      << std::strerror(errno) << "\n";
#else
        std::cout << "  SO_TIMESTAMP 本机未定义\n";
#endif
        ::close(fd);
    }

#if defined(__linux__)
    std::cout << "  [Linux 分支·占位示意] 以下代码本 Agent 在 macOS 上「未编译、未验证」：\n";
    std::cout << "    - SO_BUSY_POLL / SO_PREFER_BUSY_POLL：setsockopt 让 socket 在内核里忙轮询\n";
    std::cout << "    - PACKET_MMAP / AF_XDP / DPDK / Solarflare Onload：用户态收包数据面\n";
    std::cout << "    - /proc/irq/<irq>/smp_affinity_list + irqbalance：IRQ 亲和性与中断隔离\n";
    std::cout << "    - isolcpus / nohz_full / rcu_nocbs：隔离核、关闭调度 tick\n";
#ifdef SO_BUSY_POLL
    std::cout << "    SO_BUSY_POLL 常量 = " << SO_BUSY_POLL << "（仅示意，未验证）\n";
#endif
#else
    std::cout << "  本机 macOS：DPDK / Solarflare Onload / AF_XDP / PACKET_MMAP /\n"
              << "    SO_BUSY_POLL / IRQ 亲和性 / isolcpus / nohz_full 均不可用\n"
              << "    （均为 Linux / 特定网卡专属，本机未验证，仅在 README 正文讲解）\n";
#endif
}

}  // namespace

int main() {
    std::cout << std::fixed << std::setprecision(2);
    std::cout << "== 内核旁路与网卡调优 · 本机机制对照实验 ==\n";
    std::cout << "平台: "
#if defined(__APPLE__)
              << "macOS 26.5.1 / arm64 / Apple M2 Pro / UMA"
#elif defined(__linux__)
              << "Linux"
#else
              << "其它"
#endif
              << " | 缓存行=" << kCacheLine << "B | 每轮消息=" << kNMsg
              << " | 程序内重复=" << kRepeat << "次取中位数\n";
    std::cout << "诚实声明: 本机无 NUMA / 硬绑核 / DPDK / onload / AF_XDP / SO_BUSY_POLL；\n"
              << "          Linux 专属特性仅正文讲解 + 条件编译占位，不冒充本机实测。\n\n";

    Result blocking_med = experiment_one();
    experiment_two(blocking_med);
    experiment_three();
    experiment_four();

    std::cout << "\n方差控制: warmup + 程序内 " << kRepeat << " 次取中位数；整体建议跑 3 次再取中位数。\n";
    std::cout << "平台局限: macOS 无硬绑核，P/E 核与频率波动会放大方差；阻塞唤醒 p99 受系统调度噪声影响。\n";
    return 0;
}
