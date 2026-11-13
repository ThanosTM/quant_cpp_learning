# 系统调用路径、用户态/内核态切换与 vDSO（System Call Path & vDSO）

> 模块: os ｜ 状态: expanded ｜ 深度: L2 ｜ 创建: 2026-11-13 ｜ 更新: 2026-11-13
> 依据: [research/03 技术栈考点地图 §4](../../../research/03-tech-stack-map.md)（os P1「系统调用成本与 vDSO」）；[os 模块规划](../README.md)（低延迟主线第 3 站「系统调用与 vDSO」、清单依据「低延迟实战：时钟获取为何快」）；[research/01 量化私募 C++ 开发岗 JD 分析](../../../research/01-jd-quant-cpp.md)（JD 明确要求操作系统基础、低延迟环境下稳定运行）。

## 1. 一句话定位

系统调用（system call）是用户态（user mode）主动陷入内核态（kernel mode）的唯一合法通道，成本不只是那条 `syscall` 陷入指令（trap），还包括寄存器 / 栈切换、Spectre 缓解与 KPTI（Kernel Page Table Isolation，内核页表隔离）带来的页表切换、内核记账，以及返回后缓存 / TLB（Translation Lookaside Buffer，转址旁路缓存）冷启动；vDSO（virtual dynamic shared object，虚拟动态共享对象）的思想是「只读的数据 + 用户态可执行代码」，把不必须特权的操作（典型是读时钟）留在用户态。在量化 C++ 语境下，这条成本结构直接决定「每包行情打一次时间戳」「下单路径能承受几次陷入内核」。

## 2. 为什么面试官爱问

- **区分度在「成本结构」而非 API 名**：一句「`clock_gettime` 到底进不进内核？」就能筛人——只会调 API 的人答不出「系统调用表分派 + 共享只读数据页 + 用户态计数器换算」，更说不清为什么 `getpid()` 快得离谱、为什么测 syscall 成本不能用它。
- **与岗位直接相关**：行情组播每包要打时间戳、下单链路要数 syscall 次数、日志 `write`/`fsync` 会制造尾延迟（tail latency）；核心系统岗 JD 明确要求「优化系统性能、保障低延迟环境下稳定运行」（[research/02](../../../research/02-jd-core-system.md)）。
- **经典追问链**：一次 syscall 到底贵在哪 → 为什么 `clock_gettime` 不进内核 → vDSO 是什么、怎么映射到进程 → 为什么 `getpid` 快得离谱 → 怎么测真实 syscall 成本 → 为什么减少了 syscall 仍能优化尾延迟。这条链把「机制 → 测量 → 工程取舍」串起来，正是本文 §4 的组织顺序。

## 3. 前置知识

- [上下文切换、调度与 CPU 亲和性](../context-switch-affinity/README.md)（唤醒 / 调度 / 绑核，已展开）：**分工**——该篇讲「执行流之间切换」，本文讲「同一条执行流进出内核」；两者共享「缓存 / TLB 冷启动是间接成本」这一结论，但本文不重复其调度器与亲和性配方。其实验一只做了 `fcntl(F_GETFD)` vs `clock_gettime` 的单一对比。
- [虚拟内存：页表、TLB 与缺页中断](../virtual-memory-tlb/README.md)（页表 / TLB / 大页，已展开）：**分工**——该篇给页表与 TLB 机制，本文只借用「换页表要写 CR3、TLB 可能被刷」这一点解释 KPTI 成本。
- [计时与计数器：rdtsc / clock_gettime / 性能计数器](../../arch/timing-counters/README.md)（时钟源，已展开）：**分工**——该篇讲「怎么可信地计时」（单位、分辨率、批次放大、ARM 24 MHz 计数器），本文讲「为什么读时钟不需要陷入内核」，**不重复其时钟源开销表与分辨率实测**。
- [延迟测量：计时、直方图与尾延迟](../../low-latency/latency-measurement/README.md)（测量方法论，已展开）：**分工**——批次放大、warmup、中位数、减法扣除与协调遗漏的口径在该篇，本文只复用这些方法，不另立一套。
- [内核旁路与网卡调优](../../low-latency/kernel-bypass/README.md)（把整条内核路径移走，已展开）：**分工**——该篇是「彻底绕开内核协议栈」，本文是「在仍有 syscall 的前提下把固定成本压下去」，是同一谱系的上下游。

> 本文可独立阅读：涉及的前置概念会在正文就地解释；深入机制再跳转对应知识点。相对 [context-switch-affinity](../context-switch-affinity/README.md) 的差异化点：本文补全**完整 syscall 路径与 vDSO 机制**，并新增「强制真 syscall」与「内核态切换的间接成本」两个实验，不停留在复述那组时钟对比。

## 4. 核心讲解

### 4.1 用户态 / 内核态与一次系统调用的完整路径

CPU 用特权级隔离代码：x86-64 上用户态是 ring 3、内核态是 ring 0；AArch64 上是 EL0 / EL1。用户态不能直接访问内核内存或执行特权指令，唯一主动进入内核的合法通道就是**陷入指令**：x86-64 的 `syscall`、AArch64 的 `svc #0`（历史上还有 `int 0x80`）。

```text
用户态 (ring 3 / EL0)                          内核态 (ring 0 / EL1)
─────────────────────────                      ─────────────────────────────────
libc 包装函数（如 clock_gettime / write）
  │ ① 参数放进约定寄存器，系统调用号(syscall number)放进 rax / x8
  ▼
syscall (x86-64)  /  svc #0 (AArch64)          ← 唯一的合法「门」
  │ ② 陷入：切到内核栈，把用户寄存器现场存进 pt_regs
  ▼                                              entry_SYSCALL_64 (x86) /
                                                 el0_svc + do_el0_svc (AArch64)
                                                   │ ③ 构造 pt_regs、切内核栈、
                                                   │    KPTI 时换页表(写 CR3)
                                                   ▼
                                                 do_syscall_64()
                                                   │ ④ 用系统调用号查
                                                   │    sys_call_table[] 分派
                                                   ▼
                                                 __x64_sys_xxx() → 内核函数
                                                   │ ⑤ 真正干活：可能 audit /
                                                   │    seccomp / 调度 / 拷贝
                                                   ▼
                                                 syscall_return / ret_to_user
  ◄──────────────────────────────────────────────┘ ⑥ 恢复寄存器、切回用户栈、
                                                       换回用户页表
  │
  ▼
libc 包装：内核返回 -1..-4095 的负 errno 时改成 -1 并写 errno，再返回调用者
```

**参数寄存器约定（两个架构的关键差异）**：

