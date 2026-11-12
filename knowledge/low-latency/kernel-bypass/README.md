# 内核旁路与网卡调优（Kernel Bypass & NIC Tuning）

> 模块: low-latency ｜ 状态: expanded ｜ 深度: L2 ｜ 创建: 2026-11-13 ｜ 更新: 2026-11-13
> 依据: 核心系统岗 JD「优化交易系统性能、保障低延迟环境下稳定运行」（[research/02 §1](../../../research/02-jd-core-system.md)）；[research/03 §2](../../../research/03-tech-stack-map.md) 明确把「内核旁路与网卡调优（onload/dpdk、busy-poll）」列为 low-latency P2 考点；低延迟编码轮高频话题（[research/04](../../../research/04-interview-landscape.md)）。

## 1. 一句话定位

内核旁路（kernel bypass）不是「让网卡变快」，而是把**内核协议栈、中断、socket 拷贝与「睡眠→唤醒→调度」从每条收包的关键路径上移走**：让用户态线程以轮询方式直接读写网卡 DMA 内存，用独占核、大页、零拷贝把行情包从「几十微秒且抖动」压到「几微秒且可预测」。代价是独占一整颗 CPU、放弃内核协议栈特性与可观测性——**它是用运维复杂度和 CPU 换尾延迟（p99.9）的工程取舍，不是通用加速开关**。

## 2. 为什么面试官爱问

- 一句话筛人：「为什么 busy-poll 比 epoll 快，却不能到处用？」——只会背 DPDK 名词的人答不出「中断 / 调度 / 唤醒 / 拷贝」的成本结构。
- 与岗位直接相关：行情组播 UDP 接收、下单链路都压在收包热路径上；核心系统岗 JD 明确要求「低延迟环境下稳定运行」（[research/02](../../../research/02-jd-core-system.md)）。
- 经典追问链：一次收包经过哪些内核路径 → 哪一跳最贵 → RSS/IRQ 亲和性怎么配 → DPDK 和 Onload 差在哪 → 什么时候**不该**旁路。

## 3. 前置知识

- [上下文切换、调度与 CPU 亲和性](../../os/context-switch-affinity/README.md)（唤醒 / 调度 / 绑核 / isolcpus，已展开）
- [虚拟内存与 TLB](../../os/virtual-memory-tlb/README.md)（大页、页表、DMA 内存，已展开）
- [缓存层次与 MESI](../../arch/cache-hierarchy-mesi/README.md)（缓存行、零拷贝布局，已展开）
- [伪共享与缓存行对齐](../false-sharing/README.md)（轮询标志的 `alignas`，已展开）
- [延迟测量：计时、直方图与尾延迟](../latency-measurement/README.md)（p50/p99 口径，已展开）
- [网络模块](../../network/README.md)（协议栈、UDP/组播，规划中）

> 本文可独立阅读：涉及的前置概念会在正文就地解释；深入机制再跳转对应知识点。

## 4. 核心讲解

### 4.1 一次收包的完整内核路径（逐段标注延迟来源）

以一次行情组播 UDP 包为例，标准 Linux 内核路径：

```text
 网卡 PHY ──DMA──> 接收环形队列(rx ring，内核预分配 skb/描述符)
     │  ① 硬中断(IRQ)：中断到达、中断合并(interrupt coalescing)窗口
     ▼
 NAPI / 软中断(net_rx_action、ksoftirqd)
     │  ② 软中断排队、被其它软中断/任务抢占；收包队列锁、qdisc 锁
     ▼
 内核协议栈：链路层 → IP → UDP → 校验和 → 组播分发 → socket 查找
     │  ③ 协议栈处理、socket 哈希表锁、多核竞争
     ▼
 socket 接收缓冲区(sk_buff 入队)
     │  ④ recv 时从内核缓冲 copy_to_user 到用户态（一次拷贝）
     ▼
 recv() 系统调用(阻塞)：睡眠 → 数据到达 → wake_up → 调度 → 返回用户态
     │  ⑤ 系统调用 + 唤醒 + 上下文切换 + 缓存/TLB 冷启动
     ▼
 用户态拿到行情字节
```

