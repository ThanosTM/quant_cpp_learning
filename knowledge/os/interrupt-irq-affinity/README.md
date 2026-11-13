# 中断、软中断与收包路径：IRQ affinity / NAPI（Interrupts, SoftIRQ & IRQ Affinity）

> 模块: os ｜ 状态: expanded ｜ 深度: L2 ｜ 创建: 2026-11-13 ｜ 更新: 2026-11-13
> 依据: [research/03 技术栈考点地图](../../../research/03-tech-stack-map.md)（JD「epoll / 进程调度 / 网络原理」）；[os 模块索引](../README.md) P1 规划「低延迟网络前置；内核旁路之前必懂」；[内核旁路与网卡调优](../../low-latency/kernel-bypass/README.md)（其 §4.1 已画完整收包路径，本文聚焦中断 / 软中断这一段）；[research/02 核心系统岗 JD 分析](../../../research/02-jd-core-system.md)（「低延迟环境下稳定运行」）。

## 1. 一句话定位

中断（interrupt）是外设打断 CPU、迫使其暂停当前指令流去处理异步事件的机制。Linux 把一件耗时的中断工作拆成两段：**上半部（top half / hardirq）关中断、只做「确认中断 + 调度下半部」，下半部（bottom half / softirq）开中断、慢慢干**，以免关中断太久丢中断、拉高最坏延迟。在量化低延迟系统里，核心问题不是「中断是什么」，而是**「谁在打扰关键核」**——IRQ 亲和性（IRQ affinity）决定硬中断路由到哪颗核，软中断（softirq）排队与 NAPI（New API）轮询决定收包何时被处理，中断合并（interrupt coalescing）与每 CPU 的 `ksoftirqd` 内核线程唤醒共同决定收包尾延迟（tail latency）的 p99 / p99.9。

> 与 [kernel-bypass §4.1](../../low-latency/kernel-bypass/README.md) 的分工：那边用一张表画完了「网卡 DMA → NAPI → 协议栈 → socket → recv」整条收包路径，本文**不重复那条路径表**，而是把镜头推近到「中断控制器 → 硬中断 → 上半部/下半部 → 软中断预算 → NAPI → IRQ 路由」这一段，讲清机制与可调旋钮。

## 2. 为什么面试官爱问

- **区分度在「为什么拆」而非名词**：只会背「中断分上下半部」的人，答不出「上半部为什么必须尽快返回」「softirq 到底在哪个上下文、能不能睡眠」「`ksoftirqd` 什么时候接管」「`netdev_budget` 耗尽为什么把包推到下一个软中断窗口」「NAPI 高负载下为什么反而更省 CPU」。能把这几层串起来的人，通常真的调过收包 p99。
- **与岗位直接相关**：行情组播 UDP 接收、下单链路都压在收包热路径上；核心系统岗 JD 明确要求「低延迟环境下稳定运行」（[research/02](../../../research/02-jd-core-system.md)）。一次 IRQ 打在策略核上，就是几微秒到几十微秒的抖动加缓存污染，直接进入交易系统的尾延迟。
- **经典追问链**：硬中断和软中断区别 → 为什么需要下半部 → NAPI 怎么从中断转轮询 → 中断打在关键核会怎样 → `irqbalance` 该不该关 → 怎么观测软中断与丢包 → 什么时候不该做隔离。

## 3. 前置知识

- [上下文切换、调度与 CPU 亲和性](../context-switch-affinity/README.md)（唤醒 / 调度 / 绑核 / `isolcpus` 配方，已展开）
- [内核旁路与网卡调优](../../low-latency/kernel-bypass/README.md)（§4.1 完整收包路径、§4.4 busy-poll / RSS / IRQ 亲和性折中，已展开）
- [延迟测量：计时、直方图与尾延迟](../../low-latency/latency-measurement/README.md)（p50 / p99 / p999 口径、对数桶直方图，已展开）
- [网络模块](../../network/README.md)（协议栈、UDP / 组播；**规划中，尚未展开**，如实标注）
- [缓存层次与 MESI](../../arch/cache-hierarchy-mesi/README.md)（缓存行、缓存污染 / 伪共享，已展开）

> 本文可独立阅读：涉及的前置概念会在正文就地解释；深入机制再跳转对应知识点。

## 4. 核心讲解

### 4.1 硬中断路径与上半部 / 下半部、IRQ 亲和性

一次硬中断（hard IRQ）从外设到内核处理程序的路径：设备断言中断线 → **中断控制器（interrupt controller，x86 为 APIC、arm64 为 GIC）** 仲裁优先级、按路由配置选目标 CPU → CPU 暂停当前指令流、关本地中断、陷入内核 → `do_IRQ`（现代内核为 `generic_handle_irq`）根据 IRQ 号查 `irq_desc` → 调用设备驱动注册的 handler。

关键设计：**上半部关中断运行，只做三件事——确认/屏蔽该中断（ack/mask）、读必要状态并把数据挂到下半部队列、标记（`raise_softirq`）一个软中断待处理**，然后立刻返回。之所以必须尽快返回，是因为关中断期间该 CPU 无法响应其它中断：网卡、定时器、其它设备的中断会被延迟甚至丢失，最坏情况延迟被无限拉长；而协议栈解析、skb 分配、socket 入队这些耗时活儿绝不能放在关中断窗口里。

