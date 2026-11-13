// 文件 IO 与 page cache：write / fsync / mmap — 四个实验的可运行示例
// 编译: g++ -std=c++20 -O2 -Wall -o /tmp/os_io example.cpp && /tmp/os_io
//
// 本机平台：Apple M2 Pro / macOS 26.5.1 (Darwin 25.5.0) / arm64 / 16 KB 页 / APFS + SSD。
//   - macOS 的 fsync() 不保证数据真正落盘，需要 fcntl(fd, F_FULLFSYNC) 才会刷磁盘自带缓存；
//   - fdatasync 在 macOS 上的语义与 Linux 不同，本例只在 Linux 分支使用；
//   - 本机没有 O_DIRECT / sync_file_range / io_uring，也没有 /proc/meminfo 的 Dirty/Writeback；
//   - posix_fadvise 支持有限，缓存绕过用 fcntl(F_NOCACHE) / F_RDAHEAD。
//   - 所有 Linux-only 特性一律 #if defined(__linux__) 条件编译占位，运行时明确打印「本机 macOS 不可用、未验证」。
//
// 通用约定（与仓库既有知识点 example 一致）：
//   1. 所有临时文件用 mkstemp 建在系统临时目录 /tmp，程序结束 unlink 清理，绝不在仓库目录留编译产物或数据文件；
//   2. 每个实验 warmup 1 轮 + 程序内 5 轮测量取中位数；固定迭代、不死等；
//   3. 全局软超时兜底（g_deadline，逐轮检查），单次完整运行控制在 20 秒内；
//   4. 关键结果行统一形如 "EXPn <name> <value> <unit>"，结尾 SUMMARY 区再打印一次；
//   5. 本轮只做编译 + 一次 smoke test 的机制示意，不把本机绝对数字外推到生产 NVMe / 带电池 RAID 卡。

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <random>
#include <string>
#include <vector>

#include <cerrno>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#if defined(__linux__)
#include <fstream>
#include <sys/syscall.h>
#endif

namespace {

using Clock = std::chrono::steady_clock;

// ============ 全局：软超时死线与关键结果行 ============
Clock::time_point g_deadline;
std::vector<std::string> g_key_lines;

bool time_up() { return Clock::now() >= g_deadline; }

std::string fmt(double v, int prec = 1) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.*f", prec, v);
    return std::string(buf);
}

void emit(const std::string& line) {
    std::cout << line << "\n";
    g_key_lines.push_back(line);
}

void emit_kv(const char* tag, const std::string& name, double v, const char* unit) {
    emit(std::string(tag) + " " + name + " " + fmt(v) + " " + unit);
}

double median_of(std::vector<double> v) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const std::size_t n = v.size();
    return (n % 2) ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2.0;
}

double percentile_of(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    std::size_t idx = static_cast<std::size_t>(p * static_cast<double>(v.size() - 1));
    if (idx >= v.size()) idx = v.size() - 1;
    return v[idx];
}

inline double ns_between(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double, std::nano>(b - a).count();
}

// ============ /tmp 临时文件 RAII：构造 mkstemp，析构 close + unlink ============
struct TempFile {
    char path[64];
    int fd;

    explicit TempFile(const char* prefix) : fd(-1) {
        std::snprintf(path, sizeof(path), "/tmp/%s_XXXXXX", prefix);
        path[sizeof(path) - 1] = '\0';
        fd = ::mkstemp(path);
    }
    ~TempFile() {
        if (fd >= 0) {
            int r = ::close(fd);
            (void)r;
        }
        int u = ::unlink(path);
        (void)u;
    }
    bool ok() const { return fd >= 0; }
};

// 全量写（处理部分写），成功返回 true
bool write_all(int fd, const char* buf, std::size_t n) {
    std::size_t off = 0;
    while (off < n) {
        ssize_t r = ::write(fd, buf + off, n - off);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            return false;
        }
        off += static_cast<std::size_t>(r);
    }
    return true;
}

