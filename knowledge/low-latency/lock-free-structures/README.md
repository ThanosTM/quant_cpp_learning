# 无锁结构：SPSC 队列、CAS 与 ABA

> 模块: low-latency ｜ 状态: expanded ｜ 深度: L2 ｜ 创建: 2026-11-13 ｜ 更新: 2026-11-13
> 依据: HFT 题库 Q4-Q7；[research/03 技术栈考点地图](../../../research/03-tech-stack-map.md) §2 low-latency P0「无锁结构：SPSC 环形队列、CAS、ABA」；关联真题 [interview/](../../../interview/README.md) 待拆解

## 1. 一句话定位

无锁结构用原子操作替代互斥锁来换取可预期的尾延迟，但「无锁」只是**系统级**进展保证——本模块信条是 **lock-free ≠ wait-free**；真正简单又真 wait-free 的是 SPSC 环形缓冲，而 CAS 循环与 ABA、尤其是内存回收，才是无锁最难的部分。

## 2. 为什么面试官爱问

- 低延迟编码轮最爱让手写 SPSC 队列（[research/04](../../../research/04-interview-landscape.md) §2）：它能在 20 行里同时考内存序、伪共享、索引边界、进展保证，区分度极高。
- 「无锁是不是一定比锁快」「lock-free 和 wait-free 什么区别」是筛掉背名词的经典追问；答不出进展保证的定义，基本没做过并发数据结构。
- 与 [内存序与原子操作](../memory-ordering/README.md) 强耦合：SPSC 的 head/tail 就是 release/acquire 的教科书用例，本页是它的落地。

## 3. 前置知识

- [内存序与原子操作](../memory-ordering/README.md)（本次展开）：release/acquire、happens-before、CAS 失败序规则，本页全部依赖。
- [伪共享与缓存行对齐](../false-sharing/README.md)（已展开）：head/tail 必须分线，否则越无锁越慢。
- [缓存层次与 MESI](../../arch/cache-hierarchy-mesi/README.md)（已展开）：缓存行 ping-pong 的硬件成因。
- [分配器 / 内存池](../../cpp/allocators/README.md)（已展开）与 [内存池与热路径分配规避](../memory-pool/README.md)（已展开）：预分配是无锁绕开回收难题的常用手段。
- [订单簿数据结构复现实验](../../../experiments/reproductions/002-order-book-data-structures/README.md)：行情→策略链路的实测语境。
- 依据与真题：[技术栈考点地图](../../../research/03-tech-stack-map.md) §2、[interview/](../../../interview/README.md)（待拆解）。

## 4. 核心讲解

### 4.1 进展保证：lock-free ≠ wait-free（本模块信条）

「非阻塞（non-blocking）」有三个严格递进的层级，定义按「谁、在多少步内、一定完成」来分：

| 级别 | 严格定义 | 允许的问题 |
|---|---|---|
| **wait-free** | **每个**线程都在**有限步**内完成自己的操作，与其它线程是否停顿/快慢无关 | 无（最强，无饥饿） |
| **lock-free** | **系统整体**总有**某个**线程在有限步内完成；不因某个线程挂起而全体阻塞 | 个别线程可能反复 CAS 失败而**饥饿** |
| **obstruction-free** | 某线程**独占运行**（其它线程全暂停）时能在有限步完成 | 有竞争时可能互相干扰、谁都不进展（最弱） |
| blocking（有锁） | 无上述保证 | 持锁线程被挂起 → 所有等待者一起阻塞 |

包含关系：`wait-free ⊂ lock-free ⊂ obstruction-free`。**信条：lock-free 只保证「系统一直有人在往前走」，不保证「你这一下一定很快完成」**——把无锁当 wait-free 来设计尾延迟预算，是这类题最常见的错。

对照本目录实验：