| 段 | 动作 | 主要延迟来源 | 典型量级（x86/Linux 服务器经验，非本机实测） |
|---|---|---|---|
| ① | DMA + 硬中断 | 中断合并、IRQ 路由到哪个核 | 数 µs 级（合并窗口可调） |
| ② | NAPI / 软中断 | 软中断排队、`ksoftirqd` 调度、锁竞争 | 数 µs ~ 数十 µs，负载高时抖动 |
| ③ | 协议栈 | 校验、组播分发、socket 锁 | µs 级 |
| ④ | socket 缓冲 + 拷贝 | 一次内存拷贝、缓存污染 | 与包长成正比 |
| ⑤ | 唤醒 / 调度 | 睡眠→唤醒→被调度、上下文切换、缓存冷启动 | **尾延迟主角**，µs ~ 数百 µs |

> 关键洞察：**直接成本（协议栈处理）常常不是最贵的，间接成本（唤醒 / 调度 / 缓存冷启动）和排队抖动才是 p99 来源**，与 [上下文切换 §5](../../os/context-switch-affinity/README.md) 的结论一致。本目录 example 用 `socketpair` 对照「阻塞 recv（含⑤）」与「忙轮询（去掉⑤里的睡眠/唤醒）」，本机实测见 §5。表中量级是生产经验值，**本机 macOS 无法复现真实网卡路径，不作为本机实测**。

### 4.2 内核旁路的思想：把什么移出关键路径

旁路不是删掉内核，而是把「协议栈 + 调度」从**每条包**的关键路径上挪走：

| 被移走的东西 | 替代方案 |
|---|---|
| 硬中断 / NAPI | 用户态驱动**轮询**描述符环，关闭中断 |
| 内核协议栈 | 用户态解析 UDP / 行情协议（或 Onload 在用户态复刻 socket 语义） |
| socket 缓冲 + `copy_to_user` | **零拷贝**：网卡 DMA 直接写用户态可访问的大页内存 |
| 阻塞 `recv` 的唤醒 / 调度 | **独占核 + 忙轮询**，线程永不睡眠、永不被换出 |
| 页表 / TLB 抖动 | **大页(hugepage)** + `mlockall` 预缺页（见 [虚拟内存与 TLB](../../os/virtual-memory-tlb/README.md)） |
| 核间缓存失效 | 数据结构按核分片、`alignas` 隔离（见 [伪共享](../false-sharing/README.md)） |

核心机制可以用一段**跨平台可跑**的代码示意（即 example 实验二：共享内存 + release/acquire 原子标志，模拟「用户态驱动放包 → 用户态轮询取包」）：

```cpp
struct alignas(128) Flag { std::atomic<uint64_t> v{0}; };
Flag req, ack;           // 各独占缓存行，避免伪共享
uint64_t t0, payload;    // 由 req/ack 的 release/acquire 保护，无锁

// 生产者（对应「用户态驱动收到一个包」）
t0 = now_ns(); payload = pkt;
req.v.store(seq, std::memory_order_release);

// 消费者（忙轮询数据面：不进内核、不睡眠、不被唤醒）
while (req.v.load(std::memory_order_acquire) != seq) { /* spin */ }
auto latency = now_ns() - t0;
ack.v.store(seq, std::memory_order_release);
```

> 真实旁路里「生产者」是网卡 DMA + 用户态驱动，不是另一个线程；这里用线程 + 共享内存把「轮询标志、零拷贝、无唤醒」的机制抽象出来，本机可跑、可测 p50/p99。内存序语义见 [memory-ordering（已展开）](../memory-ordering/README.md)。

### 4.3 五种技术的定位差异（别把 DPDK 和 Onload 说成一类）

旁路是一个**谱系**，不是「用 / 不用」的开关：

| 技术 | 旁路了什么 | 保留什么 | 适用面 | 代价 |
|---|---|---|---|---|
| **DPDK** | 整个内核网络栈 + 驱动，用户态 PMD 轮询 | 需自己实现 UDP/IP、组播、socket | 极致确定延迟、可独占网卡 | 独占网卡/核、VFIO/IOMMU、生态重 |
| **Solarflare Onload** | 内核协议栈，但在**用户态复刻 BSD socket API** | `recv/send/epoll` 语义不变，应用几乎不改 | 现有 socket 程序想低延迟改造 | 绑定特定网卡/厂商、用户态协议栈授权 |
| **AF_XDP** | 绕过协议栈，包经 AF_XDP socket 零拷贝进用户态 | 仍在 Linux 内核 XDP 框架内 | 需与内核共存、可编程、比 DPDK 轻 | 需较新内核与驱动支持，仍有少量内核路径 |
| **PACKET_MMAP** | 只省掉 `recv` 的拷贝（mmap 环形缓冲） | 协议栈、中断、唤醒全在 | 抓包 / 中等延迟优化，改造最小 | 收益有限，不解决调度抖动 |
| **RDMA (verbs)** | 两端内核协议栈 + CPU 拷贝，网卡直接读写远端内存 | 需两端都支持、独立连接语义 | 机房内节点间极低延迟、零拷贝 | 需 RDMA 网卡/交换机、编程模型不同 |

