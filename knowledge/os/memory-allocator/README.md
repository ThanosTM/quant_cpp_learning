# 内存分配器：malloc 底层与 glibc / tcmalloc / jemalloc（Memory Allocator Internals）

> 模块: os ｜ 状态: expanded ｜ 深度: L2 ｜ 创建: 2026-11-13 ｜ 更新: 2026-11-13
> 依据: JD「内存管理 / Linux 系统编程」（[research/01 §1、§2](../../../research/01-jd-quant-cpp.md)）；[research/03 技术栈考点地图](../../../research/03-tech-stack-map.md) §1「分配器 / 内存池 / placement new」与 §2「内存池与热路径分配规避」（HFT 题库 **Q20「memory pool」**）；os 模块 P0 规划「内存分配器：malloc 底层 / glibc / tcmalloc / jemalloc」及[低延迟主线第 6 站](../README.md)。

## 1. 一句话定位

`malloc`（内存分配器，Memory Allocator）**不是系统调用（system call）**：它是链接进进程的用户态（user space）库，先向内核「批发」大块虚拟地址，再按任意大小零售给应用；只有缓存用尽或遇到大对象时才经 `brk`/`mmap` 进内核，而 `malloc` 返回的只是虚拟地址（virtual address），**首次写入才由缺页（page fault）分配物理页（physical page）**。核心矛盾是：**通用分配器必须兼顾任意大小、任意线程、任意生命周期**（于是有锁、元数据、取整、合并、碎片），**而低延迟热路径要的是零分配、零锁、零缺页**——这两套目标天然冲突，这正是 [内存池与热路径分配规避](../../low-latency/memory-pool/README.md) 要绕开 `malloc` 的根本原因。

## 2. 为什么面试官爱问

- **区分度极高**：一句「`malloc` 是系统调用吗？`free` 之后 RSS（常驻集，Resident Set Size）会立刻下降吗？」就能筛掉只会背 API 的人。懂的人会从「用户态缓存 → 向内核批发 → 懒分配物理页 → 释放只还给分配器」逐层拆开，而不是答「进内核要内存」。
- **与岗位直接挂钩**：行情组播收包、订单簿（order book）更新、下单链路都在热路径上，一次意外的 `new` 可能同时踩到分配器锁、堆元数据写、`mmap` 与首次触页，把不可预测的尖刺带进 p99/p999（尾延迟，tail latency）；核心系统岗 JD 点名「内存管理」正是要求能定位这类抖动。
- **经典追问链**：`malloc` 怎么工作 → `brk` / `mmap` 阈值怎么定（为什么是 128 KB、还会动态变） → 既然有每线程缓存为什么还要内存池 → `tcmalloc` 怎么做到近似无锁 → 与 NUMA 是什么关系 → 为什么 `free` 不立即把内存还给 OS。这条链把语言层、libc、内核、体系结构、工程取舍串成一张网，是量化 C++ 面试最爱用的「深挖题」。

## 3. 前置知识

- [虚拟内存：页表 / TLB / 缺页中断](../virtual-memory-tlb/README.md)（已展开）：**分工**——那边讲虚拟地址→物理页的翻译、缺页成本、大页、`mlockall` 与 TLB shootdown；本文只讲「分配器如何向内核要/还内存」，以及为什么 `malloc` 返回值会触发那边的机制。
- [分配器与内存池（cpp/allocators）](../../cpp/allocators/README.md)（已展开）：**分工**——那边讲 C++ `allocator` 模型、allocator traits、`std::pmr` 的资源传播、placement new 与对象池原型；本文讲 `malloc` **之下**的运行时实现，不重复 pmr 传播规则与容器语义。
- [内存池与热路径分配规避（low-latency/memory-pool）](../../low-latency/memory-pool/README.md)（已展开）：**分工**——那边是工程决策（为什么热路径零分配、p999 怎么看、池何时不该用）；本文是被它规避的那个 `malloc` 内部到底贵在哪、怎么分层。
- [缓存层次与 MESI（arch/cache-hierarchy-mesi）](../../arch/cache-hierarchy-mesi/README.md)（已展开）：**分工**——那边讲缓存行、局部性与一致性协议；本文讲对齐、内部碎片与「相邻对象挤进同一缓存行」的分配器后果。
- [伪共享与缓存行对齐（low-latency/false-sharing）](../../low-latency/false-sharing/README.md)（已展开）：**分工**——那边讲两个线程写同一缓存行的性能坍塌与 `alignas` 解法；本文讲分配器为什么会「无意中」把两个线程的对象放进同一缓存行。
- 交叉：[延迟测量：计时、直方图与尾延迟](../../low-latency/latency-measurement/README.md)（p50/p99/p999 口径）、[NUMA 感知](../../low-latency/numa-awareness/README.md)（跨节点内存本地性）。

> 本文可独立阅读：涉及的前置概念会在正文就地解释；深入机制再跳转对应知识点。

## 4. 核心讲解

### 4.1 分层模型：`malloc` 之上与之下

```text
 应用代码： new T / make_unique / vector::push_back / pmr::xxx
     │  operator new(size)        语言层：通常转调 malloc
     ▼
 用户态分配器（malloc 实现）：glibc ptmalloc / tcmalloc / jemalloc / macOS libmalloc
     │  tcache / 每线程缓存 / 尺寸类别(size class) / arena / bin 查找、块拆分、元数据写
     │  ┌── 命中缓存(fast path)：纯用户态，几条指令，不进内核、不系统调用
     │  └── 缓存用尽 / 堆不够 / 大对象：向内核「批发」内存
     ▼
 系统调用：brk / sbrk（移动 program break 扩张主堆）   或   mmap（独立匿名映射给大对象）
     │  注意：malloc 本身不是系统调用；系统调用只发生在「向内核要 / 还内存」时
     ▼
 内核：虚拟地址空间记账（VMA）、页分配器（buddy allocator）按需准备物理页
     │  此刻只建立「虚拟地址 → 尚未挂物理页」的映射，并不真正占物理内存
     ▼
 首次写该地址 → 缺页中断(page fault) → 分配物理页、清零、填页表(PTE)与 TLB
     ▼
 真正拿到可写的物理内存
```