```text
  外设(网卡 / 定时器 / 磁盘)
      │ 断言中断线(IRQ line)
      ▼
  中断控制器  APIC(x86) / GIC(arm64)
      │ 仲裁优先级，按 IRQ 亲和性位掩码选目标 CPU
      ▼
  目标 CPU：暂停当前指令流、关本地中断、陷入内核
      │
      ▼
  do_IRQ / generic_handle_irq ── IRQ 号(irq_desc) ──> 具体设备 handler
      │
      ├─ 上半部(top half / hardirq)：关中断运行，越短越好
      │     ① 确认/屏蔽该中断(ack/mask)
      │     ② 读必要状态，把数据交给下半部队列
      │     ③ raise_softirq(NET_RX_SOFTIRQ) 标记软中断待处理
      │     ★ 尽快返回：否则丢中断、拉高最坏延迟
      │
      ▼
  中断返回路径 irq_exit()：开中断，检查本 CPU 待处理 softirq
      │
      ▼
  下半部(softirq / NAPI) ──> 深入见 §4.2 / §4.3
```

**IRQ 亲和性（IRQ affinity）**：每个 IRQ 在 `/proc/irq/<irq>/smp_affinity`（十六进制 CPU 位掩码）或更易读的 `smp_affinity_list`（如 `2-3`）里记录「允许被路由到哪些核」。中断控制器据此把该中断投递到掩码内的某颗 CPU——**中断默认可以路由到任意允许的核，包括正在跑行情/策略线程的关键核**。这正是低延迟系统要动手的第一个旋钮：不设亲和性时，一次网卡 IRQ 可能恰好打断关键核上的策略线程。完整收包路径的后续各跳（协议栈、socket、唤醒）见 [kernel-bypass §4.1](../../low-latency/kernel-bypass/README.md)，本文继续向下拆解下半部。

### 4.2 下半部三种机制对比、`ksoftirqd` 与软中断预算

下半部有三种机制，核心差异在**执行上下文**——这决定了「能不能睡眠」和「会不会并发」：

| 机制 | 执行上下文 | 能否睡眠 | 同类型并发 | 优先级 / 时机 | 适用场景 |
|---|---|---|---|---|---|
| **softirq（软中断）** | 硬中断返回后的软中断上下文（`irq_exit`）或 `ksoftirqd`，**不关联任何进程** | 不能（睡眠无上下文可恢复） | 同一 softirq 可在多核并发，需自身加锁 | 最高，硬中断之后立即执行 | 网络收发 `NET_RX` / `NET_TX`、定时器、RCU、tasklet 载体 |
| **tasklet（小任务）** | 基于 softirq（`HI_SOFTIRQ` / `TASKLET_SOFTIRQ`），仍是软中断上下文 | 不能 | 同一 tasklet 全局串行（不会多核并发） | 次高 | 驱动里轻量的、无需睡眠的下半部；新代码更推直接用 softirq / 线程化 IRQ |
| **workqueue（工作队列）** | 每 CPU 的内核线程（`kworker/N:*`，进程上下文） | **能**（可阻塞、可重试、可拿锁） | 可由多个 worker 并发 | 最低，受调度器管辖、可被抢占 | 需要睡眠 / 阻塞 / 长耗时的驱动工作 |

要点：softirq 是**编译期静态注册**的（数量固定，`NET_RX_SOFTIRQ` 是其一），不能动态分配；tasklet 只是构建在 softirq 之上的一层 Convenience；workqueue 已经退回到「普通内核线程」，延迟最不可控，绝不该进收包热路径。

**`ksoftirqd` 何时接管**：每颗 CPU 有一个 `ksoftirqd/N` 内核线程。正常情况下 softirq 在 `irq_exit`（硬中断返回）当场就跑完了；但当①一轮 softirq 没处理完、②超过预算、③软中断来得太频繁时，内核为避免「持续软中断把用户态线程饿死」，会唤醒 `ksoftirqd` 在**进程上下文**里继续处理剩余的软中断。关键后果：一旦交给 `ksoftirqd`，收包就从「硬中断返回后即时执行」退化成「一个普通内核线程被调度器排队」，收包延迟与抖动显著上升——这是生产上 p99 突然恶化的典型根因。

**软中断预算**：`net_rx_action`（`NET_RX_SOFTIRQ` 的处理函数）一次最多处理 `netdev_budget` 个包、最多占用 `netdev_budget_usecs` 微秒（另受每设备权重 `weight` 约束）。**预算耗尽就重新 raise `NET_RX_SOFTIRQ` 或交给 `ksoftirqd`，把剩余包留到下一个软中断窗口**——于是「收包被延迟到下一个软中断窗口」。这对旋钮的本质是：预算大 → 一轮吃得多、吞吐好、但占用 CPU 久且批内排队长；预算小 → 更公平、更及时让出 CPU，但包被推迟到更多轮。这些是内核可调参数（默认值随内核版本，属文档量级，非本机实测）。

### 4.3 NAPI：中断 + 轮询混合

纯中断模式下**每个包一个 IRQ**，高 pps 时会形成**中断风暴（interrupt storm）**：CPU 全耗在「保存/恢复现场、进出中断、关开中断」上，真正干活的比例骤降，吞吐崩塌。NAPI（New API）用「中断 + 轮询（polling）混合」解决：低负载用中断保证低延迟，高负载切到轮询批量收包省 CPU。

