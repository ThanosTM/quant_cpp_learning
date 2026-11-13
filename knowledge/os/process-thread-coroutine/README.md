# 进程 / 线程 / 协程与 fork 写时复制（Process, Thread, Coroutine & Copy-on-Write）

> 模块: os ｜ 状态: expanded ｜ 深度: L2 ｜ 创建: 2026-11-13 ｜ 更新: 2026-11-13
> 依据: [research/03 技术栈考点地图 §4](../../../research/03-tech-stack-map.md) 把 os 模块「虚拟内存、页表与 TLB」「上下文切换、调度与 CPU 亲和性」列为 P0 考点，[os 模块 P0 规划](../README.md) 把「进程 / 线程 / 协程、fork 与写时复制」列为低延迟主线第 1 站；[research/01 量化私募 C++ 开发岗 JD 分析 §2](../../../research/01-jd-quant-cpp.md) 明确要求熟练运用 Linux「epoll、进程调度、内存管理」。本知识点是「一次切换 / 一次缺页到底贵在哪」的成本分层前置。

## 1. 一句话定位

进程（process）、线程（thread）、协程（coroutine）是三个**不同层级的执行流抽象**：进程是资源容器（独立地址空间 address space、文件描述符 file descriptor 表、信号处理），线程是内核调度单位（共享地址空间、各有内核栈与寄存器上下文），协程是用户态协作式切换（coroutine，共享承载线程、只换用户态栈与少量寄存器）；**成本分层的根源是三点——谁负责保存/恢复上下文、是否进入内核、是否更换地址空间**：协程都不做、线程进内核但不换地址空间、进程两者都做，所以创建与切换成本依次升高。量化交易系统的结论：热路径的线程模型（绑核、无锁、避免阻塞）与进程布局（隔离、崩溃半径、预热阶段创建）在启动时定死，交易时段禁止 `fork`；协程适合 IO 密集与生成器，不适合 CPU 密集或需要真并行的策略计算。

## 2. 为什么面试官爱问

- **区分度在「机制」而非名词**：一句「fork 之后父子内存是不是复制了一份」就能筛掉只会背「COW 是写时复制」的人——能答出「fork 只复制页表、页表项（PTE）置只读、任一方写才触发 minor fault（次缺页）复制物理页」，再补一句「多线程进程 fork 只复制调用线程」的，通常真的踩过坑。
- **与岗位直接相关**：行情、策略、下单是绑核线程，日志、回放、风控常是独立进程；「交易时段为什么不能 fork」「线程数为什么不能多于核数」「协程能不能进策略计算」都是核心系统岗的日常判断，直接连着尾延迟（tail latency, p99）与崩溃隔离。
- **经典追问链**：`fork 之后父子内存是不是复制了一份` → `COW 缺页为什么进尾延迟` → `多线程程序里 fork 为什么危险` → `协程为什么比线程快` → `既然协程快为什么不能替代线程做策略计算` → `vfork / posix_spawn / atfork 各解决什么`。这条链把进程、内存、调度、并发模型串成一张网。

## 3. 前置知识

- [虚拟内存：页表 / TLB / 缺页中断](../virtual-memory-tlb/README.md)（写时复制、minor/major fault、TLB shootdown、大页；已展开）
- [上下文切换、调度与 CPU 亲和性](../context-switch-affinity/README.md)（切换成本拆分、唤醒/调度、绑核与隔离核；已展开）
- [内存池与热路径分配规避](../../low-latency/memory-pool/README.md)（fork 后 malloc / 锁的风险；其它模块）
- [os 模块索引](../README.md)（P0 规划与低延迟主线）

> 本文可独立阅读：涉及的前置概念会在正文就地解释；深入机制再跳转对应知识点。

## 4. 核心讲解

### 4.1 三层抽象与内核视角：从 `clone` 参数看进程与线程

Linux 内核里**没有严格的「进程对象」与「线程对象」之分**，进程和线程都是同一个调度实体 `task_struct`；区别完全由 `clone(2)` 系统调用的 `flags` 决定：

| `clone` 标志 | 含义 | 不带该标志 | 带上该标志 |
|---|---|---|---|
| `CLONE_VM` | 是否共享地址空间（`mm_struct`） | 复制/独立页表 → 进程 | 共享页表 → 线程 |
| `CLONE_FS` | 是否共享文件系统上下文（`fs_struct`，根/当前目录） | 独立 | 共享 |
| `CLONE_FILES` | 是否共享文件描述符表（`files_struct`） | 复制一份 | 共享 |
| `CLONE_SIGHAND` | 是否共享信号处理（`signal_struct`） | 独立 | 共享 |

- 四个标志**全带上**（`pthread_create` 底层大致如此）→ 共享上述资源、各有一个 `task_struct` 与内核栈 → **新线程**。
- 四个标志**全不带**（`fork()` ≈ `clone(SIGCHLD)`）→ 复制/独立资源容器 → **新进程**。
- 每个 `task_struct` 有自己的内核栈与寄存器上下文，是调度器（scheduler）的最小单位；协程不对应任何 `task_struct`，**内核根本看不见它**。

一句话对齐三者：**进程 = 资源容器，线程 = 容器里的内核调度单位，协程 = 线程内部由用户态运行时调度的执行流（用户态栈 + 寄存器切换）**。

```text
 ┌────────────────────────────── 进程 P（资源容器）───────────────────────────────┐
 │  mm_struct(地址空间/页表)   files_struct(fd 表)   fs_struct   signal_struct      │
 │  ┌──────────────┐   ┌──────────────┐   ┌──────────────┐                       │
 │  │ 线程 T1       │   │ 线程 T2       │   │ 线程 T3       │  ← 各一个 task_struct │
 │  │ 内核栈+寄存器 │   │ 内核栈+寄存器 │   │ 内核栈+寄存器 │    内核调度单位        │
 │  │ ┌──────────┐  │   │              │   │              │                       │
 │  │ │协程 C1 C2│  │   │              │   │              │  ← 用户态栈+寄存器切换  │
 │  │ │协作式切换│  │   │              │   │              │    内核不可见          │
 │  │ └──────────┘  │   │              │   │              │                       │
 │  └──────────────┘   └──────────────┘   └──────────────┘                       │
 └───────────────────────────────────────────────────────────────────────────────┘
   clone(CLONE_VM|CLONE_FS|CLONE_FILES|CLONE_SIGHAND)  → 线程（共享上述结构）
   clone(SIGCHLD) / fork()                             → 进程（复制/独立上述结构）
```