- **SPSC 环形缓冲是 wait-free**：`push/pop` 都是有限步、无重试循环、无 CAS 循环，生产者/消费者互不阻塞（队列满/空时自旋重试属于「队列状态」，不是算法被别的线程卡住）。
- **基于 CAS 循环的无锁栈/MPMC 队列通常只是 lock-free**：某个线程可能一直抢不到 CAS 而饿死，但系统始终有别的线程成功。

### 4.2 SPSC 环形缓冲区完整设计

```text
                 缓存行 A (128B)          缓存行 B (128B)          数据区
生产者 ──写──> [ tail_ ]   ┌──读(acquire)── [ head_ ] <──写── 消费者
                 │          │
                 │ 发布数据  │ 归还槽位
                 v          v
        slots_[0..cap-1]  (Slot.value 非原子, 靠 release/acquire 建立 happens-before)
                 索引 = tail & mask  /  head & mask      mask = cap - 1
```

核心不变式：**单生产者独占 `tail`（只有它写），单消费者独占 `head`（只有它写）**；跨线程读对方索引用 acquire，写自己索引用 release。

```cpp
bool push(const T& v) {
    auto t = tail_.load(relaxed);                    // 自己写自己读
    if (t - head_.load(acquire) >= cap) return false; // 满: 看到消费者已归还槽位
    slots_[t & mask].value = v;                      // 写数据
    tail_.store(t + 1, release);                     // 发布数据
    return true;
}
bool pop(T& out) {
    auto h = head_.load(relaxed);
    if (h == tail_.load(acquire)) return false;      // 空: 看到生产者发布的数据
    out = slots_[h & mask].value;                    // 读数据
    head_.store(h + 1, release);                     // 归还槽位
    return true;
}
```

同步链条（详见 [memory-ordering](../memory-ordering/README.md) §4.4）：写 slot → `tail.store(release)` → `tail.load(acquire)` → 读 slot，构成 happens-before；消费完 → `head.store(release)` → `head.load(acquire)` → 生产者覆盖该槽位，保证不会踩到消费者还在读的数据。于是非原子 `Slot.value` 无数据竞争。

**2 的幂容量 + 掩码**：`cap` 取 2 的幂，`index & (cap-1)` 等价于 `index % cap` 但省掉整数除法（热路径每次 push/pop 都省一条慢指令）。

**空 / 满判别与槽位浪费**：`head/tail` 用单调递增的 `size_t`（64 位不会溢出），有两种流派：

| 方案 | 空 | 满 | 可用槽位 |
|---|---|---|---|
| 单调索引 + 差值（本例采用） | `head == tail` | `tail - head >= cap` | `cap`（不浪费） |
| 回绕索引 `& mask` | `head == tail` | `(tail+1) & mask == head` | `cap-1`（**固定浪费一个槽**） |

第二种必须留一个空槽才能区分「空」与「满」，是教科书里最常被追问的边界细节；本例用第一种，容量可吃满。

**伪共享与缓存行 ping-pong**：`tail` 被生产者写、`head` 被消费者写，若两者落在同一缓存行，MESI 会让该行在两核之间反复失效/重取（[false-sharing](../false-sharing/README.md)、[cache-hierarchy-mesi](../../arch/cache-hierarchy-mesi/README.md)）。本例把 head/tail 各自 `alignas(128)`（本机 `hw.cachelinesize=128`；x86 常见 64）分线——这是「看起来无关的几行 padding，实测却是数倍差距」的标准细节。不加 padding 时队列越是无锁、越频繁写索引，ping-pong 惩罚越明显。

### 4.3 为什么 MPMC 不能用同一套索引

SPSC 的全部正确性建立在「这个索引只有我写」上。一旦多生产者：

- 两个生产者同时 `tail.fetch_add(1)` 会拿到**不同**槽位，但「预留槽位」与「把数据写完」变成两步：先发布 tail 的生产者可能还没写完 `slots_[i]`，消费者 acquire 到 tail 后就去读 → **读到半成品**。
- 若改成 CAS 循环抢 tail，仍需给每个槽位加 `ready` 标志或序列号（如每槽 sequence 表示「已写完/可取/已回收」三态），复杂度陡增；多消费者的 head 竞争同理。
- 换句话说：**索引可以原子地预留，数据不能原子地发布**；release/acquire 的简单两两配对在 MPMC 下不再够用。工程上要么用成熟的 MPMC bounded queue（每槽 sequence），要么把链路拆成多段 SPSC。

