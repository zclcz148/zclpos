# 调度与实时策略

本文档统一记录 M-mode EDF 原型、共享 EDF policy core，以及独立 S-mode 任务运行时。系统调用号、寄存器和 TrapFrame 的二进制布局以 [ABI 约定](abi.md) 为准；构建和验收命令以 [开发与验证](development.md) 为准。

## 1. 调度模型与范围

当前调度实现均为单 hart。关中断用于保护本 hart 上的调度状态，不构成 SMP 锁。普通任务、周期作业和 idle 是不同概念：

- **任务（task）：** 持有稳定的 TCB、保存上下文和调用者提供的栈。
- **周期作业（job）：** 周期任务的一次执行实例，具有 release、absolute deadline 和 remaining budget。
- **idle：** 没有可运行作业时运行的独立上下文；其执行时间不得记入下一次释放的任务预算。

当前不支持通用阻塞/唤醒 API、信号量、互斥锁、优先级继承、任务迁移或 SMP。

## 2. EDF policy core

`include/rt_scheduler.h` / `src/rt_scheduler.c` 实现特权级和平台无关的单 hart 隐式截止期 EDF 核心。模块不依赖 CSR、SBI、console 或具体平台 timer。

核心约束：

- 最多 `RT_SCHEDULER_MAX_TASKS`（8）个普通任务；`task_count` 是普通任务数量，idle 使用 `task_count` 作为 sentinel。
- 每个任务最多注册一份预约。
- 时间统一使用平台单调计数器的原始 tick；period、budget、deadline、release 和 accounting 不进行毫秒换算。
- 第一版只接受隐式截止期：`relative_deadline == period`。
- admission utilization 以 permille 向上取整，默认容量上限为 1000；超容量、重复预约和非法参数被拒绝。
- 启动后，调度顺序是结算刚运行任务的预算、刷新周期释放和 deadline 状态，再选择有剩余预算且 absolute deadline 最早的作业。
- 周期释放会处理时间跳跃；作业完成后进入等待状态，直到下一 release。
- 预算耗尽会阻止当前作业继续运行。作业到达 deadline 仍未完成时采用 fail-stop：禁用该预约，而不是在旧调用栈上透明重启。
- `rt_scheduler_next_event()` 根据下一个预算耗尽或周期释放事件计算下一次 timer deadline，并受最小调度间隔约束。

主要 API：

| API | 职责 |
|---|---|
| `rt_scheduler_init()` | 初始化任务数、利用率容量和周期上限 |
| `rt_scheduler_reserve()` | 为 task ID 注册一份周期预约 |
| `rt_scheduler_start()` | 以当前单调时间启动调度器 |
| `rt_scheduler_account()` | 结算当前任务运行时间 |
| `rt_scheduler_complete()` | 完成本周期作业，但保留任务 |
| `rt_scheduler_refresh()` | 处理 release、deadline miss 和状态推进 |
| `rt_scheduler_pick()` | 按 EDF 选择任务或 idle |
| `rt_scheduler_next_event()` | 计算下一个调度相关 timer event |

### M-mode 运行路径

默认 M-mode 内核保留原有 syscall、trap 和 QEMU clockevent adapter。周期预约通过 `SYS_RESERVE_RT` 提交；当前演示工作负载为 A/B 两个固定任务，deadline 等于 period。两项预约成功后启动 EDF，任务通过 `SYS_RT_COMPLETE` 显式结束当前作业。

演示参数按 `OS_TIMER_INTERVAL` 缩放：

| 任务 | 周期 P | 预算 C | 截止期 D | 利用率 |
|---|---:|---:|---:|---:|
| A | 10 × interval | 2 × interval | P | 200‰ |
| B | 8 × interval | 3 × interval | P | 375‰ |
| 合计 | — | — | — | 575‰ |

正常演示应观察到 EDF active、A/B 首次 dispatch、job complete、idle 和后续 replenishment。预算耗尽和 deadline miss 可通过专门测试工作负载覆盖；它们不是正常演示的预期结果。

## 3. S-mode 任务与 Trap 集成

S-mode 调度器位于 `src/arch/riscv/s_task.c`，使用 `ArchSTrapFrame` / `ArchSTrapTaskContext`，不复用 M-mode TrapFrame。`ArchSTask` 由调用者持有且不可移动；任务栈也由调用者提供，TCB 中的上下文位于结构体偏移 0。

任务状态包括：

- `CREATED`：已初始化，尚未加入调度器；
- `READY` / `RUNNING`：可运行或当前运行；
- `WAITING`：周期作业已完成或预算耗尽，等待后续释放/策略处理；
- `IDLE_READY` / `IDLE_RUNNING`：idle 状态；
- `DEAD`：永久退出，保存上下文不再有效。

