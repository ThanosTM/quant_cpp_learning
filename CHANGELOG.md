# 更新日志

格式参照 Keep a Changelog，版本号主观递增；日期格式 `YYYY-MM-DD`。

## \[0.18.0] - 2026-11-13

### 新增

- 补齐 `knowledge/os/` 剩余 6 个知识点（planned → expanded，L2），os 模块达到 **8 / 8**：

  - `knowledge/os/process-thread-coroutine`：三层执行流抽象与 `clone(CLONE_*)` 标志、创建/切换成本分层、fork 与 COW（页表复制 / PTE 置只读 / minor fault）、`vfork`/`posix_spawn`、多线程 fork 危险、C++20 stackless 协程与选型反模式。`example.cpp` 四实验，本机 3 次中位数：`fork+wait` 528.2 µs vs `std::thread` 16.5 µs vs 协程 39.9 ns；线程 ping-pong 4.75 µs vs 协程 resume 2.8 ns（**1708x**）；COW 写入 6477 µs vs 只读 2461 µs（2.6x）；**COW 的 `minflt` 读写同为 3072，macOS 口径无区分度，如实保留并改用耗时举证**；generator 4.6x / `std::function` 3.3x 为纯累加场景**负收益**。
  - `knowledge/os/memory-allocator`：malloc 分层（brk/mmap）、glibc ptmalloc 的 arena / chunk / bins / tcache / `M_MMAP_THRESHOLD`、tcmalloc 与 jemalloc 三级缓存对比、内外碎片、多线程竞争与 p99 尖刺、池化与替换分配器的反向思考。`example.cpp` 四实验，实测：1 B→16 B（碎片 15）、24 B→32 B；1K/128K/1M/8M 首触页 minflt `0/8/64/512`；1/2/4/8 线程 23.3/72.4/34.8/64.8 ns/op，`rel_to_1` **1.00/3.11/1.52/2.76 不单调**（逐次列出 r1/r2/r3）；对象池 0.9 ns/op（0.04x）；`posix_memalign(128)` 27.0 ns/op（1.20x **负收益**）；`memset_zero` 3 次 1.08/0.97/1.03 无稳定收益。本机是 **libmalloc**，tcmalloc/jemalloc/glibc 数字一律未测。
  - `knowledge/os/syscall-vdso`：syscall 完整陷入/返回路径与成本拆解（KPTI、Spectre 缓解、记账、缓存/TLB 冷启动）、vDSO 的共享只读数据页与用户态 `__vdso_*`、macOS commpage / `mach_absolute_time` / `CNTVCT_EL0` 对照、测量陷阱（`getpid()` 缓存、空循环折叠）、批处理摊薄与反向思考。`example.cpp` 四实验，实测阶梯：空函数 0.4 → `clock_gettime` 21.2 → `gettimeofday` 10.9 → `fcntl(F_GETFD)` 124.5 → `write+read` 440.1 ns/op；重复换算 timebase 15.23x、强制真 syscall 231.69x **负收益**；`writev` 摊薄 **53.81x**（3515.7 → 65.6 ns/条）；4 MiB 缓存扰动 3 次 `-2866.0 / +5373.4 / +2386.4 ns` **方向不稳定，带符号如实记录**，明确「既不能断言不污染缓存，也不能断言污染多少」。
  - `knowledge/os/interrupt-irq-affinity`：硬中断上半部 / 下半部、softirq / tasklet / workqueue 对比、`ksoftirqd` 与 softirq budget、NAPI 中断转轮询、中断合并对 p50 与 p99 的相反作用、RSS/RPS/RFS/irqbalance/隔离核、观测手段与反向思考。`example.cpp` 四实验，实测：收包 p50 3.1 / p99 8.6 / p999 18.3 / max 59.5 µs；**信号与忙等噪声注入出现 ratio < 1 的反直觉结果（中位数 `sigalrm_max_ratio` 0.871），逐格列出三次原值并解释「信号 ≠ 硬中断，只是异步抢占代理」**；`batch_good` 54.3 ns/条 vs 过度自旋攒批 `batch_spin` 133.9 ns/条（2.44x **负收益**）、排队 p99 8.2 vs 3.0 µs；非自愿切换计数 962901。
  - `knowledge/os/kernel-preemption-rt`：四档抢占模型、PREEMPT_RT 的 rt-mutex / PI / 中断线程化、抖动源分层表（调度 / 临界区 / 中断 / tick / 缺页 / C-state / DVFS / SMT / P-E 核）、cyclictest 与 coordinated omission、隔离配方与反向思考。`example.cpp` 四实验，实测：`nanosleep` p99 2141.1 µs、`sleep_until` p99 2953.8 µs、自旋 p99 0.0 µs 但 **CPU 99.9%**；信号注入 Δp99 +1.8 µs 稳定推高，`yield_hint` 单轮 1025.2 µs 毫秒级尖刺（**善意调优负收益**）；`noise_busy`/`membw` 反转轮数 3 次不一致；`cold_trend` 3 次均 `OBSERVED_SLOWDOWN`，但醒目标注**只是「空闲后冷启动」间接代理，不得说成 C-state 退出或 DVFS 延迟**；`flagged_configs` 3 次 2/2/4。
  - `knowledge/os/file-io-page-cache`：`write()` 到 page cache 的完整路径与脏页回写、durability 阶梯（`write` < `fdatasync` < `fsync` < macOS `F_FULLFSYNC`）、预读与缓存污染、mmap vs pread 的收益边界、低延迟异步日志、常见误区与平台限制。`example.cpp` 四实验，实测：`write_plain` 8643.3 ns/笔 → 每笔 `fsync` 46675.0（5.40x）→ 每笔 `F_FULLFSYNC` **2729562.5 ns（315.8x，主负收益）** → 攒批 11691.8（1.35x，相对每笔 F_FULLFSYNC 摊薄 233.5x）；热读 / 绕缓存 / 重开 14015.8 / 15617.9 / 16712.5 MB/s（仅差 1.19x，**macOS 缓存绕不干净，只作机制示意**）；`pread` 355.2 vs `mmap` 4.3 ns/op（82.6x，不作普遍结论）；`mmap_minflt_inc` 恒 0（macOS `getrusage` 口径，标待查证）；`lseek_write` 3 次方向翻转，不写成稳定负收益。

