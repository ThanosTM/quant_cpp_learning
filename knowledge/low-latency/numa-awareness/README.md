# NUMA 感知（NUMA Awareness）

> 模块: low-latency ｜ 状态: expanded ｜ 深度: L2 ｜ 创建: 2026-11-13 ｜ 更新: 2026-11-13
> 依据: phantomcodeai 低延迟原则（[research/04](../../../research/04-interview-landscape.md) 所引 HFT 面试指南，强调绑核 / 内存局部性）；[research/03 §2](../../../research/03-tech-stack-map.md) 把「NUMA 感知」列为 low-latency P2 考点、§4 把「NUMA 拓扑」列为 arch P1；核心系统岗 JD（[research/02](../../../research/02-jd-core-system.md)）。

## 1. 一句话定位

NUMA（Non-Uniform Memory Access，非一致内存访问）指多插槽服务器上内存控制器分散在各 CPU 插槽**本地**：访问本地节点内存快，访问远程节点内存要经片间互连（QPI / UPI / Infinity Fabric），延迟更高、带宽更低。NUMA 感知就是让**线程、它访问的数据、以及收包中断队列落在同一个节点**，避免跨节点流量把低延迟链路拖出尾刺。本机 Apple Silicon 是统一内存（UMA），**无 NUMA 节点、测不出远程访问**——本文的服务器量级数字均为文献 / 经验，example 只做机制与示意。

## 2. 为什么面试官爱问

- 区分「会背 `lscpu`」和「懂 first-touch + 绑核绑内存要成对」：前者只知道有几个节点，后者能解释「为什么绑了核还是慢」。
- 与低延迟岗位直接相关：行情分片、订单簿按标的分区、收包线程与网卡队列对齐，都是节点内闭环的工程决策。
- 经典追问链：NUMA 怎么来的 → 本地/远程差多少 → first-touch 页落在哪 → 自动 NUMA balancing 为什么是抖动源 → 跨节点原子 / 伪共享放大 → UMA 机器上还需不需要优化。

## 3. 前置知识

- [缓存层次与 MESI](../../arch/cache-hierarchy-mesi/README.md)（缓存行、本地性、一致性，已展开）
- [伪共享与缓存行对齐](../false-sharing/README.md)（跨核写同行，已展开）
- [虚拟内存与 TLB](../../os/virtual-memory-tlb/README.md)（页分配、缺页、TLB，已展开）
- [上下文切换、调度与 CPU 亲和性](../../os/context-switch-affinity/README.md)（绑核、迁移、隔离核，已展开）
- [延迟测量：计时、直方图与尾延迟](../latency-measurement/README.md)（p50/p99 口径，已展开）
- [内核旁路与网卡调优](../kernel-bypass/README.md)（RSS 队列 / IRQ 亲和性与节点对齐）
- [网络模块](../../network/README.md)（协议栈 / 收包队列，规划中）

> 本文可独立阅读：涉及的前置概念会在正文就地解释；深入机制再跳转对应知识点。

## 4. 核心讲解

### 4.1 NUMA 的由来与本地 / 远程的量级差异

早期 SMP 所有 CPU 经一条共享总线访问统一内存，插槽多了总线成为瓶颈；于是把内存控制器**集成进每个 CPU 插槽**，每个插槽带自己的本地 DRAM，插槽间用高速互连相连——这就是 NUMA 节点（node）。

```text
   Node 0                                  Node 1
 ┌──────────────────────┐  QPI/UPI/IF   ┌──────────────────────┐
 │ CPU0   内存控制器    │◄─── 互连 ───►│ CPU1   内存控制器    │
 │   │ 本地 DRAM0       │               │   │ 本地 DRAM1       │
 │   L1 / L2 / LLC      │               │   L1 / L2 / LLC      │
 └──────────────────────┘               └──────────────────────┘

 CPU0 读 DRAM0 = 本地（local）：直连本地控制器，快
 CPU0 读 DRAM1 = 远程（remote）：请求经互连到 Node1 控制器，慢、带宽低、还占互连
```