关键生命周期规则：

1. `arch_s_scheduler_init()` 在添加任务前执行；配置任务时保持 SIE 关闭。
2. 普通任务可通过 `arch_s_task_set_reservation()` 注册一份隐式截止期预约。
3. 周期作业完成调用 `arch_s_task_job_complete()`：保存并保留 task context，任务进入 WAITING，后续 release 可重新唤醒。
4. 永久 task exit 会禁用预约并使 context 失效；它与 job completion 不可混为一谈。
5. 任务返回时经 `arch_s_task_exit_trampoline()` 进入永久退出路径。
6. dispatch 前检查任务栈边界、对齐和 task-owned frame；不能保存 per-hart trap stack 上的临时 TrapFrame 作为任务上下文。
7. 无普通任务可运行时选择独立 idle task；idle 使用 `wfi` 等待 timer，不消耗下一周期任务的预算。

S-mode yield、exit 和 job-complete 使用委托到 S-mode 的 EBREAK 服务。S-mode ECALL（cause 9）保留给 OpenSBI SBI 调用，不作为内核私有 syscall 通道。具体寄存器和 magic 约定见 [ABI 约定](abi.md)。

## 4. S-mode timer adapter

`src/arch/riscv/s_timer.c` 通过 SBI TIME 设置绝对 timer deadline，并读取同一 timebase 的单调 `time` 计数器。SBI TIME extension 可用并不自动保证 S-mode 有权读取 `time` CSR；SEE 必须通过 `mcounteren.TM` 或等价机制授权。

支持两种模式：

- **周期模式：** 为 round-robin/preemption 回归保留固定周期、phase-locked deadline。迟到时跳过已经过去的周期，避免不断重设过期 deadline。
- **事件驱动模式：** scheduler 计算下一预算耗尽或 release 事件，再由 `arch_s_timer_set_deadline()` 设置绝对时间。中断处理不自动按固定 quantum 续期。

STIP 进入 Trap 时 SIE 已关闭。调度器结算当前任务运行时间、刷新周期状态、选择下一任务并重设 deadline。idle timer interrupt 也必须推进 accounting baseline，避免 idle residency 被计入刚释放任务的预算。

## 5. 测量与诊断

当前可观测量包括：

- timer tick、missed periods、deadline lateness 和 inter-arrival jitter；
- task dispatch count、runtime ticks、最大连续运行时间；
- distinct-task context switches；
- C 层 scheduler decision duration（最大值、总值和样本数）；
- EDF utilization、released/completed jobs、deadline misses、budget exhaustions。

C 层 decision duration 不包含汇编 Trap prologue/epilogue、`sret` 和完整上下文切换成本。QEMU 时间单位也不是物理硬件 WCET；报告时必须注明 timebase 和测量边界。

## 6. 测试覆盖

主要 Host 测试：

- `make test-rt-scheduler-host`：admission、重复/非法预约、隐式 deadline、EDF 顺序、预算核算、作业完成、budget exhaustion、idle、release catch-up、deadline miss、next-event 和算术边界。
- `make test-s-task-edf-host`：S-mode 预约、EDF dispatch、job completion/context 保留、release wakeup。
- `make test-s-task-edf-deadline-host`：deadline miss fail-stop、deadline 边界、context invalidation。
- `make test-s-task-edf-idle-account-host`：idle accounting baseline 和 idle wakeup。
- `make test-s-task-scheduler-host`、`test-s-task-single-host`、`test-s-task-cooperative-host`、`test-s-scheduler-stress-host`：基础生命周期、协作调度与压力计数。
- `make test-s-timer-math-host`：deadline 算术、迟到处理和溢出边界。

QEMU 回归：

- `make test-rt`：M-mode EDF 演示与预算/释放路径。
- `make run-s-mode`：独立 S-mode/OpenSBI 运行时；统一 S-mode EDF 的最终验收仍需按 [开发与验证](development.md) 的 acceptance checklist 完成。

## 7. 明确限制与后续工作

- 仅单 hart；无 SMP 锁、跨 hart admission、IPI 或 remote timer。
- 仅隐式 deadline；constrained-deadline/sporadic task 需要 demand-bound 或等价精确准入分析。
- 预约固定绑定 task；没有通用动态创建/销毁服务。
- deadline miss 采用 fail-stop；没有自动恢复或透明重启。
- 当前 accounting 边界不完整计入 trap/切换成本；后续需明确开销归属。
- 没有通用阻塞态、同步原语、优先级继承或设备 I/O 等待模型。
- 不将 QEMU 通过等同于硬实时认证。
