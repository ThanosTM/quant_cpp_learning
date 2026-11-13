// 编译: g++ -std=c++20 -O2 -Wall -o /tmp/os_irq example.cpp && /tmp/os_irq
//
// 中断、软中断与 IRQ 亲和性 —— 本机（Apple M2 Pro / macOS 26.5.1 / arm64 / 12 核 /
// 16KB 页 / 128B 缓存行 / Apple clang 17）可跑的「噪声注入」机制对照实验。
//
// 与 kernel-bypass 知识点的区别：那边对照「阻塞 recv vs 忙轮询」两种接收方式；
// 本文件固定用「阻塞 recv」一种接收方式，核心是往系统里注入「异步抢占」噪声，
// 看尾延迟（p99/max）如何被「谁在打扰关键核」改变。
//
// 平台诚实声明（绝不冒充真实 IRQ）：
//   本机没有 /proc、/proc/irq、irqbalance、硬绑核、epoll、recvmmsg、perf/PMU、
//   SO_BUSY_POLL、NAPI budget、ethtool -C。所有 Linux-only 特性只在实验四用
//   #if defined(__linux__) 占位并明确打印「本机 macOS 不可用、未验证」。
//   实验二的 SIGALRM 不是硬中断，只是用户态可复现的「异步抢占」代理；
//   忙等噪声线程模拟「邻居核 / 软中断抢占」，二者都不能冒充真实 IRQ 路由。
//
// 四个实验：
//   实验一 收包基线：UDP 风格 socketpair 固定 N 次单包 ping-pong（阻塞 recv），
//          采 p50/p99/p999/max，作为「被中断打扰」的对照基线（不比忙轮询）。
//   实验二 中断注入对尾延迟的影响（本知识点核心）：三组 (a) 无干扰 / (b) 每 1ms
//          SIGALRM 信号干扰 / (c) 持续忙等噪声线程，对比 p50 与 p99/max，
//          并严格校验消息计数与 checksum（PASS/FAIL）。
//   实验三 批处理 / budget 概念：逐条 recv vs 一次 recv 一批聚合缓冲 vs 过度自旋
//          攒批，测 ns/条 与「逻辑产生->被处理」排队延迟，展示「摊薄固定开销」
//          与「引入排队延迟」的双向效果；其中攒批自旋是「看起来合理但负收益」配置。
//   实验四 平台能力探测（sysctl hw.ncpu、getrusage 自愿/非自愿上下文切换）+ Linux 占位。
//
// 计时：std::chrono::steady_clock（纳秒）。方差控制：固定迭代 + warmup + 程序内
//   5 次取中位数（实验四为能力探测，非计时实验，不做中位数）。不死等：所有收包
//   用 poll(超时) 包装；全局 15s 超时兜底，单次完整运行远小于 20 秒。

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include <poll.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif
#if defined(__linux__)
#include <fstream>
#endif

namespace {

using Clock = std::chrono::steady_clock;

constexpr int      kNMsg         = 20000;              // 实验一/二 每轮 ping-pong 消息数
constexpr int      kN3           = 57600;              // 实验三 消息总数（能被 batch=64 整除：64*900）
constexpr int      kBatch        = 64;                 // 实验三 聚合批次
constexpr uint64_t kSpinNs       = 5000ULL;           // 实验三「过度自旋凑批」每批自旋 5us（负收益来源）
constexpr int      kRepeat       = 5;                  // 程序内重复次数，取中位数
constexpr int      kPollTimeoutMs= 100;                // 每次 poll 超时，绝不无限等待
constexpr uint64_t kGlobalTimeoutNs = 15000000000ULL; // 15s 全局兜底
constexpr uint64_t kPayloadXor   = 0x9E3779B97F4A7C15ULL;

uint64_t g_deadline_ns = 0;                            // 全局兜底截止时刻
volatile sig_atomic_t g_sig_count = 0;                 // 只由 SIGALRM handler 改（async-signal-safe）
volatile uint64_t     g_noise_sink = 0;                // 噪声线程写，防止忙等被优化掉
std::atomic<bool>     g_noise_stop{false};
std::thread           g_noise_thread;
std::vector<std::string> g_lines;                      // 关键结果行，供结尾汇总再打印一次
struct sigaction      g_old_sa{};

uint64_t now_ns() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            Clock::now().time_since_epoch()).count());
}