```text
        ┌──────────── 中断态(interrupt-driven，低 pps) ────────────┐
        │  ① 第一个包到达 → 网卡发一个 IRQ → 上半部 ack             │
        │  ② 关闭「该设备」的 RX 中断(不是关全局中断)               │
        │  ③ napi_schedule()：把 napi_struct 挂到本 CPU 的 poll_list │
        │     并 raise NET_RX_SOFTIRQ                                │
        └───────────────────────┬───────────────────────────────────┘
                                ▼
        ┌──────────── 轮询态(polling，高 pps) ─────────────────────┐
        │  net_rx_action() 调 dev->poll()：一次从 rx ring 收一批     │
        │  受 netdev_budget / netdev_budget_usecs / weight 约束       │
        │  ├─ 收完(ring 空) → napi_complete → 重新开中断 → 回中断态  │
        │  └─ 没收完/超预算 → 留在 poll_list，下轮软中断或 ksoftirqd │
        └───────────────────────────────────────────────────────────┘
```

- **为什么高负载更省 CPU**：关掉设备中断后，一次 `poll` 在 budget 内从接收环批量取多个包，把「每包一次中断」的固定开销摊薄到一批上；中断数从「每包一个」降到「每批一个」。
- **为什么引入排队延迟**：批量意味着「先到的包要等整批收完 / 等 budget 窗口」，首包延迟上升；budget 耗尽还会把包推到下一个软中断窗口或 `ksoftirqd`（§4.2）。这与本文 example 实验三「批量摊薄固定开销但引入排队延迟」是同一个权衡。
- **`napi_defer_hard_irqs` 与 busy-poll 的关系**：`napi_defer_hard_irqs`（配合 `gro_flush_timeout`）让 NAPI 轮询结束后**延迟一段时间再重新开硬中断**，尽量把设备保持在轮询态以进一步压低中断数，代价是首包延迟变大。`SO_BUSY_POLL` / `SO_PREFER_BUSY_POLL` 则是让 `recv` 在内核里自旋调用 `napi_poll`、由**应用线程主动驱动** NAPI 轮询，从而绕开「软中断 / `ksoftirqd` 被调度排队」这一段——它不是另起一套机制，而是把 NAPI 的轮询提前到系统调用上下文。代价（占满 CPU、功耗、同核争抢）见 [kernel-bypass §4.5](../../low-latency/kernel-bypass/README.md)。

### 4.4 中断合并、多队列分流、irqbalance 与隔离配方

**中断合并（interrupt coalescing / interrupt moderation）**：网卡不「每包一个 IRQ」，而是等 `ethtool -C` 的 `rx-usecs`（时间窗口）或攒够 `rx-frames`（帧数）再发一个 IRQ（`ethtool -c` 查看）。这是典型的**用延迟换中断数**，对 p50 与 p99 作用相反：

- 对 **p50**：合并窗口直接叠加到每个包的等待上，常态延迟变差；
- 对高负载下的 **p99**：中断数骤降、中断风暴与软中断排队减少，尾延迟反而可能改善。

所以「低延迟优先」通常把关键流的合并调小甚至关掉（`rx-usecs 0`、`rx-frames 1`），代价是中断数上升、CPU 占用升高、吞吐型场景负收益（§4.6）。

**多队列与二次分发**：

| 机制 | 做什么 | 代价 / 关注点 |
|---|---|---|
| **RSS（Receive Side Scaling）** | 网卡硬件多队列，按流（源/目的 IP、端口）哈希把不同流分到不同 rx 队列，每队列一个 IRQ → 多核并行收包 | 队列数 ≤ 核数；哈希不均会热点 |
| **RPS（Receive Packet Steering）** | 无多队列硬件时，软件把收到的 skb 哈希后经核间中断 / 软中断**二次分发**到其它 CPU 处理 | 多一次核间转发与缓存失效 |
| **RFS（Receive Flow Steering）** | RPS 增强：尽量把软中断放到「正在消费该流的应用线程」所在核 | 减少跨核缓存失效，需维护流→核映射 |
| **irqbalance** | 用户态守护进程，周期性在各核间迁移 IRQ 以均衡负载 | 低延迟系统常关掉或把它对关键 IRQ 拉黑（`--banirq`），否则它可能把网卡 IRQ 挪到隔离的关键核上 |

**隔离配方（Linux 生产专属）**：`isolcpus=2-3 nohz_full=2-3 rcu_nocbs=2-3`（内核启动参数）把核从普通调度器、定时 tick、RCU 回调里拿走，配合 `taskset` / `sched_setaffinity` 把收包 / 策略线程钉上去，再用 `smp_affinity_list` 把关键核从所有 IRQ 掩码里摘除。绑核、隔离、EEVDF/RT 的完整配方见 [context-switch-affinity §4.4](../context-switch-affinity/README.md)，与内核旁路共存的折中见 [kernel-bypass §4.4](../../low-latency/kernel-bypass/README.md)。本机 macOS 无以上任何接口，只能在 example 实验四条件编译占位（§4.7）。

### 4.5 抖动与观测

**中断打在关键核会怎样**：硬中断抢占当前线程 → 上半部 + 下半部（softirq / NAPI）执行 → 被抢占线程损失几微秒到几十微秒，且 L1/L2 缓存、TLB、分支预测器被中断处理路径**污染**，回来后工作集冷启动。这是收包 p99 / p99.9 的直接来源，与 [context-switch-affinity §4.1](../context-switch-affinity/README.md) 的「间接成本才是主角」一致。

**Linux 观测手段**（均为生产专属，本机不可用）：