| 项 | x86-64 Linux | AArch64 Linux |
|---|---|---|
| 陷入指令 | `syscall`（返回 `sysret`） | `svc #0`（返回 `eret`） |
| 系统调用号 | `rax` | `x8` |
| 参数寄存器 | `rdi, rsi, rdx, r10, r8, r9` | `x0 ~ x5` |
| 返回值 | `rax` | `x0` |
| 与函数调用约定的差异 | 第 4 个参数用 `r10` 而非 `rcx`——因为 `syscall` 指令本身会用 `rcx` 存返回地址、用 `r11` 存 `rflags`；函数 SysV 调用约定用的是 `rcx` | 与 AAPCS 的 `x0~x7` 基本一致 |

**两个容易答错的细节**：

- **系统调用号是「下标」不是「地址」**：`do_syscall_64()` 拿 `rax`/`x8` 当索引去 `sys_call_table[]` 取函数指针；号错或越界直接返回 `-ENOSYS`。
- **`errno` 是 libc 包装（wrapper）造出来的**：内核只返回整型（负数段表示 `-errno`），glibc 的包装函数检测到负返回值后把它写到线程局部的 `errno` 并把返回值改成 `-1`。所以「`read()` 返回 -1 且 `errno == EAGAIN`」是用户态约定，不是内核协议；直接用 `::syscall()` 绕过包装时，你得自己解读负返回值。

### 4.2 成本拆解：贵的不只是那条指令

一次 syscall 的成本可以拆成「直接路径」与「返回后的间接成本」两类：

| 成本项 | 内容 | 量级 / 说明 |
|---|---|---|
| 陷入 / 返回指令本身 | `syscall` + `sysret`（或 `svc` + `eret`），特权级切换 | 几十 ~ 上百个 cycle，**本身不是大头** |
| 内核栈切换 + `pt_regs` | 保存用户寄存器现场、切到该线程的内核栈、返回时恢复 | 直接成本主体之一 |
| KPTI 页表切换 | 用户 / 内核页表分离，进出都要写 `CR3`（x86）或换 `TTBR`（ARM），TLB 可能被刷 | 缓解 Meltdown 的代价；PCID/ASID 能减少整 TLB 失效但**不能归零** |
| Spectre 缓解 | 进入内核时 `lfence`、retpoline、IBRS/STIBP 刷分支预测状态 | 与 CPU / 内核版本强相关，缓解开关会显著改变量级 |
| 内核记账与拦截 | audit、seccomp、tracepoint、`strace` 挂点、RCU / 调度检查 | 生产环境常开，微基准里容易被忽略 |
| **返回后的间接成本** | 内核代码污染 L1/L2 缓存、TLB、分支预测器；用户态工作集重新冷启动 | **随工作集大小变化，常常比直接成本更疼**，是 §5 实验三要剥离的对象 |
| 伴随成本 | 阻塞式 syscall 还会引发「睡眠 → 唤醒 → 调度」，以及一次上下文切换 | 见 [context-switch-affinity](../context-switch-affinity/README.md)、[kernel-bypass](../../low-latency/kernel-bypass/README.md) |

> **量级声明**：表中所有量级均为**文献 / 经验值，非本机实测**。本机 macOS / Apple Silicon 没有 Linux 同构的 KPTI 路径，也没有 `perf`/PMU（Performance Monitoring Unit，性能监控单元）能逐项分离这些成本，因此本文只用它们建立「成本结构」直觉，不把它们写成本机结论。

关键洞察：**直接成本是固定的「入场费」，间接成本随你热路径的工作集线性放大**。一次 `fcntl` 之后重新预热订单簿缓存，可能比这次 `fcntl` 本身贵得多——这解释了 §2 追问链最后一问「为什么减少了 syscall 仍能优化尾延迟」。

### 4.3 vDSO：把「不需要特权」的操作留在用户态

vDSO（virtual dynamic shared object）不是普通 `.so` 文件，而是**内核在每次 `exec` 时映射到进程地址空间的一段 ELF DSO（Dynamic Shared Object，动态共享对象）**，名字通常是 `linux-vdso.so.1`。它只有代码和只读数据，映射成「用户态可执行、用户态只读」，进程通过辅助向量 `getauxval(AT_SYSINFO_EHDR)` 拿到它的基址，在 `/proc/self/maps` 里能看到一行 `[vdso]`。

它只暴露一类函数：**结果来自「内核维护、用户只读」的数据，且计算过程不需要任何特权**。典型集合：

- `__vdso_clock_gettime`（`clock_gettime`）
- `__vdso_gettimeofday`（`gettimeofday`）
- `__vdso_getcpu`（`getcpu`）
- `__vdso_clock_getres`（`clock_getres`）

```text
每个进程的地址空间（用户态可见，全程不陷入内核）
┌─────────────────────────────────────────────────────────┐
│ 应用 .text / libc                                        │
│    clock_gettime() ────┐                                 │
│                        │ 符号解析到 vDSO 里的实现        │
│ ┌──────────────────────▼──────────────────────────────┐ │
│ │ linux-vdso.so.1  （内核映射的 ELF DSO，只读+可执行）   │ │
│ │   __vdso_clock_gettime() / __vdso_gettimeofday() /    │ │
│ │   __vdso_getcpu() / __vdso_clock_getres()             │ │
│ └──────────────────────┬──────────────────────────────┘ │
│                        │ ① 读                            │
│ ┌──────────────────────▼──────────────────────────────┐ │
│ │ 时间数据页（vvar：内核维护、用户态只读映射）           │ │
│ │   wall_to_monotonic、cycle_last、mult/shift、         │ │
│ │   NTP 状态、xtime 基准 …（内核在 tick / 校时时更新）   │ │
│ └──────────────────────┬──────────────────────────────┘ │
│                        │ ② 配合                          │
│            硬件计数器：x86 TSC / ARM CNTVCT_EL0          │
│            （用户态可读的单调计数器）                    │
└─────────────────────────────────────────────────────────┘
  结论：读共享数据页 + 读硬件计数器 + 用户态乘加换算
        → 得到时间，全程没有 syscall / svc，没有 ring 切换
```

**为什么 `gettimeofday` / `clock_gettime` 不需要陷入内核**：内核把「当前墙上时间基准、单调时钟偏移、计数器频率换算系数」写进一个**用户态只读、内核可写**的共享数据页；用户态再读一个**用户态可读的硬件单调计数器**（x86 TSC / AArch64 `CNTVCT_EL0`），用 `mult/shift` 把 cycle 差换算成纳秒加上基准即可。整个过程只读、不写内核状态、不需要特权，所以根本不用开门进内核——这正是「只读的数据 + 用户态可执行代码」这句话的落点。

**`CLOCK_MONOTONIC` vs `CLOCK_REALTIME` 的差异**（都走 vDSO，但换算路径不同）：