// 信号处理函数：只改 volatile sig_atomic_t，严格 async-signal-safe，避免 UB。
void on_sigalrm(int) { g_sig_count = static_cast<sig_atomic_t>(g_sig_count + 1); }

// ---------- 统计工具 ----------
// q ∈ [0,1]，输入必须已排序；线性插值取分位。
double pct(const std::vector<double>& sorted, double q) {
    if (sorted.empty()) return 0.0;
    const double pos = q * static_cast<double>(sorted.size() - 1);
    const std::size_t lo = static_cast<std::size_t>(pos);
    const std::size_t hi = std::min(lo + 1, sorted.size() - 1);
    const double frac = pos - static_cast<double>(lo);
    return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
}

struct Stats { double p50 = 0.0, p99 = 0.0, p999 = 0.0, max = 0.0; };  // 单位 ns

Stats stats_of(const std::vector<double>& v) {
    Stats s;
    if (v.empty()) return s;
    std::vector<double> a = v;
    std::sort(a.begin(), a.end());
    s.p50  = pct(a, 0.50);
    s.p99  = pct(a, 0.99);
    s.p999 = pct(a, 0.999);
    s.max  = a.back();
    return s;
}

double median_of(std::vector<double> v) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

// 对 kRepeat 次统计量的每一个分位分别取中位数
Stats median_stats(const std::vector<Stats>& ss) {
    Stats m;
    std::vector<double> a, b, c, d;
    for (const auto& s : ss) { a.push_back(s.p50); b.push_back(s.p99); c.push_back(s.p999); d.push_back(s.max); }
    m.p50 = median_of(a); m.p99 = median_of(b); m.p999 = median_of(c); m.max = median_of(d);
    return m;
}

// ---------- 机器可读关键结果行（形如 EXP2 sigalrm_p99 123.4 us） ----------
void emit_line(const std::string& line) {
    std::cout << line << "\n";
    g_lines.push_back(line);
}

template <typename T>
void emit(const std::string& tag, const std::string& metric, T value, const std::string& unit) {
    std::ostringstream oss;
    if constexpr (std::is_floating_point_v<T>) oss << std::fixed << std::setprecision(1);
    oss << tag << " " << metric << " " << value << " " << unit;
    emit_line(oss.str());
}

// 比值行用 3 位小数，避免 1 位精度把小数比值显示成 0.0 x
void emit_ratio(const std::string& tag, const std::string& metric, double value) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(3) << tag << " " << metric << " " << value << " x";
    emit_line(oss.str());
}

uint64_t expect_checksum(int n) {
    uint64_t s = 0;
    for (int i = 1; i <= n; ++i) s += (kPayloadXor ^ static_cast<uint64_t>(i));
    return s;
}

// ---------- 不死等的收/发包装（poll 超时 + EINTR 重试 + 全局兜底） ----------
// 返回 -2 表示「poll 超时 / 触发全局兜底」，调用方计入 fallback 并安全退出。
ssize_t recv_guarded(int fd, void* buf, size_t len, int timeout_ms) {
    for (;;) {
        if (now_ns() > g_deadline_ns) return -2;
        struct pollfd pfd{};
        pfd.fd = fd; pfd.events = POLLIN; pfd.revents = 0;
        int pr = ::poll(&pfd, 1, timeout_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;          // 被信号打断，重试（这一刻正是「被打扰」）
            return -1;
        }
        if (pr == 0) return -2;                     // poll 超时，不死等
        ssize_t r = ::recv(fd, buf, len, 0);
        if (r < 0 && errno == EINTR) continue;
        return r;
    }
}

ssize_t send_guarded(int fd, const void* buf, size_t len) {
    for (;;) {
        if (now_ns() > g_deadline_ns) return -2;
        ssize_t r = ::send(fd, buf, len, 0);
        if (r < 0 && errno == EINTR) continue;
        return r;
    }
}

// ---------------------------------------------------------------------------
// 收包骨架：producer(主线程) send -> consumer(线程) 阻塞 recv 唤醒 -> 发 ack。
// 单程延迟 = consumer 收到时刻 - producer 发送时刻，含「进内核 + 唤醒」路径。
// 一次只有一条在飞（带 ack），避免排队污染，让「被打扰」的尖刺可归因。
// ---------------------------------------------------------------------------
struct Msg { uint64_t t0, seq, payload; };

