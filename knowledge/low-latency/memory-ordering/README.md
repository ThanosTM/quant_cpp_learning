# 内存序与原子操作（Memory Ordering & Atomics）

> 模块: low-latency ｜ 状态: expanded ｜ 深度: L2 ｜ 创建: 2026-11-13 ｜ 更新: 2026-11-13
> 依据: HFT 题库 Q1/Q3/Q5；[research/03 技术栈考点地图](../../../research/03-tech-stack-map.md) §2 low-latency P0「内存序与原子操作（relaxed/acquire/release/seq_cst）」；关联真题 [interview/](../../../interview/README.md) 待拆解

## 1. 一句话定位

内存模型规定「一个线程写的、另一个线程什么时候、按什么顺序能看见」；`std::atomic` 消除数据竞争 UB，而内存序是在「正确性」与「硬件允许的乱序程度」之间选档位——量化热路径里默认用 release/acquire 做发布-订阅，只有确实需要单一全序才付 seq_cst 的代价。

## 2. 为什么面试官爱问

- 一句话筛人：「`flag.store(1, relaxed)` 之后别的线程读到 `flag==1`，凭什么认为前面的数据已经写好？」——答不出 happens-before 的人基本没写过无锁代码。
- 低延迟轮的高频分水岭：无锁队列、行情标志位、发布指针全都建立在内存序上；把 relaxed 当 seq_cst 用会偶发丢数据，把 seq_cst 当默认用会在 ARM 上白付屏障成本（[research/04](../../../research/04-interview-landscape.md) §2 低延迟编码轮）。
- 与体系结构直接相连：store buffer、失效队列、缓存一致性、x86-TSO 与 ARM 弱序，是「背 API」和「懂机制」的分界线；本模块下游 [无锁结构：SPSC 队列、CAS 与 ABA](../lock-free-structures/README.md) 全靠这里打底。

## 3. 前置知识

- [缓存层次与 MESI](../../arch/cache-hierarchy-mesi/README.md)（已展开）：一致性以缓存行为粒度，是理解 store buffer / 失效队列的前提。
- [伪共享与缓存行对齐](../false-sharing/README.md)（已展开）：原子变量也会伪共享，`alignas` 分线是标配。
- [无锁结构：SPSC 队列、CAS 与 ABA](../lock-free-structures/README.md)（本次展开）：本知识点的下游应用，head/tail 就是 release/acquire 的经典用法。
- [分配器 / 内存池](../../cpp/allocators/README.md)（已展开）与 [内存池与热路径分配规避](../memory-pool/README.md)（已展开）：无锁发布常配合预分配，避免回收难题。
- [订单簿数据结构复现实验](../../../experiments/reproductions/002-order-book-data-structures/README.md)：热路径里同步开销的实测语境。
- 依据与真题：[技术栈考点地图](../../../research/03-tech-stack-map.md) §2、[interview/](../../../interview/README.md)（待拆解）。

## 4. 核心讲解

### 4.1 为什么需要内存模型：三层重排

你写下的 `data = 42; flag = 1;` 到了另一个线程眼里，未必还是这个顺序。重排发生在三层：

```text
源码顺序          编译器重排          CPU 执行 / 缓冲              另一线程可见顺序
data=42  ------> flag=1(提前) ----> [store buffer] 未提交 ------> 先看到 flag=1
flag=1   ------> data=42(推后) ---> 命中 L1 立即可见 ----------> 后看到 data=42
```

- **编译器重排**：`-O2` 下编译器在不改变单线程语义的前提下调整指令顺序；普通变量之间它认为没依赖。
- **CPU 重排与 store buffer**：写先进入 store buffer 异步刷出，读可以绕过未提交的写；另一端还有**失效队列（invalidate queue）**，收到失效消息后延迟处理，于是「看见新值」和「看见旧值」可以叠加出反直觉的组合。
- **结果**：单线程看一切正常，多线程看「违反程序序」的观测。内存模型就是语言与硬件之间的契约：规定哪些重排允许、哪些必须被屏障挡住。

注意：这些重排**不是 UB**，而是「合法性范围内的多种执行结果」；真正的 UB 是下面 4.2 的数据竞争。