### 4.4 CAS 循环与 ABA

CAS 循环是无锁栈/队列的基本形：

```cpp
Node* old = head.load(relaxed);
do {
    node->next = old;
} while (!head.compare_exchange_weak(old, node, release, relaxed));  // 失败序不能是 release/acq_rel
```

`weak` 允许伪失败（[memory-ordering](../memory-ordering/README.md) §4.6），故必须循环；循环体里 `old` 会被自动更新为最新值。

**ABA 问题**：T1 读到 `head = A` 后被抢占；T2 弹出 A、把 A 复用（内容/next 已变）再压回栈顶，`head` 又等于 **A**；T1 恢复后 CAS 见 `head` 仍是 A 便成功，但 A 的语义早已不同 → 链表被接错、内存被重复释放。即「**指针值没变，语义已变**」。本目录实验四用预分配节点池 + 索引确定性复现了这一现象（避免裸指针与悬垂指针）：

- 朴素 `compare_exchange`（只比 index）→ **成功，踩中 ABA**；
- tagged pointer（高 32 位版本号 + 低 32 位索引，一次 CAS 比较整体）→ version 从 0 变 2 → **失败，正确检测到 ABA**。

工程要点：版本号必须与指针**在同一次 CAS 里比较**才有效；64 位平台上「指针 + tag」常需要 128 位 CAS（`cmpxchg16b` / `casp`），或借用指针对齐留下的低位 / ARM 的高位忽略特性存 tag。ABA 的解法与内存回收是一体两面：只要节点能被立刻释放并复用同一地址，ABA 就存在。

### 4.5 内存回收：无锁最难的部分

无锁结构里 `pop` 掉的节点**不能立刻 `delete`**：另一线程可能正持有指向它的旧快照、准备 dereference。提前释放就是悬垂指针 / use-after-free。有 GC 的语言没有这个痛点，C++ 必须显式解决，常见方案：

| 方案 | 思路 | 代价 |
|---|---|---|
| hazard pointer | 线程声明「我在看这个节点」，回收者跳过被保护的节点 | 每次访问要发布/清除保护，读路径变重 |
| epoch-based reclamation（EBR）/ RCU | 分代宽限期，确认无任何线程处于旧 epoch 后批量回收 | 需要全局 epoch 协调，暂停线程会拖住回收 |
| 引用计数 | 节点带原子计数 | 计数本身成为竞争热点，且要处理循环 |
| 不回收 / 预分配池 | 节点永不释放，或整批重用（[内存池](../memory-pool/README.md)、[分配器](../../cpp/allocators/README.md)） | 内存有上界；换来最简单、最可预测的路径 |

这正是**生产系统偏好 SPSC 环形缓冲 / 预分配数组，而非无锁链表栈**的根本原因：前者把「回收」问题整体绕开。概念性方案的经典学术出处本页 [未核实]，仅作方向概览，不作为引用依据（见 §8）。

### 4.6 开销量级与反向思考：何时该用互斥锁

本机实测（3 次中位数，详见 §5）：SPSC 传 200 万条约 **30.72 ns/消息（32.55 M msg/s）**；与 `std::mutex + std::deque` 有界队列对比，中位数 SPSC **30.23 ns**、mutex **42.00 ns**，比值 **1.37x**。CAS 循环做 4 线程计数器比 `fetch_add` 慢约 **1.55x**（竞争下 LL/SC 重试放大开销）。

但要如实看噪声：3 次里 SPSC 出现过 **49.13 ns/消息** 的一轮，反而比同轮 mutex（42.00 ns）更慢（比值 0.85x）。macOS 无硬绑核、P/E 核与频率波动会放大方差——**「无锁一定快」在平均吞吐上不成立**。