- `/proc/interrupts`：每个 IRQ 在每颗 CPU 上的累计次数，看 IRQ 落在哪些核、是否增长过快；
- `/proc/net/softnet_stat`：每行一个 CPU，第 2 列 `dropped`（收包队列满丢包）、第 3 列 `time_squeeze`（netdev budget 耗尽、收包被推迟的次数）——`time_squeeze` 增长就是「软中断预算不够」的信号；
- `mpstat -I SUM -P ALL 1`：每秒中断数，定位哪颗核被 IRQ 淹没；
- `perf` / `bpftrace`：`perf record -e irq:irq_handler_entry` 或 bpftrace 挂 `irq:irq_handler_entry` / `net:netif_receive_skb`，追踪 IRQ 与软中断的核与耗时；
- `cyclictest -m -p 99 -i 1000`：测系统级调度 / 中断抖动的最大延迟。

> **本机 macOS 全部不可用**：无 `/proc`、无 `/proc/irq`、无 `perf`/PMU、无 `irqbalance`、无硬绑核。example 实验四只能用 `sysctl hw.ncpu` 与 `getrusage` 的自愿 / 非自愿上下文切换计数（`ru_nivcsw` 间接反映「被抢占」）做能力探测，**真实 IRQ / 软中断 / 丢包观测只能做机制演示，不是本机实测**。

### 4.6 工程手段与反向思考

**工程手段（由便宜到激进）**：

1. 把关键核从各 IRQ 的 `smp_affinity_list` 里摘除，让硬中断不打策略 / 收包核；
2. 关闭 `irqbalance` 对特定 IRQ 的干预（或 `--banirq`），避免它偷偷把 IRQ 挪回隔离核；
3. 让 RSS 队列与专属 RX 核一一绑定：每个 rx 队列 IRQ 绑到一颗 RX 核，应用线程绑到相邻核，配合 RPS/RFS 减少跨核缓存失效；
4. 把中断合并（`rx-usecs` / `rx-frames`）调到「低延迟优先」，必要时 `napi_defer_hard_irqs` 也一起权衡；
5. 仍不达标再上内核旁路（DPDK / Onload / AF_XDP，见 [kernel-bypass](../../low-latency/kernel-bypass/README.md)）——用独占核与运维复杂度换确定性。

**什么时候不该关中断合并 / 做隔离（反向思考）**：

- **吞吐型服务**（离线回放、落库、Web / RPC）：中断合并调小会让中断数暴涨、CPU 被吃掉，吞吐反而下降；
- **包率低**：本来没几个 IRQ，合并窗口影响可忽略，隔离与绑核是过度设计；
- **核数少**：隔离后没有足够的 housekeeping 核，`nohz_full` / RCU 回调没处放，反而更糟；
- **运维能力不足**：绑核、隔离、`irqbalance`、RSS 队列数任一处配错都会引入新的抖动，团队维护不了就是负收益。

**过度隔离的代价**：专用核闲置浪费吞吐；`isolcpus` 后本地定时器 / RCU / `nohz_full` housekeeping 配置不当仍会打扰关键核；关掉 `irqbalance` 后其它 IRQ 可能失衡；RSS 队列数与核数不匹配导致 RPS 跨核转发；当延迟预算本就宽松（分钟级 / 日频策略），这些微秒级调优的收益远小于数据质量与执行成本（同 [context-switch-affinity §4.6](../context-switch-affinity/README.md)）。

### 4.7 量化交易场景映射、常见误区与本机平台限制

**场景映射**：

| 链路 / 线程 | 做法 | IRQ 相关关注点 |
|---|---|---|
| 行情组播（multicast）UDP 收包核 | RSS 队列 IRQ 绑到专属 RX 核、独占、必要时 busy-poll | 关键核不进任何 IRQ 掩码；合并调「低延迟优先」；`time_squeeze` 监控 |
| 策略核 | `isolcpus` / `nohz_full` / `rcu_nocbs` 隔离、绑核 | 定时器、日志线程、其它设备 IRQ 都不能落在策略核 |
| 下单核 | 与收包 / 策略分核，核间无锁队列 | 避免日志 / `fsync` / 定时器 IRQ 打扰；p99.9 测量 |

**常见误区**：

- 「软中断就是内核线程」：错。softirq 主要运行在硬中断返回后的软中断上下文，**不关联任何进程、不受调度器管辖**；只有被推迟 / 超预算时才交给 `ksoftirqd` 内核线程。
- 「关掉 `irqbalance` 就万事大吉」：错。还要手动设 `smp_affinity`、处理 RPS/RFS 二次分发、隔离核、调合并、让 RSS 队列与核数匹配；且关掉后其它 IRQ 可能失衡。
- 「中断合并越小越好」：错。合并调太小会触发中断风暴、CPU 飙升、吞吐下降，只对关键流 / 关键核才「低延迟优先」。
- 「NAPI 是内核旁路」：错。NAPI 仍在内核协议栈内，只把「每包中断」改成「中断 + 轮询混合」；旁路是 DPDK / Onload / AF_XDP 把数据面搬到用户态。

**本机平台限制（诚实标注）**：Apple M2 Pro / macOS 26.5.1（Darwin 25.5.0）/ arm64 / 12 核 / 16 KB 页 / 128 B 缓存行 / Apple clang 17。**无** `/proc`、`/proc/irq`、`irqbalance`、硬绑核、`epoll`、`recvmmsg`、`perf`/PMU、`SO_BUSY_POLL`、NAPI budget、`ethtool -C`、物理网卡 IRQ 路由。因此：