### 4.2 成本结构表：贵在哪三层

| 维度 | 进程 | 线程 | 协程 |
|---|---|---|---|
| 创建 / 销毁 | 复制页表与 fd 表等资源，`fork` 还带后续 COW 缺页 | 分配内核栈 + `task_struct` + 用户栈，要进内核 | 用户态分配协程帧（coroutine frame，通常在堆），不进内核 |
| 切换 | 换页表基址、TLB/缓存冷启动、调度器记账，最贵 | 不换地址空间，只保存/恢复寄存器与内核栈，仍进内核调度 | 只保存/恢复少量寄存器 + 换用户态栈指针，本质是函数跳转 |
| 地址空间 | 独立 `mm_struct`，隔离最好 | 共享 `mm_struct` | 共享承载线程的地址空间 |
| TLB / 缓存 | 换页表基址触发 TLB 失效（PCID/ASID 缓解），冷启动最贵 | 同进程切换 TLB 基本保留 | 完全不换页表，无 TLB 失效 |
| 栈内存占用 | 独立，默认数 MB 级 | 每线程独立栈（默认数 MB），线程多了累加大 | stackful 每协程独立栈 / stackless 每协程一个帧，KB 级起 |
| 通信与同步 | 进程间通信（IPC：管道、共享内存、socket），显式且成本最高 | 共享内存 + 锁/原子/条件变量，必须处理数据竞争 | 单线程内无需同步；跨线程调度协程时仍需同步 |

**量级（以下均为文献 / 经验值，非本机实测；本机实测见 §5）**：进程 / 线程创建约数十 µs 量级（`fork` 带大地址空间更贵），协程创建约几十 ns ~ 亚 µs（含协程帧的堆分配）；线程切换直接成本约亚 µs ~ 数 µs，算上唤醒排队与缓存冷启动的尾延迟可到数十 ~ 数百 µs；协程切换约纳秒 ~ 亚 µs 量级。

- **为什么协程切换可以做到纳秒级**：它只保存/恢复程序计数器、栈指针与少量寄存器，切的是**同一地址空间内的用户态栈**，本质是一次间接函数跳转 + 状态机跳转——没有系统调用（system call）、没有内核调度、不换页表、不触发 TLB shootdown、不刷缓存。
- **为什么进程切换贵**：要换页表基址（x86 的 CR3 / ARM 的 TTBR），TLB 与缓存冷启动，工作集越大间接成本越高；现代 CPU 用 PCID/ASID 减少整 TLB 失效，但不是零成本。直接成本与线程相近，**差异主要来自地址空间与缓存/TLB 冷启动**，详见 [上下文切换 §4.1](../context-switch-affinity/README.md) 与 [虚拟内存 §4.2](../virtual-memory-tlb/README.md)。

> 区分度提醒：直接切换成本常常不是最贵的，**间接成本（缓存/TLB 冷启动）+ 排队成本（唤醒后等调度）**才是 p99 主角，与 [上下文切换 §4.1](../context-switch-affinity/README.md) 的结论一致。

### 4.3 fork 与写时复制（COW）：页表复制、PTE 只读、写才缺页

**写时复制（Copy-on-Write, COW）完整机制**：`fork` 复制的是 `task_struct` 与**页表（不是物理内存）**，把父子双方的 PTE 都标为**只读**，物理页保持共享；此后父子任何一方写这一页，都会触发一次 minor fault（写保护缺页），内核才分配新物理页、把旧页内容复制过去、把写入方的 PTE 改成可写指向新页，另一方仍指向旧页。

```text
 fork 前（父）              fork 后（父子共享，PTE 均只读）          任一方写该页
  VMA ─ PTE(RW) ─> 物理页 P     父 PTE(RO) ─┐                     写 PTE(RO) 的页
                                子 PTE(RO) ─┴──> 同一物理页 P            │
                                                                         ▼
                                                            #PF 写保护(minor fault)
                                                                         │
                                                    内核: 分配新页 P'、复制 P→P'
                                                    写入方 PTE 改为 RW → P'
                                                    另一方 PTE 仍 RO → P
                                                    返回用户态，重新执行那条写指令
```

- **fork 本身**：复制页表（地址空间越大越贵）+ 改映射触发 TLB shootdown（核间 IPI 同步）+ 之后每一页首次写都变成一次 minor fault 并进内核。它**不复制物理内存**，这是与「fork 会复制全部内存」误区的分水岭，见 [虚拟内存 §4.3](../virtual-memory-tlb/README.md)。
- **`vfork`**：连页表都不复制、父子共享地址空间、父进程挂起直到子进程 `exec` 或 `_exit`；子进程不能返回、不能改栈，极易出错，现代代码基本不用。
- **`posix_spawn`**：把「fork + exec」这一常见组合在 libc / 内核层合并优化，避免复制大进程的页表；代价是只能用受限的属性/文件动作描述子进程，不能像 fork 那样在子进程里任意跑代码。macOS 上系统级派生进程更常用它。
- **低延迟系统为什么禁止交易时段 `fork`**：① 页表复制 + 后续 COW 缺页让每一页首次写都进内核（µs 级、且抖动）；② 改映射触发 TLB shootdown；③ 缓存/TLB 冷启动；④ 内存分配器与锁的状态在子进程里不一致。**结论：所有进程/线程在预热阶段创建，交易时段不改地址空间、不 fork、不动态建线程**，见 [虚拟内存 §4.4](../virtual-memory-tlb/README.md) 与 [上下文切换 §4.6](../context-switch-affinity/README.md)。
- **多线程进程里 `fork` 为什么危险（重点）**：
  - `fork` **只复制调用 `fork` 的那一个线程**，其它线程在子进程里凭空消失；
  - 被其它线程持有的互斥锁，在子进程里永远停在「已锁」状态（持有者不存在了），子进程一旦 `malloc`、加锁、用 `iostream` 就可能死锁——尤其分配器内部有全局锁；
  - `pthread_atfork` 提供 `prepare` / `parent` / `child` 三个 handler 让库在 fork 前后解锁、重初始化，但难写全、第三方库不一定注册，不能当保命符；
  - **黄金法则**：`fork` 后子进程只调用 async-signal-safe 函数，尽快 `exec` 或 `_exit`。本目录 example 实验一/三的子进程正是只做 `getrusage` / `clock_gettime` / `write` / `_exit`，且把 `fork` 全部放在「无其它活跃 `std::thread`」阶段（规避 macOS 多线程 fork 风险）。
  - 本机 macOS **没有 glibc**（无 glibc 的 malloc 锁语义，也**没有 `malloc_usable_size` 语义**、**没有 `/proc/self/status`**），但 libmalloc 与第三方库仍有锁，风险同理；相关 Linux 内部实现均用条件编译占位，见 §4.7。

