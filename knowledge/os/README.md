# os 模块 — 操作系统

> JD 明确要求 Linux 与操作系统原理（进程调度、内存管理）（[research/01](../../research/01-jd-quant-cpp.md)）；低延迟系统的很多「怪现象」（尾延迟、抖动）根源都在 OS。

## 知识点清单

| 知识点 | 目录 | 状态 | 优先级 | 最近更新 | 依据 |
|---|---|---|---|---|---|
| 进程 / 线程 / 协程、fork 与写时复制 | [process-thread-coroutine/](process-thread-coroutine/README.md) | expanded | P0 | 2026-11-13 | 面试必备；JD「进程调度 / 内存管理」 |
| 虚拟内存：页表 / TLB / 缺页中断 | [virtual-memory-tlb/](virtual-memory-tlb/README.md) | expanded | P0 | 2026-11-13 | 面试必备；HFT 题库；JD「内存管理」 |
| 上下文切换、调度器与 CPU 亲和性 | [context-switch-affinity/](context-switch-affinity/README.md) | expanded | P0 | 2026-11-13 | 低延迟高频题；JD「进程调度」 |
| 内存分配器：malloc 底层 / glibc / tcmalloc / jemalloc | [memory-allocator/](memory-allocator/README.md) | expanded | P0 | 2026-11-13 | HFT 题库 Q20；JD「内存管理」 |
| 系统调用路径、用户态/内核态切换、vDSO | [syscall-vdso/](syscall-vdso/README.md) | expanded | P1 | 2026-11-13 | 低延迟实战（时钟获取为何快） |
| 中断、软中断与收包路径（IRQ affinity / NAPI） | [interrupt-irq-affinity/](interrupt-irq-affinity/README.md) | expanded | P1 | 2026-11-13 | 低延迟网络前置；内核旁路之前必懂 |
| 内核抢占、PREEMPT_RT 与抖动源（C-state / 频率） | [kernel-preemption-rt/](kernel-preemption-rt/README.md) | expanded | P1 | 2026-11-13 | Linux 实时性主线；尾延迟 |
| 文件 IO 与 page cache：write / fsync / mmap | [file-io-page-cache/](file-io-page-cache/README.md) | expanded | P1 | 2026-11-13 | 行情落盘与日志场景 |

**8 / 8 全部展开（L2）**，每篇含八节正文、编译验证通过的 `example.cpp`、追问闭环清单 `followups.md`。6 篇新增于 2026-11-13，2 篇旧文于同日补齐过期互链。

优先级定义见 [research/03-tech-stack-map.md](../../research/03-tech-stack-map.md)。

## 低延迟主线（建议学习顺序）

> 思路：先建立「成本直觉」，再补内核机制，最后落到隔离、调优与测量。

> 8 站全部已展开；「实测锚点」为 2026-11-13 本机 3 次运行取中位数的关键结果，完整口径见各篇 §5。

| 顺序 | 知识点 | 这一站解决什么问题 | 本机实测锚点（3 次中位数） |
|---|---|---|---|
| 0（入口） | [上下文切换、调度与亲和性](context-switch-affinity/README.md) ✅ | 一次切换贵在哪、EEVDF/RT 怎么选任务、为什么绑核与隔离 | 最小 syscall ≈132 ns、读时钟 ≈21 ns、切换往返 ≈4.5 µs、`nanosleep(1ms)` overshoot p50 ≈511 µs |
| 1 | [进程 / 线程 / 协程与 COW](process-thread-coroutine/README.md) ✅ | 三种执行流的创建/切换成本与 fork 写时复制 | `fork+wait` 528.2 µs vs `std::thread` 16.5 µs vs 协程 39.9 ns；线程 ping-pong 4.75 µs vs 协程 resume 2.8 ns（**1708x**）；COW 写入/只读 2.6x；协程用于纯累加 **负收益 4.6x** |
| 2 | [虚拟内存与 TLB](virtual-memory-tlb/README.md) ✅ | 缺页、TLB miss、大页、`mlock` 如何进入尾延迟 | 首次触页 ≈1.08 µs/页、已驻留 ≈0.22 µs/页；指针追逐 1.2 → 103 ns（64 KB → 128 MB） |
| 3 | [系统调用与 vDSO](syscall-vdso/README.md) ✅ | 一次 syscall 的完整路径，为什么读时钟不用进内核 | 阶梯 0.4 → 21.2（`clock_gettime`）→ 124.5（`fcntl`）→ 440.1 ns（write+read）；`writev` 摊薄 **53.8x**；4 MiB 缓存扰动 3 次 `-2866/+5373/+2386 ns` **方向不稳定** |
| 4 | [中断、软中断与 IRQ 亲和性](interrupt-irq-affinity/README.md) ✅ | 从硬中断到 NAPI，谁在打扰你的关键核 | 收包 p50 3.1 / p99 8.6 µs；噪声注入 ratio **<1 的反直觉结果如实保留**；过度自旋攒批 `batch_spin` 2.44x **负收益** |
| 5 | [内核抢占、PREEMPT_RT 与抖动源](kernel-preemption-rt/README.md) ✅ | 抢占模型、抖动源分层、C-state/频率与测量 | `nanosleep` p99 2141 µs vs 自旋 p99 0.0 µs（CPU **99.9%**）；信号注入 Δp99 +1.8 µs；`yield_hint` 单次毫秒级尖刺；冷启动实验**仅间接代理** |
| 6 | [内存分配器](memory-allocator/README.md) ✅ | 热路径为什么不能 malloc，tcmalloc/jemalloc 怎么选 | 1 B → 16 B 取整；1K/128K/1M/8M 首触页 minflt `0/8/64/512`；多线程 `rel_to_1` **不单调** 1.00/3.11/1.52/2.76；对象池 0.04x；`posix_memalign(128)` 1.20x **负收益** |
| 7 | [文件 IO 与 page cache](file-io-page-cache/README.md) ✅ | 行情落盘、日志与 `fsync` 的延迟代价 | `write` 8.6 µs/笔 → 每笔 `fsync` 46.7 µs（5.4x）→ 每笔 `F_FULLFSYNC` **2.73 ms（315.8x）**；攒批 1.35x；冷/热读仅差 1.19x（本机缓存绕不干净）；`mmap` 4.3 vs `pread` 355.2 ns/op |