- 6 个 `example.cpp` 全部用 `g++ -std=c++20 -O2 -Wall` 编译运行通过、**0 警告**；为避免并行基准互相污染，**串行**跑完 18 次（每个 3 次）且退出码全为 0；每个实验 `warmup + 程序内 5 次取中位数`，整体再取 3 次中位数；固定迭代 + 超时兜底 + 校验和一致性断言；每篇至少保留一个负收益 / 无收益配置并解释原因；Linux-only 分支用 `#if defined(__linux__)` 占位并明确打印「本机 macOS 不可用、未验证」；原始输出落 `/tmp/os_bench_<slug>_r{1,2,3}.txt`，不入库。
- 6 份 `followups.md` 自查闭环清单（每篇 5-8 条，含「待查证」项与下一步），6 篇 README §7 共 **36 条**追问落盘；各篇 §5 实测小节按 3 次中位数回填，含 3 次范围、非数值项一致性与方向稳定性说明。

### 更新

- `knowledge/os/README.md`：6 个知识点状态 planned → expanded、目录列改为链接；「低延迟主线」8 站全部标记已展开并新增「本机实测锚点」列（逐站给出 3 次中位数）；新增「本机实验环境注意（2026-11-13 基准口径）」：硬件/编译器、编译与测量门槛、7 类平台缺口对照表、诚实口径与反直觉结果保留清单；领域交叉链接改指向具体知识点。
- `knowledge/README.md`：os 模块进度 2/8 → **8/8**；学习进度表新增 6 行（expanded、L2、追问 6 条、2026-11-13），旧 2 行更新日期同步为 2026-11-13。
- 根 `README.md`：os 已展开计数 2 → 8 并列出全部知识点，「规划 6」改为「详见」。
- 联动修正 **7 处**过期的「规划中」标注：`os/context-switch-affinity` §3 三处（process-thread-coroutine / virtual-memory-tlb / cache-hierarchy-mesi 改为具体互链）、`os/virtual-memory-tlb` §3 两处 + §4.4「后续 numa-awareness 展开」，`os/syscall-vdso` §4.7 表格与 §8 两处「file-io-page-cache 规划中」改为已展开；并在 `virtual-memory-tlb` §3 补 memory-allocator / file-io-page-cache 互链。`interrupt-irq-affinity` 中指向 network 模块的「规划中」标注属实，保留。
- 验收：6 篇 README 均保留模板八节、状态 expanded / 深度 L2、§5 占位符清零；全仓非代码块相对链接扫描，断链仅剩 10 处已知规划占位（network 8 处、arch/prefetch 2 处），**新增 os 知识点 0 断链**。

## \[0.17.0] - 2026-11-13

### 新增

- 补齐 `knowledge/low-latency/` 剩余 8 个知识点（planned → expanded，L2），模块达到 **9 / 9**：

  - `knowledge/low-latency/memory-ordering`：三层重排与数据竞争 UB、六种内存序分层、release-acquire 发布订阅、seq_cst 单一全序、fence、x86-TSO vs ARM 弱序、CAS 失败序、coherence ≠ consistency。`example.cpp` 四实验，本机实测：MP litmus relaxed 3 次 38/188/11 次异常、release/seq_cst 恒 0；SB litmus acq_rel 中位 56232 次 `0,0`、seq_cst 恒 0；发布订阅 2000 轮零失败；`fetch_add` 1/2/4 线程 relaxed 1.99/4.51/13.12 ns/op、acq_rel 3.96/14.35/26.46、seq_cst 4.02/14.85/27.78；`atomic<Big(32B)>::is_lock_free()=0`。
  - `knowledge/low-latency/lock-free-structures`：lock-free / wait-free / obstruction-free 严格区分、SPSC 环形队列（2 的幂掩码、head/tail `alignas(128)`、release/acquire）、CAS 与 ABA、内存回收难题、何时该用 mutex。`example.cpp` 四实验，实测：200 万条零丢失/乱序/损坏、checksum 一致；SPSC 30.23 ns/消息 vs mutex 42.00 ns（3 次含 0.85x 反转，如实记录）；CAS 循环 15.77 vs `fetch_add` 10.19 ns/op；tagged pointer 正确检出 ABA。
  - `knowledge/low-latency/cache-friendly-layout`：缓存行搬运粒度、AoS vs SoA、字段重排与 padding、热冷拆分、指针追逐、与 SIMD 的关系、AoS 反胜边界。`example.cpp` 四实验（7 档工作集 × 3 次中位数）：扫 price 的 `AoS/SoA` 从 0.992x（32 KiB）升到 2.987x（128 MiB）；乱序 48B vs 降序 32B、行利用率 12.5%→100%；热冷拆分 1.559x、纯 SoA 1.685x、乱序指针 1.720x；读全字段时紧凑 AoS 快 1.150x，撑胖后 SoA 快 1.5x（胜负反转）。
  - `knowledge/low-latency/branch-and-inline`：编译期布局提示 vs 硬件预测器、内联收益与 I-cache 代价、`inline` 的 ODR 语义、LTO/PGO、cold 路径分离、汇编核对方法。`example.cpp` 四实验，实测：`[[likely]]` 1.041x（噪声内无收益）、`[[unlikely]]` 标在 50/50 分支 **10.042x 负收益**；小函数内联 6.835x；冷逻辑内联 3 次 1.128/0.943/0.932（方向不稳定，按质量门槛保留并解释）；cold 函数地址差约 2376 B（仅作布局线索）。
  - `knowledge/low-latency/memory-pool`：`new/delete` 的成本结构与 p999 尾刺、固定容量对象池（free-list + placement new + 显式析构）、bump/pmr/slab 对比、对齐与生命周期坑、什么时候不该用池。`example.cpp` 四实验，实测：吞吐 `new/delete` 134.0 / 固定池 5.2 / bump 3.9 ns/op，p999 52708 / 708 / 708 ns、≥10µs 尾刺 392/1/0（**含注入声明**：每 512 次注入 1 MiB 大消息以复现机制，不冒充常态 malloc）；首次触页 239.2 vs 已驻留 6.6 ns/点（38.5x）；ctor/dtor 2000/2000、live=0、无泄漏。
  - `knowledge/low-latency/latency-measurement`：分位数定义与样本量、尾延迟来源、HDR/对数桶直方图、单次包围 vs 批次放大与减法扣除、coordinated omission、生产埋点。`example.cpp` 四实验，实测：mean 6089.4 ns vs p50 1100 / p999 500180（`p999/p50=454.7x`）；640 桶 2560 B vs 精确排序 1.6 MB（625x），分位误差 0.25%~2.18%；单次包围 42 ns 全是时钟开销 vs 批次 0.8942 ns/次（空循环被折叠，如实说明）；closed-loop p99 199 µs vs open-loop 9901 µs（49.8x，离散事件模拟，已标注）。
  - `knowledge/low-latency/kernel-bypass`：收包内核路径逐段成本、DPDK / Onload / AF_XDP / PACKET_MMAP / RDMA 定位、`SO_BUSY_POLL` / RSS / IRQ 亲和性、忙轮询代价、什么时候不该旁路。`example.cpp` 四实验，实测：阻塞 recv p50 2.54 µs / p99 6.63 µs / CPU 54.25%，非阻塞忙轮询 1.04 / 4.00 µs / 99.83%；共享内存 + release/acquire polling 0.04 / 0.08 µs（约 60.5x）；最小系统调用 125.41 ns、write+read 往返 455.66 ns；socket 选项探测。DPDK/onload/AF_XDP 等 Linux-only 特性为条件编译占位，明确标注「本机未验证」。
  - `knowledge/low-latency/numa-awareness`：NUMA 由来、本地/远程量级（标为典型服务器文献参考，**非本机实测**）、first-touch、绑核与绑内存四种组合、自动 NUMA balancing、网卡节点对齐、Apple Silicon UMA 事实。`example.cpp` 四实验，实测：环境探测 NUMA 节点数 0、L1d 64 KiB / L2 4 MiB / 页 16 KiB；指针追逐 1.23→122.80 ns/access（L1/L2/主存台阶，非远程延迟）；first-touch 示意 3 次 1.01x/0.76x/1.22x 方向不稳定，如实声明「示意而非 NUMA 结论」；伪共享隔离 5.32x。

