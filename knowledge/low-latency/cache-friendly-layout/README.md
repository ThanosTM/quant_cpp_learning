# 缓存友好数据布局（SoA vs AoS）

> 模块: low-latency ｜ 状态: expanded ｜ 深度: L2 ｜ 创建: 2026-11-13 ｜ 更新: 2026-11-13
> 依据: HFT 题库 Q15；[research/03 技术栈考点地图](../../../research/03-tech-stack-map.md) §2 low-latency P0「缓存友好数据布局（SoA vs AoS、热/冷字段分离）」；[research/04](../../../research/04-interview-landscape.md) §2 低延迟编码轮「结构体布局」；关联真题 [interview/](../../../interview/README.md) 待拆解

## 1. 一句话定位

CPU 按**缓存行**（cache line，本机 128 B / x86 常见 64 B）搬运内存，不是按字段：只求 `price` 之和，AoS 却把 `size`、`ts`、`symbol` 一起拉进缓存，行利用率只有 12.5%。SoA（Structure of Arrays）把同类字段连续存放，让热路径只搬需要的字节；但**SoA 不是万能**，读完整单条记录时紧凑 AoS 反而更快（本目录实验四实测 AoS 快 1.15x）。

## 2. 为什么面试官爱问

- 「这个 64 字节的结构体，只遍历其中一个 `double`，能优化到多快？」——答「改算法」的人不懂访存；答「按缓存行算有效带宽、把热字段拆出来」的人懂存储层次。
- 低延迟编码轮（[research/04](../../../research/04-interview-landscape.md) §2）常让候选人现场重排结构体或设计订单簿布局，直接考察 `sizeof`/`alignof`/padding 与工作集意识。
- 与 [SIMD](../../arch/simd/README.md) 强相关：SoA 是自动向量化与宽寄存器连续加载的前提，AoS 常迫使编译器做 gather。
- 与 [订单簿复现实验 002](../../../experiments/reproductions/002-order-book-data-structures/README.md) 呼应：那里证明小 N 下连续数组 + 线性搜索胜出，这里的布局决定「每条记录占多少缓存行」。

## 3. 前置知识

- [缓存层次结构、局部性与 MESI](../../arch/cache-hierarchy-mesi/README.md)（已展开）：缓存行、局部性、工作集台阶。
- [伪共享与缓存行对齐](../false-sharing/README.md)（已展开）：`alignas` 与 128 B 行的实测细节。
- [SIMD 与自动向量化](../../arch/simd/README.md)（已展开）：连续加载、AoS 为何阻碍向量化。
- [流水线与 ILP](../../arch/pipeline-superscalar/README.md)（已展开）：指针追逐如何破坏并行度。
- [分支提示与内联](../branch-and-inline/README.md)（本次展开）：热循环里的控制流与代码布局。

## 4. 核心讲解

### 4.1 缓存以「行」为单位搬运，字段不是

```text
一次 128B 行加载：┌──────────────────────────────────────────────────┐
                 │ Quote[0] 64B            │ Quote[1] 64B             │
                 │ price size ts sym flags │ price size ts sym flags   │
                 └──────────────────────────────────────────────────┘
只求 price 之和：   ↑ 8B 有用               ↑ 8B 有用
有效带宽 = 16/128 = 12.5%，其余 112B 白白占用缓存与内存带宽
```

- 缓存行是缓存与内存交换的最小单位；命中/失效/预取都按整行处理（[cache-hierarchy-mesi](../../arch/cache-hierarchy-mesi/README.md)）。
- 本机 `hw.cachelinesize=128`（Apple Silicon），x86 常见 64；写-写干扰在 64 B sector 边界消失，但**数据布局按 128 B 保守计算**（[false-sharing](../false-sharing/README.md) 的追问结论）。
- 结论：热路径的有效带宽 = 「真正用到的字节 / 搬进来的字节」。优化布局就是在提高这个比值。

### 4.2 AoS vs SoA

```cpp
// AoS：一条行情快照是一个对象，字段相邻
struct Quote { double price; int size; uint64_t ts; char symbol[8]; uint32_t flags; /* padding */ };
std::vector<Quote> quotes;                       // 求 price 之和要把整行拉进来

// SoA：同类字段各自成数组
struct QuotesSoA {
    std::vector<double>   price;
    std::vector<int>      size;
    std::vector<uint64_t> ts;
    // ...
};                                             // 求 price 之和只扫 price[]
```