## 模块说明

- 面试特征：喜欢问「量级」——一次系统调用多少纳秒、一次上下文切换多少微秒、一次缺页多少开销；能把数字说对就是区分度。
- 领域交叉：调度与亲和性 → [NUMA 感知](../low-latency/numa-awareness/README.md)、[延迟测量](../low-latency/latency-measurement/README.md)；malloc → [cpp/allocators](../cpp/allocators/README.md) 与 [内存池](../low-latency/memory-pool/README.md)；收包路径 → [内核旁路](../low-latency/kernel-bypass/README.md)；协议栈细节 → [network 模块](../network/README.md)（仍规划中）。
- 典型追问链示例：malloc 怎么工作 → brk/mmap 阈值 → 为什么要内存池 → tcmalloc 怎么做到无锁 → 与 NUMA 的关系。

## 本机实验环境注意（2026-11-13 基准口径）

**硬件与系统**：Apple M2 Pro / macOS 26.5.1（Darwin 25.5.0）/ arm64 / Apple clang 17 / 12 核（P/E 异构、无 SMT）/ 16 KB 页 / 128 B 缓存行 / 统一内存（UMA，无 NUMA）/ APFS + SSD。

**编译与测量门槛**：6 个新增 `example.cpp` 全部用 `g++ -std=c++20 -O2 -Wall` 编译、**0 警告**；为避免并行基准互相污染，**串行**跑完 18 次（每个 3 次）且退出码全为 0；每个实验 `warmup + 程序内 5 次取中位数`，整体再取 3 次中位数；固定迭代 + 超时兜底；关键实验均有校验和一致性断言；每篇至少保留一个负收益 / 无收益配置并解释原因。原始输出落在 `/tmp/os_bench_<slug>_r{1,2,3}.txt`，不入库。

**平台缺口（Linux 生产专属，本机不可用）**：

| 类别 | 本机缺失 / 差异 | 影响 |
|---|---|---|
| 内核可观测 | 无 `/proc`、`/proc/irq`、`/proc/net/softnet_stat`、`/proc/self/status`、`/proc/meminfo` | 中断/软中断、脏页、线程 RSS 只能做机制演示 |
| 隔离与实时 | 无硬 CPU 亲和性、`isolcpus` / `nohz_full` / `rcu_nocbs`、PREEMPT_RT、`cyclictest`、cpuidle/cpufreq sysfs、`SCHED_FIFO` 语义、RT throttling 可调项 | 抖动绝对值不可外推，P/E 核迁移放大方差 |
| 分配器 | 本机是 **libmalloc（nano/magazine zone）**，无 glibc ptmalloc / `mallopt` / `malloc_usable_size` / tcmalloc / jemalloc | tcmalloc/jemalloc 数字一律未测，正文只给文献量级 |
| 时钟与 syscall | 无 Linux **vDSO**（等价为 commpage + `mach_absolute_time` / arm64 `CNTVCT_EL0`），无 KPTI/Spectre 缓解的可观测接口 | vDSO 本身不能在本机验证 |
| 文件 IO | `fsync()` 不保证落盘（需 `F_FULLFSYNC`）；无 `O_DIRECT` / `sync_file_range` / `io_uring` / `fdatasync` 的 Linux 语义 | 持久化阶梯数字是 APFS + SSD 口径 |
| 网络 | 无 `recvmmsg` / `SO_BUSY_POLL` / IRQ 亲和性 / `irqbalance` / NAPI 可调接口 | 收包实验用 socketpair + 信号代理，不冒充真实网卡 |
| 测量 | 无 `perf` / PMU / `taskset` 硬绑核 | 无法分离缓存污染、C-state 退出、频率切换等单项成本 |

**诚实口径**：所有 Linux-only 分支均用 `#if defined(__linux__)` 占位，**本机未编译、未验证**，运行时明确打印「本机 macOS 不可用、未验证」；正文中的 Linux 量级是文献/经验值，**不是本机实测**；本机绝对数字不可外推到生产 x86/Linux 服务器。

**反直觉结果保留（不做选择性报告）**：`syscall-vdso` 4 MiB 缓存扰动 3 次带符号 `-2866/+5373/+2386 ns`；`interrupt-irq-affinity` 加噪声后 ratio **< 1**；`kernel-preemption-rt` 的 `yield_hint` 单轮毫秒级尖刺与噪声方向反转；`memory-allocator` 多线程伸缩曲线不单调；`file-io-page-cache` 冷/热读仅差 1.19x 且 `minflt` 恒为 0。全部逐次写入各篇 §5 并解释测量方法学边界。