- 8 个 `example.cpp` 全部用 `g++ -std=c++20 -O2 -Wall` 编译运行通过、**0 警告**；多版本共用同一业务计算并校验 checksum 一致；warmup + 程序内多次取中位数 + 整体 3 次取中位数；每篇至少保留一个无收益/负收益配置并解释微架构或方法学原因。
- 8 份 `followups.md` 自查问题闭环清单（每篇 5-8 条，含「待查证」项与下一步），9 篇 README §7 共 40 条追问落盘。

### 更新

- `knowledge/low-latency/README.md`：9 个知识点状态 planned → expanded、目录列改为链接；新增「低延迟主线（建议学习顺序）」9 站表（每站含实测锚点）与「本机实验环境注意」（128B 行 / UMA 无 NUMA / 无绑核 / 无 PMU / 无 DPDK / 3 次中位数 / 质量门槛）。
- `knowledge/README.md`：low-latency 进度 1/9 → 9/9；学习进度表新增 8 行（expanded、L2、追问 4-5 条、2026-11-13）。
- 根 `README.md`：low-latency 已展开计数 1 → 9，并列出全部知识点。
- 联动修正 **19 处**过期的「规划中」标注（`arch/branch-predictor`、`arch/cache-hierarchy-mesi`、`arch/timing-counters`、`cpp/smart-pointers`、`os/context-switch-affinity` 及本模块 4 篇 README/followups），并把指向模块索引的链接改为指向具体知识点；仍为 planned 的 `os/syscall-vdso`、`network/*` 保持原样。
- `knowledge/low-latency/false-sharing/README.md`：修正 2 处历史断链（`../../research/` → `../../../research/`）、把「规划中」前置知识改为已展开互链、更新日期。
- 另修 `cpp/move-semantics`、`cpp/smart-pointers` 共 5 处历史相对链接层级错误。
- 验收：9 篇 README 均保留模板八节、状态 expanded / 深度 L2；全仓 703 个相对链接扫描，非代码块断链仅剩指向 `planned` 目录的规划占位（network 8 处、arch/prefetch 2 处）。

## \[0.16.1] - 2026-11-12

### 文档

- 深化 `knowledge/cpp/allocators` §4.3「`std::pmr`」为 6 个小节：
  - §4.3.1 为什么需要 pmr（模板分配器导致类型爆炸、策略无法运行期切换；pmr 容器固定类型 + 资源指针，本机 24→32 字节开销）。
  - §4.3.2 `memory_resource` 的 NVI 接口（public 非虚 `allocate/deallocate/is_equal` + private 纯虚 `do_*`，bytes/alignment 必须匹配）。
  - §4.3.3 `polymorphic_allocator` 传播规则（三个 `propagate_on_*` 均为 false；`select_on_container_copy_construction` 返回默认资源；跨资源 move assign 逐元素、swap 为 UB）。
  - §4.3.4 标准资源一览（monotonic / pool / synchronized pool / null / default，含 `pool_options`）。
  - §4.3.5 嵌套 pmr 容器通过 `uses_allocator` 自动传播资源。
  - §4.3.6 生命周期与 8 条常见坑。
- 新增 `knowledge/cpp/allocators/example-pmr.cpp`（六实验，`clang++ -std=c++20 -O2 -Wall` 编译运行通过，无警告），本机实测：pmr vector/string 32 字节（普通 24）、monotonic 栈分配 off=4084、拷贝构造走默认资源、跨资源移动不接管缓冲区、嵌套 pmr::string 在缓冲区内 off=3840、pool 复用同一块、null 资源抛 `bad_alloc`。
- `knowledge/cpp/allocators/README.md`：§5 补 `example-pmr.cpp` 与实测输出；§6 新增 4 条 pmr 问答；§7 追加 1 条追问。
- `knowledge/README.md`：allocators 追问数 0 → 1，更新日期 2026-11-12。

## \[0.16.0] - 2026-11-09

### 新增

- 补齐 cpp 模块剩余 7 个知识点（planned → expanded，L2），cpp 模块达到 11/11：

  - `knowledge/cpp/stl-containers`：vector 几何扩容与迭代器失效、map 红黑树节点、unordered_map 桶/负载因子/rehash、容器选型、string SSO。`example.cpp` 六实验，本机实测：扩容 2 倍（1→2→4→8…）、`push_back(1000)` 11 次分配 vs `reserve(1000)` 1 次、`map` 49.7 ns/lookup vs `unordered_map` 3.7 ns/lookup（20 万键/10 万查询/3 轮取最优）、`sizeof(std::string)=24`、短串 SSO 容量 22。
  - `knowledge/cpp/raii-exception-safety`：RAII 与栈展开、三种异常保证、copy-and-swap、noexcept 契约、构造失败不调用析构、ScopeGuard、`uncaught_exceptions`、异常 vs expected。`example.cpp` 六实验，实测：异常路径 `live objects=0`、强保证失败后原对象仍为 `size=2 [1,2]`、`is_nothrow_move_constructible` 均为 1、回滚/提交两条路径。
  - `knowledge/cpp/const-and-keywords`：const 位置读法、const 成员函数与 `this` 类型、mutable、顶层/底层 const 推导、static 三种位置、inline 变量、explicit、const 返回值抑制移动、constexpr/consteval/constinit/const 区分、volatile 误区、final/override。`example.cpp` 七实验，实测：`sizeof(Widget)=4`、const 对象 `std::move` 输出 `copy`。
  - `knowledge/cpp/templates-crtp`：模板实例化与两阶段查找、CRTP 静态多态与混入、SFINAE/`void_t`、concepts 四种 requires、type_traits、标签分派、折叠表达式、模板工程代价。`example.cpp` 八实验，实测：`sizeof(Circle)=8`（EBO 无 vptr）、CRTP 计数器各自独立、concepts `static_assert` 通过。
  - `knowledge/cpp/constexpr`：常量表达式上下文、C++11→26 演进、同一函数双执行、consteval、constinit、`is_constant_evaluated`、编译期 FNV-1a 哈希、编译期成本与限制。`example.cpp` 八实验，实测：`compile=20 runtime=11`、`hash(order)=1932267671`、`hash(trade)=1362521689`。
  - `knowledge/cpp/lambdas`：闭包类生成、捕获方式语义、初始化捕获、泛型 lambda、闭包大小、`this` vs `*this`、`std::function` 类型擦除、生命周期陷阱。`example.cpp` 九实验，实测：`by_value=3 by_ref=12`、`sizeof([a,b])=8`/`sizeof([&a,&b])=16`、`by_this=101 by_copy=1`、`sizeof(std::function)=32`。
  - `knowledge/cpp/allocators`：allocator 模型与 traits、pmr 三种资源、固定容量对象池、placement new 与显式析构、over-aligned 类型、热路径分配策略、常见坑。`example.cpp` 五实验，实测：`push_back(100)` 8 次分配 vs `reserve(100)` 1 次、pmr 的 vector/string 均落在 4096 字节栈缓冲区（libc++ 从尾部向前分配，off=3696/3488）、对象池地址间距 32 字节且可复用、`alignas(64)` 地址 `%64=0`。
  - 七个 example 均用 `clang++ -std=c++20 -O2 -Wall` 编译运行通过，无警告。