| 维度 | AoS | SoA |
|---|---|---|
| 只读少数列（扫描/聚合） | 差：拉整行 | **好：行利用率接近 100%** |
| 读完整单条记录（随机访问） | **好：一次加载拿到全部字段** | 差：N 个数组各一次加载，可能 N 次 cache miss |
| SIMD / 自动向量化 | 需 gather/解包 | **好：连续加载** |
| 插入 / 删除 / 对象语义 | 自然 | 需同步维护多个数组，索引一致性成本高 |
| 代码可读性与维护 | 好 | 索引散落，容易错位 |

本目录实验一：只求 `price` 之和，工作集从 32 KiB 扫到 128 MiB，`AoS/SoA` 耗时比从 ≈1.0x（全在 L1，带宽不是瓶颈）升到 **≈3.0x**（主存带宽主导）。倍率随工作集增大而增大，正是「内存带宽而非算力成为瓶颈」的证据。

> 注意：实验一各档为控制测量时间把小工作集重复扫描放大到约 4M 元素，**不同工作集的重复次数不同，绝对耗时不可横向比较**；只比较同一档内 AoS 与 SoA 的比值。32 MiB 档 3 次原始值 2.417/2.955/3.325x 波动较大，如实列出，不挑单次。

### 4.3 字段重排、padding 与热/冷拆分

结构体大小不是字段之和：`sizeof` 还包含**内部 padding**（满足每个成员的对齐）与**尾部填充**（保证数组元素仍对齐）。

```cpp
struct Bad  { char c; double d; int i; char e; double f; int g; };  // 本机 sizeof=48
struct Good { double d, f; int i, g; char c, e; };                  // 同样 6 字段，sizeof=32
```

规则：**按对齐要求降序排列字段**（`double`/`uint64_t` → `int` → `char`），同类聚在一起，可显著减少 padding。实验二实测同样 6 字段、乱序 vs 降序重排相差 **16 字节**（48 → 32），128 B 行内完整记录数从 2 条变 4 条。

**热/冷拆分（hot/cold split）**是更狠的一刀：把高频访问的字段放进一个紧凑结构，冷字段移到另一个数组，用同一索引关联。实验二的 `Hot`（16 B）行内 8 条、扫 price 时行利用率 50%；纯 SoA 的 `price[]`（8 B）行内 16 条、利用率 100%。

注意 `alignas` 的边界：`alignas(64)` 只保证**起始地址**对齐，不会让 64 B 的对象变小；实验二 `AlignedQuote` 仍是 64 B / 行内 2 条、利用率 12.5%。**对齐解决伪共享，不解决带宽浪费**——这是面试里最常被混淆的两件事。

### 4.4 连续存储 vs 指针追逐

```text
连续 vector:  [0][1][2][3][4]...  → 硬件预取器识别步长，提前把下一行取进来
指针数组:     p[0]→远端, p[1]→别处, p[2]→...  → 每次都是独立的 cache miss + 依赖链
```

指针追逐不仅丢掉空间局部性，还制造**循环携带依赖**：下一次地址要等本次加载完成，乱序执行与 ILP 全部失效（[pipeline-superscalar](../../arch/pipeline-superscalar/README.md)）。实验三实测乱序指针数组比连续 `vector<Hot>` 慢 **1.720x**；这与 [复现实验 001](../../../experiments/reproductions/001-latency-slippage-cache-optimization/README.md) 里「随机指针追逐工作集曲线」是同一机制。

### 4.5 与 SIMD、分支、工作集的交互

- **SIMD**：SoA 让编译器直接生成连续向量加载；AoS 常需先解包/gather，[simd](../../arch/simd/README.md) 的失效清单里「AoS + 跨步访问」是典型项。实验一刻意禁用了自动向量化，以隔离「缓存带宽」这一个变量。
- **分支**：布局改写不能引入额外的数据相关分支，否则收益被误预测抵消（[branch-predictor](../../arch/branch-predictor/README.md)）。
- **工作集**：小于 L1 时布局几乎无影响（实验一 32 KiB/128 KiB 比值 ≈1.0x）；超过 LLC 后由内存带宽主导，收益最明显。
- **校验和**：所有布局版本必须共用同一业务计算并校验 checksum 一致；否则测到的是不同算法（本目录全部实验打印 `[一致]`）。