**关键洞察**：`malloc` 成功返回 ≠ 物理内存到位。它返回的是一段虚拟地址；首次写入才触发 minor fault 建立映射。这条「懒分配」是理解低延迟启动预热（pre-fault）、`mlockall` 与大页的前提，机制细节见 [虚拟内存与 TLB §4.3](../virtual-memory-tlb/README.md)。同时要分清两层「批发」：分配器向内核要的是**虚拟地址区间**（`brk`/`mmap`），内核向物理内存要的是**页框**（缺页时才发生）。

### 4.2 glibc ptmalloc：arena、chunk、bin 与阈值

Linux 默认的 `malloc` 实现是 glibc 的 **ptmalloc2**（pthreads malloc），核心结构如下：

- **arena 与 `malloc_state`**：每个分配区（arena）是一个独立的堆，由一个 `malloc_state` 结构管理，内含各 bin 的头、top chunk 指针与一把锁。主 arena 用 `brk`/`sbrk` 扩张，非主 arena 用 `mmap` 出来的子堆。多线程为降低锁竞争会创建多个 arena（数量受 CPU 核数与 `MALLOC_ARENA_MAX` 约束），线程按「尝试加锁 → 失败则换下一个 arena → 都不行再新建」的顺序取 arena。
- **chunk 头与 size 标志位**：每个已分配/空闲块（chunk）前面有元数据，其中 `size` 字段记录块大小；因块按 8/16 字节对齐，低 3 位恒为 0，被复用为标志位：`PREV_INUSE`（前一 chunk 是否在使用）、`IS_MMAPPED`（本块来自 `mmap`）、`NON_MAIN_ARENA`（是否属于非主 arena）。`free` 靠这些标志决定能否与前后块合并。
- **bins（箱/桶）分层**：

| 层 | 数据结构 | 行为 | 是否加锁 |
|---|---|---|---|
| `tcache`（thread cache，每线程缓存） | 每线程单链表，按 size class 分箱（glibc 2.26+，默认每箱 7 块） | 分配/释放的最快路径，**无锁**；命中即返回 | 否（每线程私有） |
| `fastbin` | LIFO 单链表，小尺寸 | 释放时不清除 `PREV_INUSE`、不立即合并，追求小对象复用速度 | 是（arena 锁） |
| `unsorted bin` | 双向链表，刚释放的块 / 拆分剩余先放这里 | 起「近期释放」缓存作用，分配时顺带整理到 small/large | 是 |
| `small bin` | 固定尺寸双向链表 | 同尺寸精确复用 | 是 |
| `large bin` | 按大小区间、链内排序 | 大尺寸需找最合适块、可能拆分 | 是 |
| `top chunk` | 堆顶「荒野」块 | 所有 bin 都不够时从 top chunk 切；再不够才 `brk`/`mmap` 扩张 | 是 |

- **`M_MMAP_THRESHOLD` 与动态阈值**：请求超过阈值（**默认 128 KB**）时，ptmalloc 不切堆，而是直接 `mmap` 一段匿名映射，`free` 时 `munmap` 整段归还 OS。glibc 还有一个**动态阈值调整**：当一个 `mmap` 块被释放时，会把当前阈值上调到该块大小（有上限），使后续同尺寸大对象不再反复 `mmap`/`munmap` 抖动——所以「128 KB」不是恒定分界线，`mallopt(3)` 也能显式改它。
- **`free` 不立即归还 OS**：绝大多数 `free` 只把块挂回 `tcache` / `fastbin` / `unsorted bin` 或与邻居合并进 top chunk，**堆仍然占着 RSS**；只有 `mmap` 大块会 `munmap`，或显式调用 `malloc_trim(3)` 才会尝试把 top chunk 尾部的连续空闲页用 `brk`/`madvise` 还给内核。这是误区清单第 1 条的根源。

**各层成本（机制定性，非本机实测）**：

| 路径 | 触发条件 | 主要成本 | 量级性质 |
|---|---|---|---|
| `tcache` 命中 | 同线程、同 size class 刚释放过 | 几次指针操作，纯用户态 | 最快，无锁、无系统调用 |
| fastbin / small / large | `tcache` 空，需进 arena | 取 arena 锁 + bin 扫描/拆分 + 元数据写 | 有锁竞争风险 |
| 跨线程释放（remote free） | 线程 A 分配、线程 B 释放 | 块要回到原 arena/原 `tcache`，涉及锁或延迟批量移交 | 尾延迟隐患（见 §4.5） |
| 堆扩张 | top chunk 不够 | `brk`/`sbrk` 系统调用 + VMA 记账 | 进内核 |
| 大对象 | 超过 `M_MMAP_THRESHOLD` | `mmap`/`munmap` 系统调用 + 改映射 | 进内核，且触发 TLB 维护 |
| 首次触页 | `malloc` 返回后第一次写 | minor fault：分配物理页、清零、填 PTE/TLB | 微秒级事件，见 [虚拟内存与 TLB](../virtual-memory-tlb/README.md) |

> 面试加分点：能把「为什么 glibc 要同时有 `tcache`、`fastbin`、`unsorted bin`」讲成「每线程无锁快路径 → 近期释放缓存 → 按尺寸精确/范围复用」的**分层复用**，而不是罗列名词。

### 4.3 三种替代分配器对比（ptmalloc / tcmalloc / jemalloc）

三者的共同思想都是「**每线程缓存 + 按尺寸类别分级**」，差别在中央层怎么组织、碎片怎么收拾、是否后台回收。