### 更新

- `knowledge/cpp/README.md`：7 个知识点状态 planned → expanded，目录列改为链接。
- `knowledge/README.md`：cpp 模块进度 4/11 → 11/11；学习进度表新增 7 行（均 expanded，L2，2026-11-09）。
- 根 `README.md`：cpp 已展开计数更新为 11 并列出全部知识点。

## \[0.15.0] - 2026-11-05

### 新增

- 展开 `knowledge/arch/simd`（planned → expanded，L2），arch 主线第 4 站：

  - 正文：SIMD 的 lane/吞吐与延迟、SSE/AVX/AVX-512/NEON/SVE 谱系与 x86 等价写法、编译器 loop/SLP 向量化器的「合法性 + 收益」两道判断、FP 归约为何只向量化乘法、失效清单（依赖链/跨步/别名/控制流/AoS）、对齐与尾部与 SoA、浮点语义与误差预算、ILP×SIMD 叠加与带宽衰减、量化场景映射与误区。
  - `example.cpp`：三实验 + 一组汇编探针。逐元素乘法三版本（禁向量化 / 自动 / 手写 NEON，`memcmp` 逐位一致）、点积归约五版本（标量 / 自动 / 纯标量 4 链 / NEON 单累加器 / NEON 4 累加器）、48 KiB→192 MiB 工作集扫描；`used noinline` 探针覆盖别名、循环携带依赖、跨步访问、循环内条件。含 NEON 与 SSE2/AVX2 条件编译分支（x86 分支未在本机验证）。
  - 已在 Apple M2 Pro / macOS 26.5.1（Darwin 25.5.0，arm64，Apple clang 17）上用 `g++ -std=c++20 -O2 -Wall` 编译运行通过、无警告；`-O3 -march=native` 版本同样跑通。每个配置程序内 5 次取中位数、整体 3 次再取中位数。
  - 实测写入 §5：实验一 `mul_scalar/auto/simd` = 0.3185 / 0.1185 / 0.1192 ns/元素（2.69x / 2.67x，结果逐位一致）；实验二 `dot_scalar/auto/simd1/accum4/simd4` = 1.1730 / 0.8687 / 0.2906 / 0.2205 / 0.0887 ns/元素（1.00x / 1.35x / 4.04x / 5.32x / 13.22x），checksum 263492.406 → 263449（Δ −43.4062，相对约 1.6e-4）；实验三 auto 倍率 5.22x（48 KiB）→ 2.34x（192 MiB）。
  - 汇编核对：`mul_auto` 生成 `ldp q` + `fmul.4s`（4 路展开），`dot_auto` 乘法向量化但归约仍是 16 条 `fadd s`；`probe_prefix`/`probe_stride` 零向量指令，`probe_branch` 被 if-conversion 成掩码。最初 `dot_accum4` 被 SLP 合成 `fmla.4s`，加 `KEEP_FP` 内联屏障后确认纯标量 4 链。
  - `-O2` vs `-O3 -march=native`：2.69x vs 2.68x、13.22x vs 13.68x，差异在噪声范围内——本机 `-O2` 已向量化，NEON 是基线 ISA。
  - `followups.md`：5 个学习问题闭环（写入 §7），另留 2 条 x86 分支与 `-fassociative-math` 的待查证项（缺实验环境）。

### 更新

- `knowledge/arch/README.md`：SIMD 状态 planned → expanded；主线第 4 站标记已展开并写入实际实验锚点；新增「第 3 站 → 第 4 站 ILP 与 SIMD 叠加」结论与本机编译选项实测提示。
- `knowledge/README.md`：arch 模块进度 4/7 → 5/7；学习进度表新增 simd（expanded，L2，追问 5 条）。
- 根 `README.md`：arch 已展开计数 4 → 5。
- `knowledge/arch/pipeline-superscalar/README.md`：正文与参考中「simd（规划中）」改为「已展开」，补注两条并行度的关系。

## \[0.14.0] - 2026-11-05

### 新增

- 新增复现 `experiments/reproductions/002-order-book-data-structures/`，对应 Optiver / CppCon 2024「When Nanoseconds Matter」与微信文章《Optiver 低延迟交易系统设计 10 原则（上）》：
  - 重建单侧买盘订单簿：48 层、200 万条头部主导事件（30% 改最优价、30% 顶部加量、10% 盘口内、5% 深部、25% 顶部删除），事件 12B，固定深度，最终 `{count,sum,mix}` 校验和。
  - 实现 7 个变体：`std::map` 干净堆 / 污染堆、升序 vector（最优价在尾）、降序 vector（最优价在头）、手写 branchy 二分、branchless 二分、从尾部线性搜索。
  - 主实验 A 组 3 次中位数：map-clean p50 18 ns，map-polluted 55 ns（p99 129 ns），vector-front 18 ns，vector-back 17 ns，binary-branchy 15 ns，binary-branchless 15 ns，linear 13 ns。
  - 独立 B 组：map-clean 17 ns，map-polluted 59 ns，vector-front/back 18 ns，binary-branchy 14 ns，branchless 15 ns，linear 13 ns。
  - 深度扫描（32/48/64/128 层）：linear 12/13/16/25 ns vs binary 15/15/16/16 ns，交叉点在 48~64 层。
  - 结论：`std::map` 在污染堆下退化约 3 倍、长尾显著，线性搜索在小 N 下胜出——这两条复现；反转 vector 消除长尾、无分支二分降低 Bad Speculation/提升 IPC 两条未复现。
  - `micro/search_asm.cpp` + `results/search_asm.s`：证明 Clang 已把 branchy 二分 if-convert 成 `csel`，branchless 与 branchy 的机器码逐条相同；macOS 无 PMU，原文 IPC 数字无法本机验证。
  - `--verify`：7 个结构最终 `count/sum/mix` 完全一致（PASS）。
  - `run_all.sh` / `run_repeat.sh` / `run_sweep.sh`：主实验、独立复跑、深度扫描各 3 次运行并落盘。