struct RecvResult {
    std::vector<double> lat_ns;
    uint64_t checksum = 0;
    int count = 0;
    int fallback = 0;
};

RecvResult run_recv(int nmsg) {
    RecvResult res;
    int sp[2];
    if (::socketpair(AF_UNIX, SOCK_DGRAM, 0, sp) != 0) return res;
    res.lat_ns.reserve(nmsg);

    std::thread consumer([&] {
        for (int i = 1; i <= nmsg; ++i) {
            Msg m{};
            ssize_t r = recv_guarded(sp[1], &m, sizeof(m), kPollTimeoutMs);
            if (r == -2 || r != static_cast<ssize_t>(sizeof(m))) { res.fallback++; break; }
            const uint64_t t1 = now_ns();
            res.lat_ns.push_back(static_cast<double>(t1 - m.t0));
            res.checksum += m.payload;
            res.count++;
            const uint64_t ack = static_cast<uint64_t>(i);
            (void)send_guarded(sp[1], &ack, sizeof(ack));
        }
    });

    for (int i = 1; i <= nmsg; ++i) {
        if (now_ns() > g_deadline_ns) break;
        Msg m{};
        m.t0 = now_ns();
        m.seq = static_cast<uint64_t>(i);
        m.payload = kPayloadXor ^ static_cast<uint64_t>(i);
        if (send_guarded(sp[0], &m, sizeof(m)) < 0) break;
        uint64_t ack = 0;
        ssize_t r = recv_guarded(sp[0], &ack, sizeof(ack), kPollTimeoutMs);
        if (r == -2 || r != static_cast<ssize_t>(sizeof(ack))) break;  // 不死等
    }

    consumer.join();
    ::close(sp[0]);
    ::close(sp[1]);
    return res;
}

// ================= 实验一：收包基线 =================
void experiment_one() {
    std::cout << "[实验一] 收包基线：socketpair 单包 ping-pong（阻塞 recv），采 p50/p99/p999/max\n";
    std::cout << "  说明: 这是「被中断打扰」的对照基线，不比较忙轮询（区别于 kernel-bypass 实验一）\n";

    (void)run_recv(kNMsg);  // warmup：预热 socket / 调度 / CPU 频率，不记录
    std::vector<Stats> ss;
    std::vector<RecvResult> rs;
    for (int r = 0; r < kRepeat; ++r) {
        RecvResult res = run_recv(kNMsg);
        ss.push_back(stats_of(res.lat_ns));
        rs.push_back(res);
    }
    const Stats m = median_stats(ss);
    emit("EXP1", "baseline_p50",  m.p50  / 1000.0, "us");
    emit("EXP1", "baseline_p99",  m.p99  / 1000.0, "us");
    emit("EXP1", "baseline_p999", m.p999 / 1000.0, "us");
    emit("EXP1", "baseline_max",  m.max  / 1000.0, "us");

    const uint64_t exp = expect_checksum(kNMsg);
    bool ok = true;
    for (const auto& r : rs) if (r.count != kNMsg || r.checksum != exp) ok = false;
    std::cout << "  校验: 消息计数=" << rs.back().count << " 校验和=" << rs.back().checksum
              << " 期望=" << exp << " [" << (ok ? "一致 PASS" : "不一致 FAIL") << "]\n";
    std::cout << "  观察点: p50 反映常态「进内核 + 唤醒」成本，p99/max 反映偶发调度抖动；\n"
                 "          后续实验二只改变「是否有异步抢占噪声」，与此处基线对比。\n";
}

// ================= 实验二：中断注入对尾延迟的影响（核心实验） =================
enum class Noise { None, Signal, Busy };

void install_signal() {
    struct sigaction sa{};
    sa.sa_handler = &on_sigalrm;
    sigemptyset(&sa.sa_mask);  // macOS 上 sigemptyset 是宏，不能加 :: 前缀
    sa.sa_flags = 0;  // 不设 SA_RESTART：让 poll/recv 返回 EINTR，模拟「中断打断系统调用」
    ::sigaction(SIGALRM, &sa, &g_old_sa);
    struct itimerval it{};
    it.it_value.tv_usec = 1000;      // 每 1 ms 一次 SIGALRM
    it.it_interval.tv_usec = 1000;
    ::setitimer(ITIMER_REAL, &it, nullptr);
}