| 维度 | glibc **ptmalloc2** | **tcmalloc** | **jemalloc** |
|---|---|---|---|
| 分层 | arena（锁）+ `tcache` + bin + top chunk | 三级：per-thread cache（线程缓存）→ central free list（中央空闲链表，按 size class 一把小锁）→ page heap（页堆，向 OS 要 span） | arena + size class + extent（区段）+ 后台线程（background thread）做 decay/回收 |
| 锁竞争 | 多线程争 arena 锁；多 arena 缓解但增内存/碎片 | 热路径命中每线程缓存**近似无锁**，只偶尔回中央链表 | 每线程 tcache + 多 arena，锁粒度细；后台线程异步回收 |
| 线程缓存 | `tcache`（每箱默认 7 块） | 每线程 cache 是核心卖点，最彻底 | 有 tcache，配合 arena 与 extent |
| 内部/外部碎片 | size class 取整 + 空闲块不连续 | 按 size class 分级，跨度较小 | size class 更细、extent 复用，碎片控制通常更好 |
| 大对象 | 超阈值直接 `mmap` | 由 page heap 按页(span)分配 | 大尺寸走独立 extent |
| NUMA | 多 arena 不显式感知节点 | 早期版本 NUMA 感知有限 | 有 arena↔节点绑定 / 本地化考量 |
| 透明替换方式 | 系统默认 libc | `LD_PRELOAD` 或静态链接 `libtcmalloc` | `LD_PRELOAD` 或链接 `libjemalloc`，可用 `MALLOC_CONF` 调参 |
| 典型适用 | 通用、不改动即有的默认选择 | 多线程、大量小对象、追求低锁竞争 | 长生命周期服务、碎片敏感、多线程大内存 |

> ⚠️ **平台边界**：以上三者都是 **Linux / glibc 生态**的分配器，替换依赖 `LD_PRELOAD`、链接期选择或环境变量。本机 macOS 使用 **libmalloc（malloc_zone）**，**没有** glibc 的 `malloc_usable_size`、`mallopt(M_MMAP_THRESHOLD)`、`M_ARENA_MAX`、`malloc_trim`，也**没有** `/proc/self/maps` 可查堆布局，因此 **ptmalloc / tcmalloc / jemalloc 的结构与数值本机均无法实测、未验证**；example 中相关 Linux-only 特性用 `#if defined(__linux__)` 条件编译占位并如实打印「本机 macOS 不可用、未验证」。这些结论来自机制与公开文档（§8 标注核实状态），**不是本机实测**。

### 4.4 碎片的两种形态、对齐与伪共享

- **内部碎片（internal fragmentation）**：分配器按 size class 对请求「向上取整」，返回的实际可用空间（`usable`）大于请求（`requested`），差额就是内部碎片。example 实验一用 `malloc_size()`（macOS）/ `malloc_usable_size()`（Linux 条件编译）直接读出 `requested / usable / 对齐`，能看到小对象被按固定粒度对齐取整。**注意**：macOS libmalloc 的 nano / magazine zone 取整口径与 glibc 的 size class 不同，本知识点正文不把两者混为一谈。
- **外部碎片（external fragmentation）**：总量够用但空闲块被已分配块切碎、不连续，导致大请求无法满足；分配器靠合并相邻空闲块、从 top chunk 切、`malloc_trim` 收缩来缓解，代价是锁与元数据写。
- **对齐与 `posix_memalign`**：`posix_memalign(&p, alignment, size)` 可强制返回按 `alignment` 对齐的地址（如缓存行大小）。但它会让分配器**多留填充、可能跳到更大的 size class**，还增加内部碎片；只有当「对齐真的能避免伪共享」时才划算。example 实验四把它作为一个**看起来合理却可能负收益**的配置如实对照。
- **与伪共享的关系（互链 [false-sharing](../../low-latency/false-sharing/README.md)）**：通用分配器只关心「哪块空闲内存合适」，不关心「这块内存将属于哪个线程」。两个线程各自 `malloc` 一个计数器对象，完全可能被放进**同一条缓存行**——于是两个线程写各自的变量，却因 MESI（[cache-hierarchy-mesi](../../arch/cache-hierarchy-mesi/README.md)）反复使对方缓存失效，这就是伪共享。解法不是「一律 128 字节对齐」，而是**按访问模式把真正会被不同线程并发写的对象隔离到不同缓存行**（`alignas`），其余对象保持紧凑——盲目全局对齐反而浪费内存、放大内部碎片。

### 4.5 多线程竞争与尾延迟：p99 尖刺从哪来

热路径上一次 `malloc/free` 的 p50 可能很平稳（命中每线程缓存），但 p99 会出现 µs~ms 级尖刺，来源往往不是「分配慢」本身，而是下面这些**偶发事件**：

1. **arena / 中央链表锁竞争**：多线程同时 miss 各自缓存，退回共享 arena 或 central free list 抢锁；线程越多、释放越乱，等待越长。
2. **cache 命中率下降**：分配器自己的 bin/元数据、以及被复用的地址，会把热数据挤出数据缓存；跨核移交块还伴随缓存行迁移。
3. **跨线程释放（remote free）**：线程 A 分配、线程 B 释放时，块不能简单进 B 的 `tcache`，要回到原 arena/原线程缓存，通常需加锁或延迟批量移交——这是无锁队列 / SPSC 场景最隐蔽的抖动源，细节见 [无锁结构](../../low-latency/memory-pool/README.md) 关联讨论。
4. **`mmap` / `munmap` 与 `mmap_sem`**：改地址空间要拿进程的 `mmap` 读写信号量（新内核称 `mmap_lock`）写锁，与 concurrently 发生的缺页处理（拿读锁）互相竞争；`munmap` 还触发 **TLB shootdown**（TLB 刷新）——内核发 IPI（处理器间中断）让其它核失效旧翻译，核数越多越贵，机制见 [虚拟内存与 TLB §4.2](../virtual-memory-tlb/README.md)。
5. **首次缺页**：`malloc` 返回的新页第一次写要进内核分配物理页并清零，是微秒级事件；若发生在行情高峰就是一次可见卡顿。

> 为什么必须看 p99/p999 而不看平均：这些事件稀疏但幅度大，平均值/中位数几乎不变。测量口径（直方图、分位数、样本量）见 [延迟测量](../../low-latency/latency-measurement/README.md)；「把这些抖动从请求路径移走」的工程手法见 [内存池与热路径分配规避](../../low-latency/memory-pool/README.md)。

### 4.6 工程手段与反向思考

