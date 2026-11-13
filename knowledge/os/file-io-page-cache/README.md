# 文件 IO 与 page cache：write / fsync / mmap（File I/O & Page Cache）

> 模块: os ｜ 状态: expanded ｜ 深度: L2 ｜ 创建: 2026-11-13 ｜ 更新: 2026-11-13
> 依据: [research/03 技术栈考点地图 §4](../../../research/03-tech-stack-map.md) os 考点 P2「信号与文件 I/O（page cache）」；[os 模块 P1 规划](../README.md)「行情落盘与日志场景」；[research/02 核心系统岗 JD 分析](../../../research/02-jd-core-system.md)（行情系统「落库、清洗与回放」）；[内核旁路 §4.6](../../low-latency/kernel-bypass/README.md)（热路径避免日志 / `fsync`）。

## 1. 一句话定位

`write()` 通常只把数据拷进内核页缓存（page cache）并标记脏页（dirty page）就返回，真正落盘由内核后台回写（writeback）与 `fsync` 决定；这带来「写很快但持久化（durability）语义模糊」和「回写 / 同步时 p99 尖刺」两个低延迟系统必须处理的问题。**把「写返回」当成「数据已安全」是量化系统里最危险、也最容易被面试官一问就露馅的误解。**

## 2. 为什么面试官爱问

- **区分度**：一句「`write()` 返回成功，掉电后这条行情还在吗？」就能筛掉把文件 IO 当黑盒的人。能答出「用户缓冲 → `copy_from_user` → page cache 脏页 → 后台回写 → `fsync` 强制刷 + 屏障」完整链条、并说清元数据 / 目录项 / 磁盘自带缓存的人，才是碰过崩溃一致性（crash consistency）的。
- **岗位联系**：行情落盘（tick 回放）、订单 / 成交审计日志、策略状态快照都压在这条链路上；核心系统岗 JD 要求「离在线数据一致性」与「低延迟环境下稳定运行」（[research/02](../../../research/02-jd-core-system.md)），两者恰好是「持久化」与「尾延迟（tail latency）」的拉扯。
- **经典追问链**：`write` 返回是否等于落盘 → page cache 是什么、脏页何时回写 → `fsync` / `fdatasync` 区别 → `mmap` 为什么有时比 `read` 快有时更慢 → 为什么低延迟系统把日志移出热路径 → `O_DIRECT` / `io_uring` 解决什么。

## 3. 前置知识

- [虚拟内存：页表、TLB 与缺页中断](../virtual-memory-tlb/README.md)（已展开）：负责缺页（page fault）、页表、TLB、预触 / 锁页的机制与**它的缺页成本实验**；本文只借它的 major fault 概念讲文件映射冷读，**不重复其缺页实验**。
- [系统调用路径、用户态 / 内核态切换与 vDSO](../syscall-vdso/README.md)（同批展开，按已存在处理）：负责一次系统调用（system call）的固定开销；本文关心 `write` / `fsync` 进入内核之后做了什么，不重复 syscall 路径成本表。
- [延迟测量：计时、直方图与尾延迟](../../low-latency/latency-measurement/README.md)（已展开）：负责 p50 / p99 口径、warmup、3 次中位数、微基准不可外推；本文的热点指标与「怎么读这些数」沿用其方法论。
- [内核旁路与网卡调优](../../low-latency/kernel-bypass/README.md)（已展开）：负责**收包热路径**避免日志 / `fsync`，与本文「文件 IO 热路径」互补，两边都指向「把慢操作移出关键路径」。
- [内存池与热路径分配规避](../../low-latency/memory-pool/README.md)（已展开）：负责分配尾刺；本文的异步日志 + SPSC 队列沿用其「热路径不做重活」思路。

> 本文可独立阅读：涉及的缺页、系统调用、尾延迟概念会在正文就地解释；深入机制再跳转对应知识点。

## 4. 核心讲解

### 4.1 一次 `write()` 的完整路径

以 Linux / 通用 Unix 语义写一条 4 KiB 行情记录为例（macOS 差异见 §4.2、§4.7）：

```text
用户态                          内核                                  磁盘 / SSD
─────────────────────────────────────────────────────────────────────────────────
 char buf[4096];
 write(fd, buf, 4096)
   │  ① 系统调用陷入内核（syscall、用户态->内核态）
   ▼
 copy_from_user()  ──────────> 查找 / 分配 page cache 页（Linux 4 KB / 本机 16 KB）
   │  ② 用户缓冲 -> 内核页拷贝     │  ③ 页不在缓存则先从磁盘读入（写时整页读改写）
   ▼                               ▼
 标记该页为脏页(dirty)  ─────> 挂到 inode 脏页链表 / bdi 回写队列
   │  ④ 更新页内容、置 dirty 标志、更新部分元数据
   ▼
 write() 返回写入字节数   <══════ 此刻数据通常只在内存，尚未落盘
                                    │
              ⑤ 后台回写：flusher / bdi-writeback 线程（旧内核 pdflush）
                 - 脏页驻留超时  vm.dirty_expire_centisecs
                 - 脏页占比越过  vm.dirty_background_ratio（异步）/ vm.dirty_ratio（同步阻塞写者）
                 - 内存回收压力、sync / fsync 触发
                                    ▼
              ⑥ 构造 bio -> 块层 -> 设备驱动 -> 磁盘自带写缓存 -> 介质
                                    │
 fsync(fd) ⑦ 强制把该文件脏页排入回写、等待 I/O 完成、
              并下发刷缓存屏障(flush / barrier)，返回才≈数据真正落盘
```