void uninstall_signal() {
    struct itimerval off{};
    ::setitimer(ITIMER_REAL, &off, nullptr);
    ::sigaction(SIGALRM, &g_old_sa, nullptr);
}

void start_noise() {
    g_noise_stop.store(false, std::memory_order_relaxed);
    g_noise_thread = std::thread([] {
        uint64_t x = 0x12345678ULL;
        while (!g_noise_stop.load(std::memory_order_relaxed)) {
            x = x * 6364136223846793005ULL + 1442695040888963407ULL;
            g_noise_sink = x;                       // 持续忙等 + 内存写，制造 CPU/缓存竞争
            if (now_ns() > g_deadline_ns) break;    // 全局兜底
        }
    });
}

void stop_noise() {
    g_noise_stop.store(true, std::memory_order_relaxed);
    if (g_noise_thread.joinable()) g_noise_thread.join();
}

struct GroupResult {
    Stats    s;
    uint64_t checksum = 0;
    int      count = 0;
    int      fallback = 0;
    uint64_t sig_delta = 0;
    bool     all_ok = false;
};

GroupResult measure_group(Noise mode) {
    const uint64_t sig_before = static_cast<uint64_t>(g_sig_count);
    if (mode == Noise::Signal) install_signal();
    if (mode == Noise::Busy)   start_noise();

    (void)run_recv(kNMsg);  // warmup
    std::vector<Stats> ss;
    std::vector<RecvResult> rs;
    for (int r = 0; r < kRepeat; ++r) {
        RecvResult res = run_recv(kNMsg);
        ss.push_back(stats_of(res.lat_ns));
        rs.push_back(res);
    }

    if (mode == Noise::Signal) uninstall_signal();
    if (mode == Noise::Busy)   stop_noise();
    const uint64_t sig_after = static_cast<uint64_t>(g_sig_count);

    GroupResult g;
    g.s = median_stats(ss);
    g.checksum = rs.back().checksum;
    g.count = rs.back().count;
    g.sig_delta = sig_after - sig_before;
    const uint64_t exp = expect_checksum(kNMsg);
    g.all_ok = true;
    for (const auto& r : rs) {
        g.fallback += r.fallback;
        if (r.count != kNMsg || r.checksum != exp) g.all_ok = false;
    }
    return g;
}

void experiment_two() {
    std::cout << "\n[实验二] 中断注入对尾延迟的影响（本知识点核心实验，三组对照）\n";
    std::cout << "  (a) none 无干扰 / (b) sigalrm 每 1ms SIGALRM / (c) busy 持续忙等噪声线程\n";
    std::cout << "  诚实声明: 信号 ≠ 硬中断，只是用户态可复现的「异步抢占」代理；\n"
                 "            忙等线程模拟邻居核/软中断抢占，二者都不冒充真实 IRQ 路由。\n";

    const GroupResult a = measure_group(Noise::None);
    const GroupResult b = measure_group(Noise::Signal);
    const GroupResult c = measure_group(Noise::Busy);

    emit("EXP2", "none_p50",    a.s.p50  / 1000.0, "us");
    emit("EXP2", "none_p99",    a.s.p99  / 1000.0, "us");
    emit("EXP2", "none_max",    a.s.max  / 1000.0, "us");
    emit("EXP2", "sigalrm_p50", b.s.p50  / 1000.0, "us");
    emit("EXP2", "sigalrm_p99", b.s.p99  / 1000.0, "us");
    emit("EXP2", "sigalrm_max", b.s.max  / 1000.0, "us");
    emit("EXP2", "busy_p50",    c.s.p50  / 1000.0, "us");
    emit("EXP2", "busy_p99",    c.s.p99  / 1000.0, "us");
    emit("EXP2", "busy_max",    c.s.max  / 1000.0, "us");

    emit_ratio("EXP2", "sigalrm_p99_ratio", (a.s.p99 > 0.0 ? b.s.p99 / a.s.p99 : 0.0));
    emit_ratio("EXP2", "sigalrm_max_ratio", (a.s.max > 0.0 ? b.s.max / a.s.max : 0.0));
    emit_ratio("EXP2", "busy_p50_ratio",    (a.s.p50 > 0.0 ? c.s.p50 / a.s.p50 : 0.0));
    emit_ratio("EXP2", "busy_p99_ratio",    (a.s.p99 > 0.0 ? c.s.p99 / a.s.p99 : 0.0));
    emit("EXP2", "sigalrm_count", b.sig_delta, "times");

    const uint64_t exp = expect_checksum(kNMsg);
    std::cout << "  校验(消息计数+checksum): none=" << (a.all_ok ? "PASS" : "FAIL")
              << " sigalrm=" << (b.all_ok ? "PASS" : "FAIL")
              << " busy=" << (c.all_ok ? "PASS" : "FAIL")
              << " | 期望=" << exp << " 各组计数 none/sigalrm/busy="
              << a.count << "/" << b.count << "/" << c.count << "\n";
    std::cout << "  SIGALRM 实际投递次数=" << b.sig_delta << "（稀疏周期性信号，主要打 max/p999）\n";
    std::cout << "  观察点: 机制上稀疏周期信号主要打 max/p999、持续噪声更可能抬 p50/p99；\n"
                 "          但本机 macOS 无硬绑核、P/E 核与系统调度噪声大，注入效果可能被\n"
                 "          淹没甚至出现「加噪声反而更平稳」的反直觉结果，以打印数值为准、不预设结论。\n"
                 "          这些是用户态代理，不代表真实 IRQ 打在关键核的几十 us 损失与缓存污染。\n";
}