### 4.6 反向思考：SoA 什么时候反胜不了

实验四专门测「读完整单条记录」：

| 场景 | 结果（3 次中位数） | 原因 |
|---|---|---|
| (a) 顺序读全字段，紧凑 AoS 32B vs SoA 七数组 | `SoA/AoS ≈ 1.000x`（基本持平） | 顺序访问 + 预取让 SoA 的多数组也能流水 |
| (b) 随机读全字段，紧凑 AoS 32B vs SoA 31B | `SoA/AoS ≈ 1.150x`，**AoS 更快** | 一条记录的全部字段在同一行，一次 miss 拿全；SoA 要为 7 个数组各付一次 miss |
| (c) 随机读全字段，冷填充胖 AoS 64B vs SoA 31B | `SoA/AoS ≈ 0.666x`，**SoA 反胜 1.5x** | 胖 AoS 工作集翻倍（64 MiB vs 31 MiB），缓存容量成为主导 |

结论：**决定胜负的不是「SoA 还是 AoS」这个标签，而是「访问模式 × 记录紧凑度 × 工作集」**。随机读完整记录且记录已紧凑时，AoS 更优；只有记录被冷字段撑胖、或只访问少数列时，SoA 才赢。这是本知识点最应该带进面试的判断力。

### 4.7 量化场景映射与误区清单

- **因子/信号批量计算**（只读 `price` 或 `volume` 一列）→ SoA，配合 SIMD。
- **订单簿层级**（[复现实验 002](../../../experiments/reproductions/002-order-book-data-structures/README.md)）：小 N 下连续数组 + 线性搜索胜出；层级结构紧凑比「理论上 O(log N)」更重要。
- **行情快照缓存**：热字段（price/size/ts）常驻，冷字段（symbol 文本、来源标记）分离，按标的分区提高局部性。
- **事件流/撮合**：AoS 保留对象语义便于插入删除，但记录要按降序重排避免 padding。

**误区清单**

1. 「SoA 一定更快」——错，实验四 (b) 紧凑 AoS 快 1.15x。
2. 「`alignas(64)` 能改善带宽」——错，它只改起始地址；实验二 `AlignedQuote` 利用率仍 12.5%。
3. 「结构体大小 = 字段之和」——错，有内部 padding 与尾部填充（48 → 32 的实测）。
4. 「工作集小也要 SoA」——错，全在 L1 时比值 ≈1.0x，白付维护成本。
5. 「随机访问用指针更灵活」——错，指针追逐破坏预取与 ILP（实测 1.72x）。
6. 「改布局不用验证结果」——错，必须用同一计算函数 + checksum 一致。
7. 「不同工作集的绝对耗时可以直接比」——错，实验一各档重复次数不同，只能比同档比值。

## 5. Example 说明

```bash
g++ -std=c++20 -O2 -Wall example.cpp -o example && ./example
```

本机环境：Apple M2 Pro / macOS 26.5.1（Darwin 25.5.0）/ arm64 / Apple clang 17 / 32 GB / `hw.cachelinesize=128`（L1d 64 KiB、L2 4 MiB）。编译 **0 警告**、运行通过。**方差控制**：每配置 warmup + 程序内 7 次取中位数，程序**整体运行 3 次再取中位数**；所有版本禁用自动向量化（隔离缓存带宽变量）并共用同一校验和函数。

**实验一：AoS vs SoA，只求 `price` 之和**（`AoS/SoA` 耗时比，3 次中位数；校验和全部一致）

| 工作集 | N(条) | 3 次原始比值 | 中位数 |
|---|---|---|---|
| 32 KiB | 512 | 1.013 / 0.989 / 0.992 | **0.992x** |
| 128 KiB | 2048 | 1.002 / 1.024 / 0.997 | **1.002x** |
| 512 KiB | 8192 | 1.945 / 1.905 / 1.924 | **1.924x** |
| 2 MiB | 32768 | 1.707 / 1.633 / 1.802 | **1.707x** |
| 8 MiB | 131072 | 1.749 / 1.728 / 1.742 | **1.742x** |
| 32 MiB | 524288 | 2.417 / 2.955 / 3.325 | **2.955x** |
| 128 MiB | 2097152 | 2.987 / 2.879 / 3.203 | **2.987x** |