// 顺序读满 total 字节到 buf（buf 至少 chunk 大），返回实际读到的字节数
std::uint64_t read_seq(int fd, char* buf, std::size_t chunk, std::size_t total) {
    std::uint64_t sum = 0;
    std::size_t done = 0;
    while (done < total) {
        std::size_t want = std::min(chunk, total - done);
        ssize_t r = ::read(fd, buf, want);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            break;
        }
        sum += static_cast<std::uint64_t>(r);
        done += static_cast<std::size_t>(r);
    }
    return sum;
}

constexpr const char* kPlatform =
#if defined(__APPLE__)
    "macOS / Apple Silicon";
#else
    "Linux";
#endif

// =====================================================================
// 实验一：写入路径与持久化阶梯
//   (a) write 不清缓存（page cache 命中）  (b) write+fsync 每笔
//   (c) write+F_FULLFSYNC 每笔（macOS）     (d) write 攒批 + 末尾一次 fsync
//   额外：每笔 lseek+write（看起来可控、实则徒增 syscall 的负收益）
//   Linux 分支补 fdatasync / O_DSYNC 占位。
// =====================================================================
enum class WMode { PLAIN, FSYNC_EACH, FULLFSYNC_EACH, BATCH_FSYNC, LSEEK_WRITE };

struct Exp1Result {
    double ns_per_rec = 0.0;  // 批次法：整轮耗时 / N 的 5 轮中位数
    double p50 = 0.0;         // 逐条样本 p50
    double p99 = 0.0;         // 逐条样本 p99
};

Exp1Result measure_write(int fd, char* buf, int rec, int n, int rounds, WMode mode) {
    std::vector<double> round_ns_per_rec;
    std::vector<double> per_rec_samples;

    for (int r = 0; r < rounds; ++r) {
        if (time_up()) break;  // 全局软超时兜底：逐轮检查，不死等
        int t = ::ftruncate(fd, 0);
        (void)t;
        off_t ls = ::lseek(fd, 0, SEEK_SET);
        (void)ls;

        Clock::time_point t0 = Clock::now();
        for (int i = 0; i < n; ++i) {
            Clock::time_point s0 = Clock::now();
            switch (mode) {
                case WMode::LSEEK_WRITE: {
                    off_t o = static_cast<off_t>(i) * static_cast<off_t>(rec);
                    off_t l = ::lseek(fd, o, SEEK_SET);
                    (void)l;
                    (void)write_all(fd, buf, static_cast<std::size_t>(rec));
                    break;
                }
                case WMode::PLAIN:
                case WMode::BATCH_FSYNC:
                    (void)write_all(fd, buf, static_cast<std::size_t>(rec));
                    break;
                case WMode::FSYNC_EACH:
                    (void)write_all(fd, buf, static_cast<std::size_t>(rec));
                    { int f = ::fsync(fd); (void)f; }
                    break;
                case WMode::FULLFSYNC_EACH:
                    (void)write_all(fd, buf, static_cast<std::size_t>(rec));
#if defined(__APPLE__)
                    { int f = ::fcntl(fd, F_FULLFSYNC); (void)f; }
#else
                    { int f = ::fsync(fd); (void)f; }
#endif
                    break;
            }
            Clock::time_point s1 = Clock::now();
            if (r > 0) per_rec_samples.push_back(ns_between(s0, s1));  // warmup 轮不计入
        }
        if (mode == WMode::BATCH_FSYNC) {
            int f = ::fsync(fd);
            (void)f;  // 攒批：末尾只同步一次，成本摊薄到 N 条
        }
        Clock::time_point t1 = Clock::now();
        if (r > 0) round_ns_per_rec.push_back(ns_between(t0, t1) / static_cast<double>(n));
    }

    Exp1Result res;
    res.ns_per_rec = median_of(round_ns_per_rec);
    res.p50 = percentile_of(per_rec_samples, 0.50);
    res.p99 = percentile_of(per_rec_samples, 0.99);
    return res;
}