### 4.2 `std::atomic` 与数据竞争 UB

C++ 规定：两个线程并发访问同一非原子对象、且至少一个是写、且没有 happens-before 排序 → **数据竞争（data race）→ 未定义行为**。UB 不是「读到旧值」这么简单，编译器可以据此做任意优化（把循环读提升成一次读、删掉整个判断）。

`std::atomic<T>` 的两层作用：

1. **原子性**：读-改-写不可被撕裂、不可被打断（`fetch_add` / CAS）；
2. **排序约束**：内存序参数决定它前后普通访存能否越过它，以及能否与其它线程建立同步。

关键区分（本目录实验一的写法依据）：

- 若共享数据**也是 atomic**（即使全 relaxed），则「读到旧值」是**良定义的可见性结果**，不是 UB —— 这正是 litmus test 能安全统计异常次数的前提。
- 若共享数据是**非原子** payload，则必须用 release/acquire（或更强）建立 happens-before，否则就是数据竞争 UB —— 实验二因此只在正确模式下用非原子 payload。

happens-before 是内存模型的骨架：`A` sequenced-before `B`，或 `A` synchronizes-with `B`，可传递得到 `A` happens-before `B`，则 `A` 的写对 `B` 可见。

### 4.3 六种内存序的语义分层

| 内存序 | 用于 | 保证 | 典型代价（概念） |
|---|---|---|---|
| `relaxed` | 任意 | **仅原子性**；不保证其它变量的可见性顺序 | 最便宜，普通 load/store |
| `consume` | load | 依赖序（data dependency），**不推荐**：主流编译器直接提升为 acquire，标准里也长期被弃用讨论 | 等于 acquire |
| `acquire` | load | 本线程其后的读/写不得重排到它之前；读到 release 写的值时建立同步 | ARM `ldar` 类单向屏障 |
| `release` | store | 本线程其前的读/写不得重排到它之后；写出的值可被 acquire 读到 | ARM `stlr` 类单向屏障 |
| `acq_rel` | RMW | 同时具备 acquire + release（读-改-写两侧） | 两者之和 |
| `seq_cst` | 任意 | 上述 + **所有 seq_cst 操作共享一个单一全序（single total order）** | 最贵，常需全屏障 |

分层记忆：**relaxed 只管「这一下原子」，acquire/release 管「我这一侧的前后」，seq_cst 管「全局所有人排成一队」**。RMW 的「release-acquire 档」对应 `acq_rel`（见 §5 实验三）。

### 4.4 release-acquire 的发布-订阅：建立 happens-before

```cpp
// 发布者（producer）                    订阅者（consumer）
payload = make(i);                      while (flag.load(acquire) != 1) { /* spin */ }
flag.store(1, release);  // 发布         use(payload);   // 一定能看到 make(i) 的结果
```

机制：`release` store 把「它之前的所有写」封装进一次发布；`acquire` load 读到那个值后，「它之后的所有读」都能看到被发布的写。二者通过**同一个原子变量**配对，形成 synchronizes-with，从而

```
payload 写  happens-before  release store  synchronizes-with  acquire load  happens-before  payload 读
```

于是非原子 `payload` 不再有数据竞争。要点：

- 必须**同一个**原子变量配对；A 变量 release、B 变量 acquire 不构成同步。
- 自旋等待用 acquire；纯轮询标志位不计数的场景，release/acquire 就够了。
- 换成 `relaxed`：原子性还在，但「flag=1 且 payload 是旧值」在弱序硬件上是**允许**的结果（实验一 MP 实测确实出现），若 payload 非原子还直接变成 UB。

### 4.5 seq_cst 的单一全序、fence 与 x86-TSO / ARM 弱序

**store buffering litmus**（实验一 SB）最能说明 acq_rel 与 seq_cst 的差别：

```
T1: x.store(1); r1 = y.load();      T2: y.store(1); r2 = x.load();
r1==0 && r2==0 是否允许？
relaxed        : 允许（store 还停在 buffer / load 提前）
release-acquire: 仍允许（两线程无同步关系，release/acquire 针对不同变量）
seq_cst        : 禁止（单一全序要求两次 store 必在两次 load 之前被全序排定）
```