> 面试加分点：Onload 的特别之处是「旁路了协议栈但**保留 socket API**」，所以迁移成本最低；DPDK 和 RDMA 旁路最彻底，但要重写网络层。关联 [网络模块](../../network/README.md)（规划中）的零拷贝 / RDMA 条目。

### 4.4 不彻底旁路时的折中：busy-poll、RSS/RPS、IRQ 亲和性、隔离核

即使不引入 DPDK，也能把第 ⑤ 段（唤醒 / 调度）压下去，关键是**让收包线程一直待在 CPU 上、让中断落在合适的核**：

- `SO_BUSY_POLL` / `SO_PREFER_BUSY_POLL`（Linux `socket(7)`）：让阻塞 `recv` 在内核里先自旋一小段再睡，省掉唤醒；`epoll` 亦有对应的 busy-poll 机制。**代价见 §4.5**。
- Linux-only 代码片段（**本机 macOS 未验证**）：

```cpp
#if defined(__linux__)
int busy_us = 50;  // 微秒量级自旋预算
setsockopt(fd, SOL_SOCKET, SO_BUSY_POLL, &busy_us, sizeof(busy_us));
#endif
```

- **RSS / RPS / RFS**：网卡多队列（RSS）按哈希把不同流分到不同 rx 队列；RPS 把软中断在 CPU 间再分发；RFS 尽量把软中断放到「消费该流的线程」所在核，减少跨核缓存失效。
- **IRQ 亲和性与中断隔离**：把网卡中断绑到非关键核（`/proc/irq/<irq>/smp_affinity_list`，关闭 `irqbalance` 对该 IRQ 的干预），避免中断打断行情线程；关键核只跑应用线程。
- **隔离核**：`isolcpus=2-3 nohz_full=2-3 rcu_nocbs=2-3` 把核从普通调度器拿走、关掉定时 tick 与 RCU 回调；配合 `taskset` / `sched_setaffinity` 把收包线程钉上去，细节见 [上下文切换 §4.4](../../os/context-switch-affinity/README.md)。

> 这些全是 **Linux 生产专属**。本机 macOS 26.5.1 / Apple Silicon **没有 `SO_BUSY_POLL`、没有 `/proc/irq`、没有 `isolcpus`、没有硬绑核**，example 只在实验四用条件编译占位并如实打印「本机不可用、未验证」（见 §5）。

### 4.5 忙轮询的代价与「什么时候不该旁路」（反向思考）

忙轮询把延迟换成了 CPU：

- **100% CPU 占用**：一个轮询线程钉死一颗核；本机实测忙轮询 consumer CPU≈99.8%，阻塞≈54%（§5 实验一）。
- **功耗 / 散热 / 频率**：持续满载触发功耗与温度墙，反而可能降频；多核同时忙轮询会抢内存带宽。
- **与同核其它线程争抢**：没有硬绑核时，轮询线程可能被调度到与别人共享物理核 / SMT 兄弟核，延迟反而抖动（macOS 无硬绑核，正是本机 p99 抖动来源之一）。
- **尾延迟不一定更好**：自旋预算设太小退化成唤醒，太大会饿死同核其它任务。

**什么时候不该旁路**（反向思考）：

1. **吞吐型服务**（离线回放、落库、Web/RPC）：内核协议栈 + epoll 的多连接、零拷贝、拥塞控制更划算，独占核是浪费；
2. **连接数巨大**：用户态协议栈要自己维护连接 / TCP 状态机，复杂度爆炸；
3. **需要内核协议栈特性**：TCP 拥塞控制、iptables/防火墙、TLS 卸载、QoS、cgroup 网络限流；
4. **安全与可观测性**：旁路后 `tcpdump` / `ss` / 内核 tracing 看不到包，故障排查与合规审计变难；
5. **运维复杂度**：大页、VFIO、IRQ 绑核、隔离核、专属驱动，部署与容灾成本高，团队维护不了就是负收益；
6. **延迟预算本就宽松**：分钟级 / 日频策略，收益远小于数据质量与执行成本（同 [上下文切换 §4.6](../../os/context-switch-affinity/README.md)）。