- 本知识点偏 Linux 生产 / 运维，本机只能做**机制演示 + 跨平台可跑的对照实验**：用 `socketpair` 做阻塞收包基线，用 `SIGALRM` 信号与忙等噪声线程做「异步抢占」代理，用聚合缓冲对照「批量 vs 排队延迟」；
- 所有 Linux / 物理网卡专属特性在 example 实验四用 `#if defined(__linux__)` 占位，并**运行时明确打印「本机 macOS 不可用、未验证」**；Linux 分支（读 `/proc/interrupts` 与 `/proc/net/softnet_stat`）本 Agent 在 macOS 上未编译、未执行；
- **信号 ≠ 硬中断、忙等线程 ≠ 真实 IRQ**：它们只是用户态可复现的「异步抢占」代理，不能冒充真实 IRQ 打在关键核造成的几十微秒损失与缓存污染；
- 正文里所有量级（微秒、预算默认值等）均为**经验 / 文献量级，非本机实测**；真实 IRQ 路由、NAPI、`ksoftirqd`、RSS、中断合并的改善本机一律测不到，不编数字。

## 5. Example 说明

```bash
g++ -std=c++20 -O2 -Wall -o /tmp/os_irq example.cpp && /tmp/os_irq
# 本 Agent 实测时把产物输出到 /tmp（-o /tmp/os_irq），避免在仓库目录留下编译产物
```

**本机环境**：Apple M2 Pro / macOS 26.5.1（Darwin 25.5.0）/ arm64 / Apple clang 17 / 12 核 / 16 KB 页 / 128 B 缓存行。编译 **0 警告**、运行通过。每个计时实验 `warmup + 程序内 5 次取中位数`；固定迭代、不死等（所有收包用 `poll` 超时包装）、**15 s 全局超时兜底**、单次完整运行 ≤ 20 秒。实验四为平台能力探测，非计时实验，不做取中位数。

**四个实验设计与观察点**：

1. **实验一「收包基线」**：`socketpair` 上固定 N 次单包 ping-pong（阻塞 `recv`），采 p50 / p99 / p999 / max 分位数（排序取分位，参考 [延迟测量](../../low-latency/latency-measurement/README.md)），输出 µs，并校验消息计数与 checksum。作为「被中断打扰」的对照基线——**不比较忙轮询**（这是与 kernel-bypass 实验一的本质区别）。
2. **实验二「中断注入对尾延迟的影响」（本知识点核心实验）**：三组对照 (a) 无干扰、(b) 每 1 ms `SIGALRM` 信号干扰（handler 只改 `volatile sig_atomic_t`，严格 async-signal-safe）、(c) 一个持续忙等的噪声线程；同样收包 N 次，对比 p50 与 p99 / max，并严格校验消息计数与 checksum 一致（PASS/FAIL）。如实说明「信号 ≠ 硬中断、只是用户态可复现的异步抢占代理」，不冒充真实 IRQ。
3. **实验三「批处理 / budget 概念」**：对照「每次 `recv` 一条小消息」vs「一次 `recv` 一批聚合缓冲」vs「攒批后再处理（过度自旋凑批）」，测 ns/条 与「逻辑产生 → 被处理」排队延迟 p99；展示「批量摊薄固定开销但引入排队延迟」的双向效果，并包含一个**看起来合理但负收益**的配置（每批自旋凑批，ns/条 与排队延迟双双变差），如实打印数字并解释。
4. **实验四「平台能力探测 + Linux 占位」**：macOS 下探测 `sysctl hw.ncpu` 与 `getrusage` 的 `ru_nvcsw` / `ru_nivcsw`（自愿 / 非自愿上下文切换，间接反映「被打扰」），并打印「`/proc/interrupts`、`/proc/net/softnet_stat`、`smp_affinity_list`、`irqbalance`、`ethtool -C`、`recvmmsg`、NAPI budget 本机 macOS 不可用、未验证」；Linux 分支用 `#if defined(__linux__)` 读取 `/proc/interrupts` 网卡 IRQ 行与 `/proc/net/softnet_stat` 并打印（本机不编译执行）。

**量级预期（预期 / 文献量级，非本机实测）**：生产 Linux 上一次硬中断 + 软中断打扰关键核可达数 µs ~ 几十 µs 并伴随缓存污染；默认中断合并窗口常在数十 µs 量级；`ksoftirqd` 接管会把收包推到被调度排队、尾延迟可到数百 µs 级。example 里预期「批量聚合」的 ns/条 显著低于「逐条」、但排队延迟 p99 更高，「过度攒批」两项都更差。**这些均为预期 / 文献量级，非本机实测，本机 macOS 无法复现真实 IRQ 路径。**

**怎么读这些数**：关键结果每行形如 `EXP2 sigalrm_p99 123.4 us`，程序结尾再汇总打印一次，便于统一回填；校验和 / 消息计数必须全 `PASS` 才算有效。看 p50（常态「进内核 + 唤醒」成本）与 p99 / max（偶发抖动）两条线，不要只看均值。特别注意：本机 macOS 无硬绑核、P/E 核与系统调度噪声大，稀疏的 `SIGALRM` 与忙等噪声这类**用户态代理**对尾延迟的影响可能被系统噪声淹没、甚至出现「加噪声反而更平稳」的反直觉结果——**以打印数值为准、不预设结论**；结论是相对关系与测量方法，不是可外推到生产网卡的绝对数字。

**方差控制与平台局限**：warmup + 程序内 5 次取中位数，建议整体再跑 3 次取中位数；固定迭代 + `poll` 超时 + 15 s 全局兜底保证不死等；macOS 无硬绑核，频率波动放大方差；实验二的信号 / 忙等是用户态代理而非真实 IRQ；真实 IRQ / NAPI / softnet / RSS / 合并本机测不到。