- **关键结论：`write` 返回 ≠ 落盘**。它返回「字节已进入内核页缓存」，断电（power loss）时未回写的脏页直接丢失；`fsync` 才是应用能显式要求的持久化边界。
- `vm.dirty_background_ratio` 是「后台开始异步回写」的水位，`vm.dirty_ratio` 是「写者自己被阻塞、同步回写」的水位——后者正是**热路径突然卡住**的常见来源之一：攒了一堆脏页后，某笔 `write` 撞上水位被迫等回写。
- 回写线程命名随内核版本演进：`pdflush`（2.6 早期）→ 每块设备一个 `bdi-writeback` / `flusher` 线程。面试答「有专门的后台回写线程 + 脏页水位 + 超时」即可，不必背线程名。

### 4.2 durability 语义阶梯与 macOS 差异

持久化不是开关，而是一级级「保证到哪」：

| 手段 | 保证到哪 | 元数据 | 磁盘自带写缓存 | 相对成本（**文献 / 经验量级，非本机实测**） |
|---|---|---|---|---|
| `write()` | 仅到内核 page cache | 不保证 | 不涉及 | 最低：一次 syscall + 一次内存拷贝，µs 以下 |
| `fdatasync()` | 数据 + 检索数据**必需**的元数据（如文件大小） | 部分 | 不强制 | 一次回写等待，约 ms 量级 |
| `fsync()` | 数据 + 全部元数据（mtime、inode 等） | 全部 | 不强制 | 略高于 `fdatasync`，约 ms 量级 |
| `F_FULLFSYNC`（macOS） | 数据 + 元数据 + 磁盘自带写缓存 | 全部 | **强制刷** | 最高，约 ms ~ 数十 ms |
| `O_SYNC` / `O_DSYNC`（打开标志） | 每次 `write` 隐含 `fsync` / `fdatasync` 语义 | 依标志 | 不强制 | 把同步成本摊到每笔写，热路径最差 |

> 表中成本是文献 / 生产经验量级，**非本机实测**；本机 macOS 无 Linux 语义的 `fdatasync`，`F_FULLFSYNC` 才是真正落盘，见 §4.7。

- `O_SYNC` / `O_DSYNC`：在 `open()` 时置位，等价于「每笔 `write` 自带同步」，代码简单但把持久化成本钉死在关键路径上，低延迟系统一般不用。
- **文件系统日志（journal）与崩溃一致性**：ext4 的 `ordered` / `journal` 模式、APFS 的写时复制（copy-on-write）保证的是「元数据一致性」——崩溃后文件系统能挂载、能恢复到一个一致状态，**不等于**你最近那次 `write` 的数据已在介质上。一个典型坑：新建文件并 `fsync(fd)` 后，文件的**目录项**（directory entry）可能还没落盘，需再对**所在目录** `fsync`；崩溃后文件内容在、名字却丢了。
- **原子性（atomicity）**：单次 `write` 不保证原子（大块写可能部分完成、崩溃后留下半条记录）；顺序追加日志靠「记录长度 + 校验和 + 重放时截断到最后一个完整记录」实现逻辑原子，而不是靠 `write` 本身。
- **明确 macOS 差异（本机必答）**：
  - macOS 的 `fsync()` 只把内核缓冲刷到设备，**不保证磁盘自带的写缓存**真正写入介质；要 `fcntl(fd, F_FULLFSYNC)` 才会下发刷缓存命令。
  - `fdatasync` 在 macOS 上语义与 Linux 不同（不等价于「只刷数据、省掉元数据」），不要照搬 Linux 结论。
  - 没有 `O_DIRECT`、`sync_file_range`、`io_uring`，也没有 `/proc/meminfo` 的 `Dirty` / `Writeback`；`posix_fadvise` 支持有限，绕过缓存用 `fcntl(F_NOCACHE)` / `F_RDAHEAD`。

### 4.3 page cache 与预读（readahead）

page cache 用空闲内存缓存文件页，让「刚写过的、或重复读的」数据不必碰磁盘：

- **预读（readahead）**：顺序读时内核按窗口提前把后续页读入缓存，把「每次读一个页、等一次 I/O」变成「一次 I/O 覆盖一片」；`madvise(MADV_SEQUENTIAL / MADV_RANDOM)` 是给内核的提示，`posix_fadvise(POSIX_FADV_WILLNEED / DONTNEED)` 可显式预热或丢弃（Linux 完整、macOS 有限）。
- **命中 vs 磁盘 I/O 的数量级差**：page cache 命中是内存访问（纳秒 ~ 微秒级），一次磁盘 I/O 是几十 µs（SSD）到 ms（HDD），相差 **2~3 个数量级**（文献量级，非本机实测）。这正是「写很快」的来源，也是「读回放文件把抖动放大」的来源。
- **缓存污染（cache pollution）**：一次离线回放 / 批量读大文件会把热数据（订单簿、行情缓冲对应的文件页）挤出 page cache，之后在线读重新撞磁盘 I/O。工程上用 `F_NOCACHE`（macOS）/ `POSIX_FADV_DONTNEED`（Linux）让大文件扫描尽量不挤占缓存，或把回放放到独立进程 / 独立盘。
- **脏页回写造成的延迟尖刺与 `sync` 阻塞**：攒到水位后后台回写抢 I/O 带宽，写者撞 `vm.dirty_ratio` 被同步阻塞；显式 `sync()` / `fsync()` 更是把整段回写延迟一次性拉进调用线程。这是 p99 尖刺，不是吞吐问题——与 [延迟测量](../../low-latency/latency-measurement/README.md) 的「平均值看不见尾部」一致。
- 文件映射首次读若页不在缓存会触发 **major fault**（需要磁盘 I/O），机制见 [虚拟内存与 TLB](../virtual-memory-tlb/README.md) §4.3；本文实验二、三只做机制示意，不重复其缺页成本实验。