| 指标 | 本地节点 | 远程节点 | 说明 |
|---|---|---|---|
| 内存访问延迟 | 基准 ≈ 1x | 约 **1.3–2x** | 多一跳片间互连 |
| 内存带宽 | 基准 ≈ 1x | 约 **0.5–0.8x** | 互连带宽成为瓶颈 |
| 跨节点原子 / 写共享 | — | 显著放大 | 缓存行所有权要跨互连做 MESI 转移 |

> 这些是**典型双路服务器的经验量级**（公开的体系结构参考，如 Drepper《What Every Programmer Should Know About Memory》），随 CPU 型号、互连代际、是否跨 socket 变化，**非本机实测**。本机 Apple Silicon UMA 无远程节点，根本测不出这一级差异，因此 example 不做远程访问实测（实验一明确输出 UMA / 无 NUMA 节点）。

### 4.2 first-touch 与「绑核 / 绑内存」的四种组合

Linux 默认采用 **first-touch（首次触碰）** 页分配策略：虚拟内存在 `malloc` / `mmap` 时只 reservation，真正的物理页在**第一次被写、触发缺页**时才分配，且落在**触发缺页的线程所在节点**。推论：

- 「谁初始化这块内存，页就归谁的节点」——单线程 `memset` 一整块大数组，会把所有页堆到那个线程所在的一个节点；
- 并行初始化要让「将来访问该分片的线程」去 first-touch 对应分片，页才会就近落位；
- 初始化后线程被迁移 / 页被迁移， locality 就破了（见 §4.3）。

线程绑核与内存绑定的**四种组合**（面试常考）：

| 组合 | 绑核 | 绑内存 | 结果 |
|---|---|---|---|
| 都不绑 | 否 | 否 | 调度随机迁移 + 页随机落节点，最差、抖动大 |
| **只绑核** | 是 | 否 | 线程固定，但 first-touch 页可能落在别的节点 → **持续远程访问**（最常见错误） |
| **只绑内存** | 否 | 是 | 页固定，但线程被调度到别的核 → 又变成远程 |
| 都绑且同节点 | 是 | 是 | 最优：本地访问、延迟可预测 |

> 结论：**绑核和绑内存必须成对、且落在同一节点**；这正是「绑了核还是慢」的标准答案，也是 [上下文切换 §4.5「绑核但内存跨 NUMA」](../../os/context-switch-affinity/README.md) 的展开。

### 4.3 工具 / API 与自动 NUMA balancing 的抖动

| 手段 | 作用 |
|---|---|
| `numactl --cpunodebind=0 --membind=0 ./app` | 命令行一次性绑定 CPU 与内存节点；`--interleave=all` 交错 |
| `numastat -p <pid>` | 查看进程在各节点的页分布 / 命中，验证是否真的本地 |
| `mbind(2)` / `set_mempolicy(2)` | 对一段地址设 `MPOL_BIND` / `MPOL_PREFERRED` / `MPOL_INTERLEAVE` |
| `move_pages(2)` | 查询页所在节点 / 把已分配页迁移到目标节点 |
| `sched_setaffinity(2)` / `pthread_setaffinity_np` | 绑核（见 [上下文切换](../../os/context-switch-affinity/README.md)） |
| `hwloc` / `lstopo` | 跨平台拓扑发现（节点、核、缓存、PCIe 亲缘） |

**自动 NUMA balancing**（`/proc/sys/kernel/numa_balancing`）：内核周期性扫描页表、把页迁移到「访问它的线程」所在节点。对吞吐型负载是免费优化，但**对低延迟是抖动源**——页迁移需要短暂置页为不可访问、触发缺页、TLB shootdown，热路径上可能突然卡几十微秒。生产低延迟系统通常**关掉自动 balancing，改静态绑定**。

Linux-only 代码片段（**本机 macOS 未编译、未验证，需在 Linux 容器编译验证**）：