- `CLOCK_MONOTONIC`：基于单调计数器 + 固定偏移，不受 NTP 校时、手动改时影响，换算最简单、最稳定。
- `CLOCK_REALTIME`：要额外读取数据页里的「墙上时间基准」与 NTP 状态（是否被 `adjtimex` 步进 / 闰秒调整），参与的量更多；个别 clock id（如依赖内核态才能取到的粗粒度或进程 / 线程 CPU 时间）在某些内核版本上**仍会真陷入内核**，所以「clock_gettime 一定不进内核」是过度简化。

> vDSO 的边界同样重要：`getpid()`、`write()`、`open()` 这类涉及进程私有状态写入、IO、安全审计的操作**不能**放进 vDSO——它们必须让内核做权限检查与状态变更。vDSO 只搬得动「读共享只读数据」这一小类。

### 4.4 macOS 对照：等价思想，但不是 Linux vDSO

本机 Apple M2 Pro / macOS 26.5.1（Darwin 25.5.0）/ arm64 上**没有 Linux vDSO**，也没有 `AT_SYSINFO_EHDR`、`linux-vdso.so.1`、`/proc/self/maps` 的 `[vdso]` 行，更没有「`SYS_clock_gettime` 语义的 syscall 包装差异」。等价机制是：

- **commpage（communication page，通信页）**：内核映射到每个进程的一段共享页，存放时间换算参数与一些可从用户态直接调用的小函数；`clock_gettime` 由 libSystem 走 commpage / 用户态快路径，不陷入内核。
- **`mach_absolute_time()` + `mach_timebase_info()`**：前者读单调计数器（tick），后者返回 `numer/denom` 把 tick 换算成纳秒；`mach_timebase_info` 的结果是常量，应缓存一次而非每次重算——这正是 §5 实验二「负收益配置」的抓手。
- **arm64 可直接内联 `CNTVCT_EL0`**：该虚拟计数器用户态可读（本机 24 MHz 系统计数器），无需任何库调用即可拿到单调 tick，详见 [timing-counters §4.3](../../arch/timing-counters/README.md)。
- **x86 `rdtsc` / `syscall` 指令与 `getauxval(AT_SYSINFO_EHDR)` 只能作为 Linux 分支占位**：本仓库的 `example.cpp` 用 `#if defined(__linux__)` 把这些包起来，运行时明确打印「本机 macOS 不可用、未验证」。

> **诚实标注**：macOS 只有「共享只读数据 + 用户态快路径」这一**等价思想**，本机**不能验证 vDSO 本身**（映射、`__vdso_*` 符号、`AT_SYSINFO_EHDR`、强制真 syscall 的代价都测不到）。正文里所有 Linux / Intel 生产环境的机制与量级，都是文献 / 经验，不作本机实测。

### 4.5 测量陷阱与负收益（为什么你的微基准会骗人）

- **`getpid()` 不是真 syscall**：glibc / macOS libc 缓存了 PID，调用几乎不进内核（[context-switch-affinity §7](../context-switch-affinity/README.md) 已记录）。测 syscall 成本必须用 `fcntl(F_GETFD)`、`write` 这类确实陷入内核的探针。
- **编译器会折叠空循环**：`-O2` 下没有副作用的基线循环可能被优化成常量，导致「减法扣除」失去意义；要用 `doNotOptimize`（编译器屏障）或全局 `volatile` sink，并核对 `-S` 汇编。
- **不是所有 clock id 都走快路径**：§4.3 已述，粗粒度 / CPU-time 类 clock id 可能真陷入内核；批量测量前先确认你测的 `CLOCK_MONOTONIC` 走的是用户态快路径。
- **`strace` / `dtruss` 会改变被测成本**：ptrace / DTrace 挂点本身给每次 syscall 加可观开销，测出来的不是裸成本；同理不要在热路径里 `printf`。
- **单次计时需批次放大**：读时钟本身约几十 ns，包围一个 5 ns 操作只会读到时钟开销；正确做法是固定迭代 N 次测总时长再除以 N（见 [latency-measurement §4.4](../../low-latency/latency-measurement/README.md)、[timing-counters §4.4](../../arch/timing-counters/README.md)）。
- **负收益配置要主动设计**：把「本可缓存 / 本可用户态拿到」的结果改成「每次重算 / 每次真陷入内核」，是验证你真的理解快路径的好办法（§5 实验二）。

### 4.6 工程手段与反向思考：什么时候不该优化 syscall

**摊薄 / 绕开固定成本的手段**（按侵入性从低到高）：

| 手段 | 摊薄了什么 | 典型场景 |
|---|---|---|
| 批处理 / `writev` / `readv` | 把一次 syscall 的「入场费」摊到 N 条记录上（§5 实验四） | 日志、行情批量落盘 |
| `recvmmsg` / `sendmmsg` | 一次收 / 发多个包，减少收包路径 syscall 次数 | 行情 UDP 批量收包 |
| `io_uring` | 提交 / 完成环形队列共享内存，批量提交、可选内核轮询，进一步削掉逐次陷入 | 高 IOPS 存储 / 网络 |
| `SO_BUSY_POLL` | 让收包在内核里先自旋再睡，省掉「睡眠 → 唤醒 → 调度」，但吃满 CPU | 见 [kernel-bypass §4.4](../../low-latency/kernel-bypass/README.md) |
| 共享内存替代 IPC | 用 `mmap` 共享区 + 无锁队列替代管道 / socket 往返，直接去掉 syscall | 行情→策略→下单的核间分发 |
| 把日志移出热路径 | `write` / `fsync` 交给专用线程 + 无锁队列，关键线程只做内存写 | 全链路低延迟 |

**什么时候「不该」优化 syscall**（反向思考）：

1. **本身是 IO 主导**：瓶颈在磁盘 / 网络带宽或远端，不在 syscall 入场费，批处理收益被 IO 时间淹没。
2. **正确性 / 可观测性优先**：合规审计、逐笔落库、故障排查需要每次操作都经过内核路径，去掉反而丢保障。
3. **依赖内核特性**：TCP 拥塞控制、iptables / 防火墙、cgroup 限流、seccomp 沙箱、page cache 语义——绕开就得自己重写一遍。
4. **延迟预算本就宽松**：分钟级 / 日频策略，微秒级 syscall 调优的收益远小于数据质量与执行成本（同 [context-switch-affinity §4.6](../context-switch-affinity/README.md)）。

> 与 §4.2 呼应：这些手段同时削掉「直接入场费」和「间接冷启动」，所以即便 syscall 次数已经很少，继续把剩余几次移出关键路径仍能改善 p99 / p99.9——这就是 §2 追问链最后一问的答案。

### 4.7 量化交易场景映射、常见误区与本机平台限制

