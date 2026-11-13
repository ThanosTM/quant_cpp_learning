# knowledge/ — 知识点总索引

> 每个知识点 = **详细讲解（README.md）+ 可运行 example（example.cpp）+ 追问沉淀（§深度追问记录 / followups.md）**。
> 模块规划与考点依据见各模块 README 与 [research/03-tech-stack-map.md](../research/03-tech-stack-map.md)。

## 模块一览

| 模块 | 定位 | 知识点数（已展开/规划） |
|---|---|---|
| [cpp](cpp/README.md) | C++ 语言与现代特性 | 11 / 11 |
| [low-latency](low-latency/README.md) | 低延迟系统编程 | 9 / 9 |
| [network](network/README.md) | 计算机网络 | 0 / 8 |
| [os](os/README.md) | 操作系统 | 8 / 8 |
| [arch](arch/README.md) | 计算机体系结构 | 5 / 7 |
| [brainteaser](brainteaser/README.md) | 智力题与概率题 | 0 / 8 |

## 学习进度表（Agent 维护）

状态：`planned` 仅规划 ｜ `outline` 仅大纲 ｜ `expanded` 正文+example 完成 ｜ `mastered` 追问沉淀+自测通过
深度：L1 概念 ｜ L2 原理+代码 ｜ L3 生产级权衡

| 知识点 | 模块 | 状态 | 深度 | 追问数 | 最近更新 |
|---|---|---|---|---|---|
| [move-semantics 移动语义](cpp/move-semantics/README.md) | cpp | expanded | L2 | 2 | 2026-09-02 |
| [smart-pointers 智能指针](cpp/smart-pointers/README.md) | cpp | expanded | L2 | 0 | 2026-09-02 |
| [object-model 对象模型](cpp/object-model/README.md) | cpp | expanded | L2 | 0 | 2026-11-03 |
| [stl-containers STL 容器底层](cpp/stl-containers/README.md) | cpp | expanded | L2 | 0 | 2026-11-09 |
| [raii-exception-safety RAII 与异常安全](cpp/raii-exception-safety/README.md) | cpp | expanded | L2 | 0 | 2026-11-09 |
| [const-and-keywords const 正确性与关键字](cpp/const-and-keywords/README.md) | cpp | expanded | L2 | 0 | 2026-11-09 |
| [templates-crtp 模板进阶：SFINAE→concepts、CRTP](cpp/templates-crtp/README.md) | cpp | expanded | L2 | 0 | 2026-11-09 |
| [constexpr 编译期计算](cpp/constexpr/README.md) | cpp | expanded | L2 | 0 | 2026-11-09 |
| [lambdas lambda 捕获与闭包](cpp/lambdas/README.md) | cpp | expanded | L2 | 0 | 2026-11-09 |
| [allocators 分配器与内存池](cpp/allocators/README.md) | cpp | expanded | L2 | 1 | 2026-11-12 |
| [modern-cpp 现代 C++ 版本演进（14/17/20/23/26）](cpp/modern-cpp/README.md) | cpp | expanded | L2 | 0 | 2026-11-04 |
| [false-sharing 伪共享](low-latency/false-sharing/README.md) | low-latency | expanded | L2 | 2 | 2026-11-13 |
| [memory-ordering 内存序与原子操作](low-latency/memory-ordering/README.md) | low-latency | expanded | L2 | 5 | 2026-11-13 |
| [lock-free-structures 无锁结构：SPSC 队列、CAS 与 ABA](low-latency/lock-free-structures/README.md) | low-latency | expanded | L2 | 5 | 2026-11-13 |
| [cache-friendly-layout 缓存友好数据布局](low-latency/cache-friendly-layout/README.md) | low-latency | expanded | L2 | 5 | 2026-11-13 |
| [branch-and-inline 分支提示、内联与热路径代码布局](low-latency/branch-and-inline/README.md) | low-latency | expanded | L2 | 5 | 2026-11-13 |
| [memory-pool 内存池与热路径分配规避](low-latency/memory-pool/README.md) | low-latency | expanded | L2 | 5 | 2026-11-13 |
| [latency-measurement 延迟测量：计时、直方图与尾延迟](low-latency/latency-measurement/README.md) | low-latency | expanded | L2 | 5 | 2026-11-13 |
| [kernel-bypass 内核旁路与网卡调优](low-latency/kernel-bypass/README.md) | low-latency | expanded | L2 | 4 | 2026-11-13 |
| [numa-awareness NUMA 感知](low-latency/numa-awareness/README.md) | low-latency | expanded | L2 | 4 | 2026-11-13 |
| [context-switch-affinity 上下文切换、调度与 CPU 亲和性](os/context-switch-affinity/README.md) | os | expanded | L2 | 2 | 2026-11-13 |
| [virtual-memory-tlb 虚拟内存：页表、TLB 与缺页中断](os/virtual-memory-tlb/README.md) | os | expanded | L2 | 2 | 2026-11-13 |
| [process-thread-coroutine 进程 / 线程 / 协程与 fork 写时复制](os/process-thread-coroutine/README.md) | os | expanded | L2 | 6 | 2026-11-13 |
| [memory-allocator 内存分配器：malloc 底层与 glibc / tcmalloc / jemalloc](os/memory-allocator/README.md) | os | expanded | L2 | 6 | 2026-11-13 |
| [syscall-vdso 系统调用路径、用户态/内核态切换与 vDSO](os/syscall-vdso/README.md) | os | expanded | L2 | 6 | 2026-11-13 |
| [interrupt-irq-affinity 中断、软中断与收包路径（IRQ affinity / NAPI）](os/interrupt-irq-affinity/README.md) | os | expanded | L2 | 6 | 2026-11-13 |
| [kernel-preemption-rt 内核抢占、PREEMPT_RT 与抖动源（C-state / 频率）](os/kernel-preemption-rt/README.md) | os | expanded | L2 | 6 | 2026-11-13 |
| [file-io-page-cache 文件 IO 与 page cache（write / fsync / mmap）](os/file-io-page-cache/README.md) | os | expanded | L2 | 6 | 2026-11-13 |
| [timing-counters 计时与计数器](arch/timing-counters/README.md) | arch | expanded | L2 | 4 | 2026-11-03 |
| [cache-hierarchy-mesi 缓存层次、局部性与 MESI](arch/cache-hierarchy-mesi/README.md) | arch | expanded | L2 | 5 | 2026-11-04 |
| [branch-predictor 分支预测与预测失败惩罚](arch/branch-predictor/README.md) | arch | expanded | L2 | 4 | 2026-11-04 |
| [pipeline-superscalar 流水线、乱序执行与 IPC](arch/pipeline-superscalar/README.md) | arch | expanded | L2 | 4 | 2026-11-04 |
| [simd SSE/AVX/NEON 与自动向量化](arch/simd/README.md) | arch | expanded | L2 | 5 | 2026-11-05 |

## 图例与维护说明

- 「规划中」的知识点尚未建目录，清单见各模块 README；开始学习时由 Agent 依 `AGENT.md §2.A` 创建。
- 每次追问落盘、状态变更后，Agent 会同步更新本表与模块 README。
