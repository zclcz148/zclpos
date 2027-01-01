# 调度与实时策略

本文档统一记录 M-mode EDF 原型、共享 EDF policy core，以及独立 S-mode 任务运行时。系统调用号、寄存器和 TrapFrame 的二进制布局以 [ABI 约定](abi.md) 为准；构建和验收命令以 [开发与验证](development.md) 为准。

## 1. 调度模型与范围

当前调度实现均为单 hart。关中断用于保护本 hart 上的调度状态，不构成 SMP 锁。普通任务、周期作业和 idle 是不同概念：

- **任务（task）：** 持有稳定的 TCB、保存上下文和调用者提供的栈。
- **周期作业（job）：** 周期任务的一次执行实例，具有 release、absolute deadline 和 remaining budget。
- **idle：** 没有可运行作业时运行的独立上下文；其执行时间不得记入下一次释放的任务预算。

S-mode 已提供单 hart FIFO wait queue、计数信号量和非递归互斥锁。优先级继承、超时等待、任务迁移和 SMP 尚待实现。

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
- `BLOCKED`：任务主动等待事件，保存在一个 FIFO wait queue 中；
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

### FIFO wait queue

`ArchSWaitQueue` 由调用者持有，任务通过 TCB 内的 intrusive link 按 FIFO 顺序排队。队列存储必须在首次初始化前零初始化；初始化成功后不可再次初始化。队列对象必须持续有效，直到所有等待任务都已唤醒或因 deadline miss 被移除。重复初始化会返回失败，不会清空已有等待者。

- `arch_s_task_block(queue)`：阻塞当前普通任务。实现通过 EBREAK 保存任务现场，并将恢复 PC 前进到调用后的指令。
- `arch_s_wait_queue_wake_one(queue)`：唤醒队首的一个任务。
- `arch_s_wait_queue_wake_all(queue)`：按 FIFO 顺序唤醒当前队列中的任务。
- `arch_s_wait_queue_waiter_count(queue)`：读取当前等待数量。

等待条件的检查与 `arch_s_task_block()` 必须处于同一个关中断临界区内，避免条件刚变为真时发生丢失唤醒；阻塞返回后恢复此前的中断状态。唤醒操作只将任务转为 READY，不立即抢占当前任务；需要尽快调度时由调用者执行 `arch_s_task_yield()`。

EDF 模式下，阻塞任务保留当前周期作业、绝对截止期和剩余预算，同时从可派发集合中移除，因此等待期间不消耗预算。唤醒后恢复派发资格，预算从阻塞前的剩余值继续计算；绝对截止期仍持续推进。若任务在等待期间错过截止期，deadline-miss 处理会将其从 wait queue 摘除并按现有 fail-stop 策略终止。

### 信号量与互斥锁

`include/arch/s_sync.h` / `src/arch/riscv/s_sync.c` 基于 FIFO wait queue 提供两种 S-mode 同步原语：

- `ArchSSemaphore`：计数信号量，支持初始化、阻塞等待、非阻塞 `try_wait`、`post` 和等待者计数。`post` 增加计数并唤醒一个等待任务；计数溢出时返回失败。
- `ArchSMutex`：非递归互斥锁，记录当前 `ArchSTask` 所有者，支持阻塞/非阻塞加锁、解锁、所有者查询和等待者计数。只有所有者可以解锁。

等待操作在同一个关中断临界区内检查条件并进入 wait queue，避免丢失唤醒。互斥锁解锁时先清空 owner，再按 FIFO 唤醒一个等待者；被唤醒任务恢复运行后重新检查锁状态，因此允许调度期间其他任务先获得锁，不承诺严格 FIFO 加锁顺序。当前版本不实现优先级继承，也不自动回收任务退出时持有的锁。TCB 记录任务当前持有的 Mutex 数量：普通 exit 在持锁时拒绝继续退出并进入 fail-stop；EDF deadline miss 若发生在持锁任务上，也进入 fail-stop，避免继续运行时留下指向 DEAD 任务的 owner。任务必须在退出或进入可能触发 deadline miss 的阻塞路径前释放持有的互斥锁。同步对象由调用者持有，存储必须在首次初始化前零初始化；初始化成功后不可再次初始化或移动，且必须覆盖所有等待者的生命周期。重复初始化会返回失败，避免清空等待队列或覆盖 Mutex owner。

S-mode yield、exit、job-complete 和 block 使用委托到 S-mode 的 EBREAK 服务。S-mode ECALL（cause 9）保留给 OpenSBI SBI 调用，不作为内核私有 syscall 通道。具体寄存器和 magic 约定见 [ABI 约定](abi.md)。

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

C 层 decision duration 不包含汇编 Trap prologue/epilogue、`sret` 和完整上下文切换成本。QEMU 时间单位不是物理硬件 WCET。

## 6. 当前集成状态与测试

共享 EDF 核心位于 `src/rt_scheduler.c`，不依赖 CSR、SBI 或具体平台。M-mode 和 S-mode 分别通过自己的 Trap、时钟事件和上下文适配层使用这套策略。

S-mode 已接入周期任务预约、作业完成、预算耗尽、周期释放和 deadline-miss 处理；定时器可根据下一个预算或释放事件设置绝对 SBI TIME deadline。启动工作负载使用三个隐式截止期任务，覆盖作业完成、等待、重新释放和退出流程。

Host 测试覆盖 EDF 准入与调度、预算核算、作业生命周期、deadline 边界、idle accounting、Trap ABI、timer 算术、FIFO wait queue、信号量计数/唤醒、互斥锁所有权/唤醒，以及持锁退出和持锁 deadline miss 的 fail-stop 约束。M-mode QEMU 回归与独立 S-mode/OpenSBI 运行验证分别通过对应 Makefile 目标执行。S-mode 统一工作负载已通过 GNU RISC-V GCC/QEMU/OpenSBI 运行验收。

## 7. 后续补齐

当前实现以单 hart 和隐式截止期预约为基础。后续可增加超时等待、任务取消和互斥锁优先级继承，并完善任务创建与销毁、SMP 协议及 constrained-deadline/sporadic task 的准入分析。

实时测量还需进一步明确 Trap 与上下文切换开销的归属。QEMU 结果不作为硬实时认证依据。
