# 内核抢占、PREEMPT_RT 与抖动源：C-state / 频率（Kernel Preemption, PREEMPT_RT & Jitter Sources）

> 模块: os ｜ 状态: expanded ｜ 深度: L2 ｜ 创建: 2026-11-13 ｜ 更新: 2026-11-13
> 依据: [research/03 技术栈考点地图](../../../research/03-tech-stack-map.md) P2「硬件预取、频率与 C-state」、JD 明确点名「进程调度」；[os 模块](../README.md) P1 规划「Linux 实时性主线；尾延迟」；[research/02 核心系统岗 JD 分析](../../../research/02-jd-core-system.md)「优化交易系统的性能，确保低延迟环境下的稳定运行」。

## 1. 一句话定位

内核抢占（kernel preemption）模型决定「一个被唤醒的高优先级任务，多久才能真正拿到 CPU」；但真实尾延迟（tail latency）的大头往往**不在调度器里**，而在内核不可抢占的临界区（critical section）、定时器 tick（timer tick）、中断（interrupt）、电源管理（power management）的 C-state 唤醒，以及动态电压频率调整（DVFS, Dynamic Voltage and Frequency Scaling）引起的频率变化。PREEMPT_RT 把前两类（不可抢占临界区、中断）变成可抢占，显著改善最坏情况延迟，却**换不来确定性的硬件唤醒与频率**——这正是「上了 RT 内核、关了 C-state 仍会抖」的根因。调度器怎么选任务、RT throttling 与 `nanosleep(1ms)` 的单次 overshoot 已在 [上下文切换与亲和性](../context-switch-affinity/README.md) 讲过，本文不重复其实验，聚焦**抢占模型本身 + 抖动源按层分类 + 定量抖动测量**。

## 2. 为什么面试官爱问

- **区分度**：一句「关了 C-state、上了 PREEMPT_RT，为什么 p99.9 还有尖刺？」就能筛掉只会背 `SCHED_FIFO` 名词的人。能答出「抖动源按层分，调度器只是其中一层；PREEMPT_RT 管不到硬件唤醒、SMI、频率与 SMT 争抢」的人，通常真的调过生产低延迟系统。
- **岗位联系**：行情触发 → 策略 → 下单的关键路径上，一次几十微秒的意外停顿就足以让报价失效；核心系统岗 JD 明确要求「低延迟环境下的稳定运行」（[research/02](../../../research/02-jd-core-system.md)），量化私募的核心系统轮会一路追问「怎么隔离、怎么测、怎么验收」。
- **经典追问链**：用户态抢占和内核态抢占区别 → 为什么 `spinlock` 临界区会卡住 RT 任务 → PREEMPT_RT 改了什么 → 为什么关了 C-state 还抖 → `cyclictest` 测的到底是什么 → 为什么低延迟交易更常用「隔离核 + busy-poll」而不是全 RT 内核。

## 3. 前置知识

- [上下文切换、调度与 CPU 亲和性](../context-switch-affinity/README.md)（已展开）：EEVDF、RT throttling、PREEMPT_RT 6.12 合入主线、`nanosleep(1ms)` overshoot 均在彼处；**本文把调度器细节与那组实验留给前者**，只做互链与对照。
- [中断、软中断与 IRQ 亲和性](../interrupt-irq-affinity/README.md)（本批同时展开，按已存在处理）：硬中断 / 软中断（softirq）/ NAPI 如何打断关键核。
- [延迟测量：计时、直方图与尾延迟](../../low-latency/latency-measurement/README.md)（已展开）：分位数、尾延迟、协调遗漏（coordinated omission）。
- [计时与计数器](../../arch/timing-counters/README.md)（已展开）：时钟源、分辨率与开销。
- [内核旁路与网卡调优](../../low-latency/kernel-bypass/README.md)（已展开）：把「睡眠 → 唤醒 → 调度」移出每条收包的关键路径。
- [虚拟内存与 TLB](../virtual-memory-tlb/README.md)（已展开）：缺页、TLB miss、大页与 `mlock`。

> 本文可独立阅读：涉及的调度、中断、测量概念会在正文就地解释；深入机制再跳转对应知识点。

## 4. 核心讲解

### 4.1 抢占模型四档：高优先级任务到底要等多久

Linux 的抢占能力由编译期配置决定，四档从「几乎不抢占」到「几乎处处可抢占」：

| 配置 | 用户态抢占 | 内核态抢占 | 典型用途 |
|---|---|---|---|
| `CONFIG_PREEMPT_NONE` | 可以（系统调用返回用户态时） | **不可抢占**，只能等内核代码主动返回或显式调度 | 吞吐优先的服务器 / 批处理 |
| `CONFIG_PREEMPT_VOLUNTARY` | 可以 | 仅在内核里显式插入的抢占点（preemption point，`might_resched()` / `cond_resched()`）可抢占 | 桌面响应性折中 |
| `CONFIG_PREEMPT`（常被称 preemptible kernel） | 可以 | 大多数内核代码可被抢占，但临界区、中断上下文、调度器自身仍不可抢占 | 通用低延迟 / 桌面 |
| `CONFIG_PREEMPT_RT`（`PREEMPT_RT`） | 可以 | 把 `spinlock` 换成可睡眠锁、中断线程化，**把不可抢占区间压到最小** | 实时 / 最坏延迟敏感 |

**三类不可抢占区间**（即使 `CONFIG_PREEMPT` 也仍然存在）：

1. **中断上下文（interrupt context）**：硬中断、软中断、tasklet 里不能睡眠、不能被调度器换出；
2. **自旋锁临界区（spinlock critical section）**：持锁期间 `preempt_disable()`，必须等 `spin_unlock` 才能抢占；
3. **调度器自身与 `preempt_disable()` / 关中断区间**：`schedule()`、RCU 读侧临界区等。

延迟链用一张 ASCII 图说清「唤醒 ≠ 立即运行」：

```text
  低优先级任务 L 正在内核态持 spinlock 执行系统调用
  ┌──────────────────────────────────────────────────────────────┐
  │ L:  syscall → spin_lock(&lock) → [不可抢占临界区] → spin_unlock │
  └─────────────────┬────────────────────────────────────────────┘
                    │ 期间 H 被唤醒（网卡中断 / 定时器到期）
  t0  高优先级任务 H 就绪（wake_up，进入运行队列 rq）
      │  ① 唤醒到被调度器看见：IPI / 唤醒抢占检查
      ▼
  t1  调度器想选 H，但当前 CPU 在内核临界区里，抢占被禁止
      │  ② 内核不可抢占区间：spinlock / 中断上下文 / 调度器自身
      ▼
  t2  L 退出临界区（spin_unlock / 中断返回），preempt_count 归零
      │  ③ 抢占点检查 → 真正发生 context_switch
      ▼
  t3  H 拿到 CPU 开始运行   ←  cyclictest 测的「目标时刻 vs 实际时刻差」≈ t3 - t0

  抖动 = ② 的长度（内核临界区 / 中断） + ① 的唤醒延迟 + ③ 的切换与缓存冷启动
        + 期间插入的 tick / SMI / C-state 唤醒 / 频率变化
```