> 一句话：**旁路是「为了 p99.9 确定性，用一整颗核和整套运维体系去换」**。先量延迟预算再决定，不要默认上 DPDK。

### 4.6 量化交易场景映射与常见误区

| 链路 | 做法 | 关注点 |
|---|---|---|
| 行情组播 UDP 接收 | DPDK / Onload / AF_XDP 收组播 → 用户态解析 → SPSC 队列分发 | 组播加入 / 丢包、独占核、IRQ 隔离、无锁分发、零拷贝解析 |
| 下单网关（发出） | 用户态直接写网卡发送描述符，绕过 socket | 避免热路径系统调用 / 日志 / `fsync`、p99.9 尾延迟 |
| 行情 → 策略 → 下单 | 收包核、策略核、下单核分片，核间无锁队列 | 绑核 + 内存同节点（见 [NUMA 感知](../numa-awareness/README.md)）、避免跨核伪共享 |

**误区清单**：

- 「旁路一定更快」：错。连接多、包少、负载低时，独占核忙轮询的吞吐与能效都不如 epoll；本机实验一也显示忙轮询 p50 只比阻塞低约 2.4x，却多占近一倍 CPU。
- 「用户态就没有内核参与」：错。网卡仍由内核初始化 / 配置，DMA 内存、VFIO/IOMMU、大页、线程创建都依赖内核；旁路的是**每包数据路径**，不是整个内核。
- 「busy-poll 是白拿延迟」：错。它把「唤醒 / 调度」成本转成「持续占用 CPU + 功耗 + 同核争抢」，本机 CPU 从 ~54% 升到 ~99.8%。

### 4.7 本机平台限制（诚实标注）

本机 Apple M2 Pro / macOS 26.5.1 / arm64 / 统一内存（UMA）：

- **没有** NUMA 节点、**没有**硬 CPU 亲和性、**没有** `/proc`、`SO_BUSY_POLL`、DPDK、Solarflare Onload、AF_XDP、PACKET_MMAP、RDMA、`isolcpus` / `nohz_full`、IRQ 亲和性可调接口。
- 因此本知识点**偏生产系统 / 运维，本机只能做「机制演示 + 跨平台可跑的对照实验」**：用 `socketpair` 模拟内核 socket 唤醒路径，用共享内存 + 原子标志模拟用户态轮询数据面。
- 所有 Linux / Intel 生产环境的具体数字与结论**均为正文里的经验 / 文献量级，非本机实测**；example 中 Linux-only 特性用 `#if defined(__linux__)` 占位，**本机未编译、未验证**，README 与程序输出均如实标注。
- **本机测不出来的效果**（不编数字）：真实网卡 DMA / 中断 / NAPI、RSS / IRQ 亲和性、`SO_BUSY_POLL` 内核自旋、DPDK / Onload 的真实旁路延迟、隔离核与 `nohz_full` 的抖动改善。

## 5. Example 说明

```bash
g++ -std=c++20 -O2 -Wall example.cpp -o example && ./example
# 本 Agent 实测时把产物输出到 /tmp（-o /tmp/ll_d1），避免在仓库目录留下编译产物
```

**本机环境**：Apple M2 Pro / macOS 26.5.1（Darwin 25.5.0）/ arm64 / Apple clang 17 / 12 核（无 SMT）/ 缓存行 128B / 32 GB。编译 **0 警告**、运行通过。每个实验 `warmup + 程序内 5 次取中位数`；**整体再跑 3 次取中位数**，下表即 3 次中位数（原始输出见 `/tmp/ll_d1_r{1,2,3}.txt`）。计数均固定迭代、不死等（含 30s 全局超时兜底，实测兜底触发 = 0）。

**实验一：阻塞 recv（内核唤醒） vs 非阻塞 recv + 用户态忙轮询**（`socketpair`，每条消息一次 ping-pong，单程延迟 p50/p99，CPU 占用 = 线程 CPU 时间 / wall）

| 路径 | p50 | p99 | consumer CPU |
|---|---|---|---|
| 阻塞 recv（内核唤醒/调度） | **2.54 µs** | **6.63 µs** | **54.25%** |
| 忙轮询 recv(MSG_DONTWAIT) | **1.04 µs** | **4.00 µs** | **99.83%** |