**反向思考：什么时候不该用无锁**

- 临界区大、需要多字段事务性或失败回滚 → 一把 `std::mutex` 更短更对；
- 需要阻塞等待 / 条件变量（等行情、等订单回报）→ 无锁自旋是白烧 CPU；
- 竞争不激烈、锁并非瓶颈 → 先测量，别为了几纳秒引入 ABA 与回收复杂度；
- 团队维护成本、可调试性优先时 → mutex 的临界区一眼能审，无锁结构要靠形式化论证。
- 无锁真正的价值常在**尾延迟**（无阻塞、无优先级反转、无上下文切换），而非平均吞吐；用 p99/p999 而不是平均值来决策。建议路径：先写 mutex + 测量 → 确认锁是瓶颈 → 再上 SPSC（少数「简单且真 wait-free」的例外）。

### 4.7 量化交易场景映射与误区清单

**行情 → 策略 → 下单**的线程间传递：feed handler（解析组播/行情）→ strategy（信号计算）→ order gateway（报单），每一段用一个 **SPSC 队列**串起来，避免共享 MPMC 的索引竞争与锁；配合 [订单簿数据结构复现实验 002](../../../experiments/reproductions/002-order-book-data-structures/README.md) 看热路径。行情快照指针的无锁发布、旧快照回收要按 §4.4/§4.5 处理；热路径配合 [内存池](../memory-pool/README.md) 预分配规避分配开销。

**误区清单**

1. 「lock-free = wait-free」——错，前者是系统级进展、允许饥饿；SPSC 才是 wait-free，CAS 循环通常不是。
2. 「无锁一定比 mutex 快」——错，本机 3 次里出现过 0.85x 反转，平均值不可靠。
3. 「SPSC 直接给多生产者用」——错，索引独占假设一破就要每槽序列号（§4.3）。
4. 「用 `volatile` 做 head/tail」——错，见 [memory-ordering](../memory-ordering/README.md) §4.6，必须 `std::atomic` + 正确内存序。
5. 「忘了给 head/tail 分线」——伪共享 ping-pong 会吃掉无锁的收益（§4.2）。
6. 「pop 后直接 delete 节点」——UAF；需要 hazard pointer / epoch / 预分配（§4.5）。
7. 「CAS 只比指针相等就够」——ABA，要 tagged pointer / 版本号（§4.4）。
8. 「队列满了自旋等于 wait-free 失效」——需区分「队列状态」与「算法进展保证」，别把背压当成锁竞争。

## 5. Example 说明

```bash
g++ -std=c++20 -O2 -Wall example.cpp -o example && ./example
```

本机环境：Apple M2 Pro / macOS 26.5.1（Darwin 25.5.0）/ arm64 / Apple clang 17 / 32 GB / `hw.cachelinesize=128` / 12 核；UMA 统一内存，**无硬 CPU 亲和性/绑核、无 NUMA、无 `perf` PMU**，P/E 核与频率波动放大方差。计时 `std::chrono::steady_clock`。**方差控制**：性能实验程序内 warmup 1 次 + 5 次取中位数；每个程序**整体运行 3 次再取中位数**；所有线程有限迭代并 join、自旋有上限保护、无数据竞争。

**实验一：SPSC 队列正确性 + 吞吐**（模板化、容量 1024=2^10、head/tail 各 `alignas(128)`；生产者/消费者两线程传 2000000 条）

| 指标 | 3 次原始值 | 中位数 |
|---|---|---|
| 收到 / 丢失 / 乱序 / 损坏 | 2000000 / 0 / 0 / 0（三次一致） | — |
| checksum | 7521094507746640922（与期望一致，OK） | — |
| 平均每消息 | 30.64 / 32.86 / 30.72 ns | **30.72 ns** |
| 吞吐 | 32.64 / 30.43 / 32.55 M msg/s | **32.55 M msg/s** |