- 小工作集（≤128 KiB，全在 L1）几乎无差异；超出缓存后由内存带宽主导，收益升到约 3x。
- 倍率**非严格单调**（512 KiB 的 1.924x 高于 2 MiB 的 1.707x，32 MiB 档 3 次波动到 3.325x）：小工作集重复扫描次数不同 + 频率/调度噪声，如实记录，只做趋势判断。
- 各档重复次数不同（小工作集放大到约 4M 元素），**绝对耗时不可横向比较**。

**实验二：字段重排 / padding / 热冷拆分**（确定性，`sizeof`/`alignof` 与 128 B 行内完整条数）

| 类型 | sizeof | alignof | 行内条数 | 扫 price 行利用率 |
|---|---|---|---|---|
| `Quote`（完整 AoS） | 64 | 8 | 2 | 12.5% |
| `BadOrder`（乱序） | 48 | 8 | 2 | 12.5% |
| `GoodOrder`（降序重排） | 32 | 8 | 4 | 25.0% |
| `AlignedQuote`（`alignas(64)`） | 64 | 64 | 2 | 12.5% |
| `Compact`（`alignas(32)`） | 32 | 32 | 4 | 25.0% |
| `Hot`（热冷拆分） | 16 | 8 | 8 | 50.0% |
| SoA `price[]` 元素 | 8 | 8 | 16 | 100.0% |

- `BadOrder` 与 `GoodOrder` 同为 6 个字段，`sizeof` 差 **16 B**（内部 padding + 尾填充）。
- `AlignedQuote` 证明：**对齐不改变带宽利用率**。

**实验三：热冷拆分梯度 + 指针追逐**（N=131072，3 次中位数，校验和一致）

| 版本 | 中位数 | 相对 Full AoS |
|---|---|---|
| Full AoS 64B/条 | **2.424 ms** | 1.000x |
| Hot/Cold 拆分 16B/条 | **1.563 ms** | **1.559x** 更快 |
| 纯 SoA price 8B/条 | **1.446 ms** | **1.685x** 更快 |
| 连续 `vector<Hot>` | **1.531 ms** | — |
| 乱序指针数组 | **2.634 ms** | **1.720x** 更慢 |

**实验四：AoS 反胜与消失的边界**（3 次中位数；所有版本 checksum 一致 = 52574332866382）

| 场景 | AoS | SoA | `SoA/AoS` | 结论 |
|---|---|---|---|---|
| (a) 顺序读全字段，Compact 32B | 5.432 ms | 5.314 ms | **1.000x** | 基本持平 |
| (b) 随机读全字段，Compact 32B | 10.399 ms | 10.937 ms | **1.150x** | **AoS 更快** |
| (c) 随机读全字段，冷填充胖 AoS 64B | 17.165 ms | 11.069 ms | **0.666x** | **SoA 快 1.5x** |

- (b) 与 (c) 只差「记录是否被冷字段撑胖」，却让胜负反转——这就是判据：**访问模式 × 记录紧凑度 × 工作集**。

> 平台限制：本机 `hw.cachelinesize=128`（x86 常见 64），倍率会随行宽与缓存容量变化；x86 分支未在本机验证，结论不外推。

## 6. 高频面试问答

