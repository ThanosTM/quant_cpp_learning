// 进程 / 线程 / 协程与 fork 写时复制 — 四个机制对照实验
// 编译: g++ -std=c++20 -O2 -Wall -o /tmp/os_ptc example.cpp && /tmp/os_ptc
//
// 设计约定：
//   1. 四个实验 + 一个平台占位实验，性能实验各自 warmup + 程序内 5 次取中位数；
//      固定迭代次数、不死等、全局 alarm(18) 超时兜底，单次完整运行 <= 20 秒。
//   2. 关键结果每行形如 "EXPn key value unit"，结尾原样汇总一次，便于主代理整体跑 3 次取中位数。
//   3. 所有 fork 都在「无其它活跃 std::thread」阶段执行（规避 macOS 多线程 fork 风险）；
//      子进程只调用 _exit / write / read / close / getrusage / clock_gettime 等
//      async-signal-safe 操作，绝不碰 iostream、malloc、锁。
//   4. 所有 Linux-only 特性用 #if defined(__linux__) 占位，macOS 下明确打印「本机不可用、未验证」。
//   5. 中文注释；代码里的字符串/字符字面量一律使用 ASCII 直引号。

#include <algorithm>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <csignal>
#include <exception>
#include <fstream>
#include <functional>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef MAP_ANON
#define MAP_ANON MAP_ANONYMOUS
#endif

#if defined(__GNUC__) || defined(__clang__)
#define NOINLINE __attribute__((noinline))
#else
#define NOINLINE
#endif

namespace {

// ---------------- 全局工具 ----------------
volatile uint64_t g_vsink = 0;                        // 防止循环被优化掉的 volatile sink
volatile uint64_t g_mix = 0x9e3779b97f4a7c15ULL;     // 运行期混合值，阻止把直接循环闭式优化成常数
uint64_t g_byte_acc = 0;                             // ping-pong 收到的字节累加
uint64_t g_sum_gen = 0, g_sum_for = 0, g_sum_cb = 0; // 实验四三条路径的校验和
bool g_checksum_ok = true;                           // 全局校验和一致性断言

std::vector<std::string> g_results;                   // 所有关键结果，结尾汇总再打印一次

// clock_gettime(CLOCK_MONOTONIC) 是只读调用，父进程与 fork 后的子进程都能安全使用。
inline double now_ns() {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}

void emit(const char* key, double value, const char* unit) {
    char buf[256];
    std::snprintf(buf, sizeof(buf), "%s %.1f %s", key, value, unit);
    std::cout << buf << "\n";
    g_results.emplace_back(buf);
}

// 程序内 5 次取中位数：run() 跑一轮，返回该轮的 ns/op（或 us / faults 等指标）。
template <typename F>
double median5(F&& run) {
    double s[5];
    for (int i = 0; i < 5; ++i) s[i] = run();
    std::sort(s, s + 5);
    return s[2];
}

// warmup 一次（不计入中位数）+ 5 次取中位数 + 打印。
template <typename F>
double bench(const char* key, const char* unit, F&& run) {
    (void)run();               // warmup
    double med = median5(run);
    emit(key, med, unit);
    return med;
}

void on_alarm(int) {
    const char m[] = "\n[全局超时兜底触发] 运行超过预算(18s)，强制退出\n";
    (void)::write(2, m, sizeof(m) - 1);
    ::_exit(124);
}

// ---------------- 手写最小 C++20 协程 generator（不依赖 <generator>）----------------
// 三件套：promise_type / coroutine_handle / awaiter(此处用标准 suspend_always)。
// co_yield v 会调用 promise.yield_value(v) 并挂起；每次 handle.resume() 恢复执行到下一个 co_yield。
struct Generator {
    struct promise_type {
        int current_value = 0;
        std::suspend_always initial_suspend() noexcept { return {}; }
        std::suspend_always final_suspend() noexcept { return {}; }
        std::suspend_always yield_value(int v) noexcept {
            current_value = v;
            return {};
        }
        void return_void() noexcept {}
        void unhandled_exception() { std::terminate(); }
        Generator get_return_object() {
            return Generator{std::coroutine_handle<promise_type>::from_promise(*this)};
        }
    };