void experiment_one() {
    std::cout << "== 实验一：写入路径与持久化阶梯（记录 4 KiB，warmup+5 轮中位数）==\n";
    TempFile f("os_io_w");
    if (!f.ok()) {
        std::cout << "  mkstemp 失败，跳过实验一\n";
        return;
    }
    constexpr int kRec = 4096;
    std::vector<char> buf(static_cast<std::size_t>(kRec), 0x5A);
    char* b = buf.data();

    std::cout << "  说明：每轮 ftruncate(0) 重置同一文件；PLAIN 为顺序追加（page cache 命中）。\n";

    Exp1Result plain = measure_write(f.fd, b, kRec, 512, 6, WMode::PLAIN);
    Exp1Result fsync_each = measure_write(f.fd, b, kRec, 40, 6, WMode::FSYNC_EACH);
    Exp1Result full_each = measure_write(f.fd, b, kRec, 8, 6, WMode::FULLFSYNC_EACH);
    Exp1Result batch = measure_write(f.fd, b, kRec, 512, 6, WMode::BATCH_FSYNC);
    Exp1Result lseek = measure_write(f.fd, b, kRec, 512, 6, WMode::LSEEK_WRITE);

    // 关键结果行：主口径 ns/rec（批次法） + 逐条 p99
    emit_kv("EXP1", "write_plain", plain.ns_per_rec, "ns/rec");
    emit_kv("EXP1", "write_plain_p99", plain.p99, "ns");
    emit_kv("EXP1", "fsync_each", fsync_each.ns_per_rec, "ns/rec");
    emit_kv("EXP1", "fsync_each_p99", fsync_each.p99, "ns");
    emit_kv("EXP1", "fullfsync_each", full_each.ns_per_rec, "ns/rec");
    emit_kv("EXP1", "fullfsync_each_p99", full_each.p99, "ns");
    emit_kv("EXP1", "batch_fsync", batch.ns_per_rec, "ns/rec");
    emit_kv("EXP1", "batch_fsync_p99", batch.p99, "ns");
    emit_kv("EXP1", "lseek_write", lseek.ns_per_rec, "ns/rec");
    emit_kv("EXP1", "lseek_write_p99", lseek.p99, "ns");

    std::cout << "  [语义阶梯] write < fdatasync(仅 Linux) < fsync < F_FULLFSYNC(macOS)。\n";
    std::cout << "  [负收益配置] fullfsync_each：每笔追求最强持久化，热路径 ns/rec 相对 write_plain 数量级劣化；\n";
    std::cout << "               lseek_write：显式 lseek + write 每笔多一次 syscall，负收益体现在 syscall 次数增加。\n";
    std::cout << "  [标注] write_plain / batch_fsync / lseek_write 的逐条 p99 受计时分辨率限制（纳秒级操作），\n";
    std::cout << "         以批次法 ns/rec 为主口径；lseek_write 本机 ns/rec 受噪声影响未必稳定高于 write_plain。\n";
    std::cout << "         fsync / F_FULLFSYNC 模式的逐条 p99 反映真实同步抖动。\n";
    std::cout << "  [标注] macOS 的 fsync 不保证落盘，F_FULLFSYNC 才刷磁盘缓存；断电仍可能丢写入 page cache 的数据。\n";

#if defined(__linux__)
    // Linux 分支：补 O_DSYNC 打开方式的实际测量（fdatasync 语义仅 Linux 本例使用）
    int dfd = ::open(f.path, O_WRONLY | O_DSYNC);
    if (dfd >= 0) {
        Exp1Result od = measure_write(dfd, b, kRec, 40, 6, WMode::PLAIN);
        emit_kv("EXP1", "o_dsync_each", od.ns_per_rec, "ns/rec");
        int c = ::close(dfd);
        (void)c;
    }
    std::cout << "  [Linux] fdatasync / O_DSYNC：每笔同步数据 + 必要元数据，成本介于 write 与 fsync 之间。\n";
#else
    std::cout << "  [占位] fdatasync_each / O_DSYNC：本机 macOS 语义与 Linux 不同，本机 macOS 不可用、未验证。\n";
#endif
}