### 4.4 `mmap` vs `read` / `pread`：反向思考「mmap 不是万能零拷贝」

`mmap` 把文件页直接映射到进程地址空间，省掉 `read` 的「内核 page cache → 用户缓冲」一次拷贝；但代价换来的是另一组成本：

- **首次访问触发缺页**：`mmap` 本身不读盘，第一次按指针访问才触发 minor fault（页已在 page cache、仅建页表）或 major fault（页不在缓存、要读盘），页表 / TLB 随之填充。冷启动 / 首访落在交易时段就是一次卡顿（见 [虚拟内存与 TLB](../virtual-memory-tlb/README.md)）。
- **随机小写放大**：写映射页会把**整页**置脏，随机改几个字节也要回写一整页；`MAP_SHARED` 的脏页由内核择时回写，持久化时机比 `write + fsync` 更模糊。
- **页表 / TLB 压力**：大映射占页表项、吃 TLB；`munmap` / `mprotect` 还触发 TLB shootdown。
- **`msync(MS_SYNC / MS_ASYNC)`**：`MS_SYNC` 等待回写完成（近似 `fsync`），`MS_ASYNC` 只提交、异步刷；粒度与时机都不如直接 `fsync` 好论证崩溃一致性。
- **`MAP_SHARED` vs `MAP_PRIVATE`**：`MAP_SHARED` 改动可见且会回写文件；`MAP_PRIVATE` 是写时复制（copy-on-write），改动不落文件，适合只读回放。

| 场景 | 更合适 | 原因 |
|---|---|---|
| 顺序大块读（回放、扫描） | `mmap` 或 `read` + 大缓冲 + 预读 | 省一次拷贝；顺序访问被 readahead 放大收益 |
| 随机小写 | `read` / `pwrite` | 避免整页置脏、回写放大、页表 / TLB 压力、`msync` 难控 |
| 需要精确持久化 | `write` + `fsync` / `fdatasync` | 持久化边界清晰、崩溃一致性可论证 |
| 生命周期长、常驻 | `mmap` + 启动预热 | 映射建一次长期复用，摊薄缺页成本 |
| 短生命周期 / 一次性 | `read` | 省掉 `mmap` / `munmap` 与页表建立 / TLB shootdown |

> **反向思考**：`mmap` 省的是「内核 → 用户」那一次拷贝，却引入缺页、页表、TLB、`msync`、脏页回写与 `munmap` 成本。小规模、随机小写、短生命周期下它可能**更慢**——「零拷贝」不等于「更快」，选型看访问模式与持久化要求，不看名词。

### 4.5 低延迟工程手段与反向思考

把慢操作从关键路径挪走，是这一族手段的共同思想（与 [内核旁路](../../low-latency/kernel-bypass/README.md) 收包热路径同理，与 [内存池](../../low-latency/memory-pool/README.md) 预分配同理）：

- **预分配文件 + `ftruncate`**：启动时把文件扩到固定大小，避免运行时追加触发元数据分配 / 块分配抖动。
- **追加写顺序日志**：顺序追加最利于预读与回写，配「记录长度 + 校验和 + 重放截断」做逻辑原子。
- **批量 `writev`**（聚集写 / vectored I/O）：一次 syscall 写多个缓冲，减少系统调用次数。
- **异步日志线程 + SPSC 队列**（单生产者单消费者，single-producer / single-consumer）：热路径只做一次无锁入队，磁盘写与 `fsync` 交给后台线程。
- **单笔 `fsync` 移到非关键路径**：攒批后一次 `fsync`，把固定同步开销摊薄到 N 笔（本目录实验一的核心对照）。
- **按固定大小轮转文件**：写满即切，配合预分配，便于归档、回放与 `fsync` 收尾。
- **`O_DIRECT` 绕过 page cache**（Linux，直接 I/O）：自己管缓存与对齐，避免脏页回写抖动与缓存污染——**本机 macOS 无此接口，example 用 `#if defined(__linux__)` 占位，未验证**。
- **`io_uring`**（Linux 异步 I/O）：把提交 / 完成与内核解耦，减少 syscall 与阻塞——**本机 macOS 无此接口，占位未验证**。

**什么时候不该追求「零 `fsync`」或 `O_DIRECT`**（反向思考）：

1. **合规 / 审计要求持久化**：订单、成交日志必须可证明已落盘，不能为了 p99 省掉 `fsync`，只能把它移出热路径或攒批；
2. **随机小写**：`O_DIRECT` 要求对齐、绕过缓存后每次小写都直接落盘，反而更慢；
3. **缓存命中已足够**：数据集小、重复读多时 page cache 命中已是「内存速度」，绕过缓存是负收益；
4. **团队运维成本**：`O_DIRECT` / `io_uring` 引入对齐约束、自建缓存、内核版本依赖与排障复杂度，维护不了就是负收益。

### 4.6 量化交易场景映射与常见误区

| 链路 | 做法 | 关注点 |
|---|---|---|
| 行情落盘（tick 回放） | 顺序追加、攒批 `fsync`、按固定大小轮转 | 离在线一致性、回放吞吐、大文件读不挤占热缓存 |
| 订单 / 成交审计日志 | 异步日志线程 + SPSC 队列，单笔 `fsync` 移出关键路径 | 合规持久化 vs 热路径 p99，二者不可兼得时优先合规 |
| 策略状态快照 | 预分配 + 双缓冲 + 原子替换（`rename`） | 崩溃一致性、快照完整性、`rename` 后仍需 `fsync` 目录 |
| 故障恢复 | 顺序日志 + 检查点（checkpoint）+ 重放 | `write` 返回 ≠ 落盘，掉电后靠日志重放到一致状态 |

**常见误区清单**：