> 关键点：`t3 - t0` 里，**调度器直接成本（③ 的 `switch_to`）常常不是大头**，② 的「不可抢占临界区 + 中断」和排队才是 p99 的来源；而 C-state 唤醒、DVFS、SMI 又会在 ② 之外独立叠加。这与 [上下文切换 §4.1](../context-switch-affinity/README.md) 的「间接成本 + 排队成本更贵」结论一致。

### 4.2 PREEMPT_RT 改了四件事（以及它没改什么）

`PREEMPT_RT` 的目标是把「不可抢占区间」压到最小，让最坏情况延迟（worst-case latency）可预测。四件核心改动：

| 改动 | 机制 | 解决了什么 |
|---|---|---|
| `spinlock` → `rt_mutex` | 把大多数自旋锁换成**可睡眠的实时互斥锁（rt_mutex）**，持锁者可以被抢占、可以让出 CPU | 消除「高优先级任务在 `spinlock` 上干等持锁低优先级任务」的长临界区 |
| 优先级继承（priority inheritance, PI） | 高优先级任务等待锁时，临时把持锁者优先级提升 | 解决**优先级反转（priority inversion）**：中等优先级任务不再能无限期饿死高优先级任务 |
| 中断线程化（threaded IRQ） | 把硬中断主体挪到可调度、有优先级的中断线程，硬中断只剩极短的唤醒动作 | 中断不再是不可抢占的黑洞；可给关键 IRQ 更高优先级、把网卡 IRQ 绑到非关键核 |
| 本地锁与 `raw_spinlock_t` 保留 | 调度器、中断屏蔽、真正不能睡眠的极短临界区仍用**原始自旋锁（raw_spinlock_t）**与 `local_lock_t` | 保证内核自洽：不是所有锁都能睡眠，抢占点仍有理论下限 |

