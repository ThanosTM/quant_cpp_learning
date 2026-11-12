# 内存池与热路径分配规避

> 模块: low-latency ｜ 状态: expanded ｜ 深度: L2 ｜ 创建: 2026-11-13 ｜ 更新: 2026-11-13
> 依据: HFT 题库 Q20；[research/03 技术栈考点地图](../../../research/03-tech-stack-map.md) §2 low-latency P1「内存池与热路径分配规避」与 §1「分配器 / 内存池 / placement new」；[research/04](../../../research/04-interview-landscape.md) §2 评分侧重点「热路径分配意识」；关联真题 [interview/](../../../interview/README.md) 待拆解

## 1. 一句话定位

模块信条：**热路径上的分配几乎总是 bug 而非优化机会**。`new/delete` 背后是分配器锁、bin/arena 查找、元数据写、可能触发的 `mmap` 与首次触页，它不只慢，更会把**不可预测的尾刺**带进 p999；解法是启动时预分配 + 复用（固定容量对象池、bump allocator），把分配从请求路径移到初始化路径。

## 2. 为什么面试官爱问

- 低延迟编码轮（[research/04](../../../research/04-interview-landscape.md) §2）明确考察「热路径分配意识」：看到 `auto p = std::make_unique<Order>(...)` 出现在每笔行情处理里，能不能立刻指出问题并给出替代方案。
- 区分度在**尾延迟**而非吞吐：只答「malloc 慢」是初级；答「分配器锁竞争 + 首次触页 + 堆碎片让 p999 失控，且 fast path 的 p50 可能看不出差别」才是做过在线系统。
- 与 [cpp/allocators](../../cpp/allocators/README.md)（allocator 模型、`std::pmr`、placement new）互补：那里讲语言机制，这里讲低延迟工程决策。
- 与 [延迟测量](../latency-measurement/README.md) 构成闭环：不报 p999 就根本看不出池化的价值（本目录实验二 p50 三者相同，p999 差 74 倍）。

## 3. 前置知识

- [分配器与内存池](../../cpp/allocators/README.md)（已展开）：allocator traits、`std::pmr`、placement new、对象池原型。
- [虚拟内存：页表、TLB 与缺页](../../os/virtual-memory-tlb/README.md)（已展开）：首次触页为什么贵。
- [延迟测量：计时、直方图与尾延迟](../latency-measurement/README.md)（本次展开）：p50/p99/p999 与样本量。
- [缓存友好数据布局](../cache-friendly-layout/README.md)（本次展开）：池化对象同样要考虑缓存行与字段布局。
- [无锁结构：SPSC 队列、CAS 与 ABA](../lock-free-structures/README.md)（本次展开）：跨线程归还对象时的 ABA 与内存回收。

## 4. 核心讲解

### 4.1 `new/delete` 到底做了什么

```text
new T
 ├─ operator new(size)          → malloc(size)
 │    ├─ 线程本地缓存 tcache / arena 查找（可能有锁）
 │    ├─ bin 扫描、块拆分、元数据（size/flag）写入
 │    ├─ 大块 → mmap → 只拿到虚拟地址
 │    └─ 首次写入 → 缺页中断 → 页表/TLB 填充   ← 尾刺主要来源
 ├─ T::T()                      构造
 └─ 返回指针

delete p
 ├─ T::~T()                    析构
 └─ free(p) → 合并/归还 tcache/arena，可能 munmap
```

成本不在「几条指令」，而在**不可预测**：小对象通常有线程缓存、几十纳秒；一旦触发 arena 锁竞争、堆扩张或 `mmap` + 首次触页，就是微秒到几十微秒的尖刺。此外每次分配/释放都要写堆元数据，会污染数据缓存并把相邻热数据挤出缓存行（[cache-hierarchy-mesi](../../arch/cache-hierarchy-mesi/README.md)）。

### 4.2 为什么必须看 p999

| | p50（快路径） | p999（最坏 0.1%） |
|---|---|---|
| `new/delete` | 分配器 tcache 命中，几十 ns | 页错误 / 锁竞争 / `mmap`，可达几十 µs |
| 预分配池 | 一次指针弹出，几 ns | 同样几 ns（无系统调用、无缺页） |

本目录实验二 p50 三者在 `steady_clock` 的 41 ns 量化下**全部相同**（0 或 42 ns），吞吐却差 25~34 倍、p999 差约 74 倍。这正是 [延迟测量](../latency-measurement/README.md) 的核心结论：**只看平均值/中位数会完全漏掉池化的收益**。