- **「`write` 成功就安全」**：错。数据可能只在 page cache，掉电即丢（§4.1）。
- **「`fsync` 只刷自己的数据」**：错。它还刷该文件全部元数据；新建 / 改名后**目录项**要单独 `fsync` 所在目录，且 macOS 的 `fsync` 连磁盘自带缓存都未必刷（§4.2）。
- **「`mmap` 一定更快」**：错。首访缺页、页表 / TLB、随机小写整页脏、`msync` 粒度都可能让它更慢（§4.4）。
- **「`O_DIRECT` 一定更快」**：错。绕过缓存后失去预读与合并写，随机小写 / 小数据集反而更慢，还有对齐约束（§4.5）。
- **「日志同步写不影响热路径」**：错。每笔 `fsync` / `F_FULLFSYNC` 把 ms 级同步延迟直接钉进下单链路，是 p99 尖刺主角，见 [内核旁路 §4.6](../../low-latency/kernel-bypass/README.md)。

> 上述结论在**本机 macOS 上能被验证到什么程度**、哪些是文献 / 生产经验而非实测，集中列在 §4.7。

### 4.7 本机平台限制（诚实标注）

本机 Apple M2 Pro / macOS 26.5.1（Darwin 25.5.0）/ arm64 / Apple clang 17 / 12 核 / 16 KB 基础页 / 128 B 缓存行 / APFS + SSD / 统一内存（UMA）：

- **APFS + macOS 的持久化语义不同**：`fsync()` 不保证真正落盘，需 `fcntl(fd, F_FULLFSYNC)`；`fdatasync` 语义与 Linux 不同；`O_SYNC` / `O_DSYNC` 行为不能直接照搬 Linux 结论。
- **没有** `O_DIRECT`、`sync_file_range`、`io_uring`，也**没有** `/proc/meminfo` 的 `Dirty` / `Writeback` 水位可读；`posix_fadvise` 支持有限，缓存绕过只能用 `fcntl(F_NOCACHE)` / `F_RDAHEAD`，且**绕不干净**（`F_NOCACHE` 只影响该 fd 后续 I/O，系统 page cache 里已有副本仍在）。
- 因此本知识点**偏机制与持久化语义，本机只能做「跨平台可跑的对照实验」**：用同一文件测写入路径与持久化阶梯、冷 / 热顺序读、`mmap` vs `pread` 随机读；`F_FULLFSYNC` / `F_NOCACHE` / 页大小是真实探测，Linux-only 特性一律 `#if defined(__linux__)` 占位并如实打印「本机 macOS 不可用、未验证」。
- 所有正文里的成本量级、生产 NVMe / 带电池 RAID 卡（BBU）下的持久化延迟，均为**文献 / 生产经验，非本机实测**；example 的 Linux 分支本机**未编译、未验证**。
- **本机测不出来的效果（不编数字）**：真实磁盘带宽与缓存绕干净的冷读、`O_DIRECT` / `io_uring` 的真实收益、脏页水位触发的同步阻塞、文件系统 journal 的崩溃一致性、带电池 RAID 卡与掉电（power-loss）测试下的持久化边界。本机 SSD + 系统级缓存 + 调度噪声使**绝对数字不可外推到生产环境**，只作机制示意与相对关系对照。

## 5. Example 说明

```bash
g++ -std=c++20 -O2 -Wall -o /tmp/os_io example.cpp && /tmp/os_io
# 产物输出到 /tmp（/tmp/os_io），不在仓库目录留编译产物；程序内所有数据文件也由 mkstemp 建在 /tmp 并 unlink
```

**本机环境**：Apple M2 Pro / macOS 26.5.1（Darwin 25.5.0）/ arm64 / Apple clang 17 / 12 核 / 16 KB 页 / 128 B 缓存行 / APFS + SSD。计时用 `std::chrono::steady_clock`。本轮完成编译（**0 警告**）与一次 smoke test（运行通过），四个实验均 `warmup 1 轮 + 程序内 5 次取中位数`、固定迭代、逐轮软超时兜底（18 s），整体单次运行控制在 20 秒内；关键结果行统一 `EXPn <name> <value> <unit>`，结尾 `SUMMARY` 区再打印一次。同目录 [example.cpp](example.cpp) 头部有同一编译命令。

**四个实验设计与观察点**：

| 实验 | 测什么 | 主要观察点 |
|---|---|---|
| 一 写入路径与持久化阶梯 | 4 KiB 记录分别测 `write` 不清缓存、每笔 `write+fsync`、每笔 `write+F_FULLFSYNC`（macOS）、攒批 `write` + 末尾一次 `fsync`；另加每笔 `lseek+write` | ns/rec 与逐条 p99；**负收益配置**：每笔 `F_FULLFSYNC` 追求最强持久化 → 热路径数量级劣化；Linux 分支补 `fdatasync` / `O_DSYNC` 占位 |
| 二 page cache 冷 / 热 | 32 MiB 文件：刚写完立刻顺序读（热）、`F_NOCACHE` / `POSIX_FADV_DONTNEED`（Linux）尽量绕缓存后读、关闭再重新 `open` 后读 | MB/s 与 ns/page；「关闭再 open」≠ 冷读；本机 macOS 缓存绕不干净 |
| 三 `mmap` vs `pread` 随机读 | 固定次数随机偏移读，对比 `pread`、`mmap` + 指针访问、`mmap` + `madvise(MADV_RANDOM)` | ns/op、`getrusage` 的 minor fault 增量、checksum 一致性 PASS/FAIL；若 `mmap` 更慢如实标注反转并解释缺页 / 页表成本 |
| 四 平台能力探测 + Linux 占位 | `sysconf(_SC_PAGESIZE)`、`F_FULLFSYNC` / `F_NOCACHE` / `F_RDAHEAD` 真实探测、`pathconf`；Linux 读 `/proc/meminfo` 的 `Dirty` / `Writeback` | macOS 侧明确打印「`O_DIRECT` / `sync_file_range` / `io_uring` / `/proc/meminfo` 本机不可用、未验证」 |