本机 20 万轮实测：relaxed 与 acq_rel 都出现成千上万次 `0,0`，**seq_cst 恒为 0**（§5 实验一）。这就是「只靠 release/acquire 拿不到全局全序」的直接证据；需要 Dekker/ Peterson 这类互斥或 IRIW 一致性时才付 seq_cst。

**fence**：`std::atomic_thread_fence(order)` 是独立的屏障，不依附某个原子变量。典型用法是「relaxed 原子 + fence」组合出 acquire/release 语义（例如 `atomic_thread_fence(release)` 夹在写数据与 relaxed store 之间）。fence 的排序约束由标准给出，但必须与原子操作配合，单独对普通变量无效。

**x86-TSO vs ARM 弱序**（架构通识，本机未反汇编核对，不声称本机生成了某条具体指令）：

| | x86-TSO | ARM / ARM64 弱序 |
|---|---|---|
| 允许的乱序 | 主要是 StoreLoad（store buffer 使后续 load 绕过） | StoreStore、LoadLoad、LoadStore、StoreLoad 均可 |
| acquire/release | 普通 `mov` 即可（TSO 已够强），编译器只需阻止编译期重排 | 需 `ldar` / `stlr`（单向屏障） |
| seq_cst / 全屏障 | `lock` 前缀指令或 `mfence` | 更强的全屏障（`dmb` 类） |

因此**同一句 `seq_cst` 在 x86 上常常几乎免费、在 ARM 上明显更贵**；反过来 relaxed 的违规结果在 x86 上更难观察、在 ARM 上容易观察。写跨平台低延迟代码不能拿 x86 的直觉套 ARM。

### 4.6 CAS、失败序、volatile 与 coherence ≠ consistency

**`compare_exchange_weak/strong`**：`strong` 只有当「当前值 ≠ expected」才失败；`weak` **允许伪失败（spurious failure）**——即使值相等也可能失败（LL/SC 实现下被中断/干扰）。所以 weak 必须放进循环，且循环天然容忍伪失败；单线程无竞争时两者结果一样（实验四 10 万次伪失败均为 0，但标准允许，不能据此省掉循环）。

**失败序规则**（实验四逐条打印合法组合）：

- `compare_exchange` 带两个序：成功序 + 失败序；
- 失败序**不能**是 `release` 或 `acq_rel`（失败时不产生写，无所谓发布）；
- 失败序**不能强于**成功序（如 `success=relaxed, failure=seq_cst` 是 UB）；
- 合法组合例：`(release, relaxed)`、`(acq_rel, acquire)`、`(seq_cst, seq_cst)`。

**`volatile` 不是同步工具**：它只保证「每次都真的去内存读写、不被优化掉」，不提供原子性、不建立 happens-before、不阻止 CPU 重排。用它做线程标志位是经典错误；该用 `std::atomic`。

**缓存一致性 ≠ 内存序**（coherence ≠ consistency，接 [cache-hierarchy-mesi](../../arch/cache-hierarchy-mesi/README.md)）：

- **一致性 coherence**：针对**单个**地址，所有核最终就该地址的写入顺序达成一致（MESI 保证）；
- **内存序 consistency**：针对**多个**地址之间，一个核的写以什么顺序被另一个核观察到。
- MESI 让 `flag=1` 最终一定可见，但**不保证** `data` 与 `flag` 的可见先后——后者是内存序的活。把「缓存一致所以不用内存序」当结论，是面试里最隐蔽的错答。

### 4.7 开销量级与反向思考

本机 `fetch_add` 实测（3 次中位数，详见 §5 实验三）：单线程 `relaxed ≈ 1.99 ns/op`、`acq_rel ≈ 3.96`、`seq_cst ≈ 4.02`；4 线程竞争同一缓存行时放大到 `13.12 / 26.46 / 27.78 ns/op`。量级结论：

- 单线程：更强的序约 **2x** relaxed；
- 多线程：瓶颈转为**缓存行在核间 ping-pong**（见 [伪共享](../false-sharing/README.md)），内存序差异被竞争开销掩盖，且噪声大。