// =====================================================================
// 实验二：page cache 冷 / 热
//   (a) 刚写完立刻顺序读（热缓存）  (b) F_NOCACHE / DONTNEED 尽量绕缓存  (c) 关闭再重新 open 后读
// =====================================================================
void experiment_two() {
    std::cout << "== 实验二：page cache 冷/热（32 MiB 顺序读，warmup+5 轮中位数）==\n";
    constexpr std::size_t kFile = 32u * 1024u * 1024u;
    constexpr std::size_t kChunk = 1u * 1024u * 1024u;
    const long page = ::sysconf(_SC_PAGESIZE);

    char path[] = "/tmp/os_io_cold_XXXXXX";
    int fd = ::mkstemp(path);
    if (fd < 0) {
        std::cout << "  mkstemp 失败，跳过实验二\n";
        return;
    }
    std::vector<char> wbuf(kChunk, static_cast<char>(0xA5));
    for (std::size_t off = 0; off < kFile; off += kChunk) {
        (void)write_all(fd, wbuf.data(), kChunk);
    }
    int sf = ::fsync(fd);
    (void)sf;
    std::vector<char> rbuf(kChunk);

    // rounds = warmup 1 + 5 轮测量；reopen=true 表示每轮都 close/open 重建 fd
    auto run_seq = [&](int rfd, int rounds, const char* label, bool reopen_each_round,
                       bool nocache) -> void {
        std::vector<double> mbs, nsp;
        for (int r = 0; r < rounds; ++r) {
            if (time_up()) break;
            int cur = rfd;
            if (reopen_each_round) {
                cur = ::open(path, O_RDONLY);
                if (cur < 0) break;
#if defined(__APPLE__)
                if (nocache) { int f = ::fcntl(cur, F_NOCACHE, 1); (void)f; }
#elif defined(__linux__)
                if (nocache) { int f = ::posix_fadvise(cur, 0, 0, POSIX_FADV_DONTNEED); (void)f; }
#endif
            }
            off_t l = ::lseek(cur, 0, SEEK_SET);
            (void)l;
            Clock::time_point t0 = Clock::now();
            std::uint64_t got = read_seq(cur, rbuf.data(), kChunk, kFile);
            Clock::time_point t1 = Clock::now();
            (void)got;
            if (reopen_each_round) { int c = ::close(cur); (void)c; }
            if (r > 0) {
                double ns = ns_between(t0, t1);
                mbs.push_back(static_cast<double>(kFile) * 1000.0 / ns);  // MB/s
                double npages = static_cast<double>(kFile) /
                                static_cast<double>(page > 0 ? page : 16384);
                nsp.push_back(ns / npages);
            }
        }
        emit_kv("EXP2", std::string(label) + "_mbs", median_of(mbs), "MB/s");
        emit_kv("EXP2", std::string(label) + "_nspage", median_of(nsp), "ns/page");
    };

    // (a) 热：写完未关闭的 fd，缓存命中
    run_seq(fd, 6, "hot", false, false);
    // 关闭原始 fd，后续 (b)/(c) 都重新 open，模拟「关闭再重新打开」
    int c0 = ::close(fd);
    (void)c0;
    // (b) 尽量绕过缓存：macOS F_NOCACHE / Linux POSIX_FADV_DONTNEED
    run_seq(-1, 6, "nocache", true, true);
    // (c) 关闭再重新 open 后读（不做任何绕过设置）
    run_seq(-1, 6, "reopen", true, false);

    int u = ::unlink(path);
    (void)u;

    std::cout << "  [标注] 本机 macOS 缓存绕不干净：F_NOCACHE 只影响该 fd 后续 I/O，系统 page cache 中已有副本，\n";
    std::cout << "         结果只作机制示意，不等于磁盘真实带宽；APFS + SSD + 本机统一内存缓存使绝对数字不可外推。\n";
    std::cout << "  [标注] reopen 与 hot 接近，说明「关闭再 open」并不等于冷读；缓存污染（回放读大文件挤出热数据）\n";
    std::cout << "         与脏页回写造成的延迟尖刺，见 README §4.3 及 virtual-memory-tlb 的 major fault 说明。\n";
#if !defined(__linux__)
    std::cout << "  [占位] posix_fadvise(POSIX_FADV_DONTNEED) 为 Linux 方案，本机 macOS 未验证。\n";
#endif
}