> ⚠️ 实验二的 `new/delete` 尾刺是**人为注入**的：每 512 次迭代注入一次 1 MiB 大消息，让 heap 走运行期 `mmap` + 首次触页，池/bump 则使用启动期 pre-fault 的预分配缓冲。目的是可控地复现「分配把页错误带进热路径」这一机制，**不代表常态 malloc 天然有 52 µs 的 p999**。生产里这类尖刺由堆扩张、碎片整理、其它线程的分配竞争与调度共同造成，更稀疏也更难复现。

### 4.3 固定容量对象池：free-list + placement new

```cpp
template <class T, std::size_t Cap>
class FixedPool {
    alignas(T) std::byte storage_[sizeof(T) * Cap];   // 启动时一次性分配
    std::size_t free_list_[Cap];                      // 空闲索引栈
    std::size_t free_top_ = Cap;

public:
    T* allocate() {
        if (free_top_ == 0) return nullptr;           // 明确耗尽策略，不偷偷 malloc
        return new (slot(free_list_[--free_top_])) T; // placement new：只构造
    }
    void deallocate(T* p) {
        p->~T();                                      // 显式析构
        free_list_[free_top_++] = index_of(p);        // 归还索引，地址复用
    }
};
```

要点：

- **构造/析构与内存分配解耦**：placement new 只调用构造函数，内存早已存在；归还时必须显式调用析构，否则对象资源泄漏。
- **free-list 用索引而非裸指针**：便于检测重复释放、越界与 ABA（[lock-free-structures](../lock-free-structures/README.md)）。
- **耗尽策略要显式**：返回 `nullptr`、阻塞、还是扩容？热路径里静默 fallback 到 `malloc` 是最危险的选择——它把确定性重新变成不确定。
- **对齐**：`alignas(T)` 或 `std::aligned_storage` 保证 `addr % alignof(T) == 0`；本机 `Order` 为 `alignas(64)`，实验一实测地址间距 64 字节、起始 `%64=0`，与 [伪共享](../false-sharing/README.md) 的缓存行对齐一致。
- **单线程池不是线程安全的**：多线程归还需要无锁 free-list 或每线程池（TLS），后者更简单也更快。

### 4.4 同族手段对比：bump / pmr / slab

| 手段 | 分配 | 释放 | 适用 | 代价 |
|---|---|---|---|---|
| 固定容量对象池 | 弹 free-list，O(1) | 单个归还、可复用 | 同尺寸对象反复创建销毁（订单、事件） | 容量固定、需管理生命周期 |
| bump / monotonic arena | 指针 +size，O(1) | **整体重置**，不支持单个 | 一个请求/一批行情内的临时对象 | 生命周期必须同批结束 |
| `std::pmr::monotonic_buffer_resource` | 同上，标准库实现 | 同上 | 与标准容器组合，避免模板类型爆炸 | 资源指针间接开销（[cpp/allocators](../../cpp/allocators/README.md) 实测 24→32 字节） |
| `std::pmr::unsynchronized_pool_resource` | 按大小分级 | 单个归还 | 多种尺寸、无跨线程共享 | 内部仍要管理 chunk |
| slab / 分级池 | 按 size class 分块 | 归还到对应 slab | 通用服务、多线程 | 实现复杂、内部碎片 |

选择顺序：**能预分配就预分配 → 能批量释放就 bump → 需要单个归还再上对象池 → 尺寸不定才考虑通用池**。热路径里最忌讳的是「为了通用性引入一个什么都能干的 allocator」。

### 4.5 生命周期、对齐与常见坑

- **悬垂指针**：对象归还后内存仍在，旧指针仍「可读」，是最难查的 bug；归还时置空、用句柄/索引而非裸指针。
- **析构遗漏**：placement new 的对象不会自动析构；池析构时若还有 live 对象，必须显式全部析构，否则资源泄漏（实验四用 ctor/dtor 计数与 `live=0` 校验）。
- **重复释放 / 越界**：free-list 里加水位与索引范围检查（实验四验证重复释放被拦截）。
- **over-aligned 类型**：`alignas(64)` 对象需要按 64 对齐的存储，普通 `new` 在 C++17 起支持对齐分配，但手写池必须自己处理。
- **ABI 与缓存行**：把冷热字段拆开（[cache-friendly-layout](../cache-friendly-layout/README.md)），别让池化对象大到跨越两条缓存行。
- **跨线程归还**：涉及 ABA 与安全内存回收（hazard pointer / epoch），是 [无锁结构](../lock-free-structures/README.md) 里最难的一环；单线程池 + 消息传递往往更划算。

### 4.6 反向思考：什么时候不该用池

- 对象大小/数量**不确定**、生命周期长短不一 → 固定容量池要么浪费要么耗尽。
- 长生命周期对象（配置、连接、线程池）→ 启动时创建一次即可，不需要池。
- 需要**把内存还给 OS**（内存受限、批处理结束）→ bump/monotonic 只会越占越多。
- 低频路径（初始化、运维接口、错误处理）→ 直接用 `new`，可读性更重要；优化只会增加心智负担。
- 团队无法保证生命周期正确性时 → 池化引入的悬垂/重复释放风险，比省下的纳秒贵得多。

