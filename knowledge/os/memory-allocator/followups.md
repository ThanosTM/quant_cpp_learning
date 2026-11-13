# 内存分配器 — 自查问题闭环清单（followups）

> 用途：学习 memory-allocator 过程中提出的自查 / 核对问题，统一在此登记闭环状态。
> 两类状态：**已闭环 → README §7**（结论已写入知识点 README 的「深度追问记录」，本页只留索引，结论不双处维护）；**待查证**（缺环境 / 缺资料，保留卡点，后续补齐后转正）。
> 已闭环项不再改动；待查证项按「处理规则」第 3 条保留并标注卡点。

## 闭环清单

| # | 日期 | 自查问题 | 状态 | 结论 / 下一步 |
|---|---|---|---|---|
| 1 | 2026-11-13 | `malloc` 返回的是物理内存吗？`free` 之后 RSS 会立即下降吗？ | 已闭环 → README §7 | 机制上只返回虚拟地址、首次写才缺页；`free` 只还给 `tcache`/bin/top chunk，堆仍占 RSS，仅 `mmap` 大块 `munmap` 或 `malloc_trim` 才可能还页。结论见 §4.1/§4.2/§4.7 |
| 2 | 2026-11-13 | macOS libmalloc 的 size class 与 glibc ptmalloc 一致吗？ | 已闭环 → README §7 | 不一致。本机 `malloc_size` 读数按 nano/magazine zone 固定粒度取整，与 glibc `tcache`/bin 口径不同，且无 `mallopt` 阈值可查；结论见 §4.2/§4.4 与 §5 平台差异，不外推 |
| 3 | 2026-11-13 | 实验二为什么必须「每轮拿新块、末尾统一释放」才看得到首次触页？ | 已闭环 → README §7 | 立即 `free` 会被分配器复用已驻留内存，minor fault 增量归零；只有新鲜映射才触发逐页缺页，印证「分配器缓存让首次触页只发生一次」。结论见 §4.1/§4.5 与 §5 实验二 |
| 4 | 2026-11-13 | 强制 `posix_memalign(128)` 对齐、分配后 `memset` 清零为什么不一定划算？ | 已闭环 → README §7 | 对齐引入取整/内部碎片且单线程无伪共享可避，清零对「马上被覆盖」对象是多余写；smoke test 定性观察到对齐更慢、清零无明显收益，倍率只作相对关系。结论见 §4.4/§4.6 与 §5 实验四 |
| 5 | 2026-11-13 | tcmalloc / jemalloc 的三级缓存、后台线程、`MALLOC_ARENA_MAX` 能在本机验证吗？ | 待查证（缺 Linux / glibc / tcmalloc 环境） | 本机 macOS 是 libmalloc，无 glibc 接口 / `/proc` / NUMA / 硬绑核，相关结构仅作机制讲解、未实测；example 用 `#if defined(__linux__)` 占位并打印「本机 macOS 不可用、未验证」。下一步：在有 glibc + gperftools / jemalloc 的 Linux 环境编译对照 |
| 6 | 2026-11-13 | `M_MMAP_THRESHOLD` 的 128 KB 默认值、动态阈值调整与 `malloc_trim` 的真实归还行为？ | 待查证（缺 Linux / glibc / tcmalloc 环境） | 正文按机制与 man page 名称描述（§4.2，§8 标 `[未核实]` 的具体 URL），本机无 `mallopt` / `malloc_trim` 可调用、无 `/proc/self/maps` 可查堆布局。下一步：Linux 上用 `mallopt` + `malloc_trim` + 读 `/proc/self/maps` 实测阈值前后 RSS 变化 |
| 7 | 2026-11-13 | 跨线程 remote free、`mmap_sem` 竞争与 TLB shootdown 的真实 p99 代价量级？ | 待查证（缺 Linux / glibc / tcmalloc 环境，且无 `perf`/PMU/硬绑核） | 正文只作机制定性（§4.5），本机无法隔离这些事件、也无 PMU 计数；smoke test 的多线程伸缩是调度噪声混合结果，不能当 remote free 代价。下一步：Linux + 绑核 + `perf stat` 对照 arena 数与释放模式 |

## 处理规则（Agent 执行）

1. 回答某个问题后：结论写入对应知识点 README 的 §7 深度追问记录；若结论修正了正文，同步更新正文并在「联动更新」列注明。
2. 问题升级为独立知识点（值得单开目录）时：新建知识点并在此处留下指向新目录的链接。
3. 长期无结论的问题保留在本页，并标注卡点（缺资料 / 缺实验环境 / 超出范围）；本页「待查证」项统一卡点为缺 Linux / glibc / tcmalloc 环境（含 `perf`/PMU/硬绑核），不删除、不编数字。
4. 已闭环项只作为「已闭环 → README §7」索引保留，结论以 README §7 为准，避免双处维护产生不一致。