```cpp
#if defined(__linux__)
#include <sched.h>
#include <numaif.h>
cpu_set_t set; CPU_ZERO(&set); CPU_SET(3, &set);
sched_setaffinity(0, sizeof(set), &set);            // 绑核到目标节点上的 CPU
unsigned long nodemask = 1UL << 0;
mbind(addr, len, MPOL_BIND, &nodemask, 8 * sizeof(unsigned long),
      MPOL_MF_STRICT | MPOL_MF_MOVE);               // 内存绑定到 node 0
// move_pages(0, n, pages, nodes, status, MPOL_MF_MOVE);
#endif
```

> example 实验一有对应条件编译占位（只读 `sched_getaffinity` 示意 + `mbind` / `move_pages` 注释），本机如实输出「无 NUMA 绑定 API 可验证」。

### 4.4 跨节点原子、伪共享放大与线程模型

- **跨节点原子 / 写共享**：一条缓存行被两个节点的核交替写，MESI 所有权要跨互连转移，比同节点跨核再贵一截。**跨节点共享队列（SPSC 两端在不同节点）是典型反模式**：每条消息既跨互连又跨节点转移缓存行。
- **线程模型（行情分片 / 按标的分区）**：每个节点一组线程 + 本节点的订单簿分片 + 本节点收包队列，节点内闭环；按标的（symbol）哈希把行情固定分到某节点，避免订单簿状态跨节点共享。
- **中断与网卡 NUMA 对齐**：网卡所在 PCIe 根复合体属于某个节点；应把该网卡 RSS 队列的 IRQ 绑到**同节点**的核，收包线程也绑同节点、DMA/收包内存 `first-touch` 在同节点，否则每个包都在跨节点搬数据（与 [内核旁路 §4.4 RSS/IRQ 亲和性](../kernel-bypass/README.md) 联动）。
- **与缓存层次 / MESI 的区别**：缓存层次是「核 ↔ L1/L2/LLC ↔ 本地内存」的**垂直距离**；NUMA 是「节点 ↔ 互连 ↔ 另一节点内存」的**水平距离**。伪共享是缓存行 ping-pong（[MESI](../false-sharing/README.md)），NUMA 是**页落在哪个节点**。**跨核伪共享比跨节点更常见**：本机 UMA 上唯一能测的共享成本就是它（实验四实测 5.45x），见 §5。

### 4.5 Apple Silicon UMA 的事实与「什么时候不需要 NUMA 优化」

本机 Apple M2 Pro 是**统一内存架构（UMA）**：CPU 与 GPU 共享同一内存控制器与地址空间，所有核到内存的访存距离相同，**没有节点、没有远程访问、没有 first-touch 的节点归属差异**。实测（`sysctl` / `sysconf`）：12 逻辑核、页 16 KiB、`hw.cachelinesize=128`、L1d 64 KiB、L2 4 MiB、`hw.l3cachesize` 不暴露、`/sys/devices/system/node` 不存在、`detect_numa_nodes()=0`（§5 实验一）。

**什么时候不需要 NUMA 优化**（反向思考）：

1. 单插槽 / UMA 机器（含本机 Apple Silicon）——根本没有远程节点；
2. **工作集很小**（全在 L1/L2/LLC 里）、访存不密集——本地/远程差异被缓存掩盖；
3. 纯计算、延迟预算宽松的服务——绑核 + 绑内存的运维成本大于收益；
4. 线程间不共享写热点、无跨节点队列——没有跨节点流量可优化。

> 在 UMA 上强行「绑核 + 绑内存」没有收益，还可能因减少调度器自由度而变差。面试答「先看拓扑、先测，再决定优化」比背结论更稳。

### 4.6 常见误区