**量级预期（预期 / 文献量级，非本机实测）**：实验一里 `write_plain` 最快、每笔 `fsync` 进入更慢一档、每笔 `F_FULLFSYNC` 数量级劣化、攒批 `fsync` 摊薄后接近 `write_plain`；实验二热缓存吞吐应高于绕缓存读，但本机 `F_NOCACHE` 绕不干净会压缩差距；实验三 `mmap` 稳态随机读可能快于 `pread`（省一次拷贝），但首访缺页使小规模 / 冷启动未必更快；实验四页大小等为平台真实探测值。以上全部为**预期 / 文献量级，非本机实测**，正式数值见 §5.1 本机实测。

**怎么读这些数**：`ns/rec` 是批次法（整轮总耗时 / 记录数）的 5 轮中位数，是主口径；逐条 `p99` 对同步类模式反映真实抖动，但对纳秒级 `write_plain` 受计时分辨率限制（方法论见 [延迟测量](../../low-latency/latency-measurement/README.md)），不能当成单次写的纯成本。`MB/s` 与 `ns/page` 是同一吞吐的两种归一化（页大小取 `sysconf`）。`checksum_match PASS` 只证明三种读法拿到相同字节，不证明谁更快。**优先看相对关系与机制差异，绝对数字不外推**（§4.7）。

**方差控制与平台局限**：warmup 消除首次触页与频率爬升；程序内 5 次中位数抑制单次抖动；`F_FULLFSYNC` 可能较慢，故该配置刻意缩小记录数并设 18 s 全局软超时兜底（固定迭代、不死等）。macOS 无硬绑核、P/E 核与频率波动放大方差，APFS + SSD + 本机统一内存缓存使绝对数字不可外推到生产 NVMe / 带电池 RAID 卡。**正式基准已由主代理串行 3 次取整体中位数回填至 §5.1 本机实测**。

### 5.1 本机实测

**环境与口径**：Apple M2 Pro / macOS 26.5.1（Darwin 25.5.0）/ arm64 / Apple clang 17 / 12 核 / 16 KB 页 / 128 B 缓存行 / **APFS + SSD**；macOS 的 `fsync()` 不保证落盘、需 `fcntl(fd, F_FULLFSYNC)`，本机**无** `O_DIRECT` / `sync_file_range` / `io_uring` / `/proc/meminfo` 的 Dirty/Writeback。6 个 example 重新编译 `g++ -std=c++20 -O2 -Wall` **0 警告**、串行运行退出码全 0；本知识点 `warmup 1 轮 + 程序内 5 次取中位数`，再**整体 3 次取中位数**。原始输出 `/tmp/os_bench_file-io-page-cache_r{1,2,3}.txt`；每个指标取该文件中**最后一次出现**（`SUMMARY` 汇总）的值，3 次排序取中间；非数值项检查 3 次一致性。

**实验一：写入路径与持久化阶梯（3 次中位数）**

| 写入路径 | ns/rec 中位数 | 相对 `write_plain` 倍率 | 逐条 p99 中位数 (ns) |
|---|---|---|---|
| `write_plain`（page cache 命中） | 8643.3 | 1.00x（基准） | 19584.0 |
| `fsync_each`（每笔 `fsync`） | 46675.0 | 5.40x | 92500.0 |
| `fullfsync_each`（每笔 `F_FULLFSYNC`） | 2729562.5 | **315.8x** | 3170125.0 |
| `batch_fsync`（攒批 + 末尾一次 `fsync`） | 11691.8 | 1.35x | 27625.0 |
| `lseek_write`（每笔 `lseek` + `write`） | 9501.1 | 1.10x（方向不稳，见下） | 22875.0 |

> 倍率以 `write_plain` 的 3 次中位数 8643.3 ns/rec 为基准；`fullfsync_each` / `batch_fsync` = **233.5x**。

- **主负收益（如实保留）**：`fullfsync_each` 约 2.73 ms/笔、p99 约 3.17 ms，是 `write_plain` 的 **315.8 倍**（两个数量级以上）；每笔追求最强持久化、把 `F_FULLFSYNC` 钉进热路径是灾难。`fsync_each` 为 5.40x、p99 92500.0 ns，也明显更慢。
- **批量摊薄（如实保留）**：`batch_fsync` 11691.8 ns/rec（1.35x）已接近 `write_plain`，相对每笔 `F_FULLFSYNC` 差 233.5 倍，p99 27625.0 ns 远低于 `fullfsync_each_p99` 3170125.0 ns。
- **`lseek_write` 方向不稳定（不得强行写成负收益）**：3 次与 `write_plain` 的逐次对比为 r1 `9181.8 vs 9633.0`（lseek **快** 4.7%）、r2 `9501.1 vs 8643.3`（**慢** 9.9%）、r3 `9964.4 vs 8327.9`（**慢** 19.7%）。中位数层面虽 1.10x 略慢，但单次方向翻转；额外一次 syscall 是机制层面的成本，被本机计时分辨率与调度噪声淹没，**不写成稳定负收益结论**。

**实验二：page cache 冷 / 热（3 次中位数）**

| 配置 | MB/s 中位数 | ns/page 中位数 |
|---|---|---|
| `hot`（刚写完热读） | 14015.8 | 1169.0 |
| `nocache`（`F_NOCACHE` 绕缓存） | 15617.9 | 1049.1 |
| `reopen`（关闭再 `open`） | 16712.5 | 980.3 |