| 手段 | 解决什么 | 落到哪一层 | 关联知识点 |
|---|---|---|---|
| 预分配 / `reserve` / `resize` | 消除运行期扩容与分配 | 应用/容器 | [cpp/allocators §4.7](../../cpp/allocators/README.md) |
| 对象池 / `std::pmr` resource | 固定尺寸复用、零 malloc、地址稳定 | 应用/分配器接口 | [cpp/allocators](../../cpp/allocators/README.md)、[memory-pool](../../low-latency/memory-pool/README.md) |
| 大页 + `mlockall` + 启动预触 | 消除首次缺页、降 TLB miss、防换出 | 内核/虚拟内存 | [virtual-memory-tlb §4.4](../virtual-memory-tlb/README.md) |
| 替换 tcmalloc / jemalloc | 降锁竞争、控碎片 | malloc 实现层 | §4.3 |
| `MALLOC_ARENA_MAX` | 限制 arena 数，换锁竞争与内存的平衡 | glibc 参数 | §4.2 |
| `madvise` / `malloc_trim` | 主动把空闲页还给 OS | 分配器/内核 | §4.2 |

**什么时候不该替换分配器、也不该做池化（反向思考）**：

1. **吞吐型服务**：离线回放、落库、Web/RPC 等以吞吐与连接数为先，分配不在 p99 关键路径上，换分配器/池化的收益远小于复杂度；
2. **生命周期复杂**：对象跨线程、长短不一、归还时机不定，固定容量池要么浪费要么耗尽，还引入悬垂指针 / 重复释放风险（见 [memory-pool §4.6](../../low-latency/memory-pool/README.md)）；
3. **内存受限**：池预占、多 arena、每线程缓存都会推高 RSS，嵌入式或内存配额紧的场景反而是负担；
4. **收益未测量**：没有 p99/p999 与分配次数基线就上 tcmalloc 或池，可能负收益且难以归因——**先量再改**是铁律。

### 4.7 量化交易场景映射、常见误区与本机平台限制

| 链路 | 分配器风险 | 做法 |
|---|---|---|
| 订单簿 / 订单对象 | 每笔更新 `new Order`、地址漂移、`mmap` 尖刺 | 启动时固定容量对象池 + 索引句柄，运行期零分配（[memory-pool](../../low-latency/memory-pool/README.md)） |
| 行情缓冲 | 每条 tick 分配、半途扩容 | 预分配环形缓冲、预触页 + 锁页，禁止热路径扩容 |
| SPSC 队列 | 节点 `malloc`、消费端 remote free | 节点预分配/侵入式链表，避免跨线程归还到分配器 |
| 日志/监控 | 逐条字符串拼接与隐式分配 | 预分配缓冲 + 异步批量提交，per-thread 直方图同 [latency-measurement](../../low-latency/latency-measurement/README.md) |

**常见误区清单**：

- 「`free` 会立即降低 RSS」——错。`free` 通常只把块还给 `tcache`/bin/top chunk，堆仍占内存；只有 `mmap` 大块 `munmap` 或 `malloc_trim` 才可能还页给 OS。
- 「`malloc` 每次都进内核」——错。命中每线程缓存是纯用户态；只有堆扩张 / 大对象才 `brk`/`mmap`，首次触页是另一回事（缺页，不是 `malloc` 本身）。
- 「小对象一定比大对象快」——错。小对象命中缓存时最快，但一旦 `tcache` 未命中、抢 arena 锁或触发堆扩张就不一定；大对象走 `mmap` + 首次逐页缺页，成本在别处。
- 「换 tcmalloc 就一定更快」——错。收益取决于分配模式，还要承担透明替换、内存占用上升、调参与运维成本；本机更**无法验证**（见下）。

**本机平台限制（诚实标注）**：本机 Apple M2 Pro / macOS 26.5.1（Darwin 25.5.0）/ arm64 / Apple clang 17 / 12 核 / **16 KB 页** / **128 B 缓存行** / 统一内存（UMA，**无 NUMA**）；无 `/proc`、**无硬绑核**、无 `perf`/PMU。系统分配器是 **libmalloc（malloc_zone）**，可用的只有 `malloc_size()`（`<malloc/malloc.h>`）与 `malloc_zone_*`；**没有** glibc `malloc_usable_size`、`mallopt(M_MMAP_THRESHOLD)`、`M_ARENA_MAX`、`malloc_trim`。因此：

- **能在本机做的**：用 `malloc_size` 观察 size class / 内部碎片、用 `getrusage` 观察首次触页的 minor fault 增量、用多线程伸缩观察锁竞争/调度噪声、用对象池/对齐/清零对照说明热路径规避与负收益配置。
- **本机测不出来、不编数字**：ptmalloc 的 arena/bin/tcache、`M_MMAP_THRESHOLD` 动态阈值、tcmalloc/jemalloc 的三级缓存与后台线程、`MALLOC_ARENA_MAX`、remote free 的真实代价、TLB shootdown 的 IPI 开销。这些只能是机制与文献量级，Linux-only 特性在 example 里用 `#if defined(__linux__)` 占位并打印「本机 macOS 不可用、未验证」。

## 5. Example 说明

**编译命令**（产物一律输出到 `/tmp`，不在仓库目录留编译产物）：

```bash
g++ -std=c++20 -O2 -Wall -o /tmp/os_malloc example.cpp && /tmp/os_malloc
```

**本机环境**：Apple M2 Pro / macOS 26.5.1（Darwin 25.5.0）/ arm64 / Apple clang 17（`g++` 即它）/ 12 核 / 16 KB 页 / 128 B 缓存行 / 统一内存无 NUMA；无 `/proc`、无硬绑核、无 `perf`/PMU。计时用 `std::chrono::steady_clock`；`getrusage(RUSAGE_SELF)` 取 minor fault；`malloc_size()`（macOS）/`malloc_usable_size()`（Linux 条件编译）读可用字节。

**四个实验设计与观察点**：