- **只看 `lscpu` 不测**：列出 NUMA 节点 ≠ 应用真的本地访问；要用 `numastat -p` / `perf` / 应用内延迟实测验证。
- **绑核不绑内存（或反过来）**：§4.2 四种组合里两种是白做 / 负收益，必须成对且同节点。
- **跨节点共享队列**：SPSC 两端跨节点 = 每条消息跨互连 + 缓存行跨节点转移，尾延迟放大器。
- **把自动 NUMA balancing 当免费优化**：对低延迟是页迁移抖动源，生产常关掉。
- **把缓存层次台阶当成 NUMA 远程延迟**：本机实验二看到的 1→6→44→121 ns 是 L1→L2→主存台阶，不是 NUMA 远程（本机 UMA）。

### 4.7 本机平台限制（诚实标注）

本机 Apple M2 Pro / macOS 26.5.1 / arm64 / UMA：

- **没有** NUMA 节点、无远程内存访问、无 `mbind` / `move_pages` / 硬 `sched_setaffinity` / `numactl` / 自动 NUMA balancing / `/sys/devices/system/node`。
- 正文里「本地 vs 远程延迟 / 带宽」数字均为**典型服务器经验量级，非本机实测**；example **不做远程访问实测**，实验一明确输出 UMA / 无 NUMA 节点。
- **实验三**是 first-touch 的 **UMA 近似示意**：差异主要来自缓存 / 调度 / 频率的顺序偏置，**不能当作 NUMA 远程 / 本地结论**；程序输出与 §5 均写明。
- **实验四**是跨核缓存行 handoff / 伪共享探针：说明「跨核共享比跨节点更常见」，是 UMA 上唯一可测的共享成本。
- Linux 分支（`mbind` / `sched_setaffinity` / `move_pages` 示意）用 `#if defined(__linux__)` 占位，**本机未验证，需在 Linux 容器编译验证**。
- **本机测不出来**（不编数字）：远程访问延迟 / 带宽、first-touch 节点归属、自动 NUMA balancing 页迁移抖动、跨节点原子放大、RSS/IRQ 节点对齐收益。

## 5. Example 说明

```bash
g++ -std=c++20 -O2 -Wall example.cpp -o example && ./example
# 本 Agent 实测时把产物输出到 /tmp（-o /tmp/ll_d2），避免在仓库目录留下编译产物
```

**本机环境**：Apple M2 Pro / macOS 26.5.1（Darwin 25.5.0）/ arm64 / Apple clang 17 / 12 核 / 缓存行 128B / 32 GB / UMA。编译 **0 警告**、运行通过。每个实验 `warmup + 程序内 5 次取中位数`；**整体再跑 3 次取中位数**，下表即 3 次中位数（原始输出见 `/tmp/ll_d2_r{1,2,3}.txt`）。所有实验固定迭代、多线程 `join`、不死等。

**实验一：环境探测 + NUMA 拓扑结论**（3 次输出一致）

| 项 | 值 |
|---|---|
| 逻辑 / 配置 CPU（`sysconf`） | 12 / 12 |
| 页大小 | 16384 字节（16 KiB） |
| `hw.cachelinesize` | 128 字节 |
| L1d / L1i / L2 | 64 KiB / 128 KiB / 4096 KiB（4 MiB） |
| `hw.l3cachesize` | **无此 sysctl 键（如实记录：本机不暴露该项）** |
| NUMA 节点数 | **0 → 统一内存架构（UMA），无 NUMA 节点** |

- 程序明确输出「本机不做本地/远程内存访问实测；正文差异均为典型服务器量级文献参考，非本机实测」；Linux `mbind` / `sched_setaffinity` 为条件编译占位、本机未验证。

**实验二：指针追逐，内存延迟随工作集变化**（ns/access，3 次中位数）——**缓存层次台阶，非 NUMA 远程延迟**

| 工作集 | ns/access | 相对 64 KiB |
|---|---|---|
| 64 KiB | **1.23** | 1.00x |
| 256 KiB | **5.77** | ≈ 4.7x |
| 1 MiB | **5.98** | ≈ 4.9x |
| 4 MiB | **6.04** | ≈ 4.9x |
| 16 MiB | **43.60** | ≈ 35x |
| 64 MiB | **120.85** | ≈ 98x |
| 256 MiB | **122.80** | ≈ 100x |