### 4.7 量化场景映射与误区清单

- **行情消息解析**：每条 tick 一个对象 → 预分配环形对象槽，随解析复用，不进堆。
- **订单/事件对象**：固定容量池 + 索引句柄；下单链路的 p999 预算不容许 `mmap`。
- **日志与监控缓冲**：预分配 + 批量提交，避免逐条分配（[延迟测量](../latency-measurement/README.md) 的 per-thread 直方图同理）。
- **回测/批处理**：每个批次一个 monotonic arena，批次结束整体 reset。

**误区清单**

1. 「池化只是为了快」——更主要是**确定性**：消除 p999 尖刺。
2. 「`reserve` 一下就够了」——只解决容器扩容，不解决容器里对象本身的分配。
3. 「智能指针能解决热路径分配」——`make_shared` 仍要分配控制块；关键是别在热路径创建。
4. 「池耗尽时 fallback 到 malloc」——把确定性丢掉了；应显式失败/降级并告警。
5. 「placement new 会自动析构」——不会，必须显式调用 `~T()`。
6. 「对象池天然线程安全」——不是，跨线程要额外同步或分片。
7. 「只用吞吐判断收益」——错，尾延迟才是主战场（§4.2）。

## 5. Example 说明

```bash
g++ -std=c++20 -O2 -Wall example.cpp -o example && ./example
```

本机环境：Apple M2 Pro / macOS 26.5.1（Darwin 25.5.0）/ arm64 / Apple clang 17 / 32 GB / 页 16 KiB / `hw.cachelinesize=128`；计时 `std::chrono::steady_clock`（约 41 ns 量化）。编译 **0 警告**、运行通过。**方差控制**：性能实验 warmup 1 轮 + 程序内 5 轮取中位数，程序**整体运行 3 次再取中位数**；正确性实验用构造/析构计数与 checksum 校验。编译产物输出到 `/tmp`，不在仓库留文件。

**实验一：固定容量对象池**（`Order` 为 `alignas(64)`，Capacity=8）

- `sizeof(Order)=64`、`alignof(Order)=64`、`storage=512` 字节，起始地址 `%64=0`；三个对象地址 `%64` 均为 0、相邻间距 64 字节。
- 释放后再分配：**复用同一地址**（新 id=4）；容量耗尽时成功 allocate=8、第 9 次返回 `nullptr`；全部释放后 `used()=0`、`free_count()=8`。

**实验二：`new/delete` vs 固定对象池 vs bump allocator**（N=200,000，3 次中位数）

| 来源 | 吞吐 ns/op | p50 | p99 | p999 | max(ns) | ≥10µs 次数 |
|---|---|---|---|---|---|---|
| `new/delete` | **134.0** | 0 | 42 | **52708** | 179542 | **392** |
| 固定对象池 | **5.2** | 0 | 42 | **708** | 13541 | **1** |
| bump arena | **3.9** | 0 | 42 | **708** | 7833 | **0** |

- 吞吐比 `new/delete` / 池 ≈ **25.8x**，/ bump ≈ **34.4x**；p999 比 ≈ **74x**。
- p50 三者相同（0 或 42 ns）是 `steady_clock` 41 ns 量化所致，单次包围分辨不出快路径差异——必须看吞吐、p999 与尾刺计数（[延迟测量](../latency-measurement/README.md) §4.4）。
- ⚠️ **注入声明**：每 512 次迭代人为注入一次 1 MiB 大消息，heap 走运行期 `mmap` + 首次触页，池/bump 走启动期 pre-fault 缓冲。该设计用于可控复现「分配引入页错误」的机制，**不是常态 malloc 的天然 p999**（详见 §4.2）。

**实验三：预热差异（首次触页 vs 已驻留）**（8 MiB 缓冲，步长 4096 B，3 次中位数）

| 阶段 | 每点耗时 |
|---|---|
| cold 首次触页 | **239.2 ns** |
| warm 已驻留 | **6.6 ns** |
| cold / warm | **38.5x**（3 次 38.5 / 33.3 / 43.9） |

- 与 [virtual-memory-tlb](../../os/virtual-memory-tlb/README.md) 的首次触页量级一致；启动时 `pre-fault` 就是把这段成本移出请求路径。校验和一致（expected=135639041）。

**实验四：正确性校验**（两轮各分配/释放 1000 个对象，容量 1024）