| 链路 | syscall 相关动作 | 关注点 |
|---|---|---|
| 行情接收 | 每包一次读时钟打时间戳；`recv`/`recvmmsg` 收包 | 读时钟必须走用户态快路径（vDSO/commpage），否则每包多一次陷入；时间戳用 `CLOCK_MONOTONIC`/TSC 相对量，跨机对时用 `CLOCK_REALTIME`+PTP |
| 下单网关 | 序列化 → `send` → 等回报，路径上的 syscall 数 | 数清「一次下单几次 syscall」，用批处理 / 共享内存把固定成本摊薄；热路径不放 `write`/`fsync`/日志 |
| 日志与落盘 | `write` / `fsync` / 缺页 | `fsync` 与 page cache 回写是尾刺来源，用专用线程 + 无锁队列异步化（见 [file-io-page-cache](../file-io-page-cache/README.md)，已展开） |
| 时钟源选择 | 单调 vs 墙上时间 | 相对延迟用单调计数器，绝对时间用 PTP/NTP 校准的 `CLOCK_REALTIME`；见 [timing-counters](../../arch/timing-counters/README.md)，本文不重复其分辨率表 |

**常见误区**：

- 「`clock_gettime` 因为快所以不是系统调用」——因果说反了：它**本身就是** libc 暴露的系统调用接口，只是被 vDSO/commpage 在用户态实现了，才不需要陷入内核。
- 「`getpid()` 便宜说明 syscall 便宜」——错，`getpid()` 被 libc 缓存，根本没进内核（§4.5）。
- 「用 `strace` 数 syscall 就能测成本」——错，ptrace 挂点本身改变了每次 syscall 的开销。
- 「vDSO 是内核给的一段加速代码，什么都能放」——错，只放「只读内核数据 + 无需特权」的函数（§4.3）。
- 「减少 syscall 次数就没得优化了」——错，间接成本随工作集变化，尾延迟仍可继续改善（§4.2、§4.6）。
- 「macOS 能验证 vDSO」——错，本机只有 commpage 等价思想（§4.4）。

**本机平台限制（诚实标注）**：Apple M2 Pro / macOS 26.5.1（Darwin 25.5.0）/ arm64 / Apple clang 17 / 12 核 / 16 KB 页 / 128 B 缓存行；**无 `/proc`、无硬绑核、无 `perf`/PMU、无 Linux vDSO、无 `AT_SYSINFO_EHDR`、无 `SYS_clock_gettime` 语义**。因此本知识点只能做「跨平台可跑的机制对照」：用 `fcntl(F_GETFD)` 当最小真 syscall 探针、用 commpage / `CNTVCT_EL0` 当用户态快路径、用 `writev` 演示批处理、用工作集扫描演示间接成本。**本机测不出来、也不编数字的效果**：vDSO 映射与 `__vdso_*` 符号、`AT_SYSINFO_EHDR`、`::syscall(SYS_clock_gettime, ...)` 的真实代价、KPTI / Spectre 逐项成本、PMU 事件分解、生产网卡 / 调度环境下的绝对延迟。Linux-only 特性在 `example.cpp` 里用 `#if defined(__linux__)` 占位，运行时明确打印「本机 macOS 不可用、未验证」。

## 5. Example 说明

编译命令（产物输出到 `/tmp`，不在仓库目录留编译产物）：

```bash
g++ -std=c++20 -O2 -Wall -o /tmp/os_vdso example.cpp && /tmp/os_vdso
```

**本机环境**：Apple M2 Pro / macOS 26.5.1（Darwin 25.5.0）/ arm64 / Apple clang 17 / 12 核 / 16 KB 页 / 128 B 缓存行；无 `/proc`、无硬绑核、无 `perf`/PMU。

**质量门（已执行）**：全部 6 个 example 以 `g++ -std=c++20 -O2 -Wall` 编译 **0 警告**，串行 18 次运行退出码均为 0；本知识点单次完整运行控制在 ≤ 20 秒（程序内 18 秒全局超时兜底，3 次均打印「触发：否」）；四个实验各带一致性 / 完整性检查并打印 PASS/FAIL（3 次均 PASS），关键结果行在结尾「汇总」重印一次。正式基准已串行跑 3 次，结果回填至下方「本机实测」。

### 四个实验设计与观察点

与 [context-switch-affinity](../context-switch-affinity/README.md) 实验一「`fcntl(F_GETFD)` vs `clock_gettime` 的单一对比」不同，本文把该对比扩成完整阶梯，并新增「强制真 syscall」与「内核态切换的间接成本」两个实验，配合 §4 的完整路径与 vDSO 机制一起读。

| 实验 | 设计 | 观察点 / 一致性检查 |
|---|---|---|
| 一 · 调用阶梯 | 用户态空函数基线 → `clock_gettime(CLOCK_MONOTONIC)`（快路径）→ `gettimeofday()` → `fcntl(F_GETFD)`（最小真 syscall）→ `write`+`read` 一字节往返（管道），每级输出 `ns/op` | 形成数量级阶梯；用 `doNotOptimize` + `noinline` 空函数防折叠，注释说明「基线被折叠该如何识别」；检查读时钟单调不减（PASS/FAIL） |
| 二 · 强制真 syscall vs 快路径（负收益） | Linux `#if defined(__linux__)` 下用 `::syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &ts)` 强制陷入内核，与 `clock_gettime()` 对比（**本机未验证**）；macOS 下用「`mach_absolute_time()` + 每次重算 `mach_timebase_info()`」与「每次 `fcntl` 真 syscall 取本可缓存的值」作为**可跑的等价负收益配置**，与内联 `CNTVCT_EL0` / `steady_clock::now()` 快路径对比 | 打印「看似等价但更慢」的倍率并解释：timebase 恒定、结果可缓存，却每次重算或每次真陷入内核；检查 `mach_timebase_info` 的 numer/denom 非零（PASS/FAIL） |
| 三 · 间接成本：内核态切换后缓存冷启动 | 在固定工作集内存扫描（**32 KiB 与 4 MiB 两档**）之间，对比「不做 syscall 的扫描」与「每次先做一次 `fcntl` 再扫描」的每次成本，并单独测一次 syscall 直接成本，剥离出「扰动」 | 量化返回用户态后缓存 / 流水线被扰动的额外开销；**方向不稳定时如实打印并解释**（无 PMU、无硬绑核、P/E 核与频率波动），不得隐藏；检查扫描校验和不变（PASS/FAIL） |
| 四 · 批处理摊薄 + 平台能力探测 | (a) 一次 `write` 写 1 字节 × N 次 vs 一次 `writev` 写 N 个 iovec，测 `ns/条`；(b) Linux 下 `getauxval(AT_SYSINFO_EHDR)` 找 vDSO、`/proc/self/maps` 打印 `vdso` 行；macOS 下打印 `mach_timebase_info` 的 numer/denom、`sysconf(_SC_PAGESIZE)`、`sysctl hw.optional.arm64`，并明确输出「Linux vDSO / AT_SYSINFO_EHDR 本机不可用、未验证」 | `writev` 把一次 syscall 固定成本摊到 N 条上，`ns/条` 明显下降；检查 `writev` 与逐条 `write` 字节数一致（PASS/FAIL） |