- 清晰的三级台阶：L1（64 KiB 内）≈1.2 ns → L2（≤4 MiB）≈6 ns → 主存（>4 MiB）≈44→121 ns。**这是 L1/L2/主存的缓存层次台阶，不是 NUMA 远程延迟**；真实多插槽服务器还会叠加「远程节点经互连」的第二级台阶，本机 UMA 无法制造，故不测、不编数字。

**实验三：first-touch 语义示意（UMA 近似，非 NUMA 结论）**（3 次中位数）

| 阶段 | 耗时 |
|---|---|
| 本地（各线程访问自己 first-touch 的数组） | **4.04 ms** |
| 交错 / 交换访问 | **4.06 ms** |

- 交错 / 本地比值 3 次中位数 = **1.01x**，但 3 次分别为 1.01x / 0.76x / 1.22x，**无稳定方向**（交错有时更快、有时更慢）；校验和每阶段「对称一致 PASS」。
- **如实结论**：本机 UMA 两阶段都在主存，差异来自缓存预热 / 线程调度 / 频率的**顺序偏置**，交换先后顺序快慢可能反转——这正是「示意而非 NUMA 结论」的证据，**不能**得出「远程比本地慢」。

**实验四：跨线程缓存行 handoff / 伪共享探针（联动 false-sharing）**（3 次中位数）

| 版本 | 耗时 |
|---|---|
| 未对齐（两计数器同行） | **88.34 ms** |
| `alignas(128)` 隔离 | **16.21 ms** |

- 加速 = **5.45x**；校验：四个计数器均 = 8000000 **[一致 PASS]**。
- 说明「跨核缓存行 ping-pong（MESI）比跨 NUMA 节点更常见，是 UMA 机器上更值得先测、先修的同步成本」；本实验不声称任何 NUMA 远程 / 本地结论。

**方差控制与平台局限**：程序内 5 次中位数 + 整体 3 次中位数；macOS 无硬绑核 / 无 NUMA，P/E 核与频率波动放大方差（64 MiB 工作集 3 次为 115.91 / 120.85 / 165.90 ns，取中位数 120.85）；first-touch 比值 3 次在 0.76–1.22x 间无稳定方向，正是示意实验噪声的体现。**结论是机制与测量方法，不是本机可外推的 NUMA 远程数字**（见 §4.7）。

## 6. 高频面试问答

| 问题 | 30 秒速答 |
|---|---|
| NUMA 是什么、为什么会有？ | 多插槽把内存控制器集成进各 CPU，本地内存快、远程要经 QPI/UPI/Infinity Fabric 互连，访问延迟/带宽非一致 |
| 本地 vs 远程差多少？ | 典型双路服务器延迟约 1.3–2x、带宽约 0.5–0.8x（经验量级，随平台变化，**非本机实测**；本机 UMA 测不出） |
| first-touch 是什么？ | 物理页在第一次被写触发缺页时才分配，落在触发线程所在节点；单线程初始化会把页堆到一个节点 |
| 绑核不绑内存为什么不行？ | 线程固定但 first-touch 页可能在远程节点 → 持续远程访问；四种组合只有「都绑且同节点」最优 |
| `numactl` / `mbind` / `move_pages` / `sched_setaffinity` / `hwloc` 各干什么？ | 命令行绑定、内存策略绑定、页迁移/查询、绑核、拓扑发现 |
| 自动 NUMA balancing 对低延迟是好事吗？ | 不是。页迁移要 TLB shootdown、短时不可访问，是抖动源；生产常关掉改静态绑定 |
| 跨节点原子 / 共享队列为什么放大延迟？ | 缓存行所有权跨互连做 MESI 转移；SPSC 两端跨节点是典型反模式 |
| 网卡 NUMA 怎么对齐？ | RSS 队列 IRQ 绑到网卡所属节点的核，收包线程同节点、DMA 内存同节点（联动内核旁路） |
| NUMA 与缓存层次 / MESI 区别？ | NUMA 是节点间水平距离（页在哪个节点），缓存层次/MESI 是核到缓存的垂直距离与一致性；伪共享比跨节点更常见 |
| Apple Silicon 需要 NUMA 优化吗？ | 不需要，UMA 无节点无远程访问；单插槽/UMA、工作集小、访存不密集都不需要 |
| 常见误区？ | 只看 `lscpu` 不测、绑核不绑内存、跨节点共享队列、把缓存台阶当成 NUMA 远程延迟 |