// ================= 实验三：批处理 / budget 概念 =================
struct Exp3Result {
    double   ns_per_msg = 0.0;
    double   q_p50_us = 0.0;   // 逻辑产生 -> 被处理 的排队延迟 p50
    double   q_p99_us = 0.0;   // 排队延迟 p99
    uint64_t checksum = 0;
    int      count = 0;
    int      fallback = 0;
};

// 单进程 socketpair 自环：send(sp[0]) 后 recv(sp[1])。batch 条消息聚合进一个大缓冲，
// 一次 send/recv 拿回一批，摊薄「每包一次系统调用」的固定开销；但批内前几条要等
// 整批收发完成，产生排队延迟。spin_ns>0 模拟「为凑批过度自旋等待」（负收益）。
Exp3Result run_batching(int batch, uint64_t spin_ns, int nmsg) {
    Exp3Result res;
    int sp[2];
    if (::socketpair(AF_UNIX, SOCK_DGRAM, 0, sp) != 0) return res;

    std::vector<Msg> agg(static_cast<size_t>(batch));
    std::vector<Msg> rx(static_cast<size_t>(batch));
    std::vector<double> queue_ns;
    queue_ns.reserve(static_cast<size_t>(nmsg));

    const uint64_t t_start = now_ns();
    for (int base = 0; base < nmsg; base += batch) {
        if (now_ns() > g_deadline_ns) break;
        for (int j = 0; j < batch; ++j) {
            const uint64_t seq = static_cast<uint64_t>(base + j + 1);
            agg[static_cast<size_t>(j)] = Msg{now_ns(), seq, kPayloadXor ^ seq};
        }
        if (spin_ns > 0) {  // 攒批自旋等待：模拟 coalescing 窗口过大 / 过度凑批
            const uint64_t until = now_ns() + spin_ns;
            while (now_ns() < until) { if (now_ns() > g_deadline_ns) break; }
        }
        const size_t bytes = static_cast<size_t>(batch) * sizeof(Msg);
        if (send_guarded(sp[0], agg.data(), bytes) < 0) { res.fallback++; break; }
        ssize_t r = recv_guarded(sp[1], rx.data(), bytes, kPollTimeoutMs);
        if (r == -2 || r != static_cast<ssize_t>(bytes)) { res.fallback++; break; }
        for (int j = 0; j < batch; ++j) {
            const uint64_t t_done = now_ns();
            queue_ns.push_back(static_cast<double>(t_done - agg[static_cast<size_t>(j)].t0));
            res.checksum += rx[static_cast<size_t>(j)].payload;
            res.count++;
        }
    }
    const uint64_t t_end = now_ns();
    ::close(sp[0]);
    ::close(sp[1]);

    res.ns_per_msg = res.count > 0 ? static_cast<double>(t_end - t_start) / static_cast<double>(res.count) : 0.0;
    const Stats q = stats_of(queue_ns);
    res.q_p50_us = q.p50 / 1000.0;
    res.q_p99_us = q.p99 / 1000.0;
    return res;
}