- 三者差距极小，最高 / 最低仅 **1.19 倍**，且 3 次一致地出现「`nocache`、`reopen` 反而比 `hot` 更快」：r1 `13520.2 / 15057.5 (1.11x) / 14205.4 (1.05x)`、r2 `14015.8 / 15617.9 (1.11x) / 16712.5 (1.19x)`、r3 `14245.4 / 16331.5 (1.15x) / 18478.4 (1.30x)`（依次为 hot / nocache / reopen）。
- **如实结论**：**macOS 缓存绕不干净，只能作机制示意，不等于磁盘真实带宽**。`F_NOCACHE` 只影响该 fd 后续 I/O，文件早已驻留系统 page cache（统一内存 UMA），APFS + SSD 下三种读法基本都是内存带宽级吞吐，完全没有出现「热缓存命中 ≫ 磁盘冷读」的数量级差；正文 §4.3 的「命中 vs 磁盘 I/O 差 2~3 个数量级」是 Linux / 裸盘文献量级，本机测不出来。「关闭再 `open`」同样不等于冷读。

**实验三：`mmap` vs `pread` 随机读（3 次中位数）**

| 指标 | 3 次中位数 | 单位 |
|---|---|---|
| `pread` | 355.2 | ns/op |
| `mmap` | 4.3 | ns/op |
| `mmap_madv_random` | 4.3 | ns/op |
| `mmap_minflt_inc` | 0 | faults |
| `mmap_madv_random_minflt_inc` | 0 | faults |
| `checksum_pread` / `checksum_mmap` / `checksum_madv` | 76800000 / 76800000 / 76800000 | sum |
| `checksum_match` | PASS（**3 次一致**） | — |

- **本机事实**：稳态随机读 `mmap` / `mmap_madv_random` 约 4.3 ns/op，`pread` 355.2 ns/op，相差约 **82.6 倍**（省一次内核→用户拷贝）；`madvise(MADV_RANDOM)` 与不调用几乎无差异（中位数都是 4.3 ns/op）。
- **不得说成普遍结论、不强行制造反转**：这是文件已预热、页已驻留后的**稳态只读**情形；首访 minor / major fault、页表 / TLB、随机小写整页脏与回写放大、`msync` 粒度、`munmap` 的 TLB shootdown 都未计入（见 §4.4）。小规模 / 冷启动 / 随机小写下 `mmap` 可能更慢，本实验没有出现反转，也不宣称 `mmap` 普遍更快。
- **`getrusage(ru_minflt)` 口径**：两个 `*_minflt_inc` 3 次均为 0，但计数为 0 **不代表零缺页**——macOS 对文件映射首访的缺页计数口径与 Linux 不同（正文 §7 已标「待查证」、§4.7 平台限制），首访缺页 / 页表成本依然存在，只是本机计数器不体现。

**实验四：平台能力探测与 Linux 占位**

| 探测项 | 3 次结果 | 一致性 |
|---|---|---|
| `sysconf(_SC_PAGESIZE)` | 16384 bytes（16 KB） | 3 次一致 |
| `pathconf(_PC_NAME_MAX)` | 255 bytes | 3 次一致 |
| `pathconf(_PC_XATTR_SIZE_BITS)` | 56 bits | 3 次一致 |
| `F_FULLFSYNC` 真实探测 | 可用（`fcntl` 返回 0） | 3 次一致 |
| `F_NOCACHE` 真实探测 | 可用（`fcntl` 返回 0） | 3 次一致 |
| `F_RDAHEAD` 真实探测 | 可用（`fcntl` 返回 0） | 3 次一致 |
| `O_DIRECT` / `sync_file_range` / `io_uring` / `/proc/meminfo` 的 Dirty/Writeback | 本机 macOS 不可用、未验证 | 3 次一致 |
| `fdatasync` / `O_DSYNC`、`posix_fadvise(POSIX_FADV_DONTNEED)` | Linux 方案，本机语义不同 / 未验证（占位） | 3 次一致 |

- Linux 占位说明：`#if defined(__linux__)` 分支负责读 `/proc/meminfo` 的 Dirty / Writeback 与 `O_DIRECT` / `sync_file_range` / `io_uring` 可用性，本机 macOS **未编译、未验证**；macOS 侧只做真实探测并如实打印「本机 macOS 不可用、未验证」。
- **非数值项一致性**：`checksum_match PASS`、`F_FULLFSYNC` / `F_NOCACHE` / `F_RDAHEAD` 探测结果、`O_DIRECT` 平台注记、`fdatasync` / `O_DSYNC` 与 `posix_fadvise` 占位行、以及 `== 完成（所有 /tmp 临时文件已 unlink）==` —— **3 次全部一致**。

**怎么读这些数（结合 3 次实测）**