- p50 延迟比（阻塞 / 忙轮询）3 次中位数 = **2.36x**；忙轮询累计无效探测（EAGAIN）约 4.6×10⁵ 次/轮。
- 校验和：阻塞 / 忙轮询 / 期望三者一致（5015854165540544416）**[一致 PASS]**。

**实验二：共享内存 + release/acquire 原子标志 = 用户态 polling 数据面**（bypass 核心机制，两 flag 各 `alignas(128)` 独占缓存行）

| 路径 | p50 | p99 | consumer CPU |
|---|---|---|---|
| 共享内存 polling | **0.04 µs** | **0.08 µs** | **99.98%** |

- 相对实验一「阻塞 socket」加速 3 次中位数 ≈ **60.5x**（3 次分别 61.5x / 60.5x / 29.6x；共享内存 p50 在 0.04–0.08 µs 间量化抖动，比值随之波动，故取中位数并如实标注）。
- 校验和一致 **[一致 PASS]**；注意 polling 同样吃满 CPU（≈99.98%），正是 bypass「用 CPU 换延迟」。

**实验三：内核路径固定开销下限探针**（ns/op，3 次中位数）

| 探针 | ns/op |
|---|---|
| 用户态 `steady_clock::now()` | **15.63** |
| `clock_gettime(MONOTONIC)` | **20.31** |
| `fcntl(F_GETFD)` 最小系统调用 | **125.41** |
| `write+read` 一字节往返 | **455.66** |

- 用户态读时钟 ≪ 系统调用 ≪ 一次往返，每级约差一个数量级，量化了「进内核」的固定开销。

**实验四：本机 socket 选项探测 + Linux 生产特性占位**（3 次输出一致）

- `SO_RCVBUF = 786896` 字节、`SO_SNDBUF = 9216` 字节、`SO_TIMESTAMP` 已定义且可读（值 0）——均「本机探测成功」。
- DPDK / Solarflare Onload / AF_XDP / PACKET_MMAP / `SO_BUSY_POLL` / IRQ 亲和性 / `isolcpus` / `nohz_full`：条件编译占位，本机 macOS **不可用、未验证**，如实输出。

**方差控制与平台局限**：程序内 5 次中位数 + 整体 3 次中位数；macOS 无硬绑核，P/E 核与频率波动放大方差，阻塞唤醒 p99 在 3 次间 6.62–7.46 µs 波动、忙轮询 p50 在 0.92–1.08 µs 波动。**结论是相对关系与测量方法，不是可外推到生产网卡的绝对数字**（见 §4.7）。

## 6. 高频面试问答

| 问题 | 30 秒速答 |
|---|---|
| 一次收包经过哪些内核路径？ | 网卡 DMA → 硬中断/NAPI → 软中断 → 协议栈 → socket 缓冲区 → `recv` 系统调用 → 唤醒/上下文切换 → 拷贝到用户态 |
| 哪一跳最贵？ | 不是协议栈处理，而是睡眠→唤醒→调度的排队成本与缓存/TLB 冷启动，是 p99 尾延迟主角 |
| 内核旁路「旁路」了什么？ | 每包的协议栈、中断、socket 拷贝、唤醒/调度；不是整个内核（初始化/大页/VFIO/线程仍依赖内核） |
| DPDK 与 Solarflare Onload 区别？ | DPDK 用户态 PMD 全旁路、要自己写协议栈；Onload 旁路协议栈但保留 BSD socket API，迁移成本最低 |
| AF_XDP / PACKET_MMAP / RDMA 定位？ | 谱系：PACKET_MMAP 只省拷贝，AF_XDP 零拷贝进用户态但仍在内核 XDP 框架，RDMA 两端旁路 + 网卡直写远端内存 |
| `SO_BUSY_POLL` / epoll busy-poll 为什么快、代价？ | 内核里先自旋再睡，省掉唤醒；代价是 100% CPU、功耗、同核争抢，自旋预算难调 |
| RSS/RPS/IRQ 亲和性/isolcpus 各解决什么？ | RSS 多队列分流、RPS/RFS 让软中断落在消费核、IRQ 亲和性让中断不打关键核、isolcpus/nohz_full 隔离核关 tick |
| 什么时候不该旁路？ | 吞吐型服务、连接数巨大、需要内核协议栈特性、安全/可观测性要求、运维能力不足、延迟预算宽松 |
| 「用户态就没有内核参与」对吗？ | 错。旁路的是每包数据路径；网卡初始化、DMA 内存、大页、VFIO/IOMMU、线程创建都靠内核 |
| 本机 macOS 能验证这些吗？ | 不能。无 `SO_BUSY_POLL`/DPDK/IRQ 亲和性/硬绑核，只能做机制对照（socketpair + 共享内存 polling），见 §4.7 |