### 量级预期（预期 / 文献量级，非本机实测）

- **阶梯方向**：用户态空函数与快路径读时钟同在「纳秒级」，最小真 syscall 高约一个数量级，一字节往返再高一个数量级——这是**机制上的相对关系**，不是绝对数字。
- **负收益**：强制真 syscall / 每次重算 timebase 相比用户态快路径应「明显更慢」，倍率随平台与 clock id 变化。
- **间接成本**：工作集越大、越超低层缓存，陷入内核返回后的额外开销越明显；小工作集下可能被噪声淹没、方向不稳定。
- **批处理**：`writev` 相对逐条 `write` 的 `ns/条` 应随批量 N 增大而下降。
- 以上均为**预期 / 文献量级，非本机实测**；本机 macOS 无 Linux vDSO，绝对数字不可外推到生产 Linux。

### 怎么读这些数

- 每行形如 `EXP<编号> <观测项> <数值> ns/op`（例如 `EXP1 clock_gettime ... ns/op`，此处为**格式示意、非实测**）；`EXP3`、`EXP4` 另有 `x` 倍率行与 PASS/FAIL 行，结尾「汇总」把关键行重印一次。
- 看**相对关系与数量级阶梯**，不要盯单个绝对值：`baseline` 与快路径读时钟同量级，说明读时钟没进内核；`fcntl` 与它们拉开差距，才是「进内核」的固定入场费；`write`+`read` 含两次陷入与内核缓冲拷贝，再上一个台阶。
- 实验三看 `sys_then_scan − scan_only`（额外开销）与 `− syscall_alone`（剥离后的扰动），而不是只看单次扫描耗时；扰动为负或接近零时，按程序提示读作「方向不稳定 / 在噪声内」。
- 实验四看 `amortize_ratio`：它才是「批处理摊薄固定成本」的直接证据。
- 平台探测行（numer/denom、页大小、`hw.optional.arm64`）只证明「本机有哪些能力」，**不是性能结论**；「本机不可用、未验证」的行不要当成测过 Linux。

**结合正式基准（3 次中位数）的实测解读**：

- **数量级阶梯**：用户态空函数 `0.4 ns/op` → `clock_gettime` `21.2` / `gettimeofday` `10.9 ns/op`（vDSO / commpage 用户态快路径）→ `fcntl(F_GETFD)` `124.5 ns/op`（最小真 syscall）→ `write`+`read` 一字节往返 `440.1 ns/op`。每级约差一个数量级，量出来的是「进不进内核」的固定入场费，而不是被测操作本身的计算量。
- **为什么 `gettimeofday` / `clock_gettime` 不进内核**：本机走 commpage + `mach_absolute_time` / arm64 `CNTVCT_EL0` 用户态快路径（§4.3、§4.4），读共享只读数据页 + 硬件计数器换算，无需特权；因此它们与用户态空函数同在几十 `ns` 内，只有 `fcntl` 才体现出「陷入内核」的成本。
- **批处理摊薄固定成本**：逐条 1 字节 `write` `3515.7 ns/条` → 一次 `writev` 写 N 个 iovec `65.6 ns/条`，`amortize_ratio` 中位数 `53.81x`——固定入场费被摊到 N 条上，是「减少 syscall 次数」最直接的收益证据。
- **⚠️ 实验三的不稳定 / 负值说明了什么（测量方法学）**：`4 MiB perturbation` 的 3 次带符号值为 **`-2866.0 / +5373.4 / +2386.4 ns/op`**（r1 为负），`extra_total` 的 r1 也为 **`-2746.5 ns/op`**；程序判定 r1 为「方向不稳定 / 差异落在噪声内」、r2/r3 为「扰动为正」，**3 次判定本身不一致**。取 3 次中位数 `+2386.4 ns/op` 会掩盖符号反转，只挑 32 KiB 的正值（`+8.9 ns/op`）当结论同样是选择性报告。原因是 4 MiB 扫描单次约 `232382.0 ns`（中位数），耗时被内存带宽、CPU 频率与调度支配，而一次 `fcntl` 的直接成本仅约 `119.4 ns/op`（中位数），它引起的缓存 / 流水线冷启动附加成本更小、完全被噪声淹没；macOS 又无 PMU、无硬绑核、P/E 核迁移放大方差，无法把「间接成本」从总时间里干净分离。**结论边界**：本实验只验证测量方法与相对关系，**既不能据此断言「系统调用不污染缓存」，也不能断言「污染多少」**，正向的 3 次中位数同样不构成定量证据。
- **Linux 相关量级是文献值、本机未测**：正文 §4.2 的 KPTI 换 CR3 / Spectre 缓解 / audit·seccomp 成本，以及 `::syscall(SYS_clock_gettime, ...)` 相对 vDSO 的倍率，均为**文献 / 经验值，非本机实测**；本机 macOS 无 Linux vDSO，未测、也未验证。

### 方差控制与平台局限

- 程序内 `warmup + 5 次取中位数`；固定迭代、不死等、18 秒全局超时兜底；正式基准由主代理**串行跑 3 次再取中位数**后统一回填（本轮已完成，见下方「本机实测」，并在「正式基准的方差观察」补充 3 次口径）。
- macOS 无硬绑核，P/E 核迁移与频率波动会放大方差；`steady_clock` / `clock_gettime` 的分辨率与量化见 [timing-counters](../../arch/timing-counters/README.md)，微基准的批次放大与减法扣除陷阱见 [latency-measurement](../../low-latency/latency-measurement/README.md)。
- **本机测不出来的效果（不编数字）**：Linux vDSO 本身、`AT_SYSINFO_EHDR`、`/proc/self/maps` 的 `vdso` 行、KPTI / Spectre 逐项成本、`::syscall(SYS_clock_gettime, ...)` 的真实代价、`perf`/PMU 事件分解。Linux-only 分支用 `#if defined(__linux__)` 占位，运行时明确打印「本机 macOS 不可用、未验证」。

**正式基准的方差观察（3 次中位数口径）**：