### 本机实测

**环境与口径**：Apple M2 Pro / macOS 26.5.1（Darwin 25.5.0）/ arm64 / Apple clang 17 / 12 核 / 16 KB 页 / 128 B 缓存行；**本机无 `/proc/irq`、`irqbalance`、`smp_affinity_list`、`recvmmsg`、NAPI、硬绑核**。全部 example 以 `g++ -std=c++20 -O2 -Wall` **编译 0 警告**、串行多次运行退出码全为 0。每个计时实验 `warmup + 程序内 5 次取中位数`，**整体再跑 3 次取中位数（median）**（下表即 3 次中位数；每个指标取该次运行末尾汇总段「最后一次出现」的值，与实时段一致）。原始输出：`/tmp/os_bench_interrupt-irq-affinity_r{1,2,3}.txt`。输出文件以 `us` 记微秒，下表统一写作 µs（等价）。

**实验一 · 收包基线**（`socketpair` 阻塞 `recv` 单包 ping-pong 单程延迟，3 次中位数）

| 分位 | 3 次中位数（µs） |
|---|---|
| p50 | 3.1 |
| p99 | 8.6 |
| p999 | 18.3 |
| max | 59.5 |

**实验二 · 噪声注入三组对照**（3 次中位数）

| 组别 | p50（µs） | p99（µs） | max（µs） |
|---|---|---|---|
| none 无干扰 | 3.1 | 7.0 | 46.0 |
| sigalrm 每 1 ms 信号 | 3.1 | 7.2 | 40.6 |
| busy 忙等噪声线程 | 3.1 | 7.5 | 29.6 |

比值（相对 none；**如实列出 3 次原始值，含 ratio < 1 的反直觉结果**）：

| 比值指标 | r1 | r2 | r3 | 3 次中位数 |
|---|---|---|---|---|
| `sigalrm_p99_ratio` | 0.776 | 1.030 | 1.012 | **1.012** |
| `sigalrm_max_ratio` | 0.860 | 0.871 | 1.315 | **0.871（< 1）** |
| `busy_p50_ratio` | 1.027 | 1.014 | 0.987 | **1.014** |
| `busy_p99_ratio` | 0.772 | 1.191 | 1.091 | **1.091** |
| `sigalrm_count`（投递次数，times） | 888 | 905 | 903 | **903** |

> ⚠️ **反直觉结果如实保留**：3 次中位数 `sigalrm_max_ratio = 0.871 < 1`；r1 的 `sigalrm_p99_ratio = 0.776`、`busy_p99_ratio = 0.772`，r3 的 `busy_p50_ratio = 0.987` 也都 **< 1**，即出现「加噪声反而 p99 / max 更低」。**绝非「中断使 p99 升高」**：本机 macOS 无硬绑核、P/E 核与系统调度噪声主导，`SIGALRM` 信号 ≠ 硬中断、只是用户态异步抢占代理，忙等线程也只是抢占代理，噪声有时反而改变了调度相位（scheduling phase）使尾延迟更低。这些比值只反映本机调度噪声，不代表真实 IRQ 路由，绝不可外推到生产机。

**实验三 · 批处理 / budget 概念**（ns/条 与「逻辑产生 → 被处理」排队延迟 p99，3 次中位数）

| 配置 | ns/条（ns） | 排队 p99（µs） |
|---|---|---|
| 逐条 `recv`（per_msg） | 1265.8 | 1.6 |
| 一次 `recv` 一批聚合缓冲（batch_good） | 54.3 | 3.0 |
| **过度自旋攒批（batch_spin，负收益配置）** | 133.9 | 8.2 |

| 比值指标 | 3 次中位数 |
|---|---|
| `batch_good_vs_per_msg_ns` | 0.043 x |
| `batch_spin_vs_good_ns` | 2.440 x |

**实验四 · 平台能力探测 + Linux 占位**（3 次中位数）

| 探测项 | 3 次中位数 |
|---|---|
| `hw_ncpu` | 12 cores |
| `voluntary_ctxt_switches`（自愿上下文切换，voluntary context switch） | 78 times |
| `involuntary_ctxt_switches`（非自愿上下文切换，involuntary context switch） | 962901 times |

平台注记（`/proc/interrupts`、`/proc/net/softnet_stat`、`smp_affinity_list`、`irqbalance`、`ethtool -C`、`recvmmsg`、NAPI budget、`epoll`、硬绑核、`perf`/PMU、`SO_BUSY_POLL` 均「本机 macOS 不可用、未验证」）**3 次一致**；Linux 分支读 `/proc/interrupts` 与 `/proc/net/softnet_stat` 在本机**未编译、未验证**。

**非数值项一致性（3 次）**：实验一 `[一致 PASS]`、实验二 `none/sigalrm/busy=PASS`、实验三 `per_msg/batch_good/batch_spin=PASS` **3 次一致**；checksum 期望（实验一 / 二 `12539635413731496208`、实验三 `13978057103640375424`）与各组消息计数 `20000/20000/20000` **3 次一致**；无 `FAIL`。

**实测数据怎么读（基于 3 次中位数）**：