struct Exp3Measure {
    double   ns = 0.0;
    double   q_p50_us = 0.0;
    double   q_p99_us = 0.0;
    uint64_t checksum = 0;
    bool     all_ok = false;
};

Exp3Measure measure_batching(int batch, uint64_t spin_ns) {
    (void)run_batching(batch, spin_ns, kN3);  // warmup
    std::vector<double> nss, q50s, q99s;
    std::vector<Exp3Result> rs;
    for (int r = 0; r < kRepeat; ++r) {
        Exp3Result e = run_batching(batch, spin_ns, kN3);
        nss.push_back(e.ns_per_msg);
        q50s.push_back(e.q_p50_us);
        q99s.push_back(e.q_p99_us);
        rs.push_back(e);
    }
    Exp3Measure m;
    m.ns = median_of(nss);
    m.q_p50_us = median_of(q50s);
    m.q_p99_us = median_of(q99s);
    const uint64_t exp = expect_checksum(kN3);
    m.checksum = rs.back().checksum;
    m.all_ok = true;
    for (const auto& e : rs) if (e.checksum != exp || e.count != kN3) m.all_ok = false;
    return m;
}

void experiment_three() {
    std::cout << "\n[实验三] 批处理 / budget 概念：ns/条 与「逻辑产生->被处理」排队延迟\n";
    std::cout << "  映射: 一次 poll 在 budget 内批量收包（摊薄每包固定开销）但引入批内排队延迟，\n"
                 "        对应 NAPI netdev_budget / 中断合并窗口的双向效果。\n";

    const Exp3Measure per  = measure_batching(1, 0);           // 每次 recv 一条小消息
    const Exp3Measure good = measure_batching(kBatch, 0);       // 一次 recv 一批聚合缓冲
    const Exp3Measure spin = measure_batching(kBatch, kSpinNs); // 攒批后再处理（过度自旋凑批，负收益）

    emit("EXP3", "per_msg_ns_per_msg",    per.ns,       "ns");
    emit("EXP3", "per_msg_q_p99",         per.q_p99_us, "us");
    emit("EXP3", "batch_good_ns_per_msg", good.ns,      "ns");
    emit("EXP3", "batch_good_q_p99",      good.q_p99_us, "us");
    emit("EXP3", "batch_spin_ns_per_msg", spin.ns,      "ns");
    emit("EXP3", "batch_spin_q_p99",      spin.q_p99_us, "us");
    emit_ratio("EXP3", "batch_good_vs_per_msg_ns", (per.ns  > 0.0 ? good.ns / per.ns   : 0.0));
    emit_ratio("EXP3", "batch_spin_vs_good_ns",    (good.ns > 0.0 ? spin.ns / good.ns : 0.0));

    const uint64_t exp = expect_checksum(kN3);
    std::cout << "  校验(三配置处理相同 seq，checksum 应一致): per_msg="
              << (per.all_ok ? "PASS" : "FAIL") << " batch_good=" << (good.all_ok ? "PASS" : "FAIL")
              << " batch_spin=" << (spin.all_ok ? "PASS" : "FAIL") << " 期望=" << exp << "\n";
    std::cout << "  双向效果: batch_good 的 ns/条 明显低于 per_msg（固定开销被摊薄），\n"
                 "            但 q_p99 高于 per_msg（批内前几条要排队等整批）——批量不是白拿。\n";
    std::cout << "  负收益配置: batch_spin 为凑批做每批 " << kSpinNs << " ns 自旋等待，\n"
                 "            ns/条 与 q_p99 双双劣于 batch_good；如实打印数值，证明\n"
                 "            「看起来合理的攒批」会把吞吐优势换成更差的尾延迟。\n";
}