### 4.4 协程机制：stackful / stackless 与 C++20 三件套

协程是用户态「可挂起 / 可恢复」的函数，调度由运行时或程序员控制，**不进内核**。

- **有栈协程（stackful coroutine）**：每个协程有独立完整用户栈（如 boost::context / 纤程），可在任意嵌套调用处挂起，切换 = 换栈指针 + 寄存器；栈内存占用大、协程数量受限。
- **无栈协程（stackless coroutine，C++20 采用）**：协程状态编译成堆上（或经优化后内联）的一个**协程帧**，只保存跨挂起点的局部变量与状态机序号；只能在本函数体内挂起；内存占用小、可开很多，但不易在深层调用栈中间挂起。

**C++20 协程三件套**（本目录 example 用它手写最小 generator，不依赖 `<generator>`）：

| 部件 | 作用 |
|---|---|
| `promise_type`（promise） | 定义协程行为：`initial_suspend` / `final_suspend` / `yield_value` / `return_void` / `get_return_object` / `unhandled_exception`；`co_yield v` 会被翻译成 `co_await promise.yield_value(v)` |
| `coroutine_handle`（句柄） | 指向协程帧的非拥有句柄：`.resume()` 恢复、`.destroy()` 销毁、`.done()` 判断是否结束 |
| `awaiter`（等待体，如 `std::suspend_always` / `std::suspend_never`） | `await_ready` / `await_suspend` / `await_resume` 三方法决定「是否挂起、挂起后由谁恢复、恢复时返回什么」 |

**`co_yield` 的挂起恢复流程**：执行到 `co_yield v` → `yield_value(v)` 存值 → `std::suspend_always` 令协程挂起，控制权回到调用 `resume()` 的一方；下次 `resume()` 从挂起点继续，直到下一个 `co_yield` 或 `co_return`。**全程是同一线程内的一次函数跳转**：无系统调用、无内核调度、无地址空间切换，这解释了 §4.2 的纳秒级量级。

- **单线程内并发（concurrency）**：多个协程在一个线程上交错执行，实现协作式多任务（cooperative scheduling）；注意这是「并发」不是「并行（parallelism）」——同一时刻只有一个协程在跑。
- **为什么适合 IO 密集与生成器**：等 IO 时挂起、把线程让给别的协程，用少量线程扛大量连接；惰性产出、按需计算的生成器天然贴合 `co_yield`。
- **为什么不适合 CPU 密集或需要真并行的策略计算**：① 单线程、没有真并行，多核吃不到；② 挂起点阻止内联与向量化，紧密数值循环里比直接循环慢（本目录 example 实验四的**负收益配置**，见 §5）；③ 协程帧默认经全局 `operator new` 在堆上分配，创建并非零成本（实验一，见 §5）；④ 协程里若调用阻塞式系统调用，卡住的是整个承载线程，所有协程一起停。CPU 密集应直接用紧密循环 + 多线程 + 绑核，见 [上下文切换](../context-switch-affinity/README.md)。
- **测量陷阱**：Apple clang 会把「可分析、全在同一翻译单元」的 generator 做协程消除 / 内联，把它降维成普通循环；本目录 example 用 `NOINLINE` 的 `next()` / `value()` 保留真实的 resume/suspend 成本（见 §5「怎么读这些数」）。

### 4.5 工程选型与反向思考

| 维度 | 进程 | 线程 | 协程 |
|---|---|---|---|
| 隔离性 / 崩溃半径（blast radius） | 最好：一个崩不拖垮其它 | 差：任一段错误整进程退出 | 差：同线程内，异常/错误会传播 |
| 共享数据 | 需显式 IPC / 共享内存 | 天然共享，需同步 | 天然共享（单线程时无需同步） |
| 并行度 | 多进程可利用多核 | 可利用多核 | 单线程内无真并行 |
| 切换成本 | 最高 | 中 | 最低 |
| 调试 / 可观测 | 边界清晰，崩溃转储易分 | 数据竞争难复现 | 栈被切碎、异步调用栈难追 |

**选型结论**：要崩溃隔离、独立重启、独立资源配额 → **进程**（日志、行情回放、离线回测、风控沙箱）；要真并行、共享订单簿、低延迟热路径 → **线程**（绑核 + 无锁队列 + 预热创建）；要海量并发 IO 连接 / 惰性生成器 / 状态机 → **协程**。常见组合是「**一个核一个线程、线程内多个协程**」：协程把 IO 等待与计算交错，线程负责吃满核。

**绑核与线程模型联动**：线程数超过物理核数只会增加切换与调度，不会增加并行度；本机 12 核、无 SMT（见 §4.7），热路径线程数应 ≤ 核数并绑核（`taskset` / `sched_setaffinity` / `isolcpus`，见 [上下文切换 §4.4](../context-switch-affinity/README.md)）。多进程模型同样要绑核与隔离，避免进程间互相抢占。

**反模式清单**：