### 更新

- `experiments/common/summarize.py` 支持 `--keys` / `--metrics` / `--checksum-cols`，001 的默认行为保持不变，002 使用自定义列聚合。
- `experiments/README.md`、`experiments/reproductions/README.md`、根 `README.md`、`knowledge/low-latency/README.md`、`CHANGELOG.md` 同步更新实验计数与索引。

## \[0.13.0] - 2026-11-05

### 新增

- 新建 `experiments/` 实验库，分两条主线：
  - `reproductions/`：复现网络低延迟技术贴/演讲，按本机硬件重测并解释偏差；
  - `agent-cases/`：由 Agent 按指令构造盲基线 + 验收指标 + 分级提示 + 参考解的性能优化案例。
- `experiments/common/bench.hpp`：纳秒计时、p50/p90/p99、QoS、ARM64/x86 缓存行操作（`prfm`、`dc civac`、`dc cvac`、`clflushopt`、`clwb`）、`cpu_relax`。
- `experiments/common/summarize.py`：把 `raw.csv` 的多配置多次运行聚合为 Markdown 中位数表。
- `templates/experiment.md`、`templates/agent-case.md`：实验报告与 Agent 案例任务书模板。
- 第一个复现 `experiments/reproductions/001-latency-slippage-cache-optimization/`：
  - 按微信文章 + CppCon 2026「The Latency Slippage」重建 64 期权重算场景：16 384 标的、每事件 140 条 128B 行、工作集约 379 MB。
  - 实现串行基线、批处理（D 扫描）、软件预取（T0/stream）、事件行驱逐、双核 48+16（完整回传/解耦/`dc cvac`）五个版本，共用同一计算函数。
  - 本机第一组 3 次运行中位数：p50 1416 → 916 ns（-35.3%），p90 1666 → 1125 ns（-32.5%），mean 1442.0 → 960.2 ns（-33.4%）；独立第二组复跑：p50 1416 → 958 ns（-32.3%），mean 1433.5 → 985.6 ns。两组稳定复现前三步（批处理+预取+事件行驱逐，约 -32%）；第四步只有 4c 的均值改善 4%~5%，4a/4b 方向不稳定。
  - 偏差实测：M2 上 D=64 没有 LFB 悬崖（反而最优）、`stream` 没有 NTA 式暴涨、双核仅 -4.4%（原文 -20%）；跨核 128B 脏行 handoff 中位数 96 ns。
  - `--stage verify`：7 个版本的 `hits/qsum/checksum` 完全一致（PASS）。
  - `micro/probe.cpp`：缓存层次延迟、`dc civac/cvac` 成本（约 1.44 ns/条）、跨核 handoff 探针。
  - `run_all.sh`：14 个配置 × 3 次运行 + 汇总 + verify + 3 次环境探针，结果落盘 `results/`。
  - `run_repeat.sh` 与独立第二组复跑数据 `results/repeat_raw.csv` / `results/repeat_summary.md`：用于暴露第三/四步的调度噪声，报告中按 A/B 两组呈现。

### 更新

- 根 `README.md`：目录树新增 `experiments/`，使用说明新增复现/案例指令，新增「实验库」进度表。
- `AGENT.md`：定位改为四支柱；新增 §2.G 实验工作流（复现 / Agent 案例）；目录命名规范新增 experiments；索引义务新增实验索引；质量门槛新增“真实编译、3 次中位数、偏差/负收益分析”。
- `experiments/README.md`、`experiments/reproductions/README.md`、`experiments/agent-cases/README.md`：实验清单、复现规范、Agent 案例契约与反作弊规则。

## \[0.12.0] - 2026-11-04

### 新增

- 展开 `knowledge/arch/pipeline-superscalar`（planned → expanded，L2）：

  - 正文：五级流水线与三类冒险、超标量/乱序/寄存器重命名/ROB、循环携带依赖与 ILP、多累加器拆归约、编译器重排限制、IPC/CPI 模型、量化场景与误区。
  - `example.cpp`：两实验（1/2/4/8 累加器浮点归约、1 条 vs 8 条纯 ALU 链），已在 Apple M2 Pro / macOS 26.5.1（Darwin 25.5.0，arm64，Apple clang 17）上用 `g++ -std=c++20 -O2 -Wall` 编译运行通过，无警告，每个配置 5 次取中位数、整体 3 次取中位数。
  - 实测写入 §5：sum1/2/4/8 = 7.28/3.70/1.97/1.14 ms（0.910/0.462/0.246/0.142 ns/元素，约 1.0x/2.0x/3.7x/6.4x）；纯 ALU chain1 91.21 ms（0.912 ns/add）vs chain8 11.35 ms（0.113 ns/add，约 8.0x）。
  - 汇编核对：`KEEP_FP` 内联屏障阻止 SLP，sum4/sum8 均为标量 `fadd d`，没有 `fadd.2d`；chain1/chain8 分别为 1 条/8 条独立 `fadd`。

### 更新

- `knowledge/arch/README.md`：pipeline-superscalar 状态 planned → expanded；学习主线第 3 站标记已完成。
- `knowledge/README.md`：arch 模块进度 3/7 → 4/7；学习进度表新增 pipeline-superscalar。
- 根 `README.md`：arch 已展开计数更新为 4。
- `knowledge/arch/pipeline-superscalar/followups.md`：4 个学习问题全部闭环，暂无未解决项。

## \[0.11.0] - 2026-11-04

### 新增