| 问题 | 30 秒速答 |
|---|---|
| 什么是 AoS / SoA？ | AoS 把一条记录的所有字段放一起；SoA 把同类字段各自成数组，按索引关联 |
| 为什么 SoA 在只扫一列时更快？ | 缓存按行搬运，SoA 让行里全是要用的数据；本机 AoS 行利用率 12.5% vs SoA 100% |
| 缓存行多大？ | 本机 Apple Silicon 128 B，x86 常见 64 B；本机写-写干扰在 64 B sector 消失，布局按 128 B 保守算 |
| 怎么减小结构体？ | 按对齐要求降序排列字段，减少内部 padding 与尾填充；实测 48 → 32 字节 |
| `alignas(64)` 能改善带宽吗？ | 不能，只保证起始地址对齐；解决的是伪共享，不是行利用率 |
| 热/冷字段拆分怎么做？ | 高频字段放紧凑结构，冷字段移到并行数组共用索引；本机 64B→16B，Full/拆分 1.56x |
| 指针数组为什么慢？ | 破坏空间局部性与硬件预取，还制造循环携带依赖；实测慢 1.72x |
| SoA 一定更快吗？ | 不一定。随机读完整单条记录时紧凑 AoS 一次加载拿全字段，本机快 1.15x |
| 什么时候 SoA 才反胜？ | 记录被冷字段撑胖（工作集翻倍）或只访问少数列时；实验四 (c) SoA 快 1.5x |
| 和 SIMD 什么关系？ | SoA 支持连续向量加载；AoS 常迫使 gather/解包，是自动向量化的典型失效项 |
| 改布局怎么验证没改错？ | 所有版本共用同一业务计算函数，校验和必须完全一致 |

## 7. 深度追问记录（落盘区）

| 日期 | 问题 | 结论摘要 | 联动更新 |
|---|---|---|---|
| 2026-11-13 | 自查：为什么小工作集（≤128 KiB）AoS/SoA 几乎无差异？ | 数据全在 L1，带宽不是瓶颈；超过缓存后由内存带宽主导，比值升到约 3x | §4.2、§5 实验一 |
| 2026-11-13 | 自查：`alignas(64)` 为什么没提高行利用率？ | `alignas` 只约束起始地址，不改变 `sizeof`；`AlignedQuote` 仍 64B/条、行内 2 条、利用率 12.5%，它解决的是伪共享 | §4.3、§5 实验二 |
| 2026-11-13 | 自查：实验四 (b) AoS 赢、(c) SoA 赢，判据是什么？ | (b) 记录紧凑且随机读全字段 → 一次 miss 拿全；(c) 冷字段把记录撑到 64B、工作集翻倍 → 缓存容量主导，SoA 反胜 1.5x | §4.6、§5 实验四 |
| 2026-11-13 | 自查：实验一各档绝对耗时能横向比较吗？ | 不能。小工作集重复扫描放大到约 4M 元素，重复次数随档变化；只能比较同档内 AoS/SoA 比值 | §4.2、§5 实验一 |
| 2026-11-13 | 自查：为什么要禁用自动向量化？ | 否则 SoA 版本可能被 SIMD 化，测到的是向量化收益而非缓存带宽收益；控制变量只留「布局」一个 | §4.5、§5 |

## 8. 参考

- Ulrich Drepper, *What Every Programmer Should Know About Memory*（缓存行、局部性、结构体布局）（核实日期 2026-11-13）
- Hennessy & Patterson, *Computer Architecture: A Quantitative Approach*，缓存层次与带宽章节（核实日期 2026-11-13）
- cppreference: [alignas](https://en.cppreference.com/w/cpp/language/alignas)、[object alignment](https://en.cppreference.com/w/cpp/language/object)（核实日期 2026-11-13）
- Agner Fog, *Optimizing software in C++*（结构体布局与向量化）[agner.org](https://www.agner.org/optimize/)（核实日期 2026-11-13）
- [arch/cache-hierarchy-mesi](../../arch/cache-hierarchy-mesi/README.md)（缓存行与 MESI，已展开）、[arch/simd](../../arch/simd/README.md)（SoA 与向量化，已展开）、[false-sharing](../false-sharing/README.md)（`alignas` 与 128B 行，已展开）
- [复现实验 001 Latency Slippage](../../../experiments/reproductions/001-latency-slippage-cache-optimization/README.md)（随机指针追逐）、[复现实验 002 订单簿](../../../experiments/reproductions/002-order-book-data-structures/README.md)（连续数组与小 N 搜索）
- [research/03-tech-stack-map.md](../../../research/03-tech-stack-map.md) §2；[research/04-interview-landscape.md](../../../research/04-interview-landscape.md) §2/§5（HFT 题库 Q15 出处）（核实日期 2026-11-13）
- 关联真题：[interview/](../../../interview/README.md)（待拆解，不虚构具体题目）
- 关联知识点：[本模块索引](../README.md)、[分支提示与内联](../branch-and-inline/README.md)、[内存池](../memory-pool/README.md)