- **阻塞收包基线**：p50 ≈ 3.1 µs 是「进内核 socket 缓冲 + 唤醒」的常态成本，p99 / p999 / max 逐级抬高；`baseline_max` 三次原始值为 35.6 / 140.5 / 59.5 µs，波动很大，正是 macOS 调度抖动的体现。
- **噪声代理的局限与反直觉**：三组 p50 几乎相同（3.1 µs），p99 / max 的差异方向与幅度在 3 次运行间并不稳定，多个 ratio < 1（见上表）。这只能说明「用户态异步抢占代理被本机调度噪声淹没、甚至改变调度相位」，**不能**得出「中断使 p99 升高」或「信号代理能复现 IRQ 抖动」的结论——信号 ≠ 硬中断。
- **批量摊薄 vs 排队延迟（双向效果）**：`batch_good` 把 ns/条 从 1265.8 ns 压到 54.3 ns（`batch_good_vs_per_msg_ns = 0.043 x`，固定开销被大幅摊薄），但排队 p99 从 1.6 µs 升到 3.0 µs——批量不是白拿，与 §4.3 的 NAPI budget 权衡一致。
- **为什么 `batch_spin` 是负收益**：`batch_spin`（过度自旋凑批）ns/条 反升到 133.9 ns（`batch_spin_vs_good_ns = 2.440 x`，约为 `batch_good` 的 2.4 倍），排队 p99 升到 8.2 µs——「看起来合理的攒批」把吞吐优势换成了更差的尾延迟，是本知识点刻意保留的负收益配置。
- **绝不可外推**：以上全部是本机 macOS 的 `socketpair` + 用户态 `SIGALRM` / 忙等代理 + 聚合缓冲的数字，**不是真实网卡 IRQ / NAPI / 软中断 / `ksoftirqd` 的数字**；正文（§4）中 Linux 中断 / 软中断的微秒级量级是文献 / 经验值，非本机实测。真实 IRQ 亲和性、NAPI、`/proc/irq` 的效果需在 Linux + 物理网卡环境验证（见 §7 待查证行）。

**方差控制与平台局限（实测口径）**：程序内 5 次中位数 + 整体 3 次中位数（3 个数排序取中间）；三次间 `baseline_max` 35.6 / 140.5 / 59.5 µs、`sigalrm_max_ratio` 0.860 / 0.871 / 1.315 波动明显，说明 macOS 无硬绑核、P/E 核与频率 / 调度噪声大，方差主要来自系统而非被测机制；`ratio` 可能 < 1 正是这种主导地位的体现，如实保留、不修正为 > 1；实验二信号 / 忙等均为用户态代理而非真实 IRQ；Linux 分支 `/proc/interrupts`、`/proc/net/softnet_stat` 本机未验证；固定迭代 + `poll` 超时 + 15 s 全局兜底保证不死等。**结论是相对关系与测量方法，不是可外推到生产网卡的绝对数字。**

> ⚠️ Agent 质量门（AGENT.md §4）：example 已真实编译运行通过（编译 0 警告）；本文件状态 `expanded` 依据「编译 0 警告 + 一次 smoke test 通过 + 正式基准 3 次中位数已回填」。

## 6. 高频面试问答

| 问题 | 30 秒速答 |
|---|---|
| 硬中断和软中断区别？ | 硬中断由外设 / 中断控制器异步触发、关中断、极短；软中断是内核在硬中断返回后（或 `ksoftirqd`）延后执行的下半部，开中断、可批量、不能睡眠 |
| 为什么需要下半部？ | 上半部关中断，耗时长会丢失其它中断、拉高最坏延迟；把协议栈 / 收包等耗时可延迟的活儿挪到下半部，缩短关中断窗口 |
| softirq / tasklet / workqueue 区别？ | softirq 软中断上下文、静态注册、同类多核并发、不能睡眠；tasklet 基于 softirq、同 tasklet 串行、不能睡眠；workqueue 是进程上下文内核线程、能睡眠、延迟最不可控 |
| `ksoftirqd` 何时接管？ | 一轮 softirq 没处理完 / 超 `netdev_budget(_usecs)` / 来得太频繁时为避免饿死用户态，唤醒每 CPU 的 `ksoftirqd` 在进程上下文继续；收包退化为被调度排队，尾延迟升高 |
| NAPI 怎么从中断转轮询？ | 首包触发 IRQ → 关「该设备」中断 → `napi_schedule` 挂 `NET_RX_SOFTIRQ` → `net_rx_action` 调 `poll` 在 budget 内批量收 → ring 空再开中断；高负载省中断 CPU，代价是批内排队 |
| 中断合并对 p50 / p99 作用为何相反？ | `rx-usecs` / `rx-frames` 用延迟换中断数：合并窗口直接抬高每包 p50；高负载却因中断数骤降、软中断排队减少而改善 p99 |
| RSS / RPS / RFS 各解决什么？ | RSS 网卡多队列按流哈希分流到不同 IRQ / 核；RPS 软件把软中断二次分发到多核；RFS 把软中断放到消费线程所在核，减少跨核缓存失效 |
| IRQ 亲和性怎么配、`irqbalance` 该不该关？ | `smp_affinity_list` 摘除关键核、关 `irqbalance` 对该 IRQ 干预、RSS 队列绑 RX 核、`isolcpus`+`nohz_full`+`rcu_nocbs` 隔离；低延迟要关，但吞吐型 / 包率低 / 核少 / 运维不足时不该一刀切 |
| 中断打在关键核会怎样、怎么观测？ | 硬中断 + 软中断打断线程、损失数 µs ~ 几十 µs 且缓存 / TLB 污染，是 p99 来源；`/proc/interrupts`、`/proc/net/softnet_stat`（`dropped` / `time_squeeze`）、`mpstat -I`、`perf` / `bpftrace`、`cyclictest` |
| NAPI 是内核旁路吗？ | 不是。NAPI 仍在内核协议栈内，只把「每包中断」改成「中断 + 轮询」；旁路是 DPDK / Onload / AF_XDP 把数据面搬到用户态 |