- 展开 `knowledge/cpp/modern-cpp`（planned → expanded，L2），按版本拆成五篇：

  - `README.md`：版本主线（14 补语法 → 17 补库 → 20 换范式 → 23 补实用 → 26 上前沿）、14/17/20/23/26 学习顺序、跨版本能力对照、本机标准开关与量化/HFT 使用原则。
  - `cpp14.md`：泛型 lambda、返回类型推导、放宽 constexpr、变量模板、`make_unique`、`index_sequence`、初始化捕获与小特性合集。
  - `cpp17.md`：结构化绑定、`if constexpr`、折叠表达式、inline 变量、CTAD、`optional/variant/any/string_view`、`filesystem`、`pmr`、硬件干扰尺寸（本机实测 64）、并行算法与保证复制消除。
  - `cpp20.md`：concepts、ranges、coroutines、modules 四大支柱，外加 `<=>`、`span`、`jthread`、`latch/barrier/semaphore`、`atomic_ref`、`format`、`source_location`、`bit_cast` 与 `[[likely]]`。
  - `cpp23.md`：`expected`、`print`、`flat_map/flat_set`、`mdspan`、`generator`、deducing this、`if consteval`、`unreachable`、`[[assume]]`、多维下标、`to_underlying`/`byteswap`、`move_only_function`、optional 单子、`ranges::to`/`zip`/`fold_left`。
  - `cpp26.md`：反射（P2996）、契约（P2900）、`#embed`、包索引、占位变量、`simd`、`linalg`、`submdspan`、`inplace_vector`、`hive`、`<rcu>`/hazard pointer、`std::execution` 与 adoption 建议。
  - `example14.cpp`（C++14）：泛型 lambda、初始化捕获、变量模板、放宽 constexpr、`make_unique`、`index_sequence`、二进制/chrono 字面量、`exchange`、`shared_lock`，已用 `clang++ -std=c++14 -O2 -Wall` 编译运行通过。
  - `example17.cpp`（C++17）：结构化绑定、`if constexpr`、折叠表达式、`optional`/`variant`/`any`、`string_view`、`filesystem`、`pmr`、inline 变量、CTAD、硬件干扰尺寸，已用 `clang++ -std=c++17 -O2 -Wall` 编译运行通过。
  - `example.cpp`（C++20）：14/17/20 三段式巡礼，已用 `clang++ -std=c++20 -O2 -Wall` 编译运行通过，无警告。
  - `example23.cpp`（C++23）：`expected` 单子链、`flat_map`、`mdspan`、`ranges::to`、`optional::transform`、`resize_and_overwrite`、`views::zip`、`println`，已用 `clang++ -std=c++23 -O2 -Wall` 编译运行通过。
  - 实测输出：`example14.cpp` 打印 `generic=42 pi=3.14159 constexpr=5050 unique=7 tuple=6 capture=42 bin=170 timeout=100 exchange=1`；`example17.cpp` 打印 `has_size=yes binding=1 2.5 three optional=7 variant=variant any=3.14 view=view`、`ctad=2.5 clamp=10 gcd=6 lcm=12 byte=66 path="/tmp/probe.txt" fold=10 inline=1 interference=64`；`example.cpp` 打印 `generic=42 pi=3.1416 constexpr=5050 unique=7 tuple=6 capture=42`、`binding: 1 2.5 three`、`optional=7 view=view variant=variant fold=10 ctad=2.5 inline=1`、`concept=42 ranges=20 span=5 <=>=true atomic=1 bitcast=0x3f800000`；`example23.cpp` 打印 `expected=43 flat_map=3 mdspan=6 to=3 optional=9 text=xbc zip=66`。
  - 本机缺口实测：C++20 的 `std::midpoint`、`std::osyncstream` 缺失；C++23 的 `generator`/`move_only_function`/`stacktrace`/`enumerate`/`chunk`/`join_with`/`cartesian_product`/`start_lifetime_as` 缺失；C++26 模式下仅 pack indexing、`#embed`（Clang 扩展）、`= delete("reason")`、占位变量可用（`[[assume]]` 为 C++23 特性，在 C++26 模式下同样可用），反射/契约/`simd`/`linalg`/`inplace_vector`/`hive` 不可用。

### 更新

- `knowledge/cpp/README.md`：`modern-cpp-23-26/`（planned）→ `modern-cpp/`（expanded），补充五篇版本子文档导航。
- `knowledge/README.md`：cpp 模块进度 3/11 → 4/11；学习进度表新增 modern-cpp（expanded，L2，2026-11-04）。
- `research/03-tech-stack-map.md`：P2 考点「C++23/26 新特性速览」更新为「现代 C++ 版本演进（14/17/20/23/26）」。
- 根 `README.md`：cpp 已展开计数更新为 4。

## \[0.10.0] - 2026-11-04

### 新增

- 展开 `knowledge/arch/branch-predictor`（planned → expanded，L2）：

  - 正文：前端预测方向/目标、BTB/RAS、静态预测、1-bit/2-bit、相关/TAGE、预测失败惩罚、CSEL/CMOV 无分支、`[[likely]]` 的真实作用、控制变量与汇编核对、量化场景与误区。
  - `example.cpp`：三实验（有序 vs 无序、随机数据 branch vs branchless、有序/交替/随机模式敏感性），已在 Apple M2 Pro / macOS 26.5.1（Darwin 25.5.0，arm64，Apple clang 17）上用 `g++ -std=c++20 -O2 -Wall` 编译运行通过，无警告，每个配置 5 次取中位数、整体 3 次取中位数。
  - 实测写入 §5：sorted 12.97 ms（0.405 ns/元素）、random 97.85 ms（3.058 ns/元素，7.55x）、random branchless 16.07 ms（0.502 ns/元素，6.11x 于 random branch）、alternating 19.10 ms（0.597 ns/元素，约 5x 快于 random）；按 50% 误预测粗估单次约 5.3 ns。
  - 汇编核对：`sum_branch` 生成 `tbz` 真分支，`sum_branchless` 生成 `and/asr` + `add` 无分支。

### 更新

- `knowledge/arch/README.md`：branch-predictor 状态 planned → expanded；学习主线第 2 站标记已完成。
- `knowledge/README.md`：arch 模块进度 2/7 → 3/7；学习进度表新增 branch-predictor。
- 根 `README.md`：arch 已展开计数更新为 3。
- `knowledge/arch/branch-predictor/followups.md`：4 个学习问题全部闭环，暂无未解决项。

## \[0.9.1] - 2026-11-04

### 文档

- 深化 `knowledge/arch/cache-hierarchy-mesi` §4.1/§4.3：
  - 新增 §4.1.1「Cache 的物理结构」：地址 `tag/set index/offset` 切分、`sets = capacity/(line × ways)`、128KB/128B/8-way 算术示例、直接映射/全相联/组相联对比、VIPT/PIPT、line vs sector、替换策略。
  - 新增 §4.3.1「MESI 状态迁移」：本地读写命中/ miss 表、snoop（BusRd/BusRdX）反应表、驱逐规则；四条关键路径（E→M 静默升级、S→M BusUpgr、M→S 供数、写 miss RFO）。
  - 新增 §4.3.2「嗅探 vs 目录」：snooping/directory、MOESI/MESIF、coherence 与 consistency 的区别。
  - 修正 §4.4 标题「关联系」→「相联度」。
  - §7 新增第 5 条追问记录；`knowledge/README.md` 追问数 4 → 5、更新日期改为 2026-11-04。