- **提取与统计口径**：每个数值指标在单次输出里打印两次（实时区 + 结尾「汇总」），取该文件**最后一次出现**（汇总区）的值作为该次运行值；再对 `r1/r2/r3` 三次运行取**中位数**（3 个数排序取中间）。本知识点**整体串行 3 次运行、取 3 次中位数**；原始输出 `/tmp/os_bench_syscall-vdso_r1.txt`、`/tmp/os_bench_syscall-vdso_r2.txt`、`/tmp/os_bench_syscall-vdso_r3.txt`。
- **P/E 核与频率波动有多大**：`clock_gettime` 三次原始值 `35.1 / 19.9 / 21.2 ns/op`（r1 明显偏高）、4 MiB `scan_only` `230032.6 / 232382.0 / 237137.5 ns/op`——未绑核时频率 / 调度噪声可达数十个百分点。这正是必须取 3 次中位数、且实验三的间接冷启动成本测不稳（出现负值 / 符号反转）的原因；动态电压频率调整（Dynamic Voltage and Frequency Scaling，DVFS）与 P/E 核迁移是主要噪声源。
- **macOS 无硬绑核 / 无 PMU、Linux 分支未验证**：无法用 `taskset` 固定核，也无法用 `perf`/PMU 把「缓存冷启动」从总时间里分离；`#if defined(__linux__)` 下的 `::syscall(SYS_clock_gettime)` 强制真 syscall、`getauxval(AT_SYSINFO_EHDR)` / `/proc/self/maps` 的 `vdso` 行在本机**未编译、未运行、未验证**，3 次输出均打印「本机不可用、未验证」。

### 本机实测

**基准环境与方法**：Apple M2 Pro / macOS 26.5.1（Darwin 25.5.0）/ arm64 / Apple clang 17 / 12 核 / 16 KB 页 / 128B 缓存行；**本机无 Linux vDSO，等价机制是 commpage + `mach_absolute_time` / arm64 `CNTVCT_EL0`**（`clock_gettime` 由 libSystem 走用户态快路径）。6 个 example 全部 `g++ -std=c++20 -O2 -Wall` 编译 **0 警告**、串行 18 次运行退出码均为 0。每个实验 `warmup + 程序内 5 次取中位数`，本知识点**整体串行 3 次运行再取 3 次中位数**。原始输出：`/tmp/os_bench_syscall-vdso_r{1,2,3}.txt`。

> **提取规则**：同一指标在单次输出里打印两次（实时区 + 结尾「汇总」），取该文件**最后一次出现**（汇总区）的值作为该次运行值；表中 `r1/r2/r3` 为三次运行值，「中位数」为 3 个数排序取中间。所有数字均来自上述 3 个输出文件；`ns/op` 为每次操作纳秒数，`x` 为倍率。3 次「全局超时兜底触发」均为「否」（在 18 s 内完成）。

#### 实验一：调用阶梯

| 观测项（`ns/op`） | r1 | r2 | r3 | 3 次中位数 |
|---|---:|---:|---:|---:|
| `baseline_empty_fn` 用户态空函数 | 0.5 | 0.3 | 0.4 | **0.4** |
| `clock_gettime`（commpage 快路径） | 35.1 | 19.9 | 21.2 | **21.2** |
| `gettimeofday`（commpage 快路径） | 15.0 | 10.8 | 10.9 | **10.9** |
| `fcntl_F_GETFD`（最小真 syscall） | 121.2 | 124.5 | 124.5 | **124.5** |
| `write_read_1byte`（一字节往返） | 440.1 | 455.4 | 439.5 | **440.1** |

- 一致性检查 `clock_monotonic`：**3 次一致 PASS**。
- 阶梯结论：`0.4` → `10.9 ~ 21.2` → `124.5` → `440.1 ns/op`，逐级约差一个数量级；`clock_gettime` / `gettimeofday` 与用户态快路径同量级，验证「读时钟不进内核」。

#### 实验二：强制真 syscall / 重复换算（负收益配置）

| 观测项 | r1 | r2 | r3 | 3 次中位数 | 单位 |
|---|---:|---:|---:|---:|---|
| `cntvct_or_steady_fast` 用户态快路径（内联 `CNTVCT_EL0`） | 0.5 | 0.6 | 0.5 | **0.5** | `ns/op` |
| `steady_clock_now` 用户态快路径 | 14.3 | 14.8 | 14.2 | **14.3** | `ns/op` |
| **`mach_recompute_timebase_NEG`**（负收益：每次重算 `mach_timebase_info` 换算） | 8.0 | 8.4 | 8.0 | **8.0** | `ns/op` |
| **`forced_syscall_fcntl_NEG`**（负收益：每次真陷入内核取可缓存值） | 122.2 | 125.3 | 123.9 | **123.9** | `ns/op` |
| `neg_ratio_recompute_over_fast`（重复换算 / 快路径） | 15.24 | 15.23 | 15.19 | **15.23** | `x` |
| `neg_ratio_syscall_over_fast`（真 syscall / 快路径） | 231.69 | 227.80 | 234.84 | **231.69** | `x` |

- 一致性检查 `timebase_nonzero`：**3 次一致 PASS**。
- **负收益配置（显式标注）与解释**：`mach_recompute_timebase_NEG`（`8.0 ns/op`，`15.23x`）——`mach_timebase_info` 的 numer/denom 是常量，本应缓存一次，却每次重算并做乘除换算，「看似等价」实为纯多余开销；`forced_syscall_fcntl_NEG`（`123.9 ns/op`，`231.69x`）——把本可缓存的 FD 标志改成每次真陷入内核，把一次 syscall 入场费重新加回热路径。二者共同反证 §4.3 / §4.4 的核心：**用户态快路径（vDSO / commpage）的价值就是把这类读操作留在用户态**。Linux 下 `::syscall(SYS_clock_gettime, ...)` 强制真 syscall 的对照属 `#if defined(__linux__)` 占位，本机**未验证**。

#### 实验三：内核态切换后的缓存冷启动（间接成本）

| 工作集 / 观测项（`ns/op`） | r1 | r2 | r3 | 3 次中位数 |
|---|---:|---:|---:|---:|
| **32 KiB** `scan_only` | 1784.0 | 1804.9 | 1779.4 | **1784.0** |
| **32 KiB** `sys_then_scan` | 1912.4 | 1958.6 | 1914.8 | **1914.8** |
| **32 KiB** `extra_total`（= `sys_then_scan − scan_only`） | 128.4 | 153.7 | 135.4 | **135.4** |
| **32 KiB** `syscall_alone` | 120.9 | 124.5 | 126.5 | **124.5** |
| **32 KiB** `perturbation`（= `extra_total − syscall_alone`） | 7.4 | 29.3 | 8.9 | **+8.9** |
| **4 MiB** `scan_only` | 230032.6 | 232382.0 | 237137.5 | **232382.0** |
| **4 MiB** `sys_then_scan` | 227286.1 | 237874.3 | 239648.6 | **237874.3** |
| **4 MiB** `extra_total` | **-2746.5** | 5492.3 | 2511.1 | **+2511.1** |
| **4 MiB** `syscall_alone` | 119.4 | 118.9 | 124.7 | **119.4** |
| **4 MiB** `perturbation` | **-2866.0** | 5373.4 | 2386.4 | **+2386.4** |