1. 交易时段 `fork` 或动态创建线程（应在预热阶段做完，见 §4.3）；
2. 线程数 = 请求数 / 远多于物理核（上下文切换吞掉吞吐）；
3. 用协程做 CPU 密集的策略计算（无真并行、阻止向量化，见实验四负收益，§5）；
4. 多线程进程里 `fork` 后在子进程用 `malloc` / 锁 / `iostream`（死锁，见 §4.3）；
5. 协程里调用阻塞式系统调用（卡住整个承载线程），协程必须配非阻塞 IO；
6. 只加线程数却不绑核、不隔离（跨核迁移与缓存冷启动抵消收益，见 [上下文切换 §4.5](../context-switch-affinity/README.md)）。

### 4.6 量化交易场景映射与常见误区

| 链路 | 执行流形态 | 关注点 |
|---|---|---|
| 行情接收 | 独占核的线程（或内核旁路）；连接密集时可在线程内用协程折叠 IO | busy-poll、无锁分发、避免唤醒抖动，见 [内核旁路](../../low-latency/kernel-bypass/README.md) |
| 策略计算 | 绑核线程，纯 CPU 紧密循环 | 不用协程、不阻塞、缓存友好、热路径零分配 |
| 下单网关 | 独占核线程 | p99.9、避免日志 / `fsync` 进热路径 |
| 日志 / 回放 / 风控 | 独立**进程** | 崩溃隔离、异步、崩了不拖垮交易主进程 |
| 预热阶段 | 主线程一次性创建线程/进程、预触页、锁页、绑核 | 交易时段零 `fork`、零线程创建、零缺页，见 [虚拟内存 §4.4](../virtual-memory-tlb/README.md) |

**常见误区清单**：

- **「fork 会复制全部内存」**：错。`fork` 复制页表、不复制物理内存，物理页父子共享且 PTE 置只读；只有写才 COW 复制（§4.3，本机对照见 §5 实验三）。
- **「协程一定更快」**：错。更快的是创建/切换与 IO 等待；CPU 密集紧密循环里反而更慢（实验四负收益，见 §5），且单线程没有真并行（§4.4）。
- **「线程越多越好」**：错。超过物理核数只增加调度 / 切换 / 缓存污染；本机 12 核无 SMT（§4.7），见 [上下文切换 §4.5](../context-switch-affinity/README.md)。
- **「fork 后能随便用 malloc/锁」**：错，尤其多线程进程。`fork` 只复制调用线程，其它线程持有的锁在子进程里永不释放，`malloc` / 加锁可能死锁；`fork` 后只应调用 async-signal-safe 函数并尽快 `exec` / `_exit`（§4.3）。
- **「协程不需要同步」**：只在单线程内成立；把协程跨线程迁移调度时，共享状态仍需同步（§4.2、§4.4）。

### 4.7 本机平台限制（诚实标注）

本机 Apple M2 Pro / macOS 26.5.1（Darwin 25.5.0）/ arm64 / Apple clang 17 / 12 核（无 SMT）/ 16 KB 页 / 128B 缓存行 / 统一内存（UMA，无 NUMA）：

- **没有** `/proc`（故无 `/proc/self/status` 的 `Threads:` / `VmRSS:`）、**没有**把 `clone(2)` 作为公开系统调用直接暴露给应用、**没有** Linux 的 `CLONE_VM` / `CLONE_FS` / `CLONE_FILES` / `CLONE_SIGHAND` 这组参数、**没有** glibc（也无 `malloc_usable_size` 语义）、**没有**硬绑核、**没有** `perf` / PMU。
- **精细 RSS 拆分**：只能拿到 `getrusage(RUSAGE_SELF / RUSAGE_CHILDREN)` 的 `ru_maxrss` / `ru_minflt` / `ru_majflt` 与 `sysconf(_SC_PAGESIZE)` / `_SC_NPROCESSORS_CONF` 这类粗粒度信息；且 macOS 的缺页统计口径与 Linux 不同（本目录实验三里「只读」与「写入」的 minflt 读数相同，见 §5），**不能用它精确判定 COW 缺页计数**。
- 因此本知识点**只能做「机制对照实验」**：用 `fork` + 管道 + `getrusage` 对照 COW、用 `std::thread` + 管道 ping-pong 对照内核调度、用 `std::coroutine_handle` 手写 generator 对照用户态切换、用 `sysconf` 探测本机真实可用信息。
- §4.1 的 `task_struct` / `clone` flags、§4.3 的 COW 内核路径、§4.2 的全部量级数字，**均为 Linux 文献 / 经验量级，非本机实测**；example 中的 Linux-only 特性用 `#if defined(__linux__)` 占位，本机 macOS **不可用、未验证**，程序如实打印。
- **本机测不出来、不编数字**：真实 Linux `clone(CLONE_*)` 行为、`/proc/self/status` 的 `Threads` / `VmRSS`、Linux COW 的精确 minor fault 计数、硬绑核后的切换成本差异、NUMA 远程内存惩罚。

## 5. Example 说明

```bash
g++ -std=c++20 -O2 -Wall -o /tmp/os_ptc example.cpp && /tmp/os_ptc
# 产物一律输出到 /tmp（本 Agent 用 -o /tmp/os_ptc），不在仓库目录留下编译产物
```

**本机环境**：Apple M2 Pro / macOS 26.5.1（Darwin 25.5.0）/ arm64 / Apple clang 17 / 12 核（无 SMT）/ 16 KB 页 / 128B 缓存行 / 统一内存无 NUMA。example 以 `g++ -std=c++20 -O2 -Wall` 编译 **0 警告**，3 次正式运行退出码全为 0（校验和 PASS、全局超时兜底未触发）。每个性能实验 `warmup + 程序内 5 次取中位数`，再**整体 3 次运行取中位数**（原始输出：`/tmp/os_bench_process-thread-coroutine_r{1,2,3}.txt`）。固定迭代次数、不死等、全局 `alarm(18)` 超时兜底，单次完整运行远小于 20 秒。关键结果每行形如 `EXPn key value unit`，结尾 `== SUMMARY ... == SUMMARY END ==` 原样汇总一次。

**四个实验的设计与观察点**：

