# 系统调用路径、用户态/内核态切换与 vDSO — 追问暂存区（followups）

> 用途：学习 syscall-vdso 过程中提出、**尚未闭环**的问题先记在这里。
> 已解决并写入知识点 README §7 的行，及时从这里移除，避免双处维护。

## 自查问题闭环清单

> 状态说明：`已闭环` = 结论已写入 [README §7 深度追问记录](README.md) 或正文；`待查证` = 缺环境 / 未联网复核 / 待正式基准回填，保留在本页并标注卡点。日期统一 2026-11-13。

| 日期 | 自查问题 | 状态 | 闭环位置 / 卡点 |
|---|---|---|---|
| 2026-11-13 | 一次 syscall 的完整路径是什么？ring 3 → `syscall`/`svc #0` → 入口汇编 → 系统调用表分派 → `do_syscall_64` → 内核函数 → 返回，各步到底做了什么？ | 已闭环 | → README §7；机制见 §4.1（含 x86-64 / AArch64 参数寄存器差异、系统调用号、`errno` 由 libc 包装） |
| 2026-11-13 | 为什么 `clock_gettime` / `gettimeofday` 不进内核？vDSO 怎么映射到进程、`AT_SYSINFO_EHDR` 与 `/proc/self/maps` 怎么看？ | 已闭环 | → README §7；机制见 §4.3（ELF DSO + 只读时间数据页 + 用户态计数器换算；`CLOCK_MONOTONIC` vs `CLOCK_REALTIME`） |
| 2026-11-13 | 为什么 `getpid()` 快得离谱？测真实 syscall 成本该用什么探针，`strace`/`dtruss` 为什么会骗人？ | 已闭环 | → README §7；见 §4.5，与 [context-switch-affinity §7](../context-switch-affinity/README.md) 结论一致，本知识点不重复那组实验 |
| 2026-11-13 | vDSO 的边界在哪？为什么 `getpid()` / `write()` 不能放进 vDSO？ | 已闭环 | → README §7（该行「联动更新」标注 §4.3）；结论：只放「只读内核数据 + 无需特权」的函数 |
| 2026-11-13 | 为什么减少 syscall 次数后仍能优化尾延迟？间接成本怎么单独量出来？ | 已闭环 | → README §7；见 §4.2、§4.6 与 §5 实验三（32 KiB / 4 MiB 两档固定工作集扫描剥离扰动，方向不稳定如实打印、不隐藏） |
| 2026-11-13 | Linux 下 `::syscall(SYS_clock_gettime, ...)` 相对 vDSO 到底慢多少？KPTI 换 CR3、Spectre 缓解、audit/seccomp 各占多少？ | 待查证 | **缺 Linux vDSO / 缺 PMU**：本机 macOS 无 Linux vDSO、无 `SYS_clock_gettime` 语义、无 `perf`/PMU、无硬绑核；`example.cpp` 的 Linux 分支仅 `#if defined(__linux__)` 占位，运行时明确打印「本机不可用、未验证」→ 需 Linux + perf/PMU 环境实跑逐项分离 |
| 2026-11-13 | macOS commpage 的时间数据页布局与 Linux `vvar` 页是否同构？`mach_timebase_info` 是否只读缓存、`CLOCK_REALTIME` 在 macOS 是否仍走快路径？ | 待查证 | **缺联网复核**：仅确认「共享只读数据 + 用户态换算」这一思想等价；具体页布局与快路径边界本轮未联网复核，见 §4.4 已诚实标注「等价思想，非 vDSO 本身」 |
| 2026-11-13 | §5「本机实测」的具体数字何时回填？ | 待查证 | 本轮只做「编译 + 一次 smoke test」，README §5 留 `<!-- RESULTS_PENDING -->` 独立占位行、不写任何具体实测数字 → 由主代理串行跑 3 次取中位数后统一回填，并把本行改为「已闭环」 |

## 处理规则（Agent 执行）

1. 回答某个问题后：结论写入对应知识点 README 的 §7 深度追问记录；若结论修正了正文，同步更新正文并在「联动更新」列注明。
2. 问题升级为独立知识点（值得单开目录）时：新建知识点并在此处留下指向新目录的链接。
3. 长期无结论的问题保留在本页，并标注卡点（缺资料 / 缺实验环境 / 超出范围）。
4. `待查证` 行在补齐环境或联网复核后转为 `已闭环`，并在「闭环位置 / 卡点」列写明落到 §7 的哪一行；`已闭环` 行不再双处维护，以 README §7 为准。
5. 本轮职责边界：只改本目录 `README.md` / `example.cpp` / `followups.md`，不 `git commit`、不在仓库目录留编译产物（`-o /tmp/os_vdso`）；正式基准串行跑 3 次后仅回填 §5 的 `<!-- RESULTS_PENDING -->` 占位处。