- 一致性检查：32 KiB / 4 MiB 的 `scan_checksum` 均 **3 次一致 PASS**。
- **⚠️ 负值 / 方向反转如实呈现（不隐藏、不改号、不挑正值当结论）**：`4 MiB perturbation` 的 3 次带符号值为 **`-2866.0 / +5373.4 / +2386.4 ns/op`**，`extra_total` 的 r1 也为 **`-2746.5 ns/op`**；程序判定 r1 为「方向不稳定 / 差异落在噪声内」，r2、r3 为「扰动为正」——**3 次判定本身就不一致**。3 次中位数 `+2386.4 ns/op` 会掩盖 r1 的负值与符号反转，32 KiB 的 `+8.9 ns/op` 也小于 `syscall_alone`（`124.5 ns/op`），二者都不足以支撑定量结论。
- **为什么测不出稳定的缓存冷启动附加成本**：4 MiB 扫描单次约 `232382.0 ns`（中位数），耗时被**内存带宽、CPU 频率（P/E 核迁移 / DVFS）与调度**支配；3 次 `perturbation` 在 `-2866.0 ~ +5373.4 ns/op` 间摆动，而一次 `fcntl` 的直接成本仅 `119.4 ns/op`（中位数），其引起的缓存 / 流水线冷启动附加成本更小、被噪声淹没。macOS 无 PMU、无硬绑核，无法把「间接成本」从总时间里干净分离，差值因此在正负间翻转。**结论边界**：本实验只验证测量方法与相对关系，**既不能据此断言「系统调用不污染缓存」，也不能断言「污染多少」**；与 §4.2 把「间接成本随工作集变化」标为文献 / 经验值、本机不作定量结论的处理一致。

#### 实验四：批处理摊薄 + 平台能力探测

| 观测项 | r1 | r2 | r3 | 3 次中位数 | 单位 |
|---|---:|---:|---:|---:|---|
| `write_1byte_per_item`（逐条 1 字节 `write`） | 3515.7 | 3544.3 | 3493.0 | **3515.7** | `ns/op` |
| `writev_N_items_per_item`（一次 `writev` 写 N 个 iovec） | 66.9 | 65.6 | 64.9 | **65.6** | `ns/op` |
| `amortize_ratio`（摊薄倍率） | 52.55 | 54.02 | 53.81 | **53.81** | `x` |

- 一致性检查 `write_bytes`：**3 次一致 PASS**（`writev` 与逐条 `write` 字节数一致）。
- 结论：`writev` 把一次 syscall 的固定入场费摊到 N 条上，`ns/条` 从 `3515.7` 降到 `65.6`（`53.81x`），是「批处理摊薄固定成本」最直接的实测证据。

**平台能力探测（非数值项，3 次一致性）**

| 探测项 | 3 次结果 | 一致性 |
|---|---|---|
| `Linux vDSO / AT_SYSINFO_EHDR` | 「本机不可用、未验证」 | 3 次一致 |
| `mach_timebase numer/denom` | `125/3` | 3 次一致 |
| `sysconf(_SC_PAGESIZE)` | `16384`（16 KB 页） | 3 次一致 |
| `sysctl hw.optional.arm64` | `1` | 3 次一致 |
| `全局超时兜底触发` | 「否（在 18 s 内完成）」 | 3 次一致 |

- 平台探测只证明「本机有哪些能力 / 不具备哪些能力」，**不是性能结论**；「本机不可用、未验证」行不要当成测过 Linux vDSO。

> 「怎么读这些数」的实测解读与「方差控制与平台局限」的 3 次中位数口径，见上文两个同名小节；本小节只负责给出数据与逐表结论。

## 6. 高频面试问答

| 问题 | 30 秒速答 |
|---|---|
| 一次 syscall 到底贵在哪？ | 不只是 `syscall` 指令：`pt_regs` / 内核栈保存、KPTI 换页表写 CR3、Spectre 缓解（lfence/retpoline/IBRS）、audit/seccomp 记账，外加返回后缓存 / TLB / 分支预测器冷启动 |
| 为什么 `clock_gettime` 不进内核？ | Linux 走 vDSO：用户态读内核共享的只读时间数据页 + 用户态可读硬件计数器（TSC / `CNTVCT_EL0`）换算，全程不需要特权 |
| vDSO 是什么、怎么映射到进程？ | 内核 `exec` 时映射的一段 ELF DSO（`linux-vdso.so.1`），基址经 `AT_SYSINFO_EHDR` 传递，`/proc/self/maps` 可见 `[vdso]` 行；只放 `clock_gettime/gettimeofday/getcpu/clock_getres` |
| 为什么 `getpid` 快得离谱？ | glibc / macOS libc 缓存了 PID，根本没进内核；测 syscall 成本要用 `fcntl(F_GETFD)` 这类真探针 |
| 怎么测真实 syscall 成本？ | 固定迭代批次放大、`doNotOptimize` 防折叠、减空循环基线、warmup + 多次中位数；别用 `strace`/`dtruss`（挂点本身改成本） |
| vDSO 为什么不能放 `getpid`/`write`？ | 它只搬得动「只读内核数据 + 无需特权」的函数；进程私有状态写入、IO、安全审计必须让内核做检查与状态变更 |
| `CLOCK_MONOTONIC` 与 `CLOCK_REALTIME` 在 vDSO 里差在哪？ | MONOTONIC 用单调计数器 + 固定偏移，不受校时影响；REALTIME 还要读墙上时间基准与 NTP 状态，个别 clock id 甚至仍会真陷入内核 |
| macOS 有 vDSO 吗？本机怎么验证？ | 没有 Linux vDSO；等价思想是 commpage + `mach_absolute_time`/`mach_timebase_info`，arm64 可直接读 `CNTVCT_EL0`。本机**不能验证 vDSO 本身**，只能验证快路径思想 |
| 减少了 syscall 为什么还能优化尾延迟？ | 间接成本（缓存 / TLB 冷启动、分支预测器污染）随工作集变化，且阻塞 syscall 常伴随唤醒 / 调度；批处理与旁路同时削掉直接和间接成本 |
| 什么时候「不该」优化 syscall？ | IO 主导、正确性 / 可观测性优先、依赖内核协议栈特性（拥塞控制、防火墙、cgroup、page cache）、延迟预算本就宽松时，复杂度不划算 |

## 7. 深度追问记录（落盘区）

学习过程中的自查 / 核对问题，按行追加；结论影响主文时同步改正文并注明。