| 实验 | 设计 | 观察点 |
|---|---|---|
| 实验一 size class / 内部碎片 | 对 1, 8, 16, 24, …, 4096, 1 MiB 一组请求各分配一次，读 `usable` 并打印 `requested / usable / 内部碎片 / 对齐（addr%16）/ zone` | size class 取整如何产生内部碎片；macOS nano/magazine zone 与 glibc size class 口径不同（如实标注平台差异） |
| 实验二 小块 vs 大块 / 阈值 | 分别分配 1 KiB / 128 KiB / 1 MiB / 8 MiB，**首次逐页写入**，用 `getrusage` 的 minor fault 增量与耗时观察；每轮分配新块、末尾统一释放，避免分配器复用已驻留内存 | 大块首次触页成本、minor fault 增量随尺寸单调上升；`mallopt(M_MMAP_THRESHOLD, …)` 与 `/proc/self/maps` 用 `#if defined(__linux__)` 占位，macOS 打印「本机不可用、未验证」 |
| 实验三 多线程竞争 | 1/2/4/8 线程各做每线程 200k 次小对象 `malloc/free`；每线程独立计数，`alignas(128)` 独占缓存行防伪共享 | `ns/op` 与总耗时随线程数的伸缩曲线；`ns/op = 墙钟总耗时 / 单线程迭代数`（不除线程数），上升即代表 zone/arena 锁竞争、调度与 cache 失效开销 |
| 实验四 对照与负收益 | (a) 每次 `malloc/free`、(b) 固定容量 free-list 对象池、(c) `posix_memalign(128)` 强制缓存行对齐、(d) 分配后 `memset` 清零；四路径处理同一 `Order` 结构 | 池化相对热路径规避的收益；`ratio_to_malloc > 1` 即负收益；四者 checksum 必须一致，打印 `PASS/FAIL`。用 `volatile` 全局让指针逃逸，阻止编译器把 `malloc/free` 对优化消除 |

**量级预期（预期 / 文献量级，非本机实测）**：小对象命中每线程缓存应是纯用户态快路径；堆扩张 / 大对象 `mmap` 才进内核；首次缺页是微秒级事件（与 [virtual-memory-tlb §4.3](../virtual-memory-tlb/README.md) 一致）；多线程下锁竞争与调度噪声会抬高 ns/op；池化应显著快于每次 `malloc`，而强制对齐 / 清零**不一定**更快。以上均为**定性预期与文献量级，不是本机实测数字**，本机具体结果由正式基准回填。

**怎么读这些数**：

- `usable - requested` 即内部碎片；`addr%16` 看对齐；`zone` 列标明取自哪个平台实现，**不可把 macOS libmalloc 的取整外推为 glibc 行为**。
- `minflt_delta` 是该轮「新增映射被首次写入」的页数，`touch` 是逐页写入耗时；二者随尺寸上升即印证「大块走独立映射 + 首次触页成本」。
- 实验三 `ns/op` 是归一化到单线程迭代数的墙钟耗时（不除线程数），`rel_to_1` 为其相对单线程的伸缩；数值受 macOS 无硬绑核 / P/E 核调度影响会波动，看**趋势与口径**而非绝对值。
- 实验四 `ratio_to_malloc` 以 (a) 为分母，`> 1` 表示更慢（负收益）；`checksum_all_equal=PASS` 证明四路径业务数据完全一致，倍率才有可比性。

**方差控制与平台局限**：性能实验（二/三/四）均 `warmup 1 轮 + 程序内 5 次取中位数`，实验一对 `usable` 读数做 5 次中位数消除偶然性；固定迭代、不死等，设 18 s 全局超时兜底（单次完整运行远低于 20 s）。正式基准由主代理**串行整体跑 3 次再取中位数**后回填「本机实测」小节。macOS 无硬绑核、P/E 核与频率波动会放大方差；无 `perf`/PMU、无 `/proc`、libmalloc 无 glibc 接口，因此所有数字是**本机 libmalloc 行为**，**不能外推到 glibc ptmalloc / tcmalloc / jemalloc 或生产服务器**（见 §4.7）。

### 本机实测

**实测环境与方法**：Apple M2 Pro / macOS 26.5.1（Darwin 25.5.0）/ arm64 / Apple clang 17 / 12 核 / 16 KB 页 / 128 B 缓存行；**本机是 libmalloc（nano/magazine zone），不是 glibc ptmalloc**。`g++ -std=c++20 -O2 -Wall` 编译 **0 警告**（6 个 example 重新编译全部 0 警告、串行 18 次运行退出码 0）。每个实验 `warmup 1 轮 + 程序内 5 次取中位数`，下表为**整体串行 3 次运行再取中位数**（median of 3 runs，3 个数排序取中间）。原始输出：`/tmp/os_bench_memory-allocator_r{1,2,3}.txt`。**提取口径**：同一指标在文件中打印两次（实时 + 末尾「关键结果汇总」），取该文件中**最后一次出现**的数值作为该次运行值；下表所有数字均来自这 3 个文件，未复用 smoke test 旧值。

##### 实验一：size class / 内部碎片（3 次中位数）

| requested (B) | usable (B) | internal_frag (B) | addr_mod16 | 3 次一致性 |
|---|---|---|---|---|
| 1 | 16 | 15 | 0 | 3 次一致 |
| 8 | 16 | 8 | 0 | 3 次一致 |
| 16 | 16 | 0 | 0 | 3 次一致 |
| 24 | 32 | 8 | 0 | 3 次一致 |
| 32 | 32 | 0 | 0 | 3 次一致 |
| 48 | 48 | 0 | 0 | 3 次一致 |
| 64 | 64 | 0 | 0 | 3 次一致 |
| 96 | 96 | 0 | 0 | 3 次一致 |
| 128 | 128 | 0 | 0 | 3 次一致 |
| 256 | 256 | 0 | 0 | 3 次一致 |
| 512 | 512 | 0 | 0 | 3 次一致 |
| 1024 | 1024 | 0 | 0 | 3 次一致 |
| 4096 | 4096 | 0 | 0 | 3 次一致 |
| 1048576（1 MiB） | 1048576 | 0 | 0 | 3 次一致 |

- 14 个请求的 `usable / internal_frag / addr_mod16` **3 次完全一致**（确定性元数据，中位数即该值）。
- 只有 1 / 8 / 24 B 三个请求产生内部碎片（15 / 8 / 8 B），其余请求恰好命中 libmalloc 的取整粒度，`internal_frag=0`；`addr_mod16` 全为 0，说明返回地址至少 16 B 对齐。
- `zone` 列 3 次均为 `libmalloc zone (nano/magazine)`，**代表 macOS libmalloc 行为，不是 glibc 的 size class**。

##### 实验二：小块 vs 大块 / 阈值（3 次中位数）