1. **实验一 创建/销毁成本**：`std::thread` 空任务创建+`join`、`fork()`+`waitpid()`（子进程立即 `_exit(0)`，且刻意放在任何线程创建之前以规避 macOS 多线程 fork 风险）、手写 C++20 generator 的创建+消费+销毁，输出 ns/op。观察「协程 ≪ 线程 ≪ fork」的分层，并注意 C++20 无栈协程帧默认在堆上分配。
2. **实验二 切换成本**：N 次「线程管道 ping-pong」（一个往返含 2 次阻塞切换 + 4 次系统调用）vs「协程 resume/suspend 往返」vs「noinline 普通函数调用基线」，输出 ns/次与相对倍率。观察线程切换含内核调度/唤醒/系统调用，而协程只是同线程内函数跳转。
3. **实验三 fork 与 COW**：父进程 `mmap` 并预触 48 MB 匿名内存，每轮 `fork` 两个子进程分别做 (a) 全页只读扫描、(b) 逐页写入触发 COW；子进程用 `getrusage(RUSAGE_SELF)` 统计 minor/major faults 与耗时，经管道回传父进程；父进程另用 `RUSAGE_CHILDREN` 交叉验证，子进程校验和必须 PASS。验证「fork 不复制物理内存、写入才额外花钱」。
4. **实验四 协程 vs 普通循环 / 负收益配置**：generator 产出 100 万个整数，对比 (a) 手写 generator、(b) 直接 `for` 循环累加、(c) `std::function` 回调（类型擦除）；三条路径共用同一业务计算与 volatile 混合值防闭式优化，校验和必须一致（打印 PASS/FAIL）。**负收益配置**：协程与回调在纯 CPU 密集累加里都明显慢于直接循环，如实打印倍率并注释解释原因（挂起点阻止内联/向量化、帧在堆；回调是间接调用 + 过度抽象）。
5. **平台占位实验**：Linux 下用 `#if defined(__linux__)` 读 `/proc/self/status` 的 `Threads:` / `VmRSS:` 并打印 `clone` 标志说明；macOS 下打印「本机 macOS 不可用、未验证」，并用 `getrusage` / `sysconf` 探测本机真实可用信息（页大小、核数等）。

**量级预期（预期 / 文献量级，非本机实测）**：创建/销毁 协程 ≪ 线程 ≪ `fork`+`waitpid`；切换 普通函数调用 ≲ 协程 resume/suspend ≪ 线程 ping-pong；COW 只读接近「零额外复制」、逐页写入触发缺页且明显更慢，`fork` 本身只复制页表；负收益 纯累加里 generator 与 `std::function` 都慢于直接 `for` 循环。以上均为**预期 / 文献量级，非本机实测**，具体数字见下方「本机实测」小节（见下表）。

### 本机实测

**实测口径**：Apple M2 Pro / macOS 26.5.1（Darwin 25.5.0）/ arm64 / Apple clang 17 / 12 核（无 SMT）/ 16 KB 页 / 128B 缓存行 / 统一内存无 NUMA；`g++ -std=c++20 -O2 -Wall` 编译 **0 警告**。下表为**整体 3 次运行取中位数**（median）：对 `== SUMMARY ... == SUMMARY END ==` 内每条 `EXPn key value unit` 取该文件中最后一次出现的数值，3 个数排序取中间；「3 次范围」列展示方差（variance）。原始输出 `/tmp/os_bench_process-thread-coroutine_r{1,2,3}.txt`，**所有数字均来自这 3 个文件**。

#### 平台探测

| 指标 | 3 次中位数 | 3 次范围 | 单位 |
|---|---|---|---|
| `sysconf(_SC_PAGESIZE)` | 16384 | 16384~16384 | B |
| `sysconf(_SC_NPROCESSORS_CONF)` | 12 | 12~12 | cores |
| `/proc/self/status`、`clone(2)` 直接暴露、`CLONE_*` 参数 | 本机 macOS 不可用、未验证 | 3 次一致 | — |

> 平台注记「本机 macOS 不可用、未验证」「无 glibc、无 `malloc_usable_size` 语义、无 `/proc/self/status`」3 次一致。探测行的粗粒度数值 3 次并不完全一致：`ru_maxrss` = 1425408 / 1441792 / 1425408、`ru_minflt` = 317 / 318 / 317、`ru_majflt` = 1 / 1 / 1（如实列出，属进程启动状态差异，不影响任何 `EXPn` 指标）。

#### 实验一：创建 / 销毁成本

| 配置 | 3 次中位数 (ns/op) | 3 次范围 (ns/op) |
|---|---|---|
| `fork()` + `waitpid()`（子进程立即 `_exit(0)`） | 528205.0 | 513740.0~562355.0 |
| `std::thread` 创建 + `join`（空任务） | 16454.0 | 15827.5~18044.5 |
| 手写 C++20 generator 创建 + 消费 + 销毁 | 39.9 | 38.4~40.0 |

- 排序 `coro_create` ≪ `thread_create` ≪ `fork_wait` 3 次稳定；`fork_wait` 三次单调上升（513740.0→528205.0→562355.0）、`thread_create` 非单调（16454.0→15827.5→18044.5），绝对值波动已列入范围列，但方向未变。
- `fork` 最贵对应「复制页表 + 建子进程 + `waitpid` 回收」；协程最轻但仍非「零成本」——无栈协程帧默认经全局 `operator new` 在堆上分配。

#### 实验二：切换成本

| 配置 | 3 次中位数 (ns/次) | 3 次范围 (ns/次) |
|---|---|---|
| 线程管道 ping-pong | 4748.6 | 4631.6~4802.2 |
| 协程 resume/suspend 往返 | 2.8 | 2.8~2.8 |
| 普通函数调用（noinline 基线） | 0.9 | 0.9~0.9 |
| ping-pong / 协程 倍率 | 1708.1 x | 1681.2~1721.2 x |
| 协程 / 函数调用 倍率 | 3.0 x | 3.0~3.0 x |

- 线程切换进内核（睡眠→唤醒→调度 + 4 次系统调用），比协程用户态跳转贵 `pingpong_vs_coro_x` 中位数 1708.1 倍（3 次 1681.2~1721.2）；协程虽快，但仍比 noinline 普通函数调用慢 `coro_vs_func_x` 3.0 倍，因为要过协程帧状态机与 `coroutine_handle`。**「快 1708.1 倍」与「慢 3.0 倍」两个方向同时呈现，不单挑有利数字**。