// =====================================================================
// 实验三：mmap vs pread 随机读（含缺页 minor fault 增量与 checksum 一致性）
// =====================================================================
void experiment_three() {
    std::cout << "== 实验三：mmap vs pread 随机读（固定种子，warmup+5 轮中位数）==\n";
    constexpr std::size_t kFile = 16u * 1024u * 1024u;
    constexpr std::size_t kChunk = 1u * 1024u * 1024u;
    constexpr int kOps = 20000;
    constexpr std::size_t kLen = 64;

    TempFile f("os_io_mm");
    if (!f.ok()) {
        std::cout << "  mkstemp 失败，跳过实验三\n";
        return;
    }
    std::vector<char> wbuf(kChunk, static_cast<char>(0x3C));
    for (std::size_t off = 0; off < kFile; off += kChunk) {
        (void)write_all(f.fd, wbuf.data(), kChunk);
    }
    int sf = ::fsync(f.fd);
    (void)sf;

    // 固定种子生成可复现的随机偏移（64B 对齐，保证 +kLen 不越界）
    std::mt19937 rng(20261113u);
    std::vector<off_t> offs(static_cast<std::size_t>(kOps));
    const std::uint64_t slots = (kFile - kLen) / kLen;
    for (int i = 0; i < kOps; ++i) {
        offs[static_cast<std::size_t>(i)] =
            static_cast<off_t>((static_cast<std::uint64_t>(rng()) % slots) * kLen);
    }

    auto checksum_bytes = [&](const char* p) -> std::uint64_t {
        std::uint64_t s = 0;
        for (std::size_t j = 0; j < kLen; ++j) {
            s += static_cast<unsigned char>(p[j]);
        }
        return s;
    };

    // ---- (a) pread ----
    std::vector<double> pread_ns;
    std::uint64_t sum_pread = 0;
    {
        std::vector<char> rb(kLen);
        for (int r = 0; r < 6; ++r) {
            if (time_up()) break;
            Clock::time_point t0 = Clock::now();
            std::uint64_t s = 0;
            for (int i = 0; i < kOps; ++i) {
                ssize_t got = ::pread(f.fd, rb.data(), kLen, offs[static_cast<std::size_t>(i)]);
                if (got == static_cast<ssize_t>(kLen)) s += checksum_bytes(rb.data());
            }
            Clock::time_point t1 = Clock::now();
            sum_pread = s;
            if (r > 0) pread_ns.push_back(ns_between(t0, t1) / static_cast<double>(kOps));
        }
    }
    double pread_op = median_of(pread_ns);
    emit_kv("EXP3", "pread", pread_op, "ns/op");

    // ---- (b)(c) mmap 变体 ----
    struct MmapResult {
        double op = 0.0;
        std::uint64_t sum = 0;
        long minflt = 0;
    };

    auto run_mmap = [&](bool use_madvise, const char* label) -> MmapResult {
        MmapResult res;
        void* mm = ::mmap(nullptr, kFile, PROT_READ, MAP_PRIVATE, f.fd, 0);
        if (mm == MAP_FAILED) {
            std::cout << "  mmap 失败，跳过 " << label << "\n";
            return res;
        }
        const char* base = static_cast<const char*>(mm);
#if defined(MADV_RANDOM)
        if (use_madvise) {
            int m = ::madvise(mm, kFile, MADV_RANDOM);
            (void)m;
        }
#else
        if (use_madvise) {
            std::cout << "  MADV_RANDOM 本机不可用、未验证\n";
        }
#endif
        // 首访 minor fault 增量：getrusage 前后差值（首次指针访问触发缺页建页表）
        struct rusage a, b;
        (void)::getrusage(RUSAGE_SELF, &a);
        std::uint64_t touch = 0;
        for (int i = 0; i < kOps; ++i) {
            touch += checksum_bytes(base + offs[static_cast<std::size_t>(i)]);
        }
        (void)::getrusage(RUSAGE_SELF, &b);
        (void)touch;
        res.minflt = static_cast<long>(b.ru_minflt - a.ru_minflt);
        emit(std::string("EXP3 ") + label + "_minflt_inc " + std::to_string(res.minflt) + " faults");

        // warmup + 5 轮稳态随机读（映射已驻留，测稳态 ns/op）
        std::vector<double> samples;
        for (int r = 0; r < 6; ++r) {
            if (time_up()) break;
            Clock::time_point t0 = Clock::now();
            std::uint64_t s = 0;
            for (int i = 0; i < kOps; ++i) {
                s += checksum_bytes(base + offs[static_cast<std::size_t>(i)]);
            }
            Clock::time_point t1 = Clock::now();
            res.sum = s;
            if (r > 0) samples.push_back(ns_between(t0, t1) / static_cast<double>(kOps));
        }
        int mu = ::munmap(mm, kFile);
        (void)mu;

        res.op = median_of(samples);
        emit_kv("EXP3", label, res.op, "ns/op");
        return res;
    };

    MmapResult m = run_mmap(false, "mmap");
    MmapResult madv = run_mmap(true, "mmap_madv_random");

    // checksum 一致性（三种方式读到的字节完全相同）
    bool ok = (sum_pread == m.sum) && (sum_pread == madv.sum);
    emit(std::string("EXP3 checksum_pread ") + std::to_string(sum_pread) + " sum");
    emit(std::string("EXP3 checksum_mmap ") + std::to_string(m.sum) + " sum");
    emit(std::string("EXP3 checksum_madv ") + std::to_string(madv.sum) + " sum");
    emit(std::string("EXP3 checksum_match ") + (ok ? "PASS" : "FAIL"));

    // 反转 / 负收益判断（如实按实测结果标注，不预判）
    if (m.op > pread_op) {
        std::cout << "  [反转/负收益] 本规模下 mmap 随机读稳态 ns/op 高于 pread：首次访问 minor fault 建立页表、\n";
        std::cout << "                 页表/TLB 压力超过省下的一次内核->用户拷贝；mmap 不是万能零拷贝。\n";
    } else {
        std::cout << "  [观察] 本规模下 mmap 稳态快于 pread（省一次内核->用户拷贝）；但首访 minor fault 增量\n";
        std::cout << "         （见 *_minflt_inc）是冷启动成本，随机小写还会造成页脏与回写放大，见 README §4.4。\n";
    }
    std::cout << "  [反向思考] mmap 在小规模 / 随机小写 / 生命周期短的场景未必更快：缺页、页表、TLB、\n";
    std::cout << "             msync 与脏页回写都要算进成本，不能只看「少一次拷贝」。\n";
    std::cout << "  [平台标注] getrusage(ru_minflt) 的 mmap 首访增量本机可能为 0：macOS 对文件映射缺页的\n";
    std::cout << "             计数口径与 Linux 不同，计数为 0 不代表「零缺页」，缺页/页表成本见 README §4.4。\n";
}