| 请求大小 | minflt_delta（次） | minflt 3 次值 | touch（ns，中位数） | touch 3 次值（ns） |
|---|---|---|---|---|
| 1 KiB | 0 | 0 / 0 / 0 | 41 | 41 / 42 / 0 |
| 128 KiB | 8 | 8 / 8 / 8 | 7541 | 18834 / 7541 / 7375 |
| 1 MiB | 64 | 64 / 64 / 64 | 81709 | 203208 / 81709 / 69500 |
| 8 MiB | 512 | 512 / 512 / 512 | 579459 | 776584 / 579459 / 577750 |

- `minflt_delta` 3 次完全一致且随尺寸线性（0 / 8 / 64 / 512），与 16 KB 页吻合（128 KiB=8 页、1 MiB=64 页、8 MiB=512 页），印证「大块首次逐页写入触发 minor fault（次缺页）」。
- `touch` 耗时 3 次波动明显（8 MiB 为 776584 / 579459 / 577750 ns，r1 普遍偏高），故取中位数；**缺页计数稳定、耗时不稳定**，是零页填充与后台负载影响的体现。
- 平台占位 `EXP2 linux_feature=mallopt(M_MMAP_THRESHOLD)/proc/self/maps 本机 macOS 不可用、未验证` —— **3 次一致**。

##### 实验三：多线程竞争 / 伸缩曲线（3 次中位数）

| 线程数 | ns/op | total（ms） | rel_to_1 | checksum |
|---|---|---|---|---|
| 1 | 23.3 | 4.7 | 1.00 | 48369322336 |
| 2 | 72.4 | 14.5 | 3.11 | 290815567168 |
| 4 | 34.8 | 7.0 | 1.52 | 1360002311040 |
| 8 | 64.8 | 13.0 | 2.76 | 5928910606080 |

> ⚠️ **曲线不单调、3 次方向不一致，如实呈现**：`rel_to_1` 的 3 次中位数本身就不单调（2 线程 3.11 > 4 线程 1.52），**禁止**把不稳定的 `rel_to_1` 当成「线程越多越慢」的稳定结论。

| 运行 | 1→2→4→8 线程 `rel_to_1` | 1→2→4→8 线程 `ns/op` |
|---|---|---|
| r1 | 1.00 → 4.97 → 1.43 → 2.75 | 23.6 → 117.4 → 33.7 → 64.8 |
| r2 | 1.00 → 3.11 → 3.55 → 3.56 | 23.3 → 72.4 → 82.6 → 83.0 |
| r3 | 1.00 → 2.90 → 1.52 → 2.76 | 22.9 → 66.7 → 34.8 → 63.2 |
| **3 次中位数** | **1.00 → 3.11 → 1.52 → 2.76** | **23.3 → 72.4 → 34.8 → 64.8** |

- r2 近似单调上升，r1 / r3 却是「2 线程突然最慢 → 4 线程回落 → 8 线程回升」；2 线程在 3 次里均明显高于单线程（2.90~4.97），但 4 / 8 线程的相对高低 3 次并不一致，**故不挑有利数字、只报告「多线程相对单线程变慢」这一方向**。
- 各线程 `checksum` 3 次完全一致（48369322336 / 290815567168 / 1360002311040 / 5928910606080），差异来自**时序**而非算错。

##### 实验四：对照与负收益（3 次中位数）

| variant | ns/op | ratio_to_malloc | 3 次 ratio | 判定 |
|---|---|---|---|---|
| `malloc_free`（a） | 22.5 | 1.00 | 1.00 / 1.00 / 1.00 | 基线 |
| `pool_freelist`（b） | 0.9 | 0.04 | 0.04 / 0.04 / 0.04 | 显著收益（**本机 libmalloc 口径**） |
| `posix128`（c） | 27.0 | 1.20 | 1.20 / 1.20 / 1.20 | **负收益**（3 次一致更慢） |
| `memset_zero`（d） | 22.8 | 1.03 | 1.08 / 0.97 / 1.03 | **无稳定收益**（方向不一致，落在噪声内） |

- 四 variant 的 `checksum` 均为 `7862205868690848384`，`checksum_all_equal=PASS` —— **3 次一致**，证明四路径处理同一业务数据，倍率才有可比性。
- `pool_freelist` 的 0.04 倍是**本机 libmalloc、单线程、固定小对象、无跨线程归还**口径下的收益，不可外推到 glibc / 多线程服务。

**怎么读这些数（结合实测）**：

1. **size class 取整与内部碎片**：libmalloc 按固定粒度把 1 B→16 B、8 B→16 B、24 B→32 B，`usable - requested` 即内部碎片（internal fragmentation）；命中粒度的请求（16 / 32 / 48 / … / 1 MiB）内部碎片为 0。这是「取整换对齐与缓存复用」的代价，且**是 libmalloc 粒度，不是 glibc 的 size class**。
2. **大块首次触页的 minor fault 与耗时**：`minflt_delta` 随尺寸线性（0 / 8 / 64 / 512 次）且与 16 KB 页吻合，说明「`malloc` 只返回虚拟地址、首次写才建物理页映射」；`touch` 从 41 ns 升到 579459 ns（8 MiB），但 3 次波动大，只能看量级与单调趋势，不能当精确常数。
3. **多线程曲线为何不单调**：`ns/op = 墙钟总耗时 / 单线程迭代数`（不除线程数），多线程下同时包含 zone/arena 锁竞争（lock contention）、缓存行核间迁移，以及 macOS 无硬绑核时线程被调度到性能核 / 能效核（P-core / E-core）与频率波动。2 线程常因两核争抢同一 zone 与缓存而最慢；4 线程在部分运行里回落、8 线程又回升，是并行度、锁竞争与调度噪声的**混合结果，不是稳定单调函数**；`rel_to_1` 只作本次观察，不作稳定结论。
4. **池化收益**：`pool_freelist` 0.9 ns/op（0.04 倍）体现「热路径零分配」把分配器查找、元数据与锁移出请求路径的收益，口径限定为本机 libmalloc，与 [内存池与热路径分配规避](../../low-latency/memory-pool/README.md) 结论一致。
5. **对齐 / 清零看似合理却不划算**：`posix_memalign(128)` 强制缓存行对齐（cache-line alignment），在本实验单线程、无伪共享（false sharing）可避的场景下只带来取整、内部碎片与额外分配开销，3 次一致慢约 1.20 倍，是**稳定负收益**；`memset` 清零对「马上被 `placement new` 覆盖」的对象是多余写，3 次 ratio 在 0.97~1.08 间来回，属**无稳定收益**（既不快也无必要），不能说它「一定更慢」。
6. **不可外推**：tcmalloc / jemalloc / glibc ptmalloc 的具体数字**本机一律没测**（macOS 是 libmalloc，无 glibc 接口、无 `/proc`、无 NUMA、无硬绑核）。§4 正文中的 `128 KB` 阈值、arena / tcache / 三级缓存等描述是**文献 / 经验值，非本机实测**，只能用于理解机制，**不可外推为生产服务器或 Linux 分配器的性能结论**。