#### 实验三：fork 与 COW

| 指标 | 3 次中位数 | 3 次范围 | 单位 |
|---|---|---|---|
| 匿名内存页数 | 3072 | 3072~3072 | pages |
| 父进程预触 minflt 增量 | 3072 | 3072~3072 | faults |
| 子进程只读 minflt | 3072 | 3072~3072 | faults |
| 子进程写入 minflt | 3072 | 3072~3072 | faults |
| 子进程只读 majflt | 0 | 0~0 | faults |
| 子进程写入 majflt | 0 | 0~0 | faults |
| 只读扫描耗时 | 2461.0 | 2343.0~2772.0 | us |
| 逐页写入耗时 | 6477.0 | 6268.0~7210.0 | us |
| 写入 / 只读 耗时比 | 2.6 x | 2.6~2.7 | x |
| `RUSAGE_CHILDREN` 累计 minflt | 131438.0 | 129637.0~131446.0 | faults |
| `RUSAGE_CHILDREN` 累计 majflt | 0 | 0~0 | faults |
| 子进程校验和 | PASS | 3 次一致 | — |

- **无收益 / 口径限制（显式标注）**：`cow_read_minflt` 与 `cow_write_minflt` 的 3 次中位数**都是 3072，读数完全相同**。本机 macOS 的 `getrusage` 把两者都记为「子进程首次建立映射」的缺页，**用 minflt 差值判定 COW 在本机完全无区分度（无收益配置）**，不能按 Linux（只读≈0、写入≈页数）解读。
- COW 的本机证据是**耗时**：逐页写入 6477.0 us、只读 2461.0 us，写入 / 只读 = 2.6 x（3 次 2.6~2.7，方向稳定），对应写时复制物理页 + 缺页处理；`majflt` 全为 0，说明没有磁盘 I/O。
- 只读 / 写入耗时绝对值在 3 次间波动明显（只读 2343.0~2772.0 us、写入 6268.0~7210.0 us），但「写入 > 只读」的方向 3 次一致。

#### 实验四：协程 vs 普通循环 / 负收益配置

| 配置 | 3 次中位数 (ns/op) | 3 次范围 (ns/op) | 备注 |
|---|---|---|---|
| 手写 generator | 2.8 | 2.8~2.8 | **负收益** |
| 直接 `for` 循环 | 0.6 | 0.6~0.6 | 基线 |
| `std::function` 回调（类型擦除） | 2.0 | 1.9~2.0 | **负收益** |
| generator / `for` 倍率 | 4.6 x | 4.5~4.9 | 负收益倍率 |
| `std::function` / `for` 倍率 | 3.3 x | 3.1~3.5 | 负收益倍率 |
| 三条路径校验和 | PASS | 3 次一致 | 一致值 18239216763170608672 |

- **负收益配置（显式标注）**：generator 与 `std::function` 在纯 CPU 密集累加里**都慢于直接 `for` 循环**，倍率 3 次中位数 4.6 x / 3.3 x，3 次全部 > 1（范围 4.5~4.9 / 3.1~3.5），方向稳定、无反转。原因：协程每次取值要 resume/suspend、过 `promise_type` / `coroutine_handle`、帧在堆上，挂起点阻止内联与向量化；`std::function` 是类型擦除（type erasure）的间接调用，编译器难以内联。
- 校验和 `18239216763170608672` 三条路径 3 次一致（PASS），证明三条路径做了完全相同的业务计算，差异只来自执行流抽象本身。

#### 非数值项一致性

| 项 | 3 次结果 |
|---|---|
| `EXP4 checksum_all` | PASS / PASS / PASS → **3 次一致** |
| 实验三子进程校验和 | PASS / PASS / PASS → **3 次一致** |
| 平台占位「本机 macOS 不可用、未验证」 | **3 次一致** |
| 全局 `alarm(18)` 超时兜底 | 3 次均未触发 |

#### 方向稳定性与如实记录

- 3 次里**没有负值指标**；`pingpong_vs_coro_x`、`coro_vs_func_x`、`generator_vs_for_x`、`stdfunction_vs_for_x`、`cow_write_read_us_x` 这 5 个倍率指标**3 次全部 > 1，方向稳定、无反转**。
- 绝对值存在方差但排序不变：`fork_wait` 三次单调上升（513740.0~562355.0）、`thread_create` 非单调（15827.5~18044.5）、`cow_read_us`（2343.0~2772.0）、`cow_write_us`（6268.0~7210.0）、`children_cumulative_minflt`（129637.0~131446.0）、`EXP4 std_function`（1.9~2.0）均在 3 次间波动；已全部列入各表「3 次范围」列，未抹去、未只挑有利的一次。

**怎么读这些数**：