**反向思考：什么时候不该用无锁/强序 / 何时负收益**

- 只需要计数、不发布数据 → `relaxed` 足够，上 seq_cst 是纯浪费；
- 竞争激烈的多写者热点 → 原子 RMW 的缓存行争用可能比「mutex + 每线程分片累加再合并」更慢；
- 逻辑本身需要事务性（多字段一致、失败回滚）→ 别硬凑 CAS 循环，一把 `std::mutex` 更短、更对、尾延迟更可控；
- 在 ARM 上把热路径默认全写 seq_cst → 白付全屏障；先按发布-订阅用 acq_rel，只在确需全序的少数点升 seq_cst；
- **不要为了「看起来更快」把 publish 降级成 relaxed**：省下的几纳秒换不来偶发丢数据的正确性。

### 4.8 量化交易场景映射与误区清单

- **行情标志位**（snapshot ready / shutdown flag）：生产者写好行情快照后 `ready.store(seq, release)`，策略线程 `ready.load(acquire)`；shutdown 标志可 relaxed，但涉及资源释放时要配对。
- **SPSC 队列的 head/tail**（见 [lock-free-structures](../lock-free-structures/README.md)）：生产者 release-store tail 发布槽位数据，消费者 acquire-load tail；消费完 release-store head 归还槽位。两侧索引按 [伪共享](../false-sharing/README.md) 的 `alignas` 分线。
- **无锁发布指针**（策略参数、订单簿快照指针）：`atomic<Snapshot*>` + release/acquire 发布；难点在**旧指针何时回收**（ABA / 内存回收，见下游知识点），不是内存序本身。
- **订单簿热路径**（[复现实验 002](../../../experiments/reproductions/002-order-book-data-structures/README.md)）：能用单写者就别引入多写者原子竞争。

**误区清单**

1. 「`volatile` 能同步」——错，见 §4.6。
2. 「缓存一致所以不需要内存序」——错，coherence ≠ consistency。
3. 「relaxed 也能安全发布非原子数据」——错，是数据竞争 UB。
4. 「acq_rel 就等于 seq_cst」——错，SB litmus 实测 acq_rel 仍大量 `0,0`。
5. 「x86 上没复现，说明 relaxed 没问题」——错，架构差异 + 时序随机，未观察 ≠ 不允许。
6. 「weak CAS 不用循环」——错，伪失败合法。
7. 「失败序可以随便填」——错，release/acq_rel 与「强于成功序」是 UB。
8. 「seq_cst 一定比 acq_rel 慢很多」——本机单线程几乎同价，多线程在噪声内互有高低；代价是语义约束而非必然指令数。

## 5. Example 说明

```bash
g++ -std=c++20 -O2 -Wall example.cpp -o example && ./example
```

本机环境：Apple M2 Pro / macOS 26.5.1（Darwin 25.5.0）/ arm64 / Apple clang 17 / 32 GB / `hw.cachelinesize=128` / 12 核；统一内存（UMA），无 NUMA、无硬 CPU 亲和性、无 `perf` PMU。计时用 `std::chrono::steady_clock`。**方差控制**：性能实验程序内 warmup 1 次 + 5 次取中位数；每个程序**整体运行 3 次再取中位数**；litmus 为计数型结果，波动极大，报告 3 次各自原始值与中位数，不以单次计数下结论。

**实验一：message-passing / store-buffering litmus**（每配置 200000 轮，共享变量全为 atomic 以规避 UB）

| 配置 | 异常含义 | 3 次原始值 | 中位数 |
|---|---|---|---|
| MP / relaxed | flag=1 但 data 旧值 | 38 / 188 / 11 | **38** |
| MP / release-acquire | 同上 | 0 / 0 / 0 | **0** |
| MP / seq_cst | 同上 | 0 / 0 / 0 | **0** |
| SB / relaxed | 两读者都读到 0 | 62907 / 4960 / 5642 | **5642** |
| SB / release-acquire | 同上 | 45180 / 86842 / 56232 | **56232** |
| SB / seq_cst | 同上 | 0 / 0 / 0 | **0** |