- 顺序 + checksum 双重校验：无丢失、无重复、无乱序、无损坏，证明 release/acquire 配对正确。

**实验二：SPSC vs `std::mutex + std::deque` 吞吐 / 每消息延迟**（每配置 500000 条，两者均**有界**且自旋重试，公平对比；3 次中位数）

| 配置 | 3 次原始值 ns/消息 | 中位数 |
|---|---|---|
| `SPSCQueue<Msg,1024>` | 30.23 / 49.13 / 25.83 | **30.23** |
| `MutexQueue<Msg,1024>` | 41.34 / 42.00 / 42.22 | **42.00** |
| mutex / SPSC 耗时比 | 1.37 / 0.85 / 1.63 | **1.37x** |

- **如实报告反转**：第 2 轮 SPSC 49.13 ns 反而慢于 mutex 42.00 ns（0.85x）。这是 macOS 无硬绑核下的调度噪声，不能据此断言「无锁必快」；中位数 1.37x 才是可比口径，且真实收益更应看尾延迟而非平均值。

**实验三：4 生产者计数器 CAS 循环 vs `fetch_add`**（均 relaxed，每线程 200000 次；3 次中位数）

| 配置 | 3 次原始值 ns/op | 中位数 |
|---|---|---|
| `fetch_add` | 10.19 / 16.47 / 9.06 | **10.19** |
| CAS 循环 | 15.77 / 18.42 / 14.17 | **15.77** |
| CAS / fetch_add | 1.55 / 1.12 / 1.56 | **1.55x** |

- 终值每次都校验为 `4 × 200000`；CAS 在竞争下因 LL/SC 重试明显更重，说明「能用单条 RMW 就别自己写 CAS 循环」。

**实验四：ABA 演示**（tagged pointer；确定性，3 次一致）

- 用**预分配节点池 + 索引**代替裸指针，避免 UB 与悬挂指针；把并发交错展开成确定性顺序步骤以稳定复现。
- 朴素 CAS（只比 index）：**成功 → 踩中 ABA**（value 已是 99 而非快照时的 10）。
- tagged CAS（比 `version|index`）：**失败 → 正确检测到 ABA**（version 0 → 2）。

> x86 / Linux 条件编译分支（`cpu_relax` 的 `pause` 等）本机 arm64/macOS **未验证**，仅按架构通识编写。

## 6. 高频面试问答

| 问题 | 30 秒速答 |
|---|---|
| lock-free / wait-free / obstruction-free 区别？ | wait-free 每个线程有限步完成；lock-free 系统总有线程完成、个别可饥饿；obstruction-free 只在独占运行时保证进展。三者依次变弱 |
| **lock-free 等于 wait-free 吗？** | 不等于（本模块信条）：lock-free 是系统级进展保证，允许单个线程饿死；SPSC 才是 wait-free |
| SPSC 队列为什么用 2 的幂容量？ | `index & (cap-1)` 代替取模，热路径省掉整数除法 |
| head/tail 为什么要分缓存行？ | 生产者写 tail、消费者写 head，同行会触发 MESI ping-pong；`alignas(128)` 隔离（本机行宽 128B） |
| push/pop 该用什么内存序？ | 写数据后 `tail.store(release)` 发布、`tail.load(acquire)` 观察；归还槽位用 `head.store(release)` / `head.load(acquire)` 配对 |
| 空 / 满怎么判？为什么要浪费一个槽位？ | 单调索引用 `head==tail` / `tail-head>=cap` 不浪费；回绕索引用 `(tail+1)&mask==head` 判满必须留一空槽区分空满 |
| 为什么 MPMC 不能直接套 SPSC？ | 索引可原子预留但数据不能原子发布，多生产者会读到半成品；需每槽序列号/ready 标志 |
| 什么是 ABA？怎么解？ | 指针值没变但节点已被复用、语义变了；用 tagged pointer（指针+版本号一次 CAS）、hazard pointer、epoch 回收 |
| 为什么无锁的内存回收最难？ | pop 的节点可能被别的线程持有旧快照，提前 delete 就是 UAF；需 hazard pointer / epoch / 预分配池 |
| 什么时候该用 mutex 而不是无锁？ | 临界区大、要事务性/阻塞等待、锁不是瓶颈、可维护性优先；无锁的价值主要在尾延迟不在平均吞吐 |
| CAS 循环和 fetch_add 哪个快？ | 能单条 RMW 就别写 CAS 循环；本机 4 线程实测 CAS 慢约 1.55x |