- 看**相对倍率与数量级**，不看绝对 ns；不同平台、负载、频率下绝对值会变。
- 实验二：`coro_resume` 与 `func_call` 都在用户态，差距来自「协程帧状态机 + 帧在堆 + 挂起点阻止内联」；`thread_pingpong` 与它们的巨大差距来自进内核、唤醒/调度与系统调用。若不加 `NOINLINE`，Apple clang 会把 generator 消除成普通循环，测到失真的低值。
- 实验三：本机 macOS 的 `getrusage` minflt 口径把「只读」与「写入」都记为约等于页数（子进程首次建立映射），**读数相同，不能用 minflt 差值判定 COW**；真正证明 COW 的是写入耗时显著高于只读（复制物理页）以及「fork 前后内存没有被整体复制」的机制推理。Linux 上通常只读 ≈ 0、写入 ≈ 页数。
- 实验四：三条路径校验和必须一致（PASS）；倍率 > 1 即为负收益，协程 / 回调路径的价值不在这个场景。
- 所有 Linux 内部实现数字均为文献量级，**结论是相对关系与测量方法，不是可外推到生产环境的绝对数字**（见 §4.7）。
- **成本分层（以下均为本机实测中位数）**：创建/销毁 `fork_wait` 528205.0 ns/op ≫ `thread_create` 16454.0 ns/op ≫ `coro_create` 39.9 ns/op；切换 `thread_pingpong` 4748.6 ns/次 ≫ `coro_resume` 2.8 ns/次 > `func_call` 0.9 ns/次。三组数字只说明「谁保存/恢复上下文、是否进内核、是否换地址空间」这三层在本机的相对关系，不是可移植的常数。
- **COW 为什么写入更贵（本机实测）**：写入 6477.0 us vs 只读 2461.0 us（`cow_write_read_us_x` = 2.6 x），多出来的成本是写保护缺页后复制物理页；`majflt` 全为 0 说明没有磁盘 I/O。注意本机 `minflt` 两侧同为 3072、完全无区分度，所以**不能用缺页计数、只能用耗时**判定复制。
- **协程在 CPU 密集循环为什么是负收益（本机实测）**：`generator_vs_for_x` 4.6 x、`stdfunction_vs_for_x` 3.3 x，两者 3 次都 > 1；协程的优势在「不进内核的切换」与 IO 等待折叠，不在紧密数值循环，单线程也没有真并行。
- **严格区分「文献 / 经验量级」与「本机实测」**：§4.2 的成本量级、§4.3 的 `clone` flags 与 COW 内核路径、§4.6 场景表都是**文献 / 经验值，非本机实测**；本小节所有 `EXPn` 数字才是**本机 macOS 实测**。前者是机制解释，后者只用于验证相对关系，两者不能混用。
- **不可外推到 Linux 生产机**：本机 `fork` 绝对耗时、线程 ping-pong 的微秒数、COW 的 `minflt` 读数、协程帧成本，都受 Apple Silicon 调度、16 KB 页、统一内存与「无硬绑核」影响；Linux 生产机是 4 KB 页、可硬绑核 / 隔离核、不同调度器与 COW fault 口径，绝对值会变。能带走的只有「分层关系 + 测量方法 + 负收益判断」。

**方差控制与平台局限**：程序内 5 次中位数 + 整体 3 次中位数；macOS 无硬绑核、P/E 核与频率波动、后台负载会放大方差（尤其线程 ping-pong 的唤醒抖动与 `fork` 的 COW 缺页）。所有 `fork` 都放在「无其它活跃 `std::thread`」阶段，子进程只做 async-signal-safe 操作并尽快 `_exit`。本机测不出的效果（真实网卡、硬绑核、NUMA、Linux COW 精确计数）不编数字，见 §4.7。

- 本次为**整体 3 次取中位数**（`/tmp/os_bench_process-thread-coroutine_r{1,2,3}.txt`，各表附「3 次范围」列）；`fork_wait`（513740.0~562355.0）、`thread_create`（15827.5~18044.5）、`cow_read_us`（2343.0~2772.0）、`cow_write_us`（6268.0~7210.0）的波动来自 P/E 核与频率波动、后台负载，以及 macOS **无硬绑核**导致线程 / 子进程被调度到不同核，是本平台固有噪声，**不是指标方向变化**（5 个倍率指标 3 次全部 > 1）。
- `#if defined(__linux__)` 分支（读 `/proc/self/status` 的 `Threads:` / `VmRSS:`、打印 `clone` 标志说明）**本机 macOS 未编译、未验证**，3 次输出都如实打印「本机 macOS 不可用、未验证」；相关 Linux 内部实现数字全部停留在文献量级。
- COW 的 `getrusage` minflt 在 macOS 口径下**只读与写入读数相同（3072 / 3072），不能用来判定物理页是否复制**；这正是本知识点最需要如实标注的口径限制（见 §4.7、§7），Linux 上通常只读≈0、写入≈页数，两者不可互相外推。

## 6. 高频面试问答

| 问题 | 30 秒速答 |
|---|---|
| 进程、线程、协程差在哪？ | 进程=资源容器（独立地址空间），线程=内核调度单位（共享地址空间），协程=用户态协作式切换（内核不可见）；成本分层看「谁存上下文 / 是否进内核 / 是否换地址空间」 |
| Linux 内核里怎么区分进程和线程？ | 都是 `task_struct`；由 `clone()` 的 `CLONE_VM/FS/FILES/SIGHAND` 决定：全共享=线程，全独立=进程；`fork ≈ clone(SIGCHLD)` |
| fork 之后父子内存是不是复制了一份？ | 不是。fork 复制页表、PTE 置只读，物理页共享；任一方写才触发 minor fault 复制物理页（COW） |
| fork 本身贵在哪？ | 复制页表（地址空间越大越贵）+ TLB shootdown + 之后每页首次写都是一次 COW 缺页；不复制物理内存 |
| 为什么低延迟系统禁止交易时段 fork？ | 页表复制 + COW 缺页 + TLB shootdown + 缓存冷启动 + 锁/分配器状态不一致；进程/线程都在预热阶段创建 |
| 多线程程序里 fork 为什么危险？ | fork 只复制调用线程，其它线程持有的锁在子进程里永不释放，子进程 malloc/加锁可能死锁；`pthread_atfork` 可缓解但难写全；fork 后只调 async-signal-safe 函数并尽快 exec/_exit |
| vfork / posix_spawn 解决什么？ | vfork 不复制页表且父挂起（危险、少用）；posix_spawn 把「fork+exec」合并优化，避免复制大进程页表，语义受限 |
| 协程为什么比线程切换快？ | 只换用户态栈与少量寄存器，是同线程内一次函数跳转；不进内核、不换页表、不刷 TLB、不过调度器，理想可到纳秒级 |
| C++20 协程三件套是什么？ | `promise_type`（挂起/产出/返回）、`coroutine_handle`（resume/destroy/done）、`awaiter`（`suspend_always` 等三方法）；`co_yield` 翻译成 `co_await promise.yield_value` |
| 协程一定比线程/循环快吗？ | 不一定。优势在创建/切换与 IO 等待；CPU 密集紧密循环里挂起点阻止内联/向量化、单线程无真并行，反而更慢（见 §5 实验四负收益） |

## 7. 深度追问记录（落盘区）

学习过程中的自查 / 核对问题，按行追加；结论影响主文时同步改正文并注明。前四行来自本目录实现的机制与一次 smoke test 的定性观察；末行补充了正式 3 次基准（见 §5）的结论。