- `ctor_count=2000`、`dtor_count=2000`、`live=0`、`used()=0`、`free_count()=1024`；两轮 checksum 一致。
- 重复释放被拦截、地址集合复用（`|s1|=1000` 且 `s1==s2`）、无泄漏 → **校验通过**。

> 平台限制：本机 macOS 无硬绑核、无 `perf` PMU；分配器的真实行为随 libc 版本与并发负载变化，注入实验只作机制演示，不外推到生产数值。

## 6. 高频面试问答

| 问题 | 30 秒速答 |
|---|---|
| 热路径为什么不该分配？ | 不只是慢：分配器锁、堆元数据、`mmap` 与首次触页把不可预测的尖刺带进 p999 |
| 池化的最大收益是什么？ | 确定性，不是吞吐；本机 p50 三者相同，p999 差约 74x |
| 固定容量对象池怎么实现？ | 预分配对齐存储 + 索引 free-list + placement new 构造 + 显式析构 + 归还索引 |
| placement new 要注意什么？ | 必须显式调用析构、保证 `alignas` 对齐、处理重复释放与耗尽策略 |
| bump allocator 适合什么？ | 一批对象同生命周期、可整体 reset；不能单个释放 |
| 池耗尽了怎么办？ | 显式失败/降级并告警，不要静默 fallback 到 malloc，否则确定性丢失 |
| `reserve` 能替代池吗？ | 不能，只解决容器扩容，不解决元素对象本身的分配 |
| 跨线程归还有什么坑？ | free-list 需要同步或 TLS 分片；裸指针归还涉及 ABA 与安全内存回收 |
| 什么时候不该用池？ | 尺寸/数量不定、生命周期长、需要归还 OS、低频路径、生命周期正确性没把握时 |
| 怎么证明池没有泄漏？ | 构造/析构计数 + live 归零 + checksum + 地址复用校验（本目录实验四） |

## 7. 深度追问记录（落盘区）

| 日期 | 问题 | 结论摘要 | 联动更新 |
|---|---|---|---|
| 2026-11-13 | 自查：为什么 p50 三者相同而吞吐差 25x？ | `steady_clock` 约 41 ns 量化使单次包围只能得到 0/42 ns；池化收益体现在吞吐、p999 与尾刺计数，不在 p50 | §4.2、§5 实验二 |
| 2026-11-13 | 自查：52 µs 的 malloc 尾刺是常态吗？ | 不是。实验每 512 次注入一次 1 MiB 大消息，人为制造 `mmap` + 首次触页；用于复现机制，正文与 §5 均标注注入，不冒充天然值 | §4.2、§5 实验二 |
| 2026-11-13 | 自查：placement new 的对象谁负责析构？ | 池负责显式 `~T()`；池析构时若仍有 live 对象必须全部析构。实验四用 ctor/dtor 计数与 `live=0` 校验 | §4.3、§4.5、§5 实验四 |
| 2026-11-13 | 自查：为什么要按索引而不是裸指针做 free-list？ | 便于检测重复释放/越界、避免地址复用带来的 ABA 歧义；与无锁结构的 tagged pointer 思路一致 | §4.3、§4.5 |
| 2026-11-13 | 自查：冷启动预热为什么值 38.5x？ | 首次触页要填页表与 TLB（本机 16 KiB 页），预分配 + pre-fault 把成本移到初始化阶段 | §4.4、§5 实验三 |

## 8. 参考

- ISO/IEC 14882:2020（C++20）§[new.delete]、§[expr.new] placement new；cppreference: [placement new](https://en.cppreference.com/w/cpp/language/new)、[std::pmr](https://en.cppreference.com/w/cpp/memory/memory_resource)（核实日期 2026-11-13）
- glibc malloc 设计（`arena` / `tcache` / `bin` / `mmap` 阈值）与 `mallopt(3)`、`madvise(2)`、`mlock(2)` man pages（核实日期 2026-11-13）
- [cpp/allocators](../../cpp/allocators/README.md)（allocator 模型与 `std::pmr`，已展开）、[os/virtual-memory-tlb](../../os/virtual-memory-tlb/README.md)（缺页与预触，已展开）
- [延迟测量](../latency-measurement/README.md)（p999 方法论）、[缓存友好布局](../cache-friendly-layout/README.md)（池化对象的字段布局）、[无锁结构](../lock-free-structures/README.md)（ABA 与回收）
- [research/03-tech-stack-map.md](../../../research/03-tech-stack-map.md) §1/§2；[research/04-interview-landscape.md](../../../research/04-interview-landscape.md) §2（HFT 题库 Q20 出处）（核实日期 2026-11-13）
- 关联真题：[interview/](../../../interview/README.md)（待拆解，不虚构具体题目）
- 关联知识点：[本模块索引](../README.md)、[伪共享](../false-sharing/README.md)