## 7. 深度追问记录（落盘区）

| 日期 | 问题 | 结论摘要 | 联动更新 |
|---|---|---|---|
| 2026-11-13 | 自查：SPSC 环形缓冲属于哪一级进展保证？ | 是 wait-free（有限步、无重试循环、无 CAS 循环）；CAS 循环型无锁栈/队列通常只是 lock-free，可能饥饿 | §4.1、§6 |
| 2026-11-13 | 自查：为什么第 2 轮 SPSC 反而比 mutex 慢（0.85x）？ | macOS 无硬绑核 + P/E 核/频率波动放大方差；平均值不可靠，看 3 次中位数（1.37x）与尾延迟 | §4.6、§5 实验二 |
| 2026-11-13 | 自查：ABA 为什么不能只靠「指针相等」判定？ | 节点可在 T1 抢占期间被弹入弹出并复用同一地址，位模式相同但语义已变；tagged pointer 让 version 参与同一次 CAS | §4.4、§5 实验四 |
| 2026-11-13 | 自查：为什么实验四用索引池而不用裸指针？ | 预分配节点池 + 索引避免悬挂指针/UAF，且能把并发交错展开成确定性步骤稳定复现现象 | §4.4、§4.5、§5 实验四 |
| 2026-11-13 | 自查：既然无锁这么难，生产里怎么选？ | 优先把链路拆成多段 SPSC + 预分配，绕开 MPMC 与回收复杂度；先 mutex + 测量，确认瓶颈再换 | §4.3、§4.5、§4.6 |

## 8. 参考

- ISO/IEC 14882:2020（C++20）§[atomics.order]、§[atomics.types.operations]（CAS / 失败序）、§[intro.races]（核实日期 2026-11-13）
- cppreference: [std::atomic](https://en.cppreference.com/w/cpp/atomic/atomic)、[compare_exchange](https://en.cppreference.com/w/cpp/atomic/atomic/compare_exchange)、[std::memory_order](https://en.cppreference.com/w/cpp/atomic/memory_order)、[std::atomic::is_always_lock_free](https://en.cppreference.com/w/cpp/atomic/atomic/is_always_lock_free)（核实日期 2026-11-13）
- Anthony Williams, *C++ Concurrency in Action*, 2nd ed., 第 7 章「Designing lock-free concurrent data structures」（进展保证、SPSC/无锁栈、ABA、内存回收）（核实日期 2026-11-13）
- 无锁队列 / hazard pointer / epoch-based reclamation 的经典学术文献：具体出处与年份 **[未核实]**，本页 §4.5 仅作概念概览，不作为引用依据（核实日期 2026-11-13）
- [research/03-tech-stack-map.md](../../../research/03-tech-stack-map.md) §2 low-latency P0；[research/04-interview-landscape.md](../../../research/04-interview-landscape.md) §2/§5（quantt C++ Quant Interview Questions Q4-Q7 出处）（核实日期 2026-11-13）
- 关联真题：[interview/](../../../interview/README.md)（待拆解，不虚构具体题目）
- 关联知识点：[本模块索引](../README.md)、[内存序与原子操作](../memory-ordering/README.md)、[伪共享](../false-sharing/README.md)、[内存池](../memory-pool/README.md)（已展开）、[缓存层次与 MESI](../../arch/cache-hierarchy-mesi/README.md)、[分配器](../../cpp/allocators/README.md)、[订单簿复现实验](../../../experiments/reproductions/002-order-book-data-structures/README.md)