**方差控制与平台局限（实测补充）**：

- 每个实验 `warmup 1 轮 + 程序内 5 次取中位数`，整体再**串行跑 3 次取中位数**；同一指标取文件中最后一次出现值；3 次方向不一致处（实验三曲线、`memset_zero` 倍率）已逐次列出，未只挑有利数字。
- macOS **无硬绑核**、P/E 核与频率波动放大方差：实验二 `touch`、实验三 `ns/op` 的 3 次数值离散明显（如 2 线程 66.7~117.4 ns/op），这正是取中位数并如实标注不稳定方向的原因。
- `#if defined(__linux__)` 分支（`mallopt(M_MMAP_THRESHOLD, …)` 与 `/proc/self/maps`）**本机未编译、未验证**，3 次均只打印「本机 macOS 不可用、未验证」；ptmalloc 的动态阈值行为无法在本机复现。
- `malloc_size()`（macOS）返回 zone 分配的实际可用字节，`malloc_usable_size()`（glibc）语义为「含 chunk 头复用的可写字节数」，**二者语义不同、不可直接比较**；实验一的 `usable` 只在 libmalloc 口径下有意义。

> ⚠️ Agent 质量门（[AGENT.md §4](../../../AGENT.md)）：example 必须真实编译运行通过后才能把状态标为 `expanded`；本知识点已按此执行。

## 6. 高频面试问答

| 问题 | 30 秒速答 |
|---|---|
| `malloc` 是系统调用吗？ | 不是。它是用户态分配器实现；只有缓存用尽/大对象时才经 `brk`/`mmap` 向内核批发虚拟地址，返回的是虚拟地址，首次写才缺页拿物理页 |
| `free` 后 RSS 会立即降吗？ | 通常不会。`free` 只把块还给 `tcache`/bin/top chunk，堆仍占内存；`mmap` 大块会 `munmap`，或显式 `malloc_trim` 才尝试还页给 OS |
| glibc ptmalloc 的 `tcache` / `fastbin` / `unsorted bin` / `top chunk` 各做什么？ | `tcache` 每线程无锁快路径；`fastbin` 小尺寸 LIFO 不立即合并；`unsorted` 近期释放缓存；`small`/`large` 按尺寸精确/范围复用；`top chunk` 是堆顶，切完才扩张 |
| `M_MMAP_THRESHOLD` 默认多少、会变吗？ | 默认 128 KB，超阈值走 `mmap` 且 `free` 时 `munmap`；glibc 会按已释放 mmap 块大小**动态上调**阈值，`mallopt(3)` 可显式改，不是恒定分界 |
| tcmalloc 为什么「近似无锁」？ | 三级结构：per-thread cache 命中即返回（无锁）→ central free list（按 size class 小锁）→ page heap（向 OS 要 span）；绝大多数分配停在第一级 |
| 内部碎片与外部碎片区别？ | 内部碎片是 size class 取整导致「给的比要的多」；外部碎片是总量够但空闲块不连续、大请求分不到 |
| 分配器和伪共享有什么关系？ | 分配器不关心线程归属，两个线程的对象可能被放进同一缓存行 → 并发写触发 MESI 失效；应按访问模式用 `alignas` 隔离，而非一律全局对齐 |
| 为什么热路径上的 `malloc` 会毁掉 p99？ | 偶发 arena 锁竞争、remote free、`mmap`/`munmap` 的 `mmap_sem` 与 TLB shootdown、首次缺页，都是 µs~ms 级稀疏尖刺，均值看不出来 |
| 什么时候不该换 tcmalloc 或做池化？ | 吞吐型服务、生命周期复杂、内存受限、收益未测量时；先量 p99/p999 再改，别凭感觉 |
| 本机 macOS 能实测 ptmalloc/tcmalloc/jemalloc 吗？ | 不能。macOS 是 libmalloc（malloc_zone），只有 `malloc_size`，无 glibc 接口/`/proc`/NUMA/硬绑核；相关结论仅为 Linux 生态机制，未验证 |

## 7. 深度追问记录（落盘区）

学习过程中的自查 / 核对问题，按行追加；结论影响主文时同步改正文并注明。结论来自机制、smoke test 的定性观察与正式基准（3 次中位数，见 §5）；数字以 `/tmp/os_bench_memory-allocator_r{1,2,3}.txt` 为准，不编造实测数字。