// =====================================================================
// 实验四：平台能力探测 + Linux 占位
//   macOS 下真实探测 sysconf(_SC_PAGESIZE)、F_FULLFSYNC/F_NOCACHE/F_RDAHEAD、pathconf；
//   Linux 分支读 /proc/meminfo 的 Dirty/Writeback 并说明 O_DIRECT/sync_file_range/io_uring。
// =====================================================================
void experiment_four() {
    std::cout << "== 实验四：平台能力探测 + Linux 占位 ==\n";
    long pg = ::sysconf(_SC_PAGESIZE);
    emit(std::string("EXP4 pagesize ") + std::to_string(pg) + " bytes");

    TempFile f("os_io_probe");
    if (f.ok()) {
        char one[64];
        std::memset(one, 0x11, sizeof(one));
        (void)write_all(f.fd, one, sizeof(one));
#if defined(__APPLE__)
        int r1 = ::fcntl(f.fd, F_FULLFSYNC);
        std::cout << "  F_FULLFSYNC 真实探测: " << (r1 == 0 ? "可用(fcntl 返回 0)" : "失败") << "\n";
        int r2 = ::fcntl(f.fd, F_NOCACHE, 1);
        std::cout << "  F_NOCACHE 真实探测: " << (r2 == 0 ? "可用(fcntl 返回 0)" : "失败") << "\n";
        int r3 = ::fcntl(f.fd, F_RDAHEAD, 1);
        std::cout << "  F_RDAHEAD 真实探测: " << (r3 == 0 ? "可用(fcntl 返回 0)" : "失败") << "\n";
#else
        std::cout << "  F_FULLFSYNC / F_NOCACHE / F_RDAHEAD 为 macOS fcntl 命令，本机非 macOS 未验证\n";
#endif
    }

    long nm = ::pathconf("/tmp", _PC_NAME_MAX);
    emit(std::string("EXP4 pathconf_name_max ") + std::to_string(nm) + " bytes");
#if defined(_PC_XATTR_SIZE_BITS)
    long xa = ::pathconf("/tmp", _PC_XATTR_SIZE_BITS);
    emit(std::string("EXP4 pathconf_xattr_size_bits ") + std::to_string(xa) + " bits");
#endif

#if defined(__linux__)
    {
        std::ifstream in("/proc/meminfo");
        std::string line;
        while (std::getline(in, line)) {
            if (line.rfind("Dirty:", 0) == 0 || line.rfind("Writeback:", 0) == 0) {
                std::cout << "  /proc/meminfo: " << line << "\n";
            }
        }
    }
#if defined(O_DIRECT)
    std::cout << "  O_DIRECT: 编译期可见（Linux），运行时未验证\n";
#else
    std::cout << "  O_DIRECT: 编译期不可见\n";
#endif
    std::cout << "  sync_file_range: Linux 专属回写接口，运行时未验证\n";
#if defined(__NR_io_uring_setup)
    std::cout << "  io_uring: __NR_io_uring_setup 编译期可见，运行时未验证\n";
#else
    std::cout << "  io_uring: 未检测到 __NR_io_uring_setup，运行时未验证\n";
#endif
#else
    std::cout << "  O_DIRECT / sync_file_range / io_uring / /proc/meminfo 的 Dirty/Writeback：本机 macOS 不可用、未验证\n";
#endif
}

}  // namespace

int main() {
    std::cout << "== 文件 IO 与 page cache：write / fsync / mmap ==\n";
    std::cout << "平台: " << kPlatform
              << " | 全局软超时 18s | warmup 1 + 5 轮中位数 | 临时文件在 /tmp 并 unlink\n";
    g_deadline = Clock::now() + std::chrono::seconds(18);

    experiment_one();
    experiment_two();
    experiment_three();
    experiment_four();

    std::cout << "== SUMMARY（关键结果汇总，再打印一次）==\n";
    for (const auto& l : g_key_lines) {
        std::cout << l << "\n";
    }
    std::cout << "== 完成（所有 /tmp 临时文件已 unlink）==\n";
    return 0;
}