    std::coroutine_handle<promise_type> h;
    explicit Generator(std::coroutine_handle<promise_type> handle) : h(handle) {}
    Generator(const Generator&) = delete;
    Generator& operator=(const Generator&) = delete;
    Generator(Generator&& o) noexcept : h(o.h) { o.h = {}; }
    Generator& operator=(Generator&& o) noexcept {
        if (this != &o) {
            if (h) h.destroy();
            h = o.h;
            o.h = {};
        }
        return *this;
    }
    ~Generator() { if (h) h.destroy(); }

    // 一次 next() = 一次「恢复执行 -> co_yield 挂起」往返；返回 false 表示协程结束。
    // noinline：阻止 Apple clang 把可分析的 generator 整体消除/内联成普通循环，
    // 否则测到的 ns/op 只是被优化后的空循环，不代表真实的 resume/suspend 成本。
    NOINLINE bool next() {
        if (!h || h.done()) return false;
        h.resume();
        return !h.done();
    }
    NOINLINE int value() const { return h.promise().current_value; }
};

// 惰性产出 [0, n) 的整数序列的实验用生成器。
Generator make_range(int n) {
    for (int i = 0; i < n; ++i) co_yield i;
}

// 普通函数调用基线：noinline 保证真的发生一次函数跳转，不被内联消除。
NOINLINE uint64_t func_call_baseline(uint64_t x) {
    return x * 6364136223846793005ULL + 1442695040888963407ULL;
}

// ---------------- 实验一：创建 / 销毁成本 ----------------
constexpr int ITER_THREAD_CREATE = 2000;
constexpr int ITER_FORK = 200;
constexpr int ITER_CORO_CREATE = 50000;

void experiment_one() {
    std::cout << "\n[实验一] 创建/销毁成本：std::thread 创建+join、fork+waitpid、C++20 协程 generator\n";
    std::cout << "  口径：每次 op = 创建一条执行流 + 一次最小交互 + 销毁；三者粒度不同，只看相对量级。\n";
    std::cout << "  fork 刻意放在本实验第一个跑（此时无任何 std::thread），子进程立即 _exit(0)。\n";

    // fork：fork 本身复制页表不复制物理内存；子进程只做 async-signal-safe 的退出。
    auto fork_run = []() -> double {
        auto t0 = now_ns();
        for (int i = 0; i < ITER_FORK; ++i) {
            pid_t pid = ::fork();
            if (pid == 0) {
                ::_exit(0);
            } else if (pid > 0) {
                int status = 0;
                (void)::waitpid(pid, &status, 0);
            }
        }
        auto t1 = now_ns();
        return (t1 - t0) / (double)ITER_FORK;
    };
    bench("EXP1 fork_wait", "ns/op", fork_run);

    auto thread_run = []() -> double {
        auto t0 = now_ns();
        for (int i = 0; i < ITER_THREAD_CREATE; ++i) {
            std::thread t([] {});   // 空任务
            t.join();
        }
        auto t1 = now_ns();
        return (t1 - t0) / (double)ITER_THREAD_CREATE;
    };
    bench("EXP1 thread_create", "ns/op", thread_run);

    auto coro_run = []() -> double {
        auto t0 = now_ns();
        for (int i = 0; i < ITER_CORO_CREATE; ++i) {
            Generator g = make_range(4);   // 创建一个协程帧 + 消费 4 个值 + 销毁
            uint64_t acc = 0;
            while (g.next()) acc += (uint64_t)g.value();
            g_vsink = acc;
        }
        auto t1 = now_ns();
        return (t1 - t0) / (double)ITER_CORO_CREATE;
    };
    bench("EXP1 coro_create", "ns/op", coro_run);

    std::cout << "  观察点：协程创建/销毁通常最轻，线程创建+join 次之，fork+waitpid 通常最重（见 §5）。\n";
    std::cout << "  注意：C++20 无栈协程的帧默认经全局 operator new 在堆上分配，创建并非「零成本」。\n";
}

// ---------------- 实验二：切换成本 ----------------
constexpr int ITER_PINGPONG = 10000;
constexpr int ITER_CORO_RESUME = 200000;
constexpr int ITER_FUNC_CALL = 2000000;

void experiment_two() {
    std::cout << "\n[实验二] 切换成本：线程 ping-pong / 协程 resume-suspend 往返 / 普通函数调用基线\n";

    // 线程 ping-pong：两个执行流通过管道交替，一个往返含 2 次阻塞切换 + 4 次系统调用，
    // 体现「线程切换含内核调度、睡眠/唤醒、可能的缓存冷启动」。
    auto pingpong_run = []() -> double {
        int a[2], b[2];
        if (::pipe(a) != 0 || ::pipe(b) != 0) return -1.0;
        int iters = ITER_PINGPONG;
        std::thread worker([&] {
            char c = 0;
            for (int i = 0; i < iters; ++i) {
                ssize_t n = ::read(a[0], &c, 1);
                if (n != 1) break;
                (void)::write(b[1], &c, 1);
            }
        });
        char c = 'z';
        auto t0 = now_ns();
        for (int i = 0; i < iters; ++i) {
            (void)::write(a[1], &c, 1);
            ssize_t n = ::read(b[0], &c, 1);
            if (n == 1) g_byte_acc += (uint64_t)(unsigned char)c;
        }
        auto t1 = now_ns();
        g_vsink = g_byte_acc;
        worker.join();
        ::close(a[0]); ::close(a[1]); ::close(b[0]); ::close(b[1]);
        return (t1 - t0) / (double)iters;
    };
    double pp = bench("EXP2 thread_pingpong", "ns/op", pingpong_run);

    // 协程 resume/suspend 往返：全程在单线程用户态，无系统调用、无内核调度，
    // 本质只是一次函数跳转 + 协程帧上的少量 bookkeeping。
    auto coro_run = []() -> double {
        Generator g = make_range(ITER_CORO_RESUME);
        uint64_t acc = 0;
        auto t0 = now_ns();
        for (int i = 0; i < ITER_CORO_RESUME; ++i) {
            g.next();
            acc += (uint64_t)g.value();
        }
        auto t1 = now_ns();
        g_vsink = acc;
        return (t1 - t0) / (double)ITER_CORO_RESUME;
    };
    double cr = bench("EXP2 coro_resume", "ns/op", coro_run);

    // 普通函数调用基线：noinline 的一次函数跳转，作为「用户态最低成本」参照。
    auto func_run = []() -> double {
        uint64_t acc = 0;
        auto t0 = now_ns();
        for (int i = 0; i < ITER_FUNC_CALL; ++i) {
            acc += func_call_baseline((uint64_t)i);
        }
        auto t1 = now_ns();
        g_vsink = acc;
        return (t1 - t0) / (double)ITER_FUNC_CALL;
    };
    double fc = bench("EXP2 func_call", "ns/op", func_run);

    emit("EXP2 pingpong_vs_coro_x", cr > 0 ? pp / cr : 0.0, "x");
    emit("EXP2 coro_vs_func_x", fc > 0 ? cr / fc : 0.0, "x");
    std::cout << "  解释：thread_pingpong 含睡眠/唤醒/调度/系统调用，通常是 µs 级；\n";
    std::cout << "  coro_resume 只是用户态函数跳转，介于函数调用与线程切换之间；func_call 是下限。\n";
}

// ---------------- 实验三：fork 与 COW ----------------
constexpr std::size_t COW_BYTES = 48u * 1024u * 1024u;  // 48 MB 匿名内存

struct CowResult {
    long minflt0, minflt1, majflt0, majflt1;
    double us;
    uint64_t checksum;
    int which;   // 0 = 只读扫描, 1 = 逐页写入
};

// 子进程中：对 fork 继承来的匿名内存做「只读扫描」或「逐页写入」。
// 用 getrusage(RUSAGE_SELF) 统计 minor/major fault 增量、clock_gettime 计时，
// 结果通过管道 write 回父进程后 _exit(0)。全程不碰 iostream/malloc/锁。
void cow_child(void* mem, std::size_t pages, std::size_t page_size, int which, int wfd) {
    struct rusage r0{}, r1{};
    (void)::getrusage(RUSAGE_SELF, &r0);
    double t0 = now_ns();

    volatile uint8_t* p = static_cast<volatile uint8_t*>(mem);
    uint64_t checksum = 0;
    for (std::size_t i = 0; i < pages; ++i) {
        std::size_t off = i * page_size;
        if (which == 1) {
            p[off] = (uint8_t)0xCD;          // 写 -> 触发 COW 写保护缺页 -> 复制物理页
            checksum += (uint64_t)p[off];
        } else {
            checksum += (uint64_t)p[off];    // 只读 -> 共享页，不触发 COW 缺页
        }
    }

    double t1 = now_ns();
    (void)::getrusage(RUSAGE_SELF, &r1);
    CowResult res{};
    res.minflt0 = r0.ru_minflt; res.minflt1 = r1.ru_minflt;
    res.majflt0 = r0.ru_majflt; res.majflt1 = r1.ru_majflt;
    res.us = (t1 - t0) / 1000.0;
    res.checksum = checksum;
    res.which = which;
    (void)::write(wfd, &res, sizeof(res));
    ::_exit(0);
}

// 父进程：fork 一个子进程做一轮扫描/写入，通过管道回收 CowResult。
CowResult cow_fork_round(void* mem, std::size_t pages, std::size_t page_size, int which) {
    int fd[2];
    if (::pipe(fd) != 0) { CowResult z{}; return z; }
    pid_t pid = ::fork();
    if (pid < 0) {                          // fork 失败：显式收尾，不阻塞
        ::close(fd[0]); ::close(fd[1]);
        CowResult z{};
        return z;
    }
    if (pid == 0) {
        ::close(fd[0]);
        cow_child(mem, pages, page_size, which, fd[1]);
    }
    ::close(fd[1]);
    CowResult res{};
    char* dst = reinterpret_cast<char*>(&res);
    std::size_t need = sizeof(res);
    while (need > 0) {                      // 循环读满结构体；正常一次 write 即读满
        ssize_t n = ::read(fd[0], dst, need);
        if (n <= 0) break;
        dst += n;
        need -= (std::size_t)n;
    }
    ::close(fd[0]);
    int status = 0;
    (void)::waitpid(pid, &status, 0);
    return res;
}

void experiment_three() {
    std::cout << "\n[实验三] fork 与写时复制（COW）：全页只读扫描 vs 逐页写入触发 COW\n";
    long page_size_long = ::sysconf(_SC_PAGESIZE);
    std::size_t page_size = page_size_long > 0 ? (std::size_t)page_size_long : 16384u;
    std::size_t pages = COW_BYTES / page_size;

    void* mem = ::mmap(nullptr, COW_BYTES, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANON, -1, 0);
    if (mem == MAP_FAILED) {
        std::cout << "  mmap 失败，跳过实验三\n";
        return;
    }

    // 父进程预触：按页写一遍，强制分配物理页、建立 PTE（本次缺页属于「首次触页」）。
    struct rusage pr0{}, pr1{};
    (void)::getrusage(RUSAGE_SELF, &pr0);
    volatile uint8_t* base = static_cast<volatile uint8_t*>(mem);
    for (std::size_t i = 0; i < pages; ++i) base[i * page_size] = (uint8_t)0xAB;
    (void)::getrusage(RUSAGE_SELF, &pr1);

    std::cout << "  页大小=" << page_size << " B, 匿名内存=" << COW_BYTES
              << " B, 页数=" << pages << "\n";
    emit("EXP3 cow_pages", (double)pages, "pages");
    emit("EXP3 prefault_minflt_delta", (double)(pr1.ru_minflt - pr0.ru_minflt), "faults");

    struct Round {
        double read_minflt, write_minflt, read_majflt, write_majflt;
        double read_us, write_us;
        uint64_t read_sum, write_sum;
    };
    // warmup 1 轮 + 5 轮；每轮分别 fork 一个「只读」子进程和一个「写入」子进程。
    auto one_round = [&]() -> Round {
        CowResult a = cow_fork_round(mem, pages, page_size, 0);
        CowResult b = cow_fork_round(mem, pages, page_size, 1);
        Round r{};
        r.read_minflt = (double)(a.minflt1 - a.minflt0);
        r.write_minflt = (double)(b.minflt1 - b.minflt0);
        r.read_majflt = (double)(a.majflt1 - a.majflt0);
        r.write_majflt = (double)(b.majflt1 - b.majflt0);
        r.read_us = a.us;
        r.write_us = b.us;
        r.read_sum = a.checksum;
        r.write_sum = b.checksum;
        return r;
    };

    (void)one_round();  // warmup
    Round rounds[5]{};
    for (int i = 0; i < 5; ++i) rounds[i] = one_round();

    auto med = [](double a, double b, double c, double d, double e) {
        double s[5] = {a, b, c, d, e};
        std::sort(s, s + 5);
        return s[2];
    };
    double read_minflt = med(rounds[0].read_minflt, rounds[1].read_minflt,
                            rounds[2].read_minflt, rounds[3].read_minflt, rounds[4].read_minflt);
    double write_minflt = med(rounds[0].write_minflt, rounds[1].write_minflt,
                             rounds[2].write_minflt, rounds[3].write_minflt, rounds[4].write_minflt);
    double read_majflt = med(rounds[0].read_majflt, rounds[1].read_majflt,
                            rounds[2].read_majflt, rounds[3].read_majflt, rounds[4].read_majflt);
    double write_majflt = med(rounds[0].write_majflt, rounds[1].write_majflt,
                             rounds[2].write_majflt, rounds[3].write_majflt, rounds[4].write_majflt);
    double read_us = med(rounds[0].read_us, rounds[1].read_us,
                        rounds[2].read_us, rounds[3].read_us, rounds[4].read_us);
    double write_us = med(rounds[0].write_us, rounds[1].write_us,
                         rounds[2].write_us, rounds[3].write_us, rounds[4].write_us);

    emit("EXP3 cow_read_minflt", read_minflt, "faults");
    emit("EXP3 cow_write_minflt", write_minflt, "faults");
    emit("EXP3 cow_read_majflt", read_majflt, "faults");
    emit("EXP3 cow_write_majflt", write_majflt, "faults");
    emit("EXP3 cow_read_us", read_us, "us");
    emit("EXP3 cow_write_us", write_us, "us");
    emit("EXP3 cow_write_read_us_x", read_us > 0 ? write_us / read_us : 0.0, "x");

    // 校验和：只读应读到父进程预触的 0xAB，写入后应读到 0xCD，二者都必须是确定值。
    uint64_t expect_read = (uint64_t)0xAB * pages;
    uint64_t expect_write = (uint64_t)0xCD * pages;
    bool sum_ok = true;
    for (int i = 0; i < 5; ++i) {
        if (rounds[i].read_sum != expect_read || rounds[i].write_sum != expect_write) sum_ok = false;
    }
    std::cout << "  子进程校验和: 只读=" << rounds[4].read_sum << "(期望" << expect_read
              << "), 写入=" << rounds[4].write_sum << "(期望" << expect_write
              << ") -> " << (sum_ok ? "PASS" : "FAIL") << "\n";
    if (!sum_ok) g_checksum_ok = false;

    // RUSAGE_CHILDREN 交叉验证（所有已回收子进程的累计 fault，口径与单进程 SELF 不同）。
    struct rusage cr{};
    (void)::getrusage(RUSAGE_CHILDREN, &cr);
    emit("EXP3 children_cumulative_minflt", (double)cr.ru_minflt, "faults");
    emit("EXP3 children_cumulative_majflt", (double)cr.ru_majflt, "faults");

    std::cout << "  结论：fork 只复制页表、不复制物理内存；写入一侧耗时显著高于只读\n";
    std::cout << "  （EXP3 cow_write_read_us_x，来自写时复制物理页），这就是 COW 的本机证据。\n";
    std::cout << "  平台注意：本机 macOS 的 getrusage 把「只读」与「写入」都记为约等于页数的\n";
    std::cout << "  minflt（子进程首次建立映射），两者读数相同，不能用 minflt 差值判定 COW；\n";
    std::cout << "  Linux 上通常是只读≈0、写入≈页数。这里数字仅作本机相对对照，\n";
    std::cout << "  不等同 Linux COW 缺页精确计数；Linux 内部实现数字均为文献量级（见 §4.7）。\n";

    ::munmap(mem, COW_BYTES);
}

// ---------------- 实验四：协程 vs 普通循环 / 负收益配置 ----------------
constexpr int EXP4_N = 1000000;

// 三条路径共用同一个「业务计算」：滚动累加并插入 volatile g_mix，
// 防止编译器把直接 for 循环闭式优化成常数，保证三条路径都做真实累加、校验和可比。
inline uint64_t mix_add(uint64_t acc, int v) {
    return acc + (uint64_t)v + g_mix;
}

void experiment_four() {
    std::cout << "\n[实验四] generator 产出 100 万个整数：手写 generator / 直接 for 循环 / std::function 回调\n";

    auto gen_run = []() -> double {
        uint64_t acc = 0;
        Generator g = make_range(EXP4_N);
        auto t0 = now_ns();
        for (int i = 0; i < EXP4_N; ++i) {
            g.next();
            acc = mix_add(acc, g.value());
        }
        auto t1 = now_ns();
        g_vsink = acc;
        g_sum_gen = acc;
        return (t1 - t0) / (double)EXP4_N;
    };
    double ga = bench("EXP4 generator", "ns/op", gen_run);

    auto for_run = []() -> double {
        uint64_t acc = 0;
        auto t0 = now_ns();
        for (int i = 0; i < EXP4_N; ++i) {
            acc = mix_add(acc, i);
        }
        auto t1 = now_ns();
        g_vsink = acc;
        g_sum_for = acc;
        return (t1 - t0) / (double)EXP4_N;
    };
    double fa = bench("EXP4 for_loop", "ns/op", for_run);

    auto cb_run = []() -> double {
        uint64_t acc = 0;
        std::function<void(int)> cb = [&](int v) { acc = mix_add(acc, v); };
        auto t0 = now_ns();
        for (int i = 0; i < EXP4_N; ++i) {
            cb(i);
        }
        auto t1 = now_ns();
        g_vsink = acc;
        g_sum_cb = acc;
        return (t1 - t0) / (double)EXP4_N;
    };
    double ca = bench("EXP4 std_function", "ns/op", cb_run);

    emit("EXP4 generator_vs_for_x", fa > 0 ? ga / fa : 0.0, "x");
    emit("EXP4 stdfunction_vs_for_x", fa > 0 ? ca / fa : 0.0, "x");

    // 校验和一致性断言：三条路径必须得到完全相同的累加结果。
    bool ok = (g_sum_gen == g_sum_for) && (g_sum_for == g_sum_cb);
    if (!ok) g_checksum_ok = false;
    std::cout << "  校验和: generator=" << g_sum_gen << " for_loop=" << g_sum_for
              << " std_function=" << g_sum_cb << " -> " << (ok ? "PASS" : "FAIL") << "\n";

    std::cout << "  [负收益配置] generator 与 std::function 在纯 CPU 密集累加里都比直接 for 循环慢：\n";
    std::cout << "    - generator：每次取值要 resume/suspend、过 promise/coroutine_handle、帧在堆上，\n";
    std::cout << "      且挂起点阻止内联与向量化 -> ns/op 明显更高（倍率见 EXP4 generator_vs_for_x）。\n";
    std::cout << "    - std::function：类型擦除带来间接调用、可能的堆分配，编译器难以内联回调，\n";
    std::cout << "      纯累加场景下是「过度抽象」负收益（倍率见 EXP4 stdfunction_vs_for_x）。\n";
    std::cout << "  结论：协程/回调的价值在「协作式挂起 + IO 多路复用 / 生成器惰性求值」，\n";
    std::cout << "  不是替代紧密的数值循环；CPU 密集、需要真并行的策略计算应直接用循环或线程。\n";
}

// ---------------- 平台占位实验 ----------------
void platform_probe() {
    std::cout << "\n[平台占位] Linux 内部实现探测 / macOS 可用性声明\n";
#if defined(__linux__)
    std::cout << "  [Linux] 读取 /proc/self/status:\n";
    {
        std::ifstream in("/proc/self/status");
        std::string line;
        while (std::getline(in, line)) {
            if (line.rfind("Threads:", 0) == 0 || line.rfind("VmRSS:", 0) == 0) {
                std::cout << "    " << line << "\n";
            }
        }
    }
    std::cout << "  [Linux] clone(2) 标志说明：CLONE_VM|CLONE_FS|CLONE_FILES|CLONE_SIGHAND\n";
    std::cout << "    全部置位 => 共享地址空间/文件系统/描述符/信号处理 = 线程；\n";
    std::cout << "    全不置位 => 独立资源容器 = 进程；fork(2) 大致是 clone(SIGCHLD)。\n";
#else
    std::cout << "  /proc/self/status、clone(2) 直接暴露、Linux CLONE_* 参数：\n";
    std::cout << "    本机 macOS 不可用、未验证（仅做机制对照，Linux 内部数字为文献量级）。\n";
    std::cout << "  clone 标志概念（Linux，本机未验证）：CLONE_VM|CLONE_FS|CLONE_FILES\n";
    std::cout << "    |CLONE_SIGHAND 全置位 => 线程；全不置位 => 进程。\n";
#endif
    // 跨平台真实可用的探测：getrusage + sysconf。
    struct rusage ru{};
    (void)::getrusage(RUSAGE_SELF, &ru);
    long ps = ::sysconf(_SC_PAGESIZE);
    long ncpu = ::sysconf(_SC_NPROCESSORS_CONF);
    std::cout << "  本机可用信息: sysconf(_SC_PAGESIZE)=" << ps
              << " B, _SC_NPROCESSORS_CONF=" << ncpu
              << ", getrusage(RUSAGE_SELF) ru_maxrss=" << ru.ru_maxrss
              << " ru_minflt=" << ru.ru_minflt << " ru_majflt=" << ru.ru_majflt << "\n";
    emit("EXP0 platform_pagesize", (double)ps, "B");
    emit("EXP0 platform_ncpu", (double)ncpu, "cores");
    std::cout << "  说明：macOS 无 glibc、无 malloc_usable_size 语义、无 /proc/self/status；\n";
    std::cout << "  精细 RSS 拆分仅此粗粒度可用，Linux 内部实现细节不作本机实测。\n";
}

}  // namespace

int main() {
    std::signal(SIGALRM, on_alarm);
    (void)::alarm(18);   // 全局超时兜底：单次完整运行 <= 20 秒，实测兜底触发 = 0

    std::cout << "== 进程 / 线程 / 协程与 fork 写时复制：四个机制对照实验 ==\n";
    std::cout << "本机: Apple M2 Pro / macOS 26.5.1 (Darwin 25.5.0) / arm64 / Apple clang 17\n";
    std::cout << "每个性能实验: warmup + 程序内 5 次取中位数；固定迭代、不死等、全局 alarm(18) 兜底。\n";

    platform_probe();
    experiment_one();
    experiment_two();
    experiment_three();
    experiment_four();

    std::cout << "\n== SUMMARY (所有关键结果汇总，供整体跑 3 次取中位数) ==\n";
    for (const auto& l : g_results) std::cout << l << "\n";
    std::cout << "EXP4 checksum_all " << (g_checksum_ok ? "PASS" : "FAIL") << "\n";
    std::cout << "== SUMMARY END ==\n";
    return g_checksum_ok ? 0 : 1;
}
