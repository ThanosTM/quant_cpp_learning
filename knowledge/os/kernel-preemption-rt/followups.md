# 内核抢占、PREEMPT_RT 与抖动源（C-state / 频率） — 追问暂存区（followups）

> 用途：学习 kernel-preemption-rt 过程中的自查 / 核对问题集中闭环。
> 已解决的行在「自查问题闭环清单」标注「已闭环 → README §7」，并从「未解决问题」移除，避免双处维护。
> 日期统一 2026-11-13。

## 自查问题闭环清单

| 编号 | 自查问题 | 状态 | 结论 / 去向 |
|---|---|---|---|
| 1 | PREEMPT_RT 与 RT throttling 会不会被当成同一件事？ | **已闭环 → README §7** | 前者是内核可抢占性（临界区 / 中断），后者是 RT 调度类的 CPU 带宽配额；装 RT 内核后 throttling 默认仍在。已同步 §4.2、§4.6、§6 问答 |
| 2 | 为什么实验二要专门放一个「自旋里周期性 yield」的善意负收益配置？ | **已闭环 → README §7** | 本意降低同核争抢，实际每次让出引入调度开销，常使尾延迟变差；P/E 核与频率波动还会让忙等 / 带宽噪声对照方向反转，程序按 delta 与反转轮数如实打印。已同步 §4.3、§5 实验二 |
| 3 | 实验三「空闲后计算变慢」能不能写成 C-state 退出延迟？ | **已闭环 → README §7** | 不能。本机无 `cpuidle` sysfs / 频率计数器，256 KiB 工作集常驻缓存，耗时是缓存 / 频率 / 核迁移 / 后台噪声的综合代理；程序自动标注「间接代理」或「无收益 / 无法判定」。已同步 §4.4、§4.5、§5 实验三 |
| 4 | 本文与 context-switch-affinity 的职责边界怎么划？ | **已闭环 → README §7** | 前者已讲 EEVDF / RT throttling / PREEMPT_RT 合入主线 / `nanosleep(1ms)` overshoot；本文聚焦抢占模型四档、抖动源按层分类、定量抖动测量，互链而不重复其实验。已同步 §1、§3、§4.1、§5 实验一 |
| 5 | 本机 macOS 的 `THREAD_TIME_CONSTRAINT_POLICY` 实际调度效果、定时器合并对 overshoot 的贡献能否定量分离？ | **待查证（缺 Linux RT 内核 / cyclictest / cpuidle sysfs / PMU）** | 需在 Linux RT 内核用 `cyclictest` + ftrace `preemptirqsoff` + `hwlatdetect` 复核；本机只有 `THREAD_TIME_CONSTRAINT_POLICY` 提示性策略，无法分离。同 README §7 第 5 行 |
| 6 | PREEMPT_RT 相对 `PREEMPT` 在真实吞吐型 workload 上的代价量级是多少？ | **待查证（缺 Linux RT 内核 / cyclictest / cpuidle sysfs / PMU）** | 正文只给「吞吐下降、生态复杂」的定性结论与文献量级，无本机 / 生产实测；需在双内核同机对照后回填，禁止用文献数字冒充实测 |
| 7 | 目标生产机上 C0~C6 各级退出延迟与 `nohz_full` 隔离核的抖动改善具体是多少？ | **待查证（缺 Linux RT 内核 / cyclictest / cpuidle sysfs / PMU）** | 本机 macOS 无 `cpuidle` sysfs / `turbostat` / `cyclictest` / 硬绑核，实验三只是间接代理；绝对值不可外推，需生产机复测 |

## 未解决问题

| 日期 | 问题 | 现状 / 我的假设 | 下一步 |
|---|---|---|---|
| 2026-11-13 | macOS 定时器合并（timer slack）与「调度 / 频率」对 overshoot 各贡献多少？ | 本机观察到睡眠方式 overshoot 明显高于自旋方式，但无法把定时器合并、调度排队、P/E 核频率波动分开；假设三者共同主导，未验证 | 在 Linux RT 内核上跑 `cyclictest -m -p 99 -i 1000`，配合 ftrace `preemptirqsoff` / `wakeup` tracer 与 `hwlatdetect` 分离 OS 抖动与硬件抖动；回填 §5 |
| 2026-11-13 | PREEMPT_RT 的吞吐代价、关 C-state 触发热降频的净收益，在本仓库语境下能否给出可信数字？ | 目前只有文献 / 经验值与「方向可能反转」的定性说明，无实测 | 需一台可调内核参数、可绑核、可读 `cpuidle` / `turbostat` 的 Linux 机，双配置 3 次中位数对照；未具备前保持「待查证」，不编数字 |

> 长期无结论的问题保留在本页并标注卡点：本轮卡点统一为「缺 Linux RT 内核 / cyclictest / cpuidle sysfs / PMU」，以及本机 macOS P/E 核、无硬绑核、无硬实时策略。

## 处理规则（Agent 执行）

1. 回答某个问题后：结论写入对应知识点 README 的 §7 深度追问记录；若结论修正了正文，同步更新正文并在「联动更新」列注明章节号。
2. 「自查问题闭环清单」中状态为「已闭环 → README §7」的行不再重复维护；状态为「待查证」的行保留在「未解决问题」，补齐后改状态并同步 §7。
3. 问题升级为独立知识点（值得单开目录）时：新建知识点并在此处留下指向新目录的链接。
4. 需要代码佐证时更新 `example.cpp` 并重新编译验证（编译命令见 README §5，产物输出到 `/tmp`）。
5. 长期无结论的问题保留在本页，并标注卡点（缺资料 / 缺实验环境 / 超出范围）；禁止删除用户的追问记录，只能追加或标注已解决。