- **「`write` 返回 ≠ 落盘」的持久化阶梯**：`write_plain` 8643.3 ns/rec 只是「用户缓冲 → page cache 脏页」的内存拷贝速度；`fsync_each` 5.40x、`fullfsync_each` 315.8x 才是把数据 + 元数据（乃至 macOS 磁盘自带写缓存）真正推到介质的代价。阶梯 `write < fdatasync(仅 Linux) < fsync < F_FULLFSYNC(macOS)` 在 ns/rec 上被量化。
- **每笔 `F_FULLFSYNC` 为什么是热路径灾难**：约 2.73 ms/笔、p99 约 3.17 ms，单笔就吃掉低延迟系统整条延迟预算，且同步抖动把 p99 抬得更高，平均值完全看不见（尾延迟口径见 [延迟测量](../../low-latency/latency-measurement/README.md)）。
- **批量 `fsync` 如何摊薄**：攒批后只在末尾同步一次，固定同步开销平摊到 N 笔，`batch_fsync` 1.35x 已贴近 `write_plain`，相对每笔 `F_FULLFSYNC` 差 233.5 倍；代价是崩溃最多丢一批，合规场景要权衡（§4.5）。
- **page cache 命中使「冷读」在本机测不出磁盘带宽**：实验二三种读法 MB/s 中位数 14015.8 / 15617.9 / 16712.5，最高 / 最低仅 1.19 倍，`nocache` 甚至更快——本机统一内存 + APFS + SSD 下 `F_NOCACHE` 绕不干净，三者都接近内存带宽；「命中 vs 磁盘差 2~3 个数量级」是 Linux / 裸盘文献量级，本机只能作机制示意。
- **`mmap` 省拷贝的收益边界与 macOS minflt 口径**：4.3 ns/op 是「页已在页表、文件已驻留」的理想稳态只读；首访缺页、页表 / TLB、随机小写、`msync` 都没算进来，`mmap_minflt_inc=0` 是 macOS `getrusage(ru_minflt)` 计数口径（≠ 零缺页，待查证），故 82.6x 只适用于本实验场景，不能推广为普遍结论。
- **绝对数字不可外推**：本机是 **APFS + SSD + 统一内存（UMA）**，**绝对数字不可外推到生产 NVMe / 带电池 RAID 卡（BBU）**；正文 §4.2 表格里的 ms 量级、§4.3 的数量级差均为**文献 / 生产经验值，非本机实测**；带电池 RAID 卡与掉电（power-loss）测试下的持久化边界本机测不出（§4.7）。

**方差控制与平台局限（3 次基准）**

- **3 次中位数**：每个指标取该文件「最后一次出现」（`SUMMARY` 汇总）的值，3 次数值排序取中间；程序内另有 warmup 1 轮 + 5 次中位数、固定迭代、18 s 全局软超时兜底（固定迭代、不死等）。
- **SSD 缓存与后台回写噪声**：APFS + SSD 自带写缓存与系统级 page cache，后台回写（flusher / bdi-writeback）与缓存命中状态在 3 次间漂移，实验二 `hot` 13520.2→14245.4 MB/s、`reopen` 14205.4→18478.4 MB/s 的波动即由此而来，故取中位数而非单次、不得挑好看的轮次。
- **P/E 核与频率波动**：macOS 无硬绑核，性能核 / 能效核迁移与 DVFS 放大纳秒级操作的方差（实验三 `mmap` 3.9~4.5 ns/op、实验一 `write_plain` 8327.9~9633.0 ns/rec）；`lseek_write` 方向翻转也与此有关，如实保留、未写成稳定结论。
- **`#if defined(__linux__)` 分支本机未验证**：`fdatasync` / `O_DSYNC` / `O_DIRECT` / `sync_file_range` / `io_uring` / `/proc/meminfo` 均为 Linux 占位，本机 macOS 未编译、未验证，相关结论只是文献值。
- **临时文件清理**：所有数据文件由 `mkstemp` 建在 `/tmp`，程序结束 `unlink`，3 次输出均含 `== 完成（所有 /tmp 临时文件已 unlink）==`；编译产物 `-o /tmp/os_io`，仓库目录无编译产物。原始输出 `/tmp/os_bench_file-io-page-cache_r{1,2,3}.txt`。

> 负收益配置、量级预期与实验设计见 §5 主体；追问沉淀见 [followups.md](followups.md)。

## 6. 高频面试问答

| 问题 | 30 秒速答 |
|---|---|
| `write()` 返回成功等于数据落盘了吗？ | 不等于。通常只拷进 page cache 并标记脏页，后台回写才落盘；掉电会丢未回写的脏页 |
| page cache 是什么、脏页何时回写？ | 内核用内存缓存文件页；脏页由 flusher / bdi-writeback 线程按超时（`dirty_expire`）、水位（`dirty_background_ratio` / `dirty_ratio`）或 `fsync` 触发回写 |
| `fsync` 与 `fdatasync` 区别？ | `fdatasync` 只刷数据 + 检索必需的元数据（如大小），`fsync` 刷数据 + 全部元数据；前者略便宜，但都不保证磁盘自带缓存 |
| macOS 上 `fsync` 为什么还不够？ | 它只刷到设备、不保证磁盘写缓存落介质，需要 `fcntl(fd, F_FULLFSYNC)`；`fdatasync` 语义也与 Linux 不同，本机无 `O_DIRECT` / `io_uring` |
| `O_SYNC` / `O_DSYNC` 解决什么、代价？ | 让每次 `write` 自带同步语义，代码简单但把 ms 级持久化钉死在热路径，低延迟系统一般改用攒批 `fsync` |
| `mmap` 为什么有时比 `read` 快、有时更慢？ | 省一次内核→用户拷贝，但首访缺页、页表 / TLB、随机小写整页脏、回写放大、`msync` 粒度会在小规模 / 随机写 / 短生命周期下反超 |
| `msync` 与 `MAP_SHARED` / `MAP_PRIVATE` 怎么选？ | `MS_SYNC` 等回写、`MS_ASYNC` 只提交；`MAP_SHARED` 改动回写文件、`MAP_PRIVATE` 是 COW 不落文件，精确持久化仍首选 `write + fsync` |
| 为什么低延迟系统把日志移出热路径？ | 每笔 `fsync` / `F_FULLFSYNC` 是 ms 级同步 + 回写抖动，直接进 p99；做法是异步日志线程 + SPSC 队列 + 攒批同步，见 [内核旁路](../../low-latency/kernel-bypass/README.md) |
| `O_DIRECT` / `io_uring` 解决什么？ | `O_DIRECT` 绕过 page cache 自管缓存、避免脏页抖动；`io_uring` 用异步提交 / 完成减少 syscall 与阻塞；都是 Linux 特性，本机 macOS 未验证 |
| 攒批 `fsync` 为什么能摊薄成本？ | 一次同步的固定开销平摊到 N 笔写，p99 尖刺从「每笔」变「每批」；代价是崩溃时最多丢一批，要按合规要求权衡 |

