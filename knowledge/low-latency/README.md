# low-latency 模块 — 低延迟系统编程

> 量化私募 JD 的核心加分项与面试区分轮（[research/01](../../research/01-jd-quant-cpp.md)、[research/04](../../research/04-interview-landscape.md) §2 低延迟编码轮）。

## 知识点清单

| 知识点 | 目录 | 状态 | 优先级 | 依据 |
|---|---|---|---|---|
| 伪共享与缓存行对齐 | [false-sharing/](false-sharing/README.md) | expanded | P0 | HFT 题库 Q2；JD「缓存行对齐」 |
| 内存序与原子操作 | [memory-ordering/](memory-ordering/README.md) | expanded | P0 | HFT 题库 Q1/Q3/Q5 |
| 无锁结构：SPSC 队列、CAS、ABA | [lock-free-structures/](lock-free-structures/README.md) | expanded | P0 | HFT 题库 Q4-Q7 |
| 缓存友好数据布局（SoA vs AoS） | [cache-friendly-layout/](cache-friendly-layout/README.md) | expanded | P0 | HFT 题库 Q15 |
| 分支提示、内联与热路径代码布局 | [branch-and-inline/](branch-and-inline/README.md) | expanded | P1 | HFT 题库 Q16-Q17；JD「分支预测」 |
| 内存池与热路径分配规避 | [memory-pool/](memory-pool/README.md) | expanded | P1 | HFT 题库 Q20 |
| 延迟测量：计时、直方图与尾延迟 | [latency-measurement/](latency-measurement/README.md) | expanded | P1 | phantomcodeai 低延迟原则 |
| 内核旁路与网卡调优 | [kernel-bypass/](kernel-bypass/README.md) | expanded | P2 | 核心系统岗 JD |
| NUMA 感知 | [numa-awareness/](numa-awareness/README.md) | expanded | P2 | phantomcodeai 低延迟原则 |

优先级定义见 [research/03-tech-stack-map.md](../../research/03-tech-stack-map.md)。本模块 **9 / 9 全部展开**（2026-11-13）。

## 低延迟主线（建议学习顺序）

> 思路：先有可信的测量口径，再按「现象 → 机制 → 工程手段 → 生产系统」推进；每站都必须落一个本机可复现的量化差异，且如实记录无收益/负收益配置。

| 顺序 | 知识点 | 优先级 | 这一站解决什么 | 实验锚点（本机实测） |
|---|---|---|---|---|
| 0 | [latency-measurement](latency-measurement/README.md) ✅ | P1 | 建立分位数口径：为什么平均值骗人、计时开销淹没短操作、closed-loop 漏报 p99 | `p999/p50=454.7x`；直方图 2560B vs 1.6MB；单次包围 42 ns vs 批次 0.89 ns；coordinated omission `p99` 差 49.8x |
| 1 | [false-sharing](false-sharing/README.md) ✅ | P0 | 两个线程各写各的计数器为什么更慢：MESI 行粒度与 `alignas` | 同行 vs 分线，128B 行 / 64B 一致性 sector |
| 2 | [memory-ordering](memory-ordering/README.md) ✅ | P0 | `flag=1` 凭什么代表数据已写好：happens-before、release/acquire、seq_cst 全序 | MP/SB litmus（SB acq_rel 中位 56232 次 `0,0`、seq_cst 恒 0）；`fetch_add` 单线程 relaxed 1.99 → acq_rel 3.96 ns/op |
| 3 | [lock-free-structures](lock-free-structures/README.md) ✅ | P0 | SPSC 环形队列怎么写才对：head/tail 分线、CAS 与 ABA、lock-free ≠ wait-free | 200 万条零丢失零乱序；SPSC 30.23 vs mutex 42.00 ns/消息（含反转记录）；tagged CAS 检出 ABA |
| 4 | [cache-friendly-layout](cache-friendly-layout/README.md) ✅ | P0 | 只读一列却拉整行：SoA/AoS、热冷拆分、指针追逐；以及 AoS 何时反胜 | 32 KiB→128 MiB 扫 price，`AoS/SoA` 0.99x→2.99x；紧凑 AoS 随机读全字段快 1.15x |
| 5 | [branch-and-inline](branch-and-inline/README.md) ✅ | P1 | 编译器侧布局：`[[likely]]` 不是预测器输入，内联省什么、代价是什么 | `[[unlikely]]` 标错慢 10.0x；小函数内联 6.8x；冷逻辑内联方向不稳定（1.128/0.943/0.932） |
| 6 | [memory-pool](memory-pool/README.md) ✅ | P1 | 热路径分配为什么是 bug：吞吐之外的 p999 确定性 | `new/delete` 134.0 vs 池 5.2 vs bump 3.9 ns/op；p999 52708 vs 708 ns（含注入声明）；首次触页 38.5x |
| 7 | [kernel-bypass](kernel-bypass/README.md) ✅ | P2 | 一次收包的内核路径成本，旁路到底移走了什么 | 阻塞 recv p50 2.54 µs / 忙轮询 1.04 µs / 共享内存 polling 0.04 µs；最小系统调用 125 ns |
| 8 | [numa-awareness](numa-awareness/README.md) ✅ | P2 | 本地/远程内存、first-touch、绑核绑内存；并认清本机 UMA 无法验证 | 工作集台阶 1.23→122.80 ns/access；first-touch 示意方向不稳定；伪共享隔离 5.32x |