## 7. 深度追问记录（落盘区）

学习过程中的自查 / 核对问题，按行追加；结论影响主文时同步改正文并注明。

| 日期 | 问题 | 结论摘要 | 联动更新 |
|---|---|---|---|
| 2026-11-13 | 为什么 softirq / tasklet 不能睡眠，workqueue 能？ | softirq / tasklet 运行在中断返回后的软中断上下文，不关联 `task_struct`、不受调度器管辖，一旦睡眠无上下文可恢复且易死锁；workqueue 由内核线程（进程上下文）执行，可被调度 / 阻塞 | 是（§4.2 对比表） |
| 2026-11-13 | `netdev_budget` 耗尽为何会「收包被延迟到下一个软中断窗口」？ | `net_rx_action` 一次最多处理 `netdev_budget` 个包 / `netdev_budget_usecs` 微秒，超预算就重新 raise `NET_RX_SOFTIRQ` 或交给 `ksoftirqd`，剩余包留到下轮，吞吐与延迟在此权衡 | 是（§4.2、§4.3） |
| 2026-11-13 | NAPI 高负载为何比纯中断省 CPU，却引入排队延迟？ | 纯中断每包一次 IRQ 形成中断风暴，CPU 耗在进出中断；NAPI 关中断后一次 `poll` 批量收多包摊薄固定开销，但首包要等整批 + budget 窗口，p50 / 尾延迟上升 | 是（§4.3、§5 实验三映射） |
| 2026-11-13 | 关掉 `irqbalance` 是不是就隔离了关键核？ | 不是。还需手动设 `smp_affinity_list`、处理 RPS / RFS 二次分发、`isolcpus` / `nohz_full` / `rcu_nocbs` 隔离本地 tick / RCU、调合并与 RSS 队列绑定，否则软中断仍可能落到关键核 | 是（§4.4、§4.6） |
| 2026-11-13 | 本机 macOS 能否验证真实 IRQ 打在关键核造成的几十 µs 损失与缓存污染？ | 不能。无 `/proc/irq`、`irqbalance`、硬绑核、物理网卡 IRQ 路由；example 只能用 `SIGALRM` / 忙等线程做用户态代理，无法复现真实硬中断 → **待查证（缺 Linux + 物理网卡 + `/proc/irq` 环境）** | 否（§4.7、§5 平台局限、followups.md） |
| 2026-11-13 | 正式基准里实验二为何出现「加噪声反而 p99 更低」（ratio < 1）？ | 3 次中位数 `sigalrm_max_ratio=0.871`、r1 的 `sigalrm_p99_ratio=0.776` / `busy_p99_ratio=0.772`、r3 的 `busy_p50_ratio=0.987` 均 < 1；因 macOS 无硬绑核、P/E 核与调度噪声主导，`SIGALRM` / 忙等只是用户态异步抢占代理，噪声有时反而改变调度相位使尾延迟更低，绝非「中断使 p99 升高」，不可外推到真实 IRQ | 是（§5 本机实测·实验二） |

## 8. 参考

**仓库内已核实（调研 / 互链，核实日期 2026-11-13）**

- [research/03 技术栈考点地图](../../../research/03-tech-stack-map.md)（JD「epoll / 进程调度 / 网络原理」；仓库内已读）
- [research/02 核心系统岗 JD 分析](../../../research/02-jd-core-system.md)（「低延迟环境下稳定运行」；仓库内已读）
- [os 模块索引](../README.md)（本知识点为 P1「低延迟网络前置；内核旁路之前必懂」；仓库内已读）
- [上下文切换、调度与 CPU 亲和性](../context-switch-affinity/README.md)（绑核 / `isolcpus` 配方，已展开）
- [内核旁路与网卡调优](../../low-latency/kernel-bypass/README.md)（§4.1 完整收包路径、§4.4 RSS / IRQ 亲和性 / busy-poll，已展开）
- [延迟测量：计时、直方图与尾延迟](../../low-latency/latency-measurement/README.md)、[缓存层次与 MESI](../../arch/cache-hierarchy-mesi/README.md)（分位数口径 / 缓存污染机制，已展开）
- [网络模块](../../network/README.md)（协议栈 / UDP / 组播，**规划中**）

**外部文档（复用仓库内已核实 / 已引用链接，未引入新 URL）**

- man7.org：`sched_setaffinity(2)` / `pthread_setaffinity_np(3)`，复用 [context-switch-affinity §8](../context-switch-affinity/README.md) 已核实条目（仓库内已核实，核实日期见该页 §8）。
- KernelNewbies：Linux 6.6 / 6.12 条目，复用 [context-switch-affinity §8](../context-switch-affinity/README.md) 已核实条目（仓库内已核实，核实日期见该页 §8）。
- docs.kernel.org `networking/scaling.rst`（RSS / RPS / RFS / IRQ 亲和性）：复用 [kernel-bypass §8](../../low-latency/kernel-bypass/README.md) 所列同名条目，标 **[未核实]** —— 未联网复核具体页面 URL 与内核版本，仅按通用文档名列出，不作为本机实测依据。
- 本文未引入任何新的外部 URL；未联网复核的文档一律标 `[未核实]` 并注明，禁止虚构公司名、面经题目与来源。

**关联真题**：`interview/` 待拆解，不虚构具体公司 / 题目（[interview 索引](../../../interview/README.md)）。