| 日期 | 问题 | 结论摘要 | 联动更新 |
|---|---|---|---|
| 2026-11-13 | 为什么初版 example 测到的 `coro_resume` / generator 快到接近普通函数调用？ | smoke test 观察到协程路径 ns/op 低到与 noinline 函数调用相当甚至更低，说明 Apple clang 把可分析的 generator 消除/内联成普通循环；给 `next()`/`value()` 加 `NOINLINE` 后恢复为真实 resume/suspend 成本 → 微基准必须先防编译器优化 | 是（§4.4、§5「怎么读这些数」） |
| 2026-11-13 | 本机能否用 `getrusage` 的 minflt 差值区分「COW 只读」与「COW 写入」？ | 不能。子进程只读与写入的 minflt 读数相同（macOS 记为子进程首次建立映射），但写入耗时显著更高（COW 复制物理页）→ 本机证据靠耗时而非 fault 计数；精确 COW 缺页计数需 Linux | 是（§4.3、§4.7、§5 实验三） |
| 2026-11-13 | 多线程进程 fork 后子进程为什么不能碰 malloc / 锁 / iostream？ | 实现的子进程只调用 `getrusage`/`clock_gettime`/`write`/`_exit` 等 async-signal-safe 操作并立即 `_exit`，这是「fork 只复制调用线程、其它线程持有的锁永久不释放」的直接工程对策，smoke test 全程无挂死 | 是（§4.3、§5 方差控制） |
| 2026-11-13 | 纯 CPU 累加里协程 / 回调相对直接循环的负收益来自哪几层？ | 实验四让三条路径共用同一 `mix_add` 业务计算 + volatile 混合值防闭式优化，校验和一致；generator 与 `std::function` 都慢于直接循环，分别对应「挂起点阻止内联/向量化 + 帧在堆」与「类型擦除间接调用」 | 是（§4.4、§4.5、§5 实验四） |
| 2026-11-13 | Linux 的 COW 精确 minor fault 计数、`clone(CLONE_*)` 真实行为、`/proc/self/status` 的 `Threads`/`VmRSS` 能否在本机验证？ | 不能。本机 macOS 无 `/proc`、无 `clone` 直接暴露、无 `CLONE_*` 参数，example 用 `#if defined(__linux__)` 占位并打印「本机不可用、未验证」；需 Linux 环境或查内核源码 → **待查证（缺 Linux 环境 / 需查内核源码）** | 否（§4.7、§5 平台占位） |
| 2026-11-13 | 正式 3 次基准里指标方向是否稳定、COW minflt 口径是否补证了此前结论？ | 3 次中位数显示 `fork_wait` 528205.0 ≫ `thread_create` 16454.0 ≫ `coro_create` 39.9 ns/op 分层稳定，5 个倍率指标 3 次全部 > 1（无负值 / 无反转）；绝对值在 3 次间有明显波动（`cow_read_us` 2343.0~2772.0、`fork_wait` 513740.0~562355.0），来自 P/E 核与无硬绑核。COW 的 read / write minflt 中位数同为 3072、读数完全相同，**补证并量化了「macOS 口径不能用 minflt 判定复制」**，COW 证据仍是写入耗时比 2.6 x | 是（§5 本机实测各表、方向稳定性与方差控制） |

## 8. 参考

**仓库内已核实、直接复用**（相对链接目标均已核对存在；核实日期 2026-11-13）：

- [research/03 技术栈考点地图 §4](../../../research/03-tech-stack-map.md)（os 模块 P0 考点、JD「进程调度 / 内存管理」）
- [research/01 量化私募 C++ 开发岗 JD 分析 §2](../../../research/01-jd-quant-cpp.md)（Linux「epoll / 进程调度 / 内存管理」高频加分项）
- [os 模块索引](../README.md)（P0「进程 / 线程 / 协程、fork 与写时复制」规划与低延迟主线第 1 站）
- [虚拟内存：页表 / TLB / 缺页中断](../virtual-memory-tlb/README.md)（COW、minor/major fault；其 §8 已核实 `getrusage(2)` / `mmap(2)` / `mlock(2)` 的 man7 链接与 THP / HugeTLB 内核文档）
- [上下文切换、调度与 CPU 亲和性](../context-switch-affinity/README.md)（切换成本、绑核、`isolcpus`；其 §8 已核实 docs.kernel.org 调度器文档）
- [内存池与热路径分配规避](../../low-latency/memory-pool/README.md)（fork 后 malloc / 锁风险；其它模块）
- Ulrich Drepper, *What Every Programmer Should Know About Memory*（[缓存 / TLB 经典参考](https://people.freebsd.org/~lstewart/articles/cpumemory.pdf)，已在 [虚拟内存 §8](../virtual-memory-tlb/README.md) 与 [内核旁路 §8](../../low-latency/kernel-bypass/README.md) 引用，核实日期 2026-11-03）

**本知识点新引入、未联网复核**（统一标 [未核实]）：

- man7.org：`clone(2)` / `fork(2)` / `vfork(2)` / `posix_spawn(3)` / `pthread_atfork(3)` / `getrusage(2)`；docs.kernel.org：进程与 COW 相关内核文档；cppreference：C++20 coroutine（`coroutine_handle` / `promise_type` / `co_yield`）
- **[未核实]：未联网复核具体 URL 与版本，仅按通用文档名称列出，不作为本机实测依据**；域名与路径格式沿用仓库内已核实的 man7.org / docs.kernel.org 引用体系，其中 `getrusage(2)` 的确切链接已在 [虚拟内存 §8](../virtual-memory-tlb/README.md) 核实并复用

**关联**：

- 关联知识点：[虚拟内存与 TLB](../virtual-memory-tlb/README.md)、[上下文切换与 CPU 亲和性](../context-switch-affinity/README.md)、[内核旁路](../../low-latency/kernel-bypass/README.md)、[内存池](../../low-latency/memory-pool/README.md)、[os 模块索引](../README.md)
- 关联真题：[interview 索引](../../../interview/README.md)，`interview/` 待拆解，不虚构具体公司 / 题目 / 来源
