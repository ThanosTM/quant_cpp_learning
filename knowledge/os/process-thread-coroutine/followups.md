# 进程 / 线程 / 协程与 fork 写时复制 — 自查问题闭环清单（followups）

> 用途：学习 process-thread-coroutine 过程中的自查 / 核对问题，按「已闭环」与「待查证」两类集中登记。
> 已闭环行只保留问题与「→ README §7」的指针，结论正文统一在 [README.md](README.md) §7 维护，避免双处维护；
> 待查证行保留卡点与下一步，闭环后把状态改为「已闭环」并补上指向 §7 的指针。

## 自查问题闭环清单

| 日期 | 自查问题 | 状态 | 结论落点 / 卡点 | 下一步 |
|---|---|---|---|---|
| 2026-11-13 | 为什么初版 example 测到的 coro_resume / generator 快到接近普通函数调用？ | 已闭环 | → README §7 第 1 行（Apple clang 消除/内联 generator；`NOINLINE` 保留真实 resume/suspend 成本） | 无 |
| 2026-11-13 | 本机能否用 `getrusage` 的 minflt 差值区分「COW 只读」与「COW 写入」？ | 已闭环 | → README §7 第 2 行（macOS 口径下读数相同，靠写入耗时证明 COW；精确计数需 Linux） | 无 |
| 2026-11-13 | 多线程进程 fork 后子进程为什么不能碰 malloc / 锁 / iostream？ | 已闭环 | → README §7 第 3 行（子进程只做 async-signal-safe 操作并立即 `_exit`） | 无 |
| 2026-11-13 | 纯 CPU 累加里协程 / 回调相对直接循环的负收益来自哪几层？ | 已闭环 | → README §7 第 4 行（挂起点阻止内联/向量化 + 帧在堆；类型擦除间接调用） | 无 |
| 2026-11-13 | Linux 的 COW 精确 minor fault 计数、`clone(CLONE_*)` 真实行为、`/proc/self/status` 的 `Threads`/`VmRSS` 能否在本机验证？ | 待查证（缺 Linux 环境 / 需查内核源码） | 本机 macOS 无 `/proc`、无 `clone` 直接暴露、无 `CLONE_*` 参数；example 已用 `#if defined(__linux__)` 占位并打印「本机不可用、未验证」 | 需在 Linux 环境编译运行同一 example，并查内核源码 COW 路径后转正；对应 README §7 第 5 行 |
| 2026-11-13 | C++20 协程帧的 HALO / 协程消除优化与 stackful 协程的汇编级切换成本如何量化？ | 待查证（缺实验 / 需查编译器实现） | 本知识点只测了 stackless generator 的 resume/suspend；stackful 与编译器消除的边界未做实验，正文仅定性提及 | 后续单开实验或状态升级 L3 时补齐；不虚构数字 |

## 处理规则（Agent 执行）

1. 回答某个问题后：结论写入对应知识点 README 的 §7 深度追问记录；若结论修正了正文，同步更新正文并在「联动更新」列注明。
2. 问题升级为独立知识点（值得单开目录）时：新建知识点并在此处留下指向新目录的链接。
3. 长期无结论的问题保留在本页，并标注卡点（缺资料 / 缺实验环境 / 超出范围）。
4. 闭环清单状态流转：待查证行拿到结论后，把「状态」改为「已闭环」、把「结论落点 / 卡点」改为「→ README §7 第 N 行」，并把「下一步」置为「无」；结论正文只写在 README §7，本页不重复。