| 日期 | 问题 | 结论摘要 | 联动更新 |
|---|---|---|---|
| 2026-11-13 | 为什么 `getpid()` 看起来像 syscall 却只要几 ns？ | macOS/glibc 缓存了 PID，未真正陷入内核；测 syscall 成本必须用 `fcntl(F_GETFD)` 真探针，与 [context-switch-affinity §7](../context-switch-affinity/README.md) 结论一致 | 否（§4.5、§5 实验一沿用其结论，不重复实验） |
| 2026-11-13 | vDSO 为什么不能承载 `getpid()` / `write()` 这类操作？ | vDSO 只放「无需特权 + 只读内核数据」的函数；涉及进程私有状态写入、IO、安全审计的操作必须进内核做权限检查与状态变更 | 是（§4.3 补「vDSO 的边界」） |
| 2026-11-13 | 减少了 syscall 为什么仍能优化尾延迟？ | 直接入场费之外还有返回用户态后的缓存 / TLB / 分支预测器冷启动，且阻塞 syscall 常伴随唤醒与调度排队；实验三用 32 KiB / 4 MiB 两档固定工作集扫描把这部分单独剥离，方向不稳定时如实打印 | 是（§4.2、§4.6、§5 实验三） |
| 2026-11-13 | Linux 下 `::syscall(SYS_clock_gettime, ...)` 相比 `clock_gettime()` 具体慢多少，KPTI / Spectre 各占多少？ | 本机 macOS 无 Linux vDSO、无 `SYS_clock_gettime` 语义、无 PMU / 硬绑核，无法逐项分离；`example.cpp` 的 Linux 分支仅条件编译占位、运行时打印「本机不可用、未验证」→ **待查证**（需 Linux + perf/PMU 环境实跑） | 否（§4.7、§5 实验二 / 四记录平台限制） |
| 2026-11-13 | macOS commpage 的时间数据页布局与 Linux vvar 页是否同构？ | 仅确认「共享只读数据 + 用户态换算」这一**思想**等价；具体页布局、`mach_timebase_info` 是否只读缓存、以及 `CLOCK_REALTIME` 在 macOS 是否仍走快路径，本轮未联网复核 → **待查证** | 否（§4.4 已标注「等价思想，非 vDSO 本身」） |
| 2026-11-13 | 正式基准（3 次中位数）量化了什么？实验三「缓存冷启动附加成本」为什么测不稳、甚至出现负值？ | 3 次中位数：实验一阶梯 空函数 `0.4` / `clock_gettime` `21.2` / `fcntl` `124.5` / 往返 `440.1 ns/op`；实验二负收益 `mach_recompute_timebase_NEG` `8.0 ns/op`（`15.23x`）、`forced_syscall_fcntl_NEG` `123.9 ns/op`（`231.69x`）；实验四 `writev` 摊薄 `53.81x`。**实验三 4 MiB `perturbation` 3 次为 `-2866.0 / +5373.4 / +2386.4 ns/op`（r1 负、符号反转，3 次判定不一致），中位数 `+2386.4` 会掩盖反转**：大工作集耗时被内存带宽 / 频率 / 调度支配，一次 `fcntl` 的间接成本被噪声淹没，既不能断言「系统调用不污染缓存」，也不能断言「污染多少」，只验证测量方法与相对关系 | 是（§5 回填 3 次中位数与逐表结论；§4.2 间接成本维持「文献 / 经验值，本机不作定量结论」） |

## 8. 参考

**仓库内已核实链接（复用；man7.org / docs.kernel.org / kernelnewbies.org 及 Apple / ARM 文档为仓库既有已核实来源体系，本轮引用日期 2026-11-13）**

- [man: vdso(7)](https://man7.org/linux/man-pages/man7/vdso.7.html)、[syscall(2)](https://man7.org/linux/man-pages/man2/syscall.2.html)、[clock_gettime(2)](https://man7.org/linux/man-pages/man2/clock_gettime.2.html)（man7.org/linux/man-pages 体系，与仓库内已核实的 [mmap(2)](https://man7.org/linux/man-pages/man2/mmap.2.html) 等同源，见 [virtual-memory-tlb §8](../virtual-memory-tlb/README.md)）
- [docs.kernel.org](https://docs.kernel.org/)（内核文档；仓库内已核实的具体页面见 [virtual-memory-tlb §8](../virtual-memory-tlb/README.md) 的 `transhuge.html` / `hugetlbpage.html` 与 [context-switch-affinity §8](../context-switch-affinity/README.md) 的 `sched-rt-group.html` / `sched-eevdf.html` / `no_hz.html`）
- [KernelNewbies: Linux 6.6](https://kernelnewbies.org/Linux_6.6) / [Linux 6.12](https://kernelnewbies.org/Linux_6.12)（仓库内已核实，见 [context-switch-affinity §8](../context-switch-affinity/README.md)）
- [Apple: mach_absolute_time](https://developer.apple.com/documentation/kernel/1462446-mach_absolute_time)（仓库内已核实，见 [timing-counters §8](../../arch/timing-counters/README.md)）、[ARM DDI 0487（`CNTVCT_EL0` / `CNTFRQ_EL0`）](https://developer.arm.com/documentation/ddi0487/latest/)（同上）
- Ulrich Drepper, *What Every Programmer Should Know About Memory*（缓存 / TLB 成本经典参考，已在 [context-switch-affinity §8](../context-switch-affinity/README.md) 引用）

**新引入、未联网复核的链接（[未核实]）**

- Linux 内核源码与文档中关于 vDSO 数据页 / `__vdso_clock_gettime` 实现、`arch/x86/entry/vdso/`、`Documentation/` 具体页面路径，以及 macOS commpage 布局、KPTI / Spectre 缓解、`io_uring` / `SO_BUSY_POLL` 官方文档的具体 URL —— **[未核实]：本轮未联网复核具体 URL 与版本，仅按通用技术文档名称列出，不作为本机实测依据**（与 [kernel-bypass §8](../../low-latency/kernel-bypass/README.md) 的 `[未核实]` 处理一致）。

**互链关联知识点**

- [上下文切换、调度与 CPU 亲和性](../context-switch-affinity/README.md)（唤醒 / 切换成本，已展开）、[虚拟内存：页表、TLB 与缺页中断](../virtual-memory-tlb/README.md)（页表 / TLB，已展开）
- [计时与计数器](../../arch/timing-counters/README.md)（时钟源，已展开）、[延迟测量](../../low-latency/latency-measurement/README.md)（测量方法论，已展开）、[内核旁路与网卡调优](../../low-latency/kernel-bypass/README.md)（把整条内核路径移走，已展开）
- [os 模块索引](../README.md)、[research/03 技术栈考点地图](../../../research/03-tech-stack-map.md)、[research/01 量化私募 C++ 开发岗 JD 分析](../../../research/01-jd-quant-cpp.md)、[research/02 核心系统岗 JD 分析](../../../research/02-jd-core-system.md)
- 关联真题：[interview 索引](../../../interview/README.md)（待拆解，不虚构具体公司 / 题目 / 来源）
- [文件 IO 与 page cache](../file-io-page-cache/README.md)（已展开，`write` / `fsync` 尾刺的实测见其 §5）