- 顺序理由：0 是测量地基（不先解决它，后面所有倍速都可能是噪声）；1→3 是 P0 面试高频且层层依赖（伪共享 → 内存序 → 无锁队列）；4→6 是热路径工程手段；7→8 属于生产系统层，平台限制最多，可后置。
- 交叉联读：第 1 站与 [arch/cache-hierarchy-mesi](../arch/cache-hierarchy-mesi/README.md)；第 2 站与 [arch/pipeline-superscalar](../arch/pipeline-superscalar/README.md)；第 4 站与 [arch/simd](../arch/simd/README.md)；第 5 站与 [arch/branch-predictor](../arch/branch-predictor/README.md)；第 6 站与 [cpp/allocators](../cpp/allocators/README.md)；第 7 站与 [os/context-switch-affinity](../os/context-switch-affinity/README.md)。
- 两处必须记住的反转：SoA **不一定**快（第 4 站，紧凑 AoS 随机读全字段快 1.15x）；`[[unlikely]]` 标错**真的会慢**（第 5 站，约 10x）。低延迟优化的判断力在于「访问模式 × 工作集 × 真实分布」，不在标签。

## 本机实验环境注意（Apple M2 Pro / macOS 26.5.1）

- `hw.cachelinesize=128`（x86 常见 64）；写-写干扰在 **64 B sector** 边界消失，padding 仍建议保守用 128 B（见 [false-sharing](false-sharing/README.md) 追问）。
- **统一内存（UMA），无 NUMA 节点**；第 8 站的本地/远程延迟差异均为典型服务器量级文献参考，**非本机实测**，程序输出明确声明。
- **无硬 CPU 亲和性 / 绑核、无 `perf` PMU、无 `rdtsc`**；计时用 `mach_absolute_time` / `std::chrono::steady_clock`（约 41 ns 量化），ARM 侧用 `cntvct_el0`，见 [arch/timing-counters](../arch/timing-counters/README.md)。
- **无 DPDK / Solarflare Onload / AF_XDP / `SO_BUSY_POLL` / IRQ 亲和性 / `numactl`**；第 7、8 站的 Linux-only 分支为条件编译占位，README 标注「本机未验证」，不得把生产环境数字冒充本机实测。
- P/E 核与频率波动放大方差：所有基准 warmup + 程序内多次取中位数 + 整体 3 次取中位数；litmus 计数跨轮可差 1-2 个数量级，只作「允许/不允许」的定性证据。
- 质量门槛（[AGENT.md](../../AGENT.md) §4）：8 个 `example.cpp` 全部用 `g++ -std=c++20 -O2 -Wall` 编译运行通过、**0 警告**；多版本共用同一业务计算并校验 checksum 一致；至少保留一个无收益/负收益配置并解释原因。

## 模块说明

- 本模块强调**动手实验**：9 个知识点均已配可实测的 `example.cpp`（编译 0 警告、真实运行、3 次中位数）；§5 全部写入本机实测数字与平台限制，并把「注入型实验」「模拟型实验」「无收益配置」逐一标注，避免把机制演示当成生产结论。
- 面试信条（phantomcodeai）：**热路径上的分配几乎总是 bug 而非优化机会；lock-free ≠ wait-free**。
- 综合实战见 [experiments/001 Latency Slippage 复现](../../experiments/reproductions/001-latency-slippage-cache-optimization/README.md)：批处理、软件预取、事件行驱逐、双核解耦与缓存行写回，本机 p50 1416 → 916~958 ns（稳定 -32%）。
- 数据结构实战见 [experiments/002 订单簿复现](../../experiments/reproductions/002-order-book-data-structures/README.md)：std::map / vector / 反转 / 无分支二分 / 线性搜索，map 污染堆 18 → 55~59 ns。
- 与 [arch](../arch/README.md)（缓存/流水线原理）、[os](../os/README.md)（调度/系统调用成本）、[cpp/allocators](../cpp/allocators/README.md)（分配器与 pmr）深度交叉；与 [interview/](../../interview/README.md) 真题待拆解双向互链。