- MP 证明 **release/acquire 与 seq_cst 消除了「读到旧数据」，relaxed 没有**；本机 ARM 弱序确实能稳定复现 relaxed 的可见性违规（但次数跨轮差 1-2 个数量级，如实报告）。
- SB 证明 **release-acquire 不提供全局全序**：acq_rel 仍出现大量 `0,0`，只有 seq_cst 恒为 0（§4.5）。
- 计数对调度极敏感，仅作「允许 / 不允许」的定性证据；x86-TSO 上 relaxed 违规通常更难观察（本机未验证该平台）。

**实验二：正确的发布-订阅**（2000 轮，payload 非原子 + release/acquire）

- 3 次均：完整性校验失败 **0** 次；`checksum=1253963541386504840` 与期望一致（OK）。
- 结论：非原子 payload 靠 happens-before 安全发布；若改 relaxed 即为 UB（示例不那样写）。

**实验三：`fetch_add` 吞吐 ns/op**（每线程 1000000 次；RMW 的 release-acquire 档用 `acq_rel`；3 次中位数）

| 内存序 | 1 线程 | 2 线程 | 4 线程 |
|---|---|---|---|
| relaxed | 1.99 | 4.51 | 13.12 |
| acq_rel（release-acquire 档） | 3.96 | 14.35 | 26.46 |
| seq_cst | 4.02 | 14.85 | 27.78 |

- 单线程更强序约 2x relaxed；4 线程放大到 13~28 ns/op（缓存行竞争主导）。
- seq_cst 与 acq_rel 在本机差异落在噪声内（3 次里 4 线程值互有高低），**不构成稳定快慢结论**。

**实验四：原子属性 / 失败序 / 伪失败**（确定性，3 次一致）

- `atomic<int>`：`is_always_lock_free=1`、`is_lock_free()=1`、`sizeof=4`；`atomic<uint64_t>`：1 / 1 / 8。
- `atomic<Big(32B)>`：`is_lock_free()=0`、`sizeof=32` —— 大于指针的原子由库内部锁实现，不再是 lock-free。
- 合法失败序 `(release,relaxed)`、`(acq_rel,acquire)`、`(seq_cst,seq_cst)` 三次均 OK；非法组合（failure=release/acq_rel、failure 强于 success）为 UB，代码只列举、不执行。
- CAS 循环 100000 次：weak 伪失败重试 **0**、strong 重试 **0**，终值 `w=100000 s=100000`（单线程无竞争；标准仍允许 weak 伪失败）。

> x86 / Linux 条件编译分支（`cpu_relax` 的 `pause`、平台说明）本机 arm64/macOS **未验证**，仅按架构通识编写。

## 6. 高频面试问答

| 问题 | 30 秒速答 |
|---|---|
| 为什么需要内存模型？ | 编译器重排、CPU 乱序、store buffer/失效队列让写的可见顺序不等于程序序；模型规定哪些重排合法 |
| 数据竞争为什么是 UB？ | 并发访问非原子对象且无 happens-before，编译器可任意优化；用 `std::atomic` 或同步消除 |
| relaxed 保证什么？ | 只保证这一下操作的原子性，不保证其它变量的可见性顺序；非原子数据配 relaxed 就是数据竞争 |
| release/acquire 怎么建立同步？ | 同一原子变量上 release store 与读到该值的 acquire load 形成 synchronizes-with，前置写 happens-before 后续读 |
| seq_cst 贵在哪？ | 在 acquire/release 之上再加所有 seq_cst 操作的单一全序，常需全屏障；SB litmus 只有它能禁掉 `0,0` |
| consume 为什么不用？ | 依赖序难实现，主流编译器直接当 acquire，标准长期讨论弃用；别在新代码里写 |
| x86 与 ARM 最大差别？ | x86-TSO 主要只有 StoreLoad 乱序，acq/rel 近乎免费；ARM 弱序四种乱序都可能，需 `ldar/stlr`，seq_cst 更贵 |
| 缓存一致性等于内存序吗？ | 不等于。coherence 管单个地址的写入顺序，consistency 管多个地址之间的可见顺序 |
| volatile 能当同步吗？ | 不能，只防优化，不提供原子性/happens-before/屏障 |
| compare_exchange 失败序有什么规则？ | 不能是 release/acq_rel，不能强于成功序；weak 允许伪失败必须放循环 |
| atomic 一定 lock-free 吗？ | 不一定；`is_lock_free()` 可能 false（本机 32B 结构实测为 0），由库内部锁实现 |
| 行情标志位该用什么序？ | 发布配 release/acquire；纯计数/仅观察的 shutdown 可 relaxed，涉及资源释放要配对 |