## 7. 深度追问记录（落盘区）

学习过程中的自查 / 核对问题，按行追加；结论影响主文时同步改正文并注明。

| 日期 | 问题 | 结论摘要 | 联动更新 |
|---|---|---|---|
| 2026-11-13 | 为什么本机 socketpair 的「阻塞 vs 忙轮询」只差约 2.4x，而生产上 DPDK 常被称为数量级提升？ | 本机只隔离了「睡眠/唤醒 + 调度」这一跳：socketpair 无 DMA / 硬中断 / NAPI / 协议栈 / 组播，且 macOS 调度噪声抬高了阻塞 p50。真实旁路差距含整条内核网络路径，不能用本机数字外推 | 是（§4.1、§4.7、§5 平台局限） |
| 2026-11-13 | 忙轮询 CPU≈99.8% 与阻塞≈54% 说明什么？ | 用 `CLOCK_THREAD_CPUTIME_ID` 精确测到线程级占用，证明「省唤醒」的代价是把一颗核钉死，验证「用 CPU 换延迟」的取舍，busy-poll 不是白拿 | 是（§4.5、§5 实验一） |
| 2026-11-13 | `SO_BUSY_POLL` / IRQ 亲和性 / `isolcpus` 能在本机验证吗？ | 不能。macOS 无这些接口，example 用条件编译占位并如实输出「本机不可用、未验证」；相关结论仅为 Linux 生产经验，不作本机实测 | 是（§4.4、§4.7、§5 实验四） |
| 2026-11-13 | `SO_TIMESTAMP` 探测成功（值 0）能否用于本机时间戳收包测延迟？ | 仅证明选项存在且可读；真实网卡/组播硬件时间戳需物理网卡与内核支持，本机未做端到端验证 → **待查证** | 否（§5 实验四记录探测结果） |

## 8. 参考

- [research/02 核心系统岗 JD 分析](../../../research/02-jd-core-system.md)（低延迟稳定运行要求；仓库内已读，核实日期 2026-11-13）
- [research/03 技术栈考点地图 §2](../../../research/03-tech-stack-map.md)（P2「内核旁路与网卡调优（onload/dpdk、busy-poll）」；仓库内已读，核实日期 2026-11-13）
- [research/04 笔试面试题型全景](../../../research/04-interview-landscape.md)（低延迟编码轮；仓库内已读，核实日期 2026-11-13）
- [上下文切换、调度与 CPU 亲和性](../../os/context-switch-affinity/README.md)（唤醒/绑核/isolcpus 配方，核实日期 2026-11-13）
- [伪共享与缓存行对齐](../false-sharing/README.md)（`alignas` 隔离轮询标志，核实日期 2026-11-13）
- [虚拟内存与 TLB](../../os/virtual-memory-tlb/README.md)、[缓存层次与 MESI](../../arch/cache-hierarchy-mesi/README.md)（大页 / 缓存行机制，核实日期 2026-11-13）
- Linux `socket(7)` / `packet(7)` man page（`SO_BUSY_POLL`、`PACKET_MMAP`）；Linux 内核文档 `networking/scaling.rst`（RSS/RPS/RFS）、`af_xdp.rst`、`kernel-parameters.txt`（`isolcpus` / `nohz_full`）；DPDK 官网、Solarflare Onload 文档 —— **[未核实]：未联网复核具体 URL 与版本，仅按通用技术文档名称列出，不作为本机实测依据**
- Ulrich Drepper, *What Every Programmer Should Know About Memory*（已在 [上下文切换 §8](../../os/context-switch-affinity/README.md) 引用，核实日期 2026-11-13）
- 关联知识点：[延迟测量](../latency-measurement/README.md)（已展开）、[网络模块](../../network/README.md)（规划中）、[NUMA 感知](../numa-awareness/README.md)
- 关联真题：`interview/` 待拆解（[interview 索引](../../../interview/README.md)），不虚构具体公司/题目