| 日期 | 问题 | 结论摘要 | 联动更新 |
|---|---|---|---|
| 2026-11-13 | `malloc` 返回的是物理内存吗？`free` 后 RSS 会立即降吗？ | 机制上 `malloc` 只返回虚拟地址，首次写才缺页分配物理页（互链 virtual-memory-tlb）；`free` 只把块还给分配器的 `tcache`/bin/top chunk，通常不 `munmap`/`brk` 收缩，故 RSS 不立即降。smoke test 中 `malloc_size` 显示 `usable ≥ requested`，印证取整而非「按字节精确给」 | 是（§4.1、§4.2、§4.7） |
| 2026-11-13 | macOS libmalloc 与 glibc ptmalloc 的 size class 行为一致吗？ | 不一致。smoke test 观察到本机 `usable` 随请求按固定粒度取整（nano/magazine zone），与 glibc `tcache`/bin 的 size class 口径不同；本机用 `malloc_size` 而非 `malloc_usable_size`，且无 `mallopt` 阈值可查，不能把本机读数外推为 glibc 行为 | 是（§4.2、§4.4、§5 平台差异） |
| 2026-11-13 | 实验二为什么要「每轮拿新块、末尾统一释放」才能看到首次触页？ | 若每轮 `malloc` 后立即 `free`，分配器会复用同一块已驻留内存，minor fault 增量归零；smoke test 对比确认只有新鲜映射才触发逐页 minor fault，这正说明「分配器缓存让首次触页只发生一次」，是预热的机制依据 | 是（§4.1、§4.5、§5 实验二） |
| 2026-11-13 | 强制 `posix_memalign(128)` 对齐、分配后 `memset` 清零为什么不一定划算？ | 对齐引入取整/内部碎片且单线程无伪共享可避，清零对「马上被覆盖」的对象是多余写；smoke test 定性观察到对齐路径相对普通 `malloc` 更慢、清零路径无明显收益。倍率随 libc 与负载变动，只作相对关系，不作绝对值 | 是（§4.4、§4.6、§5 实验四） |
| 2026-11-13 | tcmalloc/jemalloc 三级缓存、后台线程、`MALLOC_ARENA_MAX` 能在本机验证吗？ | 不能。macOS 是 libmalloc，无 glibc 接口、无 `/proc`、无 NUMA、无硬绑核；相关结论仅为 Linux 生态机制/文献（§8 标 `[未核实]` 的外部链接），example 用 `#if defined(__linux__)` 占位并打印「本机 macOS 不可用、未验证」 → **待查证**（缺 Linux / glibc / tcmalloc 环境） | 是（§4.3、§4.7、§5 平台局限）；followups 保留该待查证项 |
| 2026-11-13 | 正式基准（3 次中位数）对「对齐/清零负收益」与「多线程伸缩」补充了什么？ | 实测确认 `posix128` 三次一致慢于基线（ratio 中位数 1.20），是**稳定负收益**；`memset_zero` 三次 ratio 为 1.08 / 0.97 / 1.03，方向不一致，属**无稳定收益**（落在噪声内）。多线程 `rel_to_1` 三次方向不一致、且中位数曲线本身不单调（2 线程 3.11、4 线程 1.52、8 线程 2.76），**不能**当成「线程越多越慢」的稳定结论，只报告「多线程相对单线程变慢」这一方向。数字来自 `/tmp/os_bench_memory-allocator_r{1,2,3}.txt` | 是（§5 实测表格与解读、§4.5）；不改动既有行 |

## 8. 参考

**仓库内已核实（复用，含核实日期）**：

- [research/01 量化 C++ 岗 JD 分析](../../../research/01-jd-quant-cpp.md) §1/§2（JD「内存管理 / Linux 系统编程」；仓库内已读，核实日期 2026-11-13）
- [research/03 技术栈考点地图](../../../research/03-tech-stack-map.md) §1/§2（P1「分配器 / 内存池 / placement new」、HFT 题库 Q20「memory pool」；仓库内已读，核实日期 2026-11-13）
- [os 模块索引](../README.md)（P0 规划「内存分配器」与低延迟主线第 6 站；仓库内已读，核实日期 2026-11-13）
- [虚拟内存与 TLB §8](../virtual-memory-tlb/README.md) 复用已核实外部链接：[man: mmap(2)](https://man7.org/linux/man-pages/man2/mmap.2.html)、[mlock(2)](https://man7.org/linux/man-pages/man2/mlock.2.html)、[getrusage(2)](https://man7.org/linux/man-pages/man2/getrusage.2.html)、[内核文档: Transparent Hugepage Support](https://docs.kernel.org/admin-guide/mm/transhuge.html)、[HugeTLB Pages](https://docs.kernel.org/admin-guide/mm/hugetlbpage.html)（核实 2026-11-03）
- [内存池与热路径分配规避 §8](../../low-latency/memory-pool/README.md)（glibc malloc 设计 `arena`/`tcache`/`bin`/`mmap` 阈值 与 `mallopt(3)`、`madvise(2)`、`mlock(2)` man pages 名称，核实日期 2026-11-13）
- [上下文切换、调度与 CPU 亲和性 §8](../context-switch-affinity/README.md)（内核文档引用范式；核实 2026-11-03）

**新引入但未联网复核（一律标 `[未核实]`，不作为本机实测依据）**：

- `[未核实]` [man: mallopt(3)](https://man7.org/linux/man-pages/man3/mallopt.3.html)（按 man7 标准路径列出，**具体 URL 未在仓库内逐字核实、未联网复核**；上一条已复用 memory-pool §8 核实过的 man page 名称）
- `[未核实]` `malloc_trim(3)`、`posix_memalign(3)`、`madvise(2)` 具体 man page URL；glibc `malloc/malloc.c` 源码、`M_ARENA_MAX` / `MALLOC_ARENA_MAX` 环境变量说明 —— 按通用文档 / 源码名称列出，未联网复核具体 URL 与版本
- `[未核实]` tcmalloc（gperftools）与 jemalloc 的设计文档 / 源码、`LD_PRELOAD` 透明替换说明 —— 按通用开源项目名称列出，未联网复核，**不在正文中引用任何厂商或性能数字**
- 说明：以上 `[未核实]` 条目仅用于指引延伸阅读；本文关于 ptmalloc / tcmalloc / jemalloc 的结构描述均为机制性讲解，本机 macOS 未编译、未验证、未实测。

**互链关联知识点**：[虚拟内存与 TLB](../virtual-memory-tlb/README.md)、[cpp/allocators](../../cpp/allocators/README.md)、[内存池与热路径分配规避](../../low-latency/memory-pool/README.md)、[缓存层次与 MESI](../../arch/cache-hierarchy-mesi/README.md)、[伪共享与缓存行对齐](../../low-latency/false-sharing/README.md)、[延迟测量](../../low-latency/latency-measurement/README.md)、[NUMA 感知](../../low-latency/numa-awareness/README.md)、[os 模块索引](../README.md)。

**关联真题**：[interview 索引](../../../interview/README.md)（HFT 题库 Q20 相关题待拆解，不虚构具体公司 / 面经题目 / 来源）。