## 7. 深度追问记录（落盘区）

学习过程中的自查 / 核对问题，按行追加；结论影响主文时同步改正文并注明。

| 日期 | 问题 | 结论摘要 | 联动更新 |
|---|---|---|---|
| 2026-11-13 | 自查：`write` 返回后掉电，这条行情记录还在吗？ | 不在（除非已回写 / `fsync`）。数据仅在 page cache 脏页；journal 只保证元数据一致性与可恢复，不保证最近一次 `write` 的数据已落介质 | 是（§4.1、§4.2、§6） |
| 2026-11-13 | 自查：为什么攒批一次 `fsync` 比每笔 `fsync` 快一个数量级？ | 同步回写的固定开销（等待 I/O + 刷缓存屏障）被摊薄到 N 笔，尖刺从每笔变每批；代价是崩溃最多丢一批，合规场景需权衡 | 是（§4.5、§5 实验一） |
| 2026-11-13 | 自查：`mmap` 省了一次拷贝，为什么随机小写 / 小规模反而可能更慢？ | 首访 minor/major fault 建页表、TLB / 页表压力、整页置脏与回写放大、`msync` 粒度、`munmap` 的 TLB shootdown 都计入成本；「零拷贝」≠「更快」 | 是（§4.4、§5 实验三） |
| 2026-11-13 | 自查：macOS 的 `fsync` / `fdatasync` / `F_NOCACHE` 与 Linux 差在哪？ | `fsync` 不刷磁盘自带缓存、需 `F_FULLFSYNC`；`fdatasync` 语义不同；无 `O_DIRECT` / `sync_file_range` / `io_uring` / `/proc/meminfo`；`F_NOCACHE` 绕不干净，冷 / 热实验只作机制示意 | 是（§4.2、§4.7、§5 实验二 / 四） |
| 2026-11-13 | `O_DIRECT` / `io_uring` / 生产 NVMe + 带电池 RAID 卡下的真实持久化延迟与掉电边界？ | **待查证**：缺 Linux 环境、缺 `O_DIRECT` / `io_uring`、缺真实 NVMe 与掉电（power-loss）测试，本机 macOS 无法验证；相关结论仅为文献 / 生产经验，不作本机实测；详见 [followups.md](followups.md) | 否（§4.5、§4.7 已标平台限制） |
| 2026-11-13 | 自查：正式基准（3 次中位数）里 `mmap_minflt_inc` 恒为 0、冷 / 热读 MB/s 未拉开差距，说明什么？ | 结论：`getrusage(ru_minflt)` 在 macOS 对文件映射首访的计数口径与 Linux 不同（计数 0 ≠ 零缺页，仍待查证）；`F_NOCACHE` 绕不干净使 hot / nocache / reopen 仅差 1.19 倍且 nocache 更快，本机测不出磁盘真实带宽、只作机制示意。两者均不得写成普遍结论，数值与逐次方向见 §5.1 实测表 | 是（§5 实测、§5.1 表格、§4.7 已标平台限制） |

## 8. 参考

- [research/03 技术栈考点地图 §4](../../../research/03-tech-stack-map.md)（os 考点 P2「信号与文件 I/O（page cache）」；仓库内已读，核实日期 2026-11-13）
- [research/02 核心系统岗 JD 分析](../../../research/02-jd-core-system.md)（行情系统「落库、清洗与回放」；仓库内已读，核实日期 2026-11-13）
- [os 模块索引](../README.md)（P1「行情落盘与日志场景」规划；核实日期 2026-11-13）
- [虚拟内存：页表、TLB 与缺页中断](../virtual-memory-tlb/README.md) §8 已核实来源：man7 [mmap(2)](https://man7.org/linux/man-pages/man2/mmap.2.html)、[mlock(2)](https://man7.org/linux/man-pages/man2/mlock.2.html)、[getrusage(2)](https://man7.org/linux/man-pages/man2/getrusage.2.html)、docs.kernel.org [Transparent Hugepage](https://docs.kernel.org/admin-guide/mm/transhuge.html) / [HugeTLB Pages](https://docs.kernel.org/admin-guide/mm/hugetlbpage.html)、Ulrich Drepper *What Every Programmer Should Know About Memory*（仓库内已核实，见其 §8）
- 本次复用但未联网逐条复核的 man7 / 内核文档（域名沿用仓库已核实来源，**[未核实]**：未联网复核具体 URL 与版本，仅按通用技术文档名称列出，不作为本机实测依据）：man7 [write(2)](https://man7.org/linux/man-pages/man2/write.2.html)、[fsync(2) / fdatasync(2)](https://man7.org/linux/man-pages/man2/fsync.2.html)、[msync(2)](https://man7.org/linux/man-pages/man2/msync.2.html)、[open(2)](https://man7.org/linux/man-pages/man2/open.2.html)、[madvise(2)](https://man7.org/linux/man-pages/man2/madvise.2.html)，以及 docs.kernel.org 关于 page cache / 回写（`vm.dirty_*`、flusher / bdi-writeback）的文档页
- 互链知识点：[系统调用与 vDSO](../syscall-vdso/README.md)（同批展开）、[延迟测量：计时、直方图与尾延迟](../../low-latency/latency-measurement/README.md)（已展开）、[内核旁路与网卡调优](../../low-latency/kernel-bypass/README.md)（已展开）、[内存池与热路径分配规避](../../low-latency/memory-pool/README.md)（已展开）
- 关联真题：[interview/](../../../interview/README.md) 待拆解，不虚构具体公司 / 题目 / 来源