## 7. 深度追问记录（落盘区）

| 日期 | 问题 | 结论摘要 | 联动更新 |
|---|---|---|---|
| 2026-11-13 | 自查：litmus 里「读到旧值」算 UB 吗？为什么把共享变量都做成 atomic？ | 不算。atomic 之间无数据竞争，旧值是 relaxed 允许的可见性结果；只有非原子 payload 配 relaxed 才是 UB。实验一据此安全统计，实验二才改用非原子 payload | §4.2、§5 实验一/二 |
| 2026-11-13 | 自查：为何 SB litmus 在 release-acquire 下仍出现大量 `0,0`？ | 两线程没有同步关系（release/acquire 落在不同变量上），只有 seq_cst 的单一全序禁止该结果。本机 acq_rel 中位数 56232 次、seq_cst 0 次 | §4.5、§5 实验一 |
| 2026-11-13 | 自查：seq_cst 一定比 acq_rel 慢吗？ | 本机单线程约 4.0 ns/op 几乎同价，多线程在噪声内互有高低；代价主要是语义约束而非必然指令数，不能断言稳定排序 | §4.7、§5 实验三 |
| 2026-11-13 | 自查：weak CAS 为什么必须循环，本机却测到 0 次伪失败？ | 标准允许 spurious failure；单线程无竞争 10 万次实测 0 次，但未观察 ≠ 不允许，生产代码必须用循环 | §4.6、§5 实验四 |
| 2026-11-13 | 自查：litmus 计数 3 次差 1-2 个数量级，能写「精确值」吗？ | 不能。忙等 + 无绑核使时序极敏感，只作「允许/不允许」的定性证据，报告原始值与中位数 | §5 实验一 |

## 8. 参考

- ISO/IEC 14882:2020（C++20）§[intro.races] 数据竞争与 happens-before、§[atomics.order] 内存序、§[atomics.fences] fence（核实日期 2026-11-13）
- cppreference: [std::memory_order](https://en.cppreference.com/w/cpp/atomic/memory_order)、[std::atomic](https://en.cppreference.com/w/cpp/atomic/atomic)、[std::atomic_thread_fence](https://en.cppreference.com/w/cpp/atomic/atomic_thread_fence)、[compare_exchange](https://en.cppreference.com/w/cpp/atomic/atomic/compare_exchange)（核实日期 2026-11-13）
- Anthony Williams, *C++ Concurrency in Action*, 2nd ed., 第 5 章「The C++ memory model and operations on atomic types」（核实日期 2026-11-13）
- Arm, *Arm Architecture Reference Manual (Armv8-A)*（弱序、`ldar`/`stlr`）；Intel, *Intel® 64 and IA-32 Architectures SDM Vol. 3A*（`lock` 前缀、`mfence`、TSO）—— 架构通识，本机未反汇编核对（核实日期 2026-11-13）
- [research/03-tech-stack-map.md](../../../research/03-tech-stack-map.md) §2 low-latency P0；[research/04-interview-landscape.md](../../../research/04-interview-landscape.md) §2/§5（quantt C++ Quant Interview Questions Q1/Q3/Q5 出处）（核实日期 2026-11-13）
- 关联真题：[interview/](../../../interview/README.md)（待拆解，不虚构具体题目）
- 关联知识点：[本模块索引](../README.md)、[无锁结构](../lock-free-structures/README.md)、[伪共享](../false-sharing/README.md)、[内存池](../memory-pool/README.md)（已展开）、[缓存层次与 MESI](../../arch/cache-hierarchy-mesi/README.md)、[分配器](../../cpp/allocators/README.md)、[订单簿复现实验](../../../experiments/reproductions/002-order-book-data-structures/README.md)