## \[0.9.0] - 2026-11-03

### 新增

- 展开 `knowledge/arch/cache-hierarchy-mesi`（planned → expanded，L2）：

  - 正文：L1/L2/SLC/DRAM 容量-延迟台阶（含本机 `hw.perflevel0` 参数）、行粒度与写分配、时间/空间局部性与矩阵遍历、MESI 四态与真/伪共享、64B sector 实测边界、相联度/替换/写策略、量化场景映射与误区。
  - `example.cpp`：三实验（随机指针追逐的工作集曲线、2048×2048 矩阵行/列遍历、MESI 偏移扫描），已在 Apple M2 Pro / macOS 26.5.1（Darwin 25.5.0，arm64，Apple clang 17）上用 `g++ -std=c++20 -O2 -Wall` 编译运行通过，无警告，3 次运行取中位数。
  - 实测写入 §5：L1（≤128 KB）约 1.2 ns/hop，256 KB 起 3.7-6.5 ns，16 MB 约 23 ns，128 MB 约 111 ns；矩阵行优先 1.49 ms vs 列优先 15.26 ms（约 10.2x）；MESI 同 64B sector 约 5.2-5.4 ns/op，跨 64B 降至 1.15 ns/op，跨 128B 1.04 ns/op。
  - 关键发现：`sysctl hw.cachelinesize=128`，但写-写干扰在 **64B 边界**消失；正文按「128B 行、64B 一致性 sector」解释，并给出保守 padding 建议。

### 更新

- `knowledge/arch/README.md`：cache-hierarchy-mesi 状态 planned → expanded；学习主线第 1 站标记已完成，实验锚点改为已实现的三实验。
- `knowledge/README.md`：arch 模块进度 1/7 → 2/7；学习进度表新增 cache-hierarchy-mesi。
- 根 `README.md`：arch 已展开计数更新为 2。
- `knowledge/arch/cache-hierarchy-mesi/followups.md`：4 个学习问题全部闭环，暂无未解决项。

## \[0.8.1] - 2026-11-03

### 文档

- `knowledge/network/README.md`：新增「网络主线（建议学习顺序）」与「本机实验环境注意」：

  - 把知识点排成 1→8 的推进顺序，逐站给出「这一站解决什么」与 example 实验锚点；Nagle 归入 2 站，避免 `socket-parameters` 只剩背结论。
  - 明确真题落位：富途握手/队列 → 1 站，垒昂 epoll/`TCP_NODELAY` → 3/5 站，宽德粘包拆包 → 4 站；真题落 `interview/system/` 并双向互链。
  - 记录 Apple M2 Pro / macOS 的实验限制：无 epoll、`splice` 仅 Linux、`tc netem` 不在本机、队列观测需 Linux、抓包需 sudo；Linux-only 分支需在容器内编译验证。
- `knowledge/network/README.md` 知识点清单：补 `tcp-framing`（P1，依据宽德真题与 [research/03](research/03-tech-stack-map.md)），各条依据列补 JD/面经锚点。
- `knowledge/README.md`：network 模块规划数 0/7 → 0/8。

## \[0.8.0] - 2026-11-03

### 新增

- 展开 `knowledge/arch/timing-counters`（planned → expanded，L2）：

  - 正文：TSC/`rdtsc` 的序列化（`lfence`/`rdtscp`）与 invariant TSC 频率换算、多核偏移；ARM `CNTVCT_EL0` 与 Apple 24 MHz 计数器；`clock_gettime`/`steady_clock`/`mach_absolute_time` 的单位、分辨率与开销；单次包围 vs 批次计时的方法论；`perf stat`/Instruments 的定位；量化交易场景与误区清单。
  - `example.cpp`：四实验（平台时钟源与换算、时钟读取吞吐、分辨率差值分布、批次放大），已在 Apple M2 Pro / macOS 26.5.1（Darwin 25.5.0，arm64，Apple clang 17）上用 `g++ -std=c++20 -O2 -Wall` 编译运行通过，无警告，跑 3 次取中位数。
  - 实测写入 §5：`mach_timebase=125/3`（41.667 ns/tick，24 MHz）；读取成本 `mach_absolute_time` 5.07 ns、`steady_clock` 14.99 ns、`CLOCK_MONOTONIC` 19.67 ns、`MONOTONIC_RAW` 16.51 ns、`UPTIME_RAW` 14.66 ns、内联 `CNTVCT_EL0` 低于空循环基线；分辨率 `CLOCK_MONOTONIC` 1000 ns，其余 tick 类时钟 41/42 ns；批次 B=1 16.45 ns/条 → B=1000 0.31 ns/条。

### 更新

- `knowledge/arch/README.md`：timing-counters 状态 planned → expanded；学习主线第 0 站标记已完成。
- `knowledge/README.md`：arch 模块进度 0/7 → 1/7；学习进度表新增 timing-counters。
- 根 `README.md`：arch 已展开计数更新为 1。
- `knowledge/arch/timing-counters/followups.md`：4 个学习问题全部闭环，暂无未解决项。

## \[0.7.0] - 2026-11-03

### 文档

- `knowledge/arch/README.md`：新增「体系结构主线（建议学习顺序）」与「本机实验环境注意」：
  - 把 7 个 planned 知识点排成 0→6 的学习顺序，给出每站要解决的面试现象与 example 实验锚点；`timing-counters` 虽为 P2，但作为测量地基提到第 0 站。
  - 标注与已展开知识点的联读关系（false-sharing → MESI、cache ↔ virtual-memory-tlb、cpu-topology ↔ context-switch-affinity）。
  - 明确每站验收标准（README 八节 + 编译运行通过的 example + 本机实测数字 + 追问/自测）。
  - 记录 Apple M2 Pro 实验环境的四个坑（128B 缓存行、无 AVX、无 perf/rdtsc、P/E 核噪声）。
  - 未新增知识点，arch 模块进度仍为 0/7。

## \[0.6.0] - 2026-11-03

### 新增

- 展开 `knowledge/cpp/object-model`（planned → expanded，L2）：

  - 正文：对象内存布局（对齐、EBO、尾部 padding 复用、standard-layout）、vptr/vtable（Itanium ABI 的 `-1`/`-2` 槽、析构器槽、去虚化）、多重继承（this 调整、thunk、offset-to-top、对象切片）、虚继承、RTTI 与 `dynamic_cast` 成本、量化场景权衡。

  - `example.cpp`：五实验（sizeof/EBO、vptr 与 vtable 槽、多重继承指针调整、虚继承共享子对象、RTTI），已在 Apple M2 Pro / macOS Darwin 25.5（arm64，Apple clang 17）上用 `g++ -std=c++20 -O2 -Wall` 编译运行通过，无警告。

  - 实测结果写入 §5：`sizeof(Multi)=32`（尾部 padding 复用）、Base2 偏移 +16 / offset-to-top -16、`sizeof(Diamond)=48` 等。