**主线状态**：PREEMPT_RT 已在 **Linux 6.12 合入主线**（[KernelNewbies: Linux 6.12](https://kernelnewbies.org/Linux_6.12)，仓库内已核实），不再是必须单独打补丁的树外分支；[KernelNewbies: Linux 6.6](https://kernelnewbies.org/Linux_6.6) 记录了同期 EEVDF 取代 CFS。

**代价（必须会答）**：
- **吞吐下降**：可睡眠锁、PI、中断线程化都增加调度与锁开销，高吞吐 / 高 IOPS 场景可能明显劣化；
- **驱动与生态复杂**：依赖「中断上下文不能睡眠」假设的旧驱动、部分 `raw_spinlock` 用法需适配，专有驱动未必跟得上；
- **不是所有 workload 受益**：CPU 密集、延迟预算宽松、以吞吐为目标的服务，上了 RT 内核常常只有损耗没有收益。

> **与 [上下文切换 §4.3](../context-switch-affinity/README.md) 的 RT throttling 是两件事**，面试高频混淆点：
> - **PREEMPT_RT** 改的是「**内核代码本身能否被抢占**」，作用于临界区 / 中断，是内核可抢占性；
> - **RT throttling**（`sched_rt_runtime_us` / `sched_rt_period_us`，见[内核文档](https://docs.kernel.org/scheduler/sched-rt-group.html)）是「**RT 调度类最多占多少 CPU 带宽**」的配额治理，防止死循环的 RT 任务饿死普通任务（[NO_HZ 文档](https://docs.kernel.org/timers/no_hz.html) 说明 tick 与抖动的关系）。
> 一个管内核临界区、一个管 RT 任务配额，互不替代：装了 PREEMPT_RT 内核，RT throttling 默认仍在，一个死循环 `SCHED_FIFO` 线程照样会周期性被限流。

### 4.3 抖动源分类表：按层定位，而不是笼统说「系统抖」

排查抖动的第一原则是**按层定位**：先看应用 / 运行时，再看内核不可抢占区间，最后才看硬件电源与拓扑。下表量级均为**文献 / 经验值，非本机实测**，仅用于建立数量级直觉，绝对数字必须在目标生产机上用 `cyclictest` 等工具复测。

| 层 | 抖动源（英文） | 机制 | 典型量级（文献 / 经验值，非本机实测） |
|---|---|---|---|
| 调度 / 排队 | 运行队列排队、唤醒抢占（scheduler / runqueue） | 被唤醒后不一定立刻上 CPU，要等当前任务让出；优先级、EEVDF 选任务、跨核唤醒 IPI | 数 µs ~ 数百 µs，负载高时到 ms |
| 内核不可抢占临界区 | `spinlock`、RCU 读侧、`preempt_disable()`（non-preemptible section） | 高优先级任务必须等临界区退出，§4.1 的 ② 段 | 数 µs ~ 数十 µs；`PREEMPT_NONE` 下极端可到 ms |
| 中断与软中断 | 硬 IRQ、softirq / `ksoftirqd`、NAPI（interrupt / softirq） | 中断上下文不可抢占；软中断堆积把关键核占住 | 数 µs ~ 数十 µs，堆积时到 ms |
| 定时器 tick | 周期调度 tick、`nohz_full`（timer tick / tickless） | 每个 tick 产生一次打断与调度器记账；`nohz_full` 在隔离核上关掉周期 tick | 单次数 µs；`HZ=1000` 时每 1 ms 一次 |
| 内存 | 缺页、TLB shootdown（page fault / TLB shootdown） | minor fault 走内核、major fault 读盘；跨核 TLB 失效要发 IPI 等所有核应答 | minor 亚 µs ~ 数 µs；major 到 ms；shootdown 数 µs ~ 数十 µs |
| 电源 / 硬件唤醒 | C-state 退出延迟（C-state / CPU idle state） | 核心从浅 / 深睡眠被唤醒，要恢复时钟、供电、缓存；越深越慢 | C1 数百 ns ~ 数 µs；C3 / C6 几十 µs ~ 上百 µs |
| 频率 | DVFS / P-state 切换、睿频、热降频（DVFS / P-state / turbo / thermal throttling） | 频率变化让同一段指令耗时变化；切换本身有稳定化延迟 | 切换数十 µs ~ 数百 µs；降频期间持续偏高 |
| 拓扑 | SMT 兄弟核争抢（SMT / hyper-thread contention） | 两个逻辑核共享执行单元、L1/L2，邻居满载时「独占核」并不独占 | 可把 p99 放大数倍（相对） |
| 拓扑 | NUMA 远程访问（NUMA remote access） | 内存不在本地节点，跨 socket 访问 + 额外延迟 | 每次访问多几十 ns ~ 百 ns，尾延迟被放大 |
| 拓扑 / 平台 | P/E 核迁移、macOS 特有噪声（heterogeneous core migration） | 线程在性能核 / 能效核间迁移，频率与缓存能力突变；macOS 无硬绑核 | 数 µs ~ 数十 µs，且方向不稳定 |
| 运行时 | GC / 后台进程 / 日志（GC / background task） | STW 停顿、后台任务抢占、日志 `fsync` 制造尾刺 | ms 级（GC STW），后台任务视负载 |
| 固件 | SMI / 微码（System Management Interrupt） | 固件接管 CPU，OS 完全看不见、无法屏蔽 | 数 µs ~ 数百 µs，最难排查 |

> 一句话：**PREEMPT_RT 只覆盖前两层的一部分**，中断 / tick / 内存 / 电源 / 频率 / 拓扑 / SMI 全在它管辖范围之外。这就是为什么「关了 C-state 还抖」——DVFS、SMT、NUMA、SMI、GC、后台进程仍各自独立贡献尾延迟。关联 [中断与 IRQ 亲和性](../interrupt-irq-affinity/README.md)、[文件 IO 与 page cache](../file-io-page-cache/README.md)（同批展开，此处不引用其数字）。

### 4.4 电源与频率：C-state / P-state 为何是尾延迟主角

CPU 空闲时会逐级进入更深的休眠状态（C-state），频率也会按负载下调（P-state / DVFS）。二者都以「省电」为目标，与「确定性延迟」直接冲突。

**C-state 的典型退出延迟**（文献 / 经验值，**非本机实测**）：

| 状态 | 含义 | 退出延迟（文献 / 经验值，非本机实测） |
|---|---|---|
| C0 | 运行态 | 0 |
| C1 / C1E | 仅停时钟，缓存保留 | 数百 ns ~ 数 µs |
| C3 | 停核心时钟，缓存可能失效 | 数十 µs |
| C6 / C7 | 核心断电、缓存刷出、需恢复供电与 PLL | 几十 µs ~ 上百 µs |

**常用工程手段**（均为 Linux 生产专属，本机 macOS 不可用、未验证）：

| 手段 | 作用 | 代价 |
|---|---|---|
| `idle=poll` | 空闲时也空转，不进任何 C-state | 唤醒延迟最低，但空闲也满载、功耗 / 温度最高 |
| `processor.max_cstate=1` / `intel_idle.max_cstate=1` | 把最深 C-state 限制在 C1 | 仍有一定唤醒延迟，但避免 C6 的几十 µs |
| `cpupower frequency-set -g performance` | 锁最高 P-state，避免频率上下跳 | 功耗上升，散热压力增大 |
| 关闭睿频（turbo / `no_turbo` / BIOS） | 频率不再随温度 / 核数波动，指令耗时可预测 | 牺牲单核峰值频率 |
| 温度墙（thermal throttling） | 硬件自动降频保护 | 软件无法关闭；满载 + 关 C-state 反而更容易触发，抖动更不可控 |

> **本机限制（诚实标注）**：Apple M2 Pro / macOS 26.5.1 **没有** `cpuidle` sysfs、**没有** `cpupower`、**没有**公开的硬件频率计数器、**没有**硬绑核。因此本知识点**无法在本机直接读 C-state 退出延迟或频率变化**，只能在 `example.cpp` 实验三里做「先空闲不同时长，再测一段固定计算耗时」的**间接代理**，并如实声明「不得把结果说成 C-state 退出延迟」。P/E 异构核 + 频率波动会让这个代理趋势不稳定，程序按实测自动选择「观察到变慢」或「无收益 / 无法判定」分支。关于频率与 P/E 核对测量噪声的影响，见 [计时与计数器](../../arch/timing-counters/README.md)。

### 4.5 测量方法：cyclictest 测的到底是什么

`cyclictest`（rt-tests 套件）是实时性验收的事实标准，它的模型极简：

```text
  设定周期 P（如 1 ms）与优先级（如 SCHED_FIFO 99）
  loop:
      t_target += P                       ← 预定目标时刻（绝对时间表）
      clock_nanosleep(TIMER_ABSTIME, t_target)   ← 睡到目标时刻
      t_actual = clock_gettime(...)        ← 实际醒来时刻
      latency = t_actual - t_target        ← 抖动 = overshoot
      记入直方图（histogram）
  输出: p50 / p99 / p999 / max（µs）、直方图、样本数
```

- **它测的是「目标时刻 vs 实际时刻差」**，即从「本该被唤醒」到「真正运行」的端到端延迟，**包含**定时器精度、内核不可抢占临界区、中断、调度、C-state 唤醒、频率变化——是一个综合指标，而不是「调度器快慢」。
- **报告分位数与 max，不看 mean**：尾延迟才是 SLA；`max` 比 `mean` 重要，但单个 `max` 受异常值支配，必须与 p99/p999 一起看（[延迟测量 §4.1](../../low-latency/latency-measurement/README.md)）。**样本量要够**：p999 是千分之一分位，通常要 10⁵~10⁶ 样本才稳定。
- **协调遗漏（coordinated omission）陷阱**：若测量循环里「睡过头就顺延下一个目标」，或用 closed-loop 压测，排队时间会被系统性漏记，p99 被严重低估。正确做法是**按预定绝对时刻表发放**，用「完成时刻 − 预定到达时刻」计算；细节见 [延迟测量 §4.5](../../low-latency/latency-measurement/README.md)。
- **配套工具**：`perf sched` / ftrace（`preemptirqsoff`、`wakeup` tracer）定位内核抢占关闭区间；`oslat` / `hwlatdetect` 区分「OS 抖动」与「硬件 / SMI 抖动」；`/proc/timer_list` 看定时器；`turbostat` 看 C-state 驻留与频率。这些工具名与用途为通用技术文档名称，**[未核实]：未联网复核具体 URL 与版本**，且本机 macOS 均无对应能力。

> 本目录 `example.cpp` 用 `steady_clock` + 绝对时间表复刻了同一口径：`overshoot = 实际到达 - (start + k*1ms)`，输出 p50/p99/p999/max，并额外用 `CLOCK_THREAD_CPUTIME_ID` 量化每种等待方式投入的 CPU 占比——把「周期性唤醒抖动」做成可在 macOS 上跑的定量对照。

### 4.6 工程手段与反向思考：什么时候不该上 PREEMPT_RT

**典型低延迟配方**（Linux 生产专属，本机 macOS 不可用、未验证）：

| 层次 | 手段 | 目的 |
|---|---|---|
| 核隔离 | 启动参数 `isolcpus=... nohz_full=... rcu_nocbs=...` | 把关键核从普通调度器拿走、关周期 tick、把 RCU 回调挪走 |
| 绑核与中断摘除 | `taskset` / `sched_setaffinity`、`/proc/irq/<n>/smp_affinity_list`、关 `irqbalance` | 关键线程钉核；网卡 / 定时器 IRQ 不落到关键核 |
| 内存 | `mlockall(MCL_CURRENT\|MCL_FUTURE)` + 预触页、大页 | 消除热路径缺页与换页（[虚拟内存与 TLB](../virtual-memory-tlb/README.md)） |
| 调度 | `SCHED_FIFO` + **关 RT throttling**（`sched_rt_runtime_us=-1`） | 消除 RT 任务周期性被限流（[上下文切换 §4.3](../context-switch-affinity/README.md)） |
| 等待 | busy-poll / 自旋不睡眠，用户态协议栈（[内核旁路](../../low-latency/kernel-bypass/README.md)） | 把「睡眠 → 唤醒 → 调度」整条路径移出关键路径 |
| 验收 | `cyclictest -m -p 99 -i 1000 -l 100000` + 应用内 p99.9 埋点 | 用最坏延迟与分位数验收，而不是看平均 |

> **关 RT throttling 的风险**：设为 `-1` 后，一个死循环的 `SCHED_FIFO` 线程会独占 CPU、连 SSH / 看门狗都饿死，机器可能失联；必须保留一个更低优先级的应急通道、限制 RT 线程行为，并在灰度机上验证。这是「用可预测性换运维安全性」的取舍，不能当成默认开关。

**什么时候不该上 PREEMPT_RT 或全关 C-state**（反向思考）：

1. **吞吐型服务**（离线回放、落库、Web / RPC）：内核协议栈 + epoll 更划算，PREEMPT_RT 的锁与中断线程化开销反而降吞吐；
2. **功耗 / 散热受限**：关 C-state、锁 `performance`、关睿频会让空闲也满载，温度墙触发后频率更不可控；
3. **没有专核可隔离**：无 `isolcpus` 时，上了 RT 内核但关键线程仍与后台任务共享核，抖动源根本没被摘除，收益远小于复杂度；
4. **延迟预算宽松**：分钟级 / 日频策略，微秒级调优收益远小于数据质量、回测偏差与执行成本（同 [上下文切换 §4.6](../context-switch-affinity/README.md)）；
5. **过度调优的代价**：隔离核闲置浪费吞吐、`nohz_full` / RCU 配置错误引入新抖动、关 C-state 触发热降频、旁路后失去内核可观测性——每一项都是「为了 p99.9 用整套运维体系去换」。先量延迟预算，再决定优化到哪一层。

> 这也解释了面试终问：低延迟交易更常用「**隔离核 + 绑核 + busy-poll + 用户态协议栈**」而不是「全量 PREEMPT_RT 内核」。前者精确地摘掉了关键路径上的调度 / 中断 / 唤醒抖动，代价可控；后者改动整个内核、吞吐与生态代价大，却仍管不到 C-state / DVFS / SMI，性价比往往更低。

### 4.7 量化交易场景映射、常见误区与本机平台限制

| 链路 | 关键路径 | 抖动预算与验收 |
|---|---|---|
| 行情触发 | 网卡 / 旁路收包 → 解析 → 分发到 SPSC 队列 | 收包核独占、IRQ 摘除，p99.9 尾延迟纳管 |
| 策略计算 | 取行情 → 订单簿 / 信号计算 | 绑核、无锁、热路径零分配、缓存友好布局（[内存池](../../low-latency/memory-pool/README.md)、[伪共享](../../low-latency/false-sharing/README.md)） |
| 下单 | 序列化 → 风控 → 发送 | 避免日志 / `fsync` 进热路径、RT 优先级与限流、p99.9 验收 |
| 开盘瞬间 | 行情洪峰 + 定时器集中到期 + 后台任务 | 最坏情况延迟（max / p999）而非平均延迟，是这段的 SLA |

**常见误区清单**：

- 「**RT 内核 = 零抖动**」：错。PREEMPT_RT 只压内核不可抢占区间，C-state、DVFS、SMT、NUMA、SMI、GC 仍各自贡献尾延迟。
- 「**绑核就够**」：错。绑核不隔离（其它任务仍可上该核）、不摘 IRQ、不停 tick、不消缺页；见 [上下文切换 §4.5](../context-switch-affinity/README.md)。
- 「**关掉 C-state 就没抖动**」：错。频率切换、SMT 兄弟核、跨核 TLB shootdown、SMI、后台进程都还在；关 C-state 还可能触发热降频。
- 「**平均延迟低就安全**」：错。一次 10 ms 尖刺能让报价失效，而 mean 既被长尾抬高又看不见长尾（[延迟测量 §4.1](../../low-latency/latency-measurement/README.md)）。

**本机平台限制（诚实标注，绝对值不可外推）**：

- Apple M2 Pro / macOS 26.5.1（Darwin 25.5.0）/ arm64 / Apple clang 17 / **12 核 P/E 异构核，频率波动大** / 16 KB 页 / 128B 缓存行。
- **没有** `/proc/sys/kernel/sched_rt_*`、**没有** `SCHED_FIFO` 可用语义（macOS 实时策略是 `thread_policy_set` 的 `THREAD_TIME_CONSTRAINT_POLICY`，**仅为提示**）、**没有** `cyclictest`、`cpuidle` / `cpupower` sysfs、**没有**硬绑核、**没有** `perf` / PMU、**没有** `isolcpus` / `nohz_full`。
- 因此本知识点在本机只能做「跨平台可跑的定量对照」：用绝对时间表 + 三种等待方式量化「睡眠 / 唤醒 / 调度」路径的代价，用干扰注入量化抖动方向，用「空闲后冷启动」做电源 / 频率的**间接代理**。
- 所有 Linux / Intel 生产环境的量级与结论**均为正文里的文献 / 经验值，非本机实测**；`example.cpp` 中 Linux-only 特性用 `#if defined(__linux__)` 占位，**本机 macOS 未编译、未验证**，运行时明确打印「不可用、未验证」。
- **抖动绝对值不可外推到 Linux 生产机**：P/E 核迁移、无硬绑核、频率波动与 macOS 调度噪声会显著放大方差；本目录结论是「相对关系、分类方法与测量口径」，不是可移植的绝对延迟数字。

## 5. Example 说明

```bash
g++ -std=c++20 -O2 -Wall -o /tmp/os_rt example.cpp && /tmp/os_rt
# 产物输出到 /tmp，避免在仓库目录留下编译产物；Linux 上 std::thread 建议另加 -pthread
```

**本机环境**：Apple M2 Pro / macOS 26.5.1（Darwin 25.5.0）/ arm64 / Apple clang 17 / 12 核（P/E 异构核、频率波动大）/ 16 KB 页 / 128B 缓存行。编译 **0 警告**，正式基准串行 3 次运行全部退出码 0（实测见下方「本机实测」）。所有实验统一 `warmup + 程序内 5 轮取中位数`，固定迭代、不死等、全局 18 秒超时兜底，单次完整运行控制在 20 秒内；关键结果每行形如 `EXP1 <key> <value> us`，结尾 `SUMMARY` 区再原样打印一次。

**统一口径**：所有周期实验用同一条**绝对时间表** `target_k = start + k*1ms`，`overshoot = 实际到达时刻 - target_k`（µs），输出 p50/p99/p999/max；用 `CLOCK_THREAD_CPUTIME_ID` 测线程 CPU 时间 / wall，得到该等待方式投入的 CPU 占比。为同时满足「N=2000」「5 轮取中位数」「总时长 ≤ 20s」，实验一每个配置拆成 **5 轮 × 每轮 400 样本 = 累计 2000 样本**，报告 5 轮分位数的中位数（每轮 N=400 时 p999 尾部样本偏少，仅作相对比较）。

**四个实验设计与观察点**：

1. **实验一 · 周期性唤醒抖动基线**：1 ms 周期，对比 (a) `nanosleep(1ms)`（按剩余时间追绝对表）、(b) `std::this_thread::sleep_until` 绝对时刻、(c) 自旋等到目标时刻（busy-wait，`steady_clock::now()` 轮询）。分别输出 overshoot 的 p50/p99/p999/max 与 CPU 占比，量化「避免睡眠 → 唤醒 → 调度」这条路径的收益与 100% CPU 代价。单次 `nanosleep(1ms)` overshoot 的机制见 [上下文切换 §5](../context-switch-affinity/README.md)，此处只作三方式对照，不重复其结论。
2. **实验二 · 干扰源注入**：以 busy-wait（抖动最小的最优模式）为基线，叠加 (a) 持续忙等噪声线程、(b) 顺序扫大数组的内存带宽压力、(c) 周期性信号、(d) 一个「善意但负收益」的调优（自旋里周期性 `std::this_thread::yield()`）。逐配置打印 p99/max、相对基线的 delta、5 轮里方向反转的轮数，并**如实打印、解释至少一个方向不稳定或负收益的配置**，不剔除不利结果。
3. **实验三 · 空闲 → 冷启动代理**：先 `nanosleep` 0 / 1 / 10 / 100 ms 四档空闲，再测一段固定计算（256 KiB 数组多轮扫描）的耗时，观察是否随空闲时长变长。**明确声明这只是间接代理**：本机无 `cpuidle` sysfs / 频率计数器，不得把结果说成 C-state 退出延迟；程序按实测趋势自动选择「观察到变慢」或「趋势不稳定 → 无收益 / 无法判定」分支并解释。
4. **实验四 · 平台能力探测 + Linux 占位**：macOS 下打印 `sysctl hw.ncpu`、`hw.optional.arm64`（若可用）、`sysconf(_SC_PAGESIZE)`、`getrusage` 的 `ru_nivcsw`；Linux 分支 `#if defined(__linux__)` 读 `/proc/sys/kernel/sched_rt_runtime_us`、`/sys/devices/system/cpu/cpu0/cpuidle/state*/name|latency`、`scaling_governor`、`CONFIG_PREEMPT` 线索与 `SCHED_FIFO` 设置探测（尝试后**立即恢复**原策略）；macOS 侧明确打印「PREEMPT_RT / cyclictest / cpuidle sysfs / SCHED_FIFO / RT throttling 本机不可用、未验证」。

**量级预期（预期 / 文献量级，非本机实测）**：自旋等待（busy-wait）的 overshoot 预期落在**微秒以下到个位数微秒**，而经「睡眠 → 唤醒 → 调度」的方式预期落在**数十到数百微秒量级**（含定时器合并与调度抖动）；CPU 占比方面，睡眠方式预期为**个位数百分比**，自旋方式预期**接近 100%**。干扰注入中，能真正打断关键路径的干扰（信号中断、自旋里的调度让出）预期推高 p99/max，而核数充足时单个忙等 / 带宽噪声线程可能几乎不改变独占自旋线程的 p99、甚至方向反转。冷启动代理预期随空闲时长变长而**变慢或不显著**，两者都属合理观察。以上全部为**预期 / 文献量级，非本机实测**，仅用于建立读数的方向感。

**怎么读这些数**：

- 看**相对关系**而非绝对值：三方式之间 p99 的数量级差、CPU 占比从「省」到「吃满一核」的转换，才是「用 CPU 换尾延迟」的量化证据。
- 看 **p99/p999/max**，不看均值；delta 为正表示干扰让尾延迟变差，为负或反转轮数 > 0 表示方向不稳定 / 负收益，必须保留并解释。
- 冷启动代理的耗时是「缓存 + 频率 + 核迁移 + 后台噪声」的综合结果，**不能反推 C-state 退出延迟**；趋势不稳定时结论就是「无收益 / 无法判定」。
- `flagged_configs` 与 `unstable_or_negative_config` 两行是本轮如实记录负收益 / 方向反转配置的汇总，对应 §4.3 的「按层定位」思路：先确认干扰是否真的打到关键路径。

### 本机实测

**基准环境与方法**：Apple M2 Pro / macOS 26.5.1（Darwin 25.5.0）/ arm64 / Apple clang 17 / 12 核（**P/E 异构核，频率波动大**）/ 16 KB 页 / 128B 缓存行；**本机无 PREEMPT_RT / `cyclictest` / `cpuidle` sysfs / `SCHED_FIFO` / RT throttling**。`example.cpp` 以 `g++ -std=c++20 -O2 -Wall` 编译 **0 警告**；每个配置 `warmup + 程序内 5 次取中位数（median）`，**整体串行 3 次取中位数**（3 次运行退出码均为 0、`GUARD expired 0`，18 秒全局兜底未触发）。原始输出：`/tmp/os_bench_kernel-preemption-rt_r1.txt`、`_r2.txt`、`_r3.txt`。同一指标在输出中打印两次（实时 + 末尾 `SUMMARY` 汇总），按**最后一次出现**取该次值；数值指标取 3 次中位数（保留 1 位小数并注明单位），状态行列出 3 次各自值。**r3 行数与 r1/r2 不同**：程序按实测动态标注不稳定配置，r3 多打印了 `signal` / `yield_hint` 两行 `[负收益/方向不稳定]` 标注，`flagged_configs` 从 2 变为 4，详见下方状态行对照表。

#### 实验一 · 周期性唤醒抖动基线（3 次中位数）

| 等待方式 | p50 (µs) | p99 (µs) | p999 (µs) | max (µs) | CPU 占比 |
|---|---|---|---|---|---|
| `nanosleep`（睡眠→唤醒→调度） | 210.0 | 2141.1 | 2750.4 | 2819.0 | 0.7 % |
| `sleep_until`（绝对时刻睡眠） | 214.9 | 2953.8 | 4299.0 | 4554.9 | 1.1 % |
| `busy_wait`（自旋到目标时刻） | 0.0 | 0.0 | 0.1 | 0.1 | **99.9 %** |

- 3 次原值举例：`nanosleep` p99 = 4199.8 / 1862.8 / 2141.1 µs（中位 2141.1，r1 明显偏高）；`sleep_until` p99 = 2953.8 / 3039.2 / 2735.8 µs（中位 2953.8）；`busy_wait` p99 三次均为 0.0 µs、CPU 三次均为 99.9 %。
- **如实保留**：`busy_wait` 的 p99 ≈ 0 µs、p999 仅 0.1 µs，但 CPU ≈ 99.9 % —— 这是「用一整颗核换尾延迟」的直接量化，不是免费加速。

#### 实验二 · 干扰源注入（p99 / max / Δp99 为 3 次中位数；反转轮数列 3 次各自值）

| 配置 | p99 (µs) | max (µs) | Δp99 (µs) | reversed_rounds（r1 / r2 / r3） |
|---|---|---|---|---|
| `base`（无干扰，busy-wait 基线） | 0.0 | 0.2 | — | — |
| `noise_busy`（忙等噪声线程） | 0.0 | 0.1 | 0.0 | 2/5, 2/5, 4/5 |
| `membw`（内存带宽压力） | 0.0 | 7.5 | 0.0 | 0/5, 3/5, 0/5 |
| `signal`（周期性信号） | 1.8 | 9.8 | 1.8 | 0/5, 0/5, 1/5 |
| `yield_hint`（自旋里周期性 `yield()`） | 0.7 | 6.8 | 0.7 | 0/5, 0/5, 2/5 |

> ⚠️ **关键异常值如实记录（不剔除、不取好看轮次）**：
> - **`yield_hint` 善意调优负收益**：3 次 p99 = 0.7 / **1025.2** / 0.1 µs，max = 6.8 / **2021.8** / 3.0 µs，Δp99 = 0.7 / **1025.2** / 0.1 µs。r2 出现毫秒级尖刺，正是「自旋里 `yield()` 让出 CPU 后被长时间调度走」的负收益实证；表中位数 0.7 µs 会掩盖它，故单列，绝不写成稳定结论。
> - **`noise_busy` / `membw` 方向反转**：两者 p99 中位数均 0.0 µs、Δp99 均 0.0 µs，但反转轮数 3 次不一致（`noise_busy` 2/5→2/5→4/5，`membw` 0/5→3/5→0/5）；`membw` max 3 次 7.5 / 6.4 / 8.3 µs 说明尖刺只落在 max 而非 p99。单噪声线程在 12 核有空闲时未必打到关键路径，方向会反转。
> - **`signal` 是唯一 3 次都稳定推高 p99 的干扰**：p99 = 1.8 / 0.8 / 2.3 µs、Δp99 = 1.8 / 0.7 / 2.2 µs（均为正），反转轮数 0/5, 0/5, 1/5 基本不反转。

#### 实验三 · 空闲 → 冷启动代理（间接观测）

| 空闲时长 | 固定计算耗时中位数 (µs) | 3 次原值 (µs) |
|---|---|---|
| 0 ms | 191.2 | 203.0 / 191.2 / 179.4 |
| 1 ms | 183.1 | 195.7 / 183.1 / 179.8 |
| 10 ms | 238.5 | 194.8 / 238.5 / 245.5 |
| 100 ms | 551.6 | 862.5 / 551.6 / 525.9 |
| 100 ms 相对 0 ms | **+193.1 %** | +324.9 % / +188.6 % / +193.1 % |

- `cold_trend` 3 次**均为 `OBSERVED_SLOWDOWN`**（一致），未出现 `UNSTABLE_NO_GAIN`；100 ms 档耗时中位 551.6 µs，相对 0 ms 中位 +193.1 %。
- **⚠️ 必须明确的边界**：这**只是「空闲后冷启动」的间接代理**，**不得说成 C-state 退出延迟，也不得说成 DVFS 频率切换延迟**。本机无 `cpuidle` sysfs / 硬件频率计数器，256 KiB 工作集常驻缓存，该耗时是「缓存 + 频率 + P/E 核迁移 + 后台噪声」的综合结果，无法分离各项贡献；即使 3 次都观察到变慢，也不构成任何 C-state / 频率机制的定量结论。

#### 状态行 3 次对照（如不一致如实说明）

| 状态行 | r1 | r2 | r3 | 是否一致 |
|---|---|---|---|---|
| `noise_busy_reversed_rounds` | 2/5 | 2/5 | 4/5 | **不一致** |
| `membw_reversed_rounds` | 0/5 | 3/5 | 0/5 | **不一致** |
| `signal_reversed_rounds` | 0/5 | 0/5 | 1/5 | **不一致** |
| `yield_hint_reversed_rounds` | 0/5 | 0/5 | 2/5 | **不一致** |
| `unstable_or_negative_config` | noise_busy | noise_busy | noise_busy | 一致 |
| `flagged_configs` | 2 | 2 | **4** | **不一致**（r3 因 `signal` / `yield_hint` 出现反转轮次而多标注 2 个配置，输出行数随之增加） |
| `cold_trend` | OBSERVED_SLOWDOWN | OBSERVED_SLOWDOWN | OBSERVED_SLOWDOWN | 一致 |
| `GUARD expired` | 0 | 0 | 0 | 一致 |

#### 实验四 · 平台能力探测与 Linux 占位

| 探测项 | 3 次中位数 / 值 |
|---|---|
| `sysconf(_SC_PAGESIZE)` | 16384 bytes（3 次一致） |
| `sysctl hw.ncpu` | 12（3 次一致） |
| `sysctl hw.optional.arm64` | 1（3 次一致） |
| `getrusage` `ru_nivcsw` | 12372（12712 / 12372 / 11175，进程累计值故 3 次不同，取中位） |
| `getrusage` `ru_nvcsw` | 5（5 / 5 / 7） |
| `platform_note` | `PREEMPT_RT/cyclictest/cpuidle_sysfs/SCHED_FIFO/RT_throttling unavailable_on_macOS_NOT_verified`（3 次一致） |
| `macos_realtime_note` | `THREAD_TIME_CONSTRAINT_POLICY is_hint_only_NOT_verified`（3 次一致，仅为调度提示） |
| Linux 分支 | `#if defined(__linux__)` 条件编译占位（`sched_rt_runtime_us`、cpuidle `state*/name|latency`、`scaling_governor`、`CONFIG_PREEMPT` 线索、`SCHED_FIFO` 设置探测），**本机 macOS 未编译、未验证** |
| `GUARD expired` | 0（3 次一致） |

#### 怎么读这些数（结合本次实测）

- **「睡眠 → 唤醒 → 调度」是抖动的直接来源**：`nanosleep` p50 已 210.0 µs、p99 中位 2141.1 µs，`sleep_until` p99 中位 2953.8 µs，二者 CPU 仅 0.7 % / 1.1 % —— 省 CPU 的代价是毫秒级尾延迟，与 [上下文切换、调度与 CPU 亲和性 §5](../context-switch-affinity/README.md) 的「定时器 + 调度 + 电源管理才是尾延迟主角」结论一致（该文讲单次 `nanosleep(1ms)` overshoot 机制，本文不重复，只做三方式对照）。
- **自旋用 100 % CPU 换 p99**：`busy_wait` p99 0.0 µs、p999 0.1 µs、CPU 99.9 %，把整条「睡眠 → 唤醒 → 调度」路径从关键路径移走；数量级差距不是免费，正是 [内核旁路](../../low-latency/kernel-bypass/README.md)「用 CPU 换尾延迟」的同一取舍。
- **按层定位抖动源需要可复现的注入**：`signal` 3 次稳定推高 p99（Δ 中位 1.8 µs），而 `noise_busy` / `membw` 的 p99 中位数 0.0 µs、反转轮数 3 次在 0/5~4/5 间跳动，说明「单个噪声线程未必打到关键路径、方向会反转」——不能把方向不稳定写成稳定结论，这正是 §4.3「抖动源按层分类」的实验依据。
- **`yield_hint` 善意调优负收益**：本意降低同核争抢，r2 却出现 1025.2 µs 的 p99 尖刺，证明自旋里的调度让出会引入额外调度开销，属于必须记录的反例。
- **冷启动代理的边界**：3 次均 `OBSERVED_SLOWDOWN`，但该数字只是间接代理，**不得说成 C-state 退出延迟或频率切换延迟**，也无法分离缓存 / 频率 / 核迁移 / 后台噪声。
- **本机绝对数字不可外推到 Linux 生产机**：macOS 无硬绑核、P/E 核频率波动大、无 `cpuidle` sysfs / PMU / `cyclictest`；正文 §4.3、§4.4 里 C-state / DVFS 的量级是**文献 / 经验值，非本机实测**，本次实验只验证相对关系与测量口径。

#### 方差控制与平台局限（本次基准）

- **3 次中位数 + 程序内 5 轮反转计数**：每个配置先 warmup，程序内 5 轮取中位数，整体再串行 3 次取中位数；同一指标按输出中最后一次出现取值。状态行（`reversed_rounds`、`flagged_configs`、`cold_trend`、`GUARD`）逐次列出而非取中位数，避免掩盖不一致。
- **本次观察到的方差**：`nanosleep` p99 3 次 4199.8 / 1862.8 / 2141.1 µs（r1 偏高）、`yield_hint` r2 毫秒级尖刺、`flagged_configs` 2/2/4、`reversed_rounds` 3 次不一致，均如实列入表格与状态行对照，不挑好看轮次。
- **平台局限**：P/E 异构核迁移与频率波动放大方差；本机**无硬绑核 / 无 PMU / 无 `cpuidle` sysfs / 无 `cpupower`**，无法分离 C-state、DVFS、SMT、SMI 各自贡献；`#if defined(__linux__)` 分支与 `SCHED_FIFO` / RT throttling 的真实行为**本机未编译、未验证**；`cyclictest` 最坏延迟、PREEMPT_RT 临界区抢占、`nohz_full` 隔离核改善均测不出来、也不外推。


**方差控制与平台局限**：程序内 5 轮取中位数，正式基准再整体跑 3 次取中位数；所有配置共用同一业务计算与校验路径，只改一个变量。macOS **无硬绑核**，P/E 核迁移与频率波动会放大方差，某些对照方向反转属预期现象，须如实记录而非剔除。本机**测不出来**、也不外推的效果：真实 `cyclictest` 最坏延迟、PREEMPT_RT 内核临界区抢占、`nohz_full` 隔离核改善、C-state 各级退出延迟、DVFS 频率切换、`turbostat` / `hwlatdetect` / PMU 观测、`SCHED_FIFO` 与 RT throttling 的真实行为。Linux-only 特性为条件编译占位，**本机未编译、未验证**。

> ⚠️ Agent 质量门（AGENT.md §4）：`example.cpp` 已按上述命令实际编译（0 警告），正式基准串行 3 次运行全部退出码 0，状态方可标为 expanded。

## 6. 高频面试问答

| 问题 | 30 秒速答 |
|---|---|
| 用户态抢占和内核态抢占有什么区别？四档抢占模型怎么分？ | 用户态在系统调用 / 中断返回时总能抢占；内核态取决于四档模型：`PREEMPT_NONE` 完全不可抢占、`PREEMPT_VOLUNTARY` 仅显式抢占点、`PREEMPT` 退出临界区后可抢占、`PREEMPT_RT` 锁可睡眠 + 中断线程化；中断上下文 / spinlock / 调度器自身始终不可抢占 |
| 为什么 spinlock 临界区会卡住 RT 任务？ | 持锁期间 `preempt_disable()`，高优先级任务被唤醒也只能等 `spin_unlock`；临界区越长最坏延迟越大，且 `PREEMPT` 内核对此无解 |
| PREEMPT_RT 改了哪四件事？ | `spinlock`→可睡眠 `rt_mutex`、优先级继承 PI 解决优先级反转、中断线程化、`raw_spinlock_t`/本地锁保留极短不可抢占区；6.12 已合入主线 |
| PREEMPT_RT 和 RT throttling 是一回事吗？ | 不是。前者管「内核代码能否被抢占」，后者管「RT 任务最多占多少 CPU 带宽」；装了 RT 内核，`sched_rt_runtime_us` 默认仍在，死循环 RT 线程照样被周期性限流 |
| 关了 C-state 为什么还抖？ | PREEMPT_RT 与关 C-state 只覆盖内核临界区与深睡眠唤醒；DVFS/P-state 切换、SMT 兄弟核、NUMA 远程访问、TLB shootdown、SMI、GC、后台进程、P/E 核迁移仍独立贡献尾延迟 |
| `cyclictest` 测的是什么？ | 按绝对时间表睡眠后，`实际醒来时刻 − 目标时刻` 的端到端延迟，含定时器、不可抢占临界区、中断、调度、C-state 唤醒与频率变化；看 p99/p999/max 与直方图，不看 mean |
| 测抖动最容易踩什么坑？ | 协调遗漏：睡过头顺延目标 / closed-loop 压测会漏记排队时间，低估 p99；样本量不足时 p999 不稳；应用内埋点要看 max 与分位数、样本量与负载模型 |
| 低延迟交易的完整配方是什么？ | `isolcpus`/`nohz_full`/`rcu_nocbs` 隔离 + 绑核 + IRQ 摘除 + `mlockall` 预触页 + `SCHED_FIFO`（关限流有风险）+ busy-poll 不睡眠 + `cyclictest` 验收 p99.9 |
| 为什么更常用隔离核而不是全 RT 内核？什么时候不该上 RT / 全关 C-state？ | 隔离核精确摘掉关键路径上的调度/中断/唤醒抖动、代价可控；全 RT 内核降吞吐、生态复杂却仍管不到 C-state/DVFS/SMI。吞吐型服务、功耗散热受限、无专核、延迟预算宽松时不该上，过度调优还会带来热降频、隔离核闲置、可观测性丧失 |
| 本机 macOS 能验证这些吗？ | 不能。无 `cpuidle`/`cpupower` sysfs、`SCHED_FIFO` 语义、`cyclictest`、硬绑核、PMU；只能做定量对照与间接代理，绝对值不可外推到 Linux 生产机 |

## 7. 深度追问记录（落盘区）

学习过程中的自查 / 核对问题，按行追加；结论影响主文时同步改正文并注明。

| 日期 | 问题 | 结论摘要 | 联动更新 |
|---|---|---|---|
| 2026-11-13 | 自查：PREEMPT_RT 与 RT throttling 会不会被当成同一件事？ | 不会也不能混。PREEMPT_RT 是内核可抢占性（临界区 / 中断），RT throttling 是 RT 调度类的 CPU 带宽配额；装 RT 内核后 throttling 默认仍在，死循环 FIFO 线程照样被限流 | 是（§4.2、§4.6、§6 问答） |
| 2026-11-13 | 自查：为什么实验二要专门放一个「自旋里周期性 yield」的善意负收益配置？ | 它本意「降低同核争抢」，实际每次让出都引入调度 / 系统调用开销，常使尾延迟反而变差；同时 P/E 核与频率波动会让忙等 / 带宽噪声线程的对照方向反转，程序按 delta 与反转轮数如实打印，不剔除不利结果 | 是（§4.3 按层定位、§5 实验二） |
| 2026-11-13 | 自查：实验三的「空闲后计算变慢」能不能写成 C-state 退出延迟？ | 不能。本机无 `cpuidle` sysfs / 频率计数器，256 KiB 工作集常驻缓存，耗时是缓存 / 频率 / 核迁移 / 后台噪声的综合代理；程序按趋势自动标注「间接代理」或「无收益 / 无法判定」，严禁外推 | 是（§4.4、§4.5、§5 实验三） |
| 2026-11-13 | 自查：本文与 context-switch-affinity 的边界怎么划？ | 前者已讲 EEVDF / RT throttling / PREEMPT_RT 合入主线 / `nanosleep(1ms)` overshoot；本文聚焦抢占模型四档、抖动源按层分类、定量抖动测量（绝对时间表 + 三种等待方式 + CPU 占比 + 干扰注入），互链而不重复其实验 | 是（§1、§3、§4.1、§5 实验一） |
| 2026-11-13 | 待查证：macOS `THREAD_TIME_CONSTRAINT_POLICY` 的实际调度效果、以及本机 `CLOCK_MONOTONIC` 定时器合并对 overshoot 的贡献，能否定量分离？ | 本机无硬实时策略、无 `cyclictest`、无 PMU / `cpuidle` sysfs，无法把「定时器合并 / timer slack」与「调度 / 频率」分开；需在 Linux RT 内核上用 `cyclictest` + ftrace `preemptirqsoff` + `hwlatdetect` 复核 → **待查证**（缺 Linux RT 内核 / cyclictest / cpuidle sysfs / PMU） | 否（记入 followups.md 待查证项） |
| 2026-11-13 | 正式基准回填：3 次实测是否印证了「善意调优负收益 / 冷启动趋势 / 方向不稳定」三处结论？ | 印证且需补强：`yield_hint` 3 次 p99 = 0.7 / 1025.2 / 0.1 µs，r2 毫秒级尖刺是负收益极端实证，中位数会掩盖它故单列；`cold_trend` 3 次均为 `OBSERVED_SLOWDOWN`（一致），但仍只是间接代理，不得说成 C-state 退出延迟或频率切换延迟；`flagged_configs` 3 次 2/2/4、各配置 `reversed_rounds` 3 次不一致（0/5~4/5），方向不稳定如实保留 | 是（§5 本机实测：实验二异常值、状态行对照、实验三边界、方差控制） |

## 8. 参考

**仓库内已核实链接**（复用 [上下文切换 §8](../context-switch-affinity/README.md) 已核实日期 2026-11-03 / 本文复核 2026-11-13）：

- [KernelNewbies: Linux 6.6](https://kernelnewbies.org/Linux_6.6)（EEVDF 取代 CFS，仓库内已核实）
- [KernelNewbies: Linux 6.12](https://kernelnewbies.org/Linux_6.12)（PREEMPT_RT 合入主线、sched_ext，仓库内已核实）
- [内核文档: EEVDF Scheduler](https://docs.kernel.org/scheduler/sched-eevdf.html)（仓库内已核实）
- [内核文档: Real-Time group scheduling](https://docs.kernel.org/scheduler/sched-rt-group.html)（RT throttling 默认 950000/1000000，仓库内已核实）
- [内核文档: NO_HZ](https://docs.kernel.org/timers/no_hz.html)（`nohz_full` 与 tick 抖动，仓库内已核实）
- [man: sched_setaffinity(2)](https://man7.org/linux/man-pages/man2/sched_setaffinity.2.html) / [pthread_setaffinity_np(3)](https://man7.org/linux/man-pages/man3/pthread_setaffinity_np.3.html)（仓库内已核实）
- Ulrich Drepper, [What Every Programmer Should Know About Memory](https://people.freebsd.org/~lstewart/articles/cpumemory.pdf)（缓存 / TLB 成本，仓库内已引用）

**[未核实] 新链接与文档名称**（本轮未联网复核具体 URL 与版本，仅按通用技术文档 / 工具名称列出，不作为本机实测依据）：

- Linux 内核文档 `Documentation/locking/locktypes.rst`（`raw_spinlock_t` / `local_lock` / rt_mutex 语义）、`Documentation/core-api/local_ops.rst`、`kernel-parameters.txt`（`idle=poll` / `processor.max_cstate` / `intel_idle.max_cstate` / `isolcpus` / `nohz_full` / `rcu_nocbs`）；`cpupower frequency-set`、`turbostat`、`/proc/timer_list` —— **[未核实]**
- rt-tests `cyclictest`、`oslat`、`hwlatdetect`；ftrace `preemptirqsoff` / `wakeup` tracer；`perf sched` —— **[未核实]**
- Gil Tene, *How NOT to Measure Latency*（coordinated omission，已在 [延迟测量 §8](../../low-latency/latency-measurement/README.md) 引用）；Brendan Gregg, *Systems Performance*, 2nd ed. —— **[未核实] 本轮未联网复核**
- Apple `thread_policy_set` / `THREAD_TIME_CONSTRAINT_POLICY` 文档（macOS 实时策略仅为提示）—— **[未核实] 本轮未联网复核**

**互链知识点**：[上下文切换、调度与 CPU 亲和性](../context-switch-affinity/README.md)、[中断、软中断与 IRQ 亲和性](../interrupt-irq-affinity/README.md)、[文件 IO 与 page cache](../file-io-page-cache/README.md)、[虚拟内存与 TLB](../virtual-memory-tlb/README.md)、[延迟测量：计时、直方图与尾延迟](../../low-latency/latency-measurement/README.md)、[计时与计数器](../../arch/timing-counters/README.md)、[内核旁路与网卡调优](../../low-latency/kernel-bypass/README.md)、[NUMA 感知](../../low-latency/numa-awareness/README.md)、[内存池](../../low-latency/memory-pool/README.md)、[伪共享](../../low-latency/false-sharing/README.md)、[os 模块索引](../README.md)、[research/03 考点地图](../../../research/03-tech-stack-map.md)、[research/02 核心系统岗 JD](../../../research/02-jd-core-system.md)。

**关联真题**：[interview 索引](../../../interview/README.md)（待拆解，不虚构具体公司 / 面经题目 / 来源）。