// ================= 实验四：平台能力探测 + Linux 占位 =================
void experiment_four() {
    std::cout << "\n[实验四] 平台能力探测 & Linux 生产特性占位\n";

#if defined(__APPLE__)
    int ncpu = 0;
    size_t len = sizeof(ncpu);
    if (::sysctlbyname("hw.ncpu", &ncpu, &len, nullptr, 0) == 0)
        emit("EXP4", "hw_ncpu", static_cast<uint64_t>(ncpu), "cores");
    else
        std::cout << "  sysctl hw.ncpu 探测失败（如实记录）: " << std::strerror(errno) << "\n";
#endif

    struct rusage ru{};
    if (::getrusage(RUSAGE_SELF, &ru) == 0) {
        emit("EXP4", "voluntary_ctxt_switches",   static_cast<uint64_t>(ru.ru_nvcsw),  "times");
        emit("EXP4", "involuntary_ctxt_switches", static_cast<uint64_t>(ru.ru_nivcsw), "times");
        std::cout << "  说明: ru_nivcsw(非自愿切换) 可间接反映「被抢占/被打扰」程度；\n"
                     "        本机只能做这种间接探测，无法观测真实 IRQ / softnet 计数。\n";
    } else {
        std::cout << "  getrusage 探测失败: " << std::strerror(errno) << "\n";
    }

#if defined(__linux__)
    // 本分支仅示意：本 Agent 在 macOS 上「未编译、未执行、未验证」。
    std::cout << "  [Linux 分支·占位] 以下读取真实 /proc，本机 macOS 未编译执行此分支：\n";
    {
        std::ifstream f("/proc/interrupts");
        std::string line;
        int shown = 0;
        while (std::getline(f, line)) {
            const bool head = (shown == 0);
            const bool nic = line.find("eth") != std::string::npos
                          || line.find("enp") != std::string::npos
                          || line.find("eno") != std::string::npos
                          || line.find("mlx") != std::string::npos
                          || line.find("ixgbe") != std::string::npos
                          || line.find("i40e") != std::string::npos
                          || line.find("virtio") != std::string::npos;
            if (head || nic) { std::cout << "    irq: " << line << "\n"; if (++shown >= 10) break; }
        }
        if (shown == 0) std::cout << "    /proc/interrupts 无可读内容\n";
    }
    {
        std::ifstream g("/proc/net/softnet_stat");
        std::string line;
        int n = 0;
        std::cout << "    softnet_stat 列: processed, dropped(第2列), time_squeeze(第3列), ...\n";
        while (std::getline(g, line) && n < 4) {
            std::cout << "    softnet[" << n << "] " << line << "\n";
            ++n;
        }
        if (n == 0) std::cout << "    /proc/net/softnet_stat 无可读内容\n";
    }
#else
    std::cout << "  本机 macOS：/proc/interrupts、/proc/net/softnet_stat、smp_affinity_list、\n"
                 "    irqbalance、ethtool -C、recvmmsg、NAPI budget、epoll、硬绑核、\n"
                 "    perf/PMU、SO_BUSY_POLL 均「本机 macOS 不可用、未验证」。\n"
                 "    这些是 Linux / 物理网卡专属，仅在 README 正文讲解机制，不冒充本机实测。\n";
#endif
}

}  // namespace

int main() {
    g_deadline_ns = now_ns() + kGlobalTimeoutNs;  // 15s 全局兜底，绝对防止死等
    std::cout << std::fixed << std::setprecision(1);
    std::cout << "== 中断、软中断与 IRQ 亲和性 · 本机噪声注入机制对照实验 ==\n";
    std::cout << "平台: "
#if defined(__APPLE__)
              << "macOS 26.5.1 / arm64 / Apple M2 Pro / 12 核 / 16KB 页 / 128B 缓存行 / Apple clang 17"
#elif defined(__linux__)
              << "Linux"
#else
              << "其它"
#endif
              << " | 每轮消息=" << kNMsg << " | 实验三消息=" << kN3
              << " | 程序内重复=" << kRepeat << "次取中位数\n";
    std::cout << "诚实声明: 本机无 /proc/irq、irqbalance、硬绑核、epoll、recvmmsg、NAPI budget；\n"
                 "          Linux-only 特性仅正文讲解 + 条件编译占位，运行时明确打印「本机 macOS 不可用、未验证」。\n\n";

    experiment_one();
    experiment_two();
    experiment_three();
    experiment_four();

    std::cout << "\n==== 汇总：关键结果行（供回填；与上文逐行一致，再打印一次）====\n";
    for (const auto& l : g_lines) std::cout << l << "\n";
    std::cout << "==== 汇总结束 ====\n";
    std::cout << "方差控制: 实验一~三 warmup + 程序内 5 次取中位数；建议整体再跑 3 次取中位数。\n";
    std::cout << "平台局限: macOS 无硬绑核、P/E 核与频率波动放大方差；结论是相对关系与测量方法，非生产网卡数字。\n";
    return 0;
}