### 更新

- `knowledge/README.md`：cpp 模块 1/11 → 3/11（顺带修正原有过期计数），学习进度表新增 object-model。
- `knowledge/cpp/README.md`：object-model 状态 planned → expanded。
- 根 `README.md`：cpp 已展开计数更新为 3。
- `interview/cpp/001`：与 object-model 建立双向互链。

## \[0.5.0] - 2026-11-03

### 新增

- 展开 `knowledge/os/virtual-memory-tlb`（planned → expanded，L2）：

  - 正文：多级页表与地址翻译、TLB 覆盖范围/PCID/TLB shootdown、minor/major/非法缺页、预触/`mlock`/大页/池化、量化交易场景映射与常见误区。
  - `example.cpp`：两实验（64 MB 匿名内存首次触页 vs 已驻留、64 KB→128 MB 随机指针追逐），已在 Apple M2 Pro / macOS Darwin 25.5（16 KB 页）上用 `g++ -std=c++20 -O2 -Wall`（Apple clang 17）编译运行验证。
  - 实测结果写入 §5：首次触页约 1.08 µs/页、已驻留约 0.22 µs/页、差值约 0.90 µs/页；随机指针追逐 1.2/4.9/7.1/64/103 ns（64 KB→128 MB）。

### 更新

- `knowledge/README.md`：os 模块进度 1/8 → 2/8；学习进度表新增 virtual-memory-tlb。
- 根 `README.md`：os 模块已展开计数更新为 2。
- `knowledge/os/README.md`：虚拟内存知识点状态改为 expanded，学习路径第 2 站标记已展开。

## \[0.4.0] - 2026-11-03

### 新增

- 展开 `knowledge/os/context-switch-affinity`（planned → expanded，L2）：

  - 正文：切换的成本结构（直接/地址空间/缓存-TLB/排队）、内核切换路径、EEVDF 与 RT 调度、RT throttling、PREEMPT_RT、CPU 亲和性与隔离配方、绑核反模式、量化交易线程映射。
  - `example.cpp`：四实验（系统调用 vs vDSO/commpage、管道 ping-pong 切换、`nanosleep` 唤醒抖动、Linux 绑核），已在 Apple M2 Pro / macOS Darwin 25.5 上用 `g++ -std=c++20 -O2 -Wall`（Apple clang 17）编译运行验证；Linux 亲和性分支为条件编译，未在本机执行。
  - 实测结果写入 §5：系统调用约 132 ns、读时钟约 21 ns、切换往返约 4.5 µs、1 ms 睡眠的 overshoot p50 约 511 µs。

- `knowledge/os/README.md` 新增规划知识点：`interrupt-irq-affinity`（中断/NAPI/IRQ 亲和性）、`kernel-preemption-rt`（抢占/PREEMPT_RT/C-state 抖动），并新增「低延迟主线」学习顺序表。

### 更新

- `knowledge/README.md`：os 模块进度 0/6 → 1/8；学习进度表新增 context-switch-affinity。
- 根 `README.md`：os 模块已展开计数更新为 1。

## \[0.3.1] - 2026-09-02

### 新增

- `knowledge/cpp/smart-pointers` 追问落盘 4 条（README §7）：删除器零开销与 EBO 机制、手写 `MySharedPtr`（控制块双原子计数 / CAS 提升 / 集体弱份额）、`unique_ptr<T[]>` 用法与 UB 坑、`enable_shared_from_this` 三坑与异步自共享范式。

  - 配套实验文件（均已通过 `g++ -std=c++20 -O2 -Wall` 编译运行验证）：`example-ebo-deleter.cpp`、`example-my-shared-ptr.cpp`、`example-unique-array.cpp`、`example-shared-from-this.cpp`。

### 更新

- `knowledge/cpp/smart-pointers/README.md`：§4.2（EBO 与 `[[no_unique_address]]`、数组特化 UB 警示）、§4.5（自共享三坑与 `owner_before` 鉴别）正文随追问扩写；§5 收录追问衍生实验清单。

## \[0.3.0] - 2026-09-02

### 新增

- `research/05-company-recruit-scan.md`：八家量化私募（幻方、天演、佳期、世纪前沿、衍复、宽德、九坤、明汯）岗位结构、校招专项、招聘流程、薪资口径与笔面试真题扫描，49 条来源按 P0-P3 分级，含横向对比（3.1-3.4）、共性趋势（7 条）、备考启示（7 条）、待拆解真题清单（编程/概率/工程/网络四类）与信息局限说明。

### 更新

- `research/03-tech-stack-map.md`：新增编译链接（P1）、TCP 粘包（P1）、IPC 全家（P1）、回归统计（P1）考点；赌徒破产/几何概率/手写代码/订单簿等条目依据补强（八家真题实据）。

- `research/README.md`：文档清单收录 05 号调研。

## \[0.2.0] - 2026-09-02

### 新增

- 展开 `knowledge/cpp/smart-pointers`：outline → expanded（L2）。

  - 正文：所有权模型选型、`unique_ptr` 零开销与 move-only、`shared_ptr` 控制块与原子计数、`weak_ptr` 破环、线程安全三层边界与 `enable_shared_from_this`、低延迟热路径视角（联动 false-sharing）。

  - `example.cpp`：四实验（sizeof 零开销 / 分配次数 2 vs 1 / 循环引用泄漏与破环 / 多线程计数原子性），已通过 `g++ -std=c++20 -O2 -Wall` 编译运行验证。

- `interview/experiences/001`：九坤「智能指针线程安全性」考点并入 smart-pointers §4.5，待拆解清单对应项勾销。

## \[0.1.0] - 2026-09-02

### 新增

- 仓库框架初始化：README 导航、AGENT 维护规范、写作模板、`scripts/new_topic.sh` 脚手架脚本。

- `research/`：量化私募 C++ 岗 JD 分析、核心系统岗 JD 分析、技术栈考点地图、笔试面试题型全景（含来源链接，核实日期 2026-09-02）。

- `knowledge/`：六大模块（cpp / low-latency / network / os / arch / brainteaser）索引与考点规划。

  - seed 完整知识点：`cpp/move-semantics`、`low-latency/false-sharing`（正文 + 可运行 example + 追问记录示例）。

  - seed 大纲知识点：`cpp/smart-pointers`。

- `interview/`：真题索引；seed 真题 `cpp/001`（构造/析构函数中调用虚函数）；面经要点摘录 `experiences/001`。