## 7. 深度追问记录（落盘区）

学习过程中的自查 / 核对问题，按行追加；结论影响主文时同步改正文并注明。

| 日期 | 问题 | 结论摘要 | 联动更新 |
|---|---|---|---|
| 2026-11-13 | 本机能不能测「本地 vs 远程」内存延迟？ | 不能。Apple Silicon UMA 无节点，`detect_numa_nodes()=0`，example 明确输出并跳过远程实测；正文数字均为典型服务器经验量级、非本机实测 | 是（§4.1、§4.5、§4.7、§5 实验一） |
| 2026-11-13 | 指针追逐看到的 1→6→44→121 ns 台阶是 NUMA 远程延迟吗？ | 不是。是 L1→L2→主存的缓存层次台阶（64 KiB→256 MiB）；本机 UMA 无第二级「远程」台阶，程序输出与正文均写明 | 是（§4.6、§5 实验二） |
| 2026-11-13 | first-touch 实验为什么交错阶段有时更快（0.76x）、有时更慢（1.22x）？ | UMA 上两数组都在主存，差异来自缓存预热 / 线程调度 / 频率的顺序偏置；交换先后顺序快慢可能反转，证明是噪声而非 NUMA 效应，仅作示意 | 是（§4.7、§5 实验三） |
| 2026-11-13 | Linux `mbind` / `move_pages` / 自动 NUMA balancing 的实际页迁移抖动量级？ | 本机无法验证：无 `mbind` / 无节点 / 无 `numa_balancing`；需 Linux 容器 + `numastat` / `perf` 实测 → **待查证** | 是（§4.3、§4.7 标注未验证） |

## 8. 参考

- [research/04 笔试面试题型全景](../../../research/04-interview-landscape.md)（phantomcodeai HFT 面试指南 · 低延迟原则；仓库内已读，核实日期 2026-11-13）
- [research/03 技术栈考点地图](../../../research/03-tech-stack-map.md)（§2 low-latency P2「NUMA 感知」、§4 arch P1「NUMA 拓扑」；仓库内已读，核实日期 2026-11-13）
- [research/02 核心系统岗 JD 分析](../../../research/02-jd-core-system.md)（低延迟 / 行情链路，核实日期 2026-11-13）
- [缓存层次与 MESI](../../arch/cache-hierarchy-mesi/README.md)、[伪共享与缓存行对齐](../false-sharing/README.md)、[虚拟内存与 TLB](../../os/virtual-memory-tlb/README.md)、[上下文切换与 CPU 亲和性](../../os/context-switch-affinity/README.md)、[内核旁路](../kernel-bypass/README.md)（核实日期 2026-11-13）
- Ulrich Drepper, *What Every Programmer Should Know About Memory*（NUMA 本地/远程量级经典参考；已在 [上下文切换 §8](../../os/context-switch-affinity/README.md) 引用，核实日期 2026-11-13）
- Linux man pages: `numactl(8)` / `mbind(2)` / `move_pages(2)` / `sched_setaffinity(2)` / `numa(7)`；Linux 内核文档（NUMA balancing、NUMA topology、`numastat`）；`hwloc` 官网 —— **[未核实]：未联网复核具体 URL 与版本，仅按通用技术文档名称列出，不作为本机实测依据**
- 关联知识点：[延迟测量](../latency-measurement/README.md)（已展开）、[网络模块](../../network/README.md)（规划中）
- 关联真题：`interview/` 待拆解（[interview 索引](../../../interview/README.md)），不虚构具体公司/题目
