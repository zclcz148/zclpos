# 系统调用与数据结构 ABI（GNU C23 ）

此 ABI 是本内核自定约定，与 Linux 用户态 ABI 不兼容。

## 1. 系统调用号

| 调用号 | 名称 | 作用 |
|---:|---|---|
| 0 | `SYS_YIELD` | 主动让出当前时间片 |
| 1 | `SYS_TICKS` | 读取内核定时器中断计数 |
| 2 | `SYS_RESERVE_WINDOW` | 原有窗口准入控制接口，保留原行为 |
| 3 | `SYS_RESERVE_RT` | 为当前任务登记周期预算，接入 EDF 调度器 |
| 4 | `SYS_RT_COMPLETE` | 当前任务报告本周期作业完成，等待下次释放 |

## 2. 寄存器角色

| 寄存器 | 方向 | 角色 | handler 可否改写 |
|---|---|---|---|
| `a7` | 入 | 调用号 | 否 |
| `a0` | 入/出 | 参数 1 / 返回值 | 是，唯一返回寄存器 |
| `a1`,`a2` | 入 | 参数 2、3 | 否 |
| `a3`–`a6` | — | 未启用 | 否 |
| `mepc` | 内部 | 返回地址 | `+= 4` |
| 其余已保存寄存器 | — | 陷阱返回时恢复 | 否 |

`a0` 同时承载第一个参数和返回值，因此 `trap_handler` 必须先读取 `frame->a0`，再写入结果。

## 3. 返回值

- `a0 >= 0`：成功值。
- `-4095 <= (int64_t)a0 <= -1`：失败，值为 `-errno`。

| 名称 | 值 | 用途 |
|---|---:|---|
| `EPERM` | -1 | 权限/状态不允许，当前未接入 |
| `EBUSY` | -16 | 准入控制拒绝：带宽不足或槽位耗尽 |
| `EINVAL` | -22 | 参数非法，包括未登记调用号 |

未核实的 `ENOSYS` 与 `ENOSPC` 暂不引入；未登记调用号并入 `EINVAL`，槽位耗尽并入 `EBUSY`。

## 4. 系统调用封装契约

调用路径：任务 → `ecall` → `arch/riscv/mode_m/trap.S` → `trap_handler` → `trap_restore` → 任务。

- C 内联汇编必须将 `a0` 声明为读写操作数，将 `a1`、`a2`、`a7` 声明为输入，并声明 `memory` clobber。
- `arch/riscv/mode_m/trap.S` 保存并恢复调用者保存寄存器，以及 `mepc`、`mstatus`。
- `trap_handler` 读取 `a0..a2`、`a7`，只改写陷阱帧中的 `a0` 和 `mepc`。
- 不得给系统调用 `asm volatile` 添加 `nomem` 等与实际行为不符的优化承诺。

当前封装使用 GCC 固定寄存器局部变量：`a0` 作为 `+r` 操作数，其他参数为 `r` 输入，clobber 为 `memory`。交叉编译后仍须检查反汇编，确认寄存器分配符合 ABI。

## 5. 陷阱帧布局

`TrapFrame` 必须为 144 字节，字段偏移如下：

| 字段 | 偏移 |
|---|---:|
| `ra` | 0 |
| `t0` | 8 |
| `t1` | 16 |
| `t2` | 24 |
| `a0` | 32 |
| `a1` | 40 |
| `a2` | 48 |
| `a7` | 88 |
| `mepc` | 128 |
| `mstatus` | 136 |

编译期 `_Static_assert` 对大小与关键偏移进行校验。`TaskContext` 为 112 字节，对应 `arch/riscv/mode_m/context_switch.S` 保存的 `ra`、`sp`、`s0..s11`。

## 6. 窗口表与准入控制

- `BW_CAPACITY = 1000`，以千分位表示一个 CPU 的预算容量。
- `PERIOD_MAX = 2^32`。
- `charge_bw(budget, period) = ceil(budget * 1000 / period)`，向上取整，避免低估需求。
- 窗口表有 3 个槽位；`period == 0` 表示空槽。
- 校验顺序：非零参数 → `budget <= deadline <= period` → 最大周期 → 空槽 → 总带宽。
- 只有全部校验通过后才写入窗口表；拒绝路径不得产生副作用。
- `admit` 仅在陷阱上下文、`MIE=0` 时调用，借此保证窗口表的独占访问。

## 7. 固定回归请求

| 请求 | period | budget | deadline | 预期结果 |
|---|---:|---:|---:|---|
| R0 | 0 | 0 | 0 | `EINVAL` |
| R1 | 1000 | 300 | 1000 | 接受（0） |
| R2 | 1000 | 800 | 1000 | `EBUSY`，总需求 1100‰ |
| R3 | 1000 | 500 | 2000 | `EINVAL`，deadline 大于 period |
| R4 | 1000 | 700 | 1000 | 接受（0），总需求恰为 1000‰ |
| R5 | 1000 | 1 | 1000 | `EBUSY`，总带宽已达 1000‰，拒绝额外预算 |

预期返回序列：`-22, 0, -16, -22, 0, -16`。

## 8. 周期实时预约 ABI（`SYS_RESERVE_RT = 3`）

参数仍通过 `a0=period`、`a1=budget`、`a2=deadline` 传入，成功返回 0，失败返回负 errno。时间单位是当前平台 `mtime` 计数器的原始 tick，不在 ABI 层假定为微秒。

第一版调度器采用以下明确约束：

- 当前固定两个任务 A/B，每个任务最多登记一份实时预约。
- 仅接受隐式截止期任务，即 `deadline == period`，并要求 `0 < budget <= period <= PERIOD_MAX`。
- 所有任务的 `ceil(budget * 1000 / period)` 之和不得超过 1000‰。
- 两份预约都登记成功后启用单核 EDF；每次调度选择剩余预算非零且绝对截止期最早的任务。
- 定时器在当前任务预算耗尽、下一个任务释放/截止期边界或最大调度间隔到来时触发。
- `SYS_RT_COMPLETE` 先结算当前任务预算，再将本周期作业标记为完成；完成的任务在下次周期释放前不可运行。
- 没有可运行作业时切换到 idle 上下文；idle 使用独立栈并执行 `wfi`，在下次释放时被定时器唤醒。
- 作业到绝对截止期仍未完成时，当前原型禁用该任务预约（fail-stop），不会将旧作业跨周期续跑。

本调度器是可运行的实时调度实验，不构成硬实时保证。当前带宽准入没有计入上下文切换与陷阱开销；还没有引入任务阻塞、锁协议、释放抖动、SMP 或任意相对截止期的需求界分析。后续若支持 `deadline < period`，必须先补充相应的可调度性分析，不能直接沿用隐式截止期利用率判据。

## 9. 作业完成 ABI（`SYS_RT_COMPLETE = 4`）

当前实时任务在一个周期工作完成后调用，不需要参数。内核先按 `mtime` 结算当前作业预算，再将作业标记为完成并切换到其他可运行任务或 idle；到达下一释放点后才重新激活该任务。若作业到绝对截止期仍未完成，第一版采用 fail-stop 策略禁用该任务预约，不会把过期作业误当成新周期作业继续执行。

内核线程的正常路径直接调用内部 `kernel_service_rt_complete()`；上面的 ECALL 编号保留为 M-mode 测试/兼容入口，少量回归探针仍会主动经过该入口验证分发，不要求内核线程通过陷阱调用自身内核服务。

## 10. S-mode trap-frame ABI（独立 S-mode payload，未接入默认 M-mode）

S-mode 使用独立的 `ArchSTrapFrame`，不复用当前 M-mode 的 144 字节
`TrapFrame`。定义位于 `include/arch/trap.h`，汇编入口位于 `arch/riscv/mode_s/trap.S`。

| 字段 | 偏移 | 说明 |
|---|---:|---|
| `x[0]..x[31]` | 0..248 | 32 个整数寄存器槽；`x[0]` 固定为 0，`x[2]` 保存陷阱前 SP |
| `sepc` | 256 | S-mode 异常返回 PC |
| `sstatus` | 264 | S-mode 状态寄存器快照 |
| `scause` | 272 | 陷阱原因 |
| `stval` | 280 | 陷阱附加值/故障地址 |
| 总大小 | 288 | 16 字节对齐 |

`arch_s_trap_init()` 在安装 `stvec` 和 `sscratch` 前先关闭 SIE。调用者必须
提供足以容纳 288 字节 TrapFrame 和最坏 handler 调用深度的已映射可写 per-hart
Trap 栈；当前尚未实现该栈的分配器。

`arch/riscv/mode_s/trap.S` 通过 `sscratch` 切换到每 hart 的专用陷阱栈，保存完整整数寄存器
和上述 CSR，调用 `s_trap_handler(frame)`，再恢复 handler 返回的 frame 并执行
`sret`。返回 frame 必须非空、16 字节对齐且在 `sret` 完成前持续有效；空指针或
未对齐指针会进入 fatal `wfi` 循环。分发钩子可以返回原陷阱帧，也可以返回另一个
任务拥有的持久化帧，因此返回指针就是 Trap-exit 的上下文选择结果。

`ArchSTrapTaskContext` 是任务拥有的存储单元：`ArchSTask` TCB 按值嵌入
一个实例；每个任务独占一个实例，任务进入 runnable 状态后不得移动或释放该实例。
这些 helper 是非原子操作，当前仅适用于单 hart；初始化、保存、失效和选择必须由
调度器在 SIE 关闭的序列化上下文中执行，尚未构成 SMP 同步协议。
per-hart Trap 栈上的现场只在当前 Trap 期间有效，调度器需要保留任务状态时，必须
先通过 `arch_s_trap_task_context_save()` 将其复制到 TCB 内的持久化帧。任务退出或
销毁时先调用 `arch_s_trap_task_context_invalidate()`，并且只有在该任务不再是当前
返回目标后才能回收 TCB/栈。当前 M-mode `TaskContext` 属于 `arch/riscv/mode_m/context_switch.S` 的 112 字节
callee-saved 执行流 ABI，不是 `ArchSTrapTaskContext` 的替代品。

首次启动通过 `arch_s_trap_task_context_init_entry()` 构造相同的 288 字节返回帧，
再由 `arch_s_trap_start_first_task()` 从 S-mode 启动上下文装载该帧并执行 `sret`：
`sepc=entry_pc`、`x[2]=stack_top`、`x[10]=argument`、`x[1]=return_trampoline`，
其余整数寄存器和 trap-only CSR 清零，初始 `sstatus=SPP`。只有在 SBI TIME
定时器成功初始化后，`arch_s_scheduler_enable_timer_preemption()` 才会为所有
已登记任务帧设置 SPIE；首次 `sret` 将 SPIE 复制到 SIE，从而打开 S-mode
全局中断。`sie.STIE` 在此之前已单独启用，避免任务启动前出现可递送的定时器中断。
任务以给定参数
进入入口函数；入口函数返回时转入内核提供的 return trampoline。入口和返回地址
必须非零且 2 字节对齐，栈顶必须非零且 16 字节对齐。该构造函数只准备 ABI 帧，
不分配 TCB、任务栈或 per-hart Trap 栈。首任务入口和普通 Trap 返回共享同一套
汇编恢复路径；入口检查帧指针与 `sscratch` 中 Trap 栈顶的 16 字节对齐及非零性。
规范参见
<https://docs.riscv.org/reference/isa/priv/supervisor.html>。

初始实现不允许嵌套 S-mode trap；handler 执行期间 `sscratch` 置零，嵌套 trap
会检测到该哨兵并进入 fatal `wfi` 循环。handler 不得重新开启 SIE。当前增加了独立的单 hart 协作式 round-robin 调度器，定义在
`include/arch/s_task.h` 与 `src/arch/riscv/s_task.c`。`ArchSTask` 按值嵌入
`ArchSTrapTaskContext`，任务栈由调用者提供并在任务结束前保持有效；任务列表在
启动前配置，配置期间必须保持 SIE 关闭。普通任务通过 OpenSBI 默认委托的断点异常（`EBREAK`）请求 yield、exit、job-complete
或 block：`a6` 携带服务号（0=yield，1=exit，2=job-complete，3=block），`a7`
携带 `ARCH_S_TASK_TRAP_MAGIC`。block 服务通过 `a0` 传入调用者持有的
`ArchSWaitQueue*`。Trap handler 保存任务现场并将恢复 PC 前进 4 字节，任务被唤醒后
从 `arch_s_task_block()` 返回。陷入指令显式使用 32-bit EBREAK（关闭 RVC 压缩），
因此恢复 PC 固定前进 4 字节。wait queue 的唤醒操作只将任务加入 READY 集合，不强制
立即抢占当前任务。S-mode
ECALL cause 9 保留给 M-mode SBI 服务，不用于内核内部调度。调度器只在没有普通
READY 任务时选择可选 idle task；普通任务 block 后也不参与派发。如果未配置 idle task
且没有普通 READY 任务（例如所有普通任务退出或均处于阻塞状态），当前实现返回 NULL
并进入 Trap fail-stop。单 hart SBI TIME 定时器启用后，`scause` interrupt code 5（STIP）
会触发 round-robin 抢占：保存当前任务的完整现场（异步中断不修改 `sepc`），
选择下一个 READY 任务，并按上一绝对 deadline 推进固定 interval；若处理器延迟导致周期已过，则跳过过期周期并将 deadline 推进到未来，避免重设一个已过期的 deadline。
当 idle 成为当前任务时，定时器被设置为 `UINT64_MAX` 并屏蔽 `sie.STIE`。保存 Trap frame 前检查任务 SP 的 16 字节对齐和任务栈边界。当前支持的同步原语定义在 `include/arch/s_sync.h`：计数信号量和非递归互斥锁，均通过
`ArchSWaitQueue` 阻塞等待。互斥锁由任务所有者解锁，任务退出前必须释放持有的锁；
当前不实现优先级继承。外部中断确认、动态创建、SMP 和用户态隔离仍未实现。该路径已通过 GNU
RISC-V GCC + QEMU/OpenSBI v1.8 运行验证。调度诊断为 TCB 增加饱和计数的
`dispatch_count`、`runtime_ticks` 和 `max_run_ticks`；调度器另记录不同任务之间的
`context_switch_count`，以及 C 层 scheduler decision 的最大/累计 tick 和样本数。
Timer backend 记录最大/累计 deadline lateness 与最大 observed inter-arrival deviation。
这些指标仅在 SBI TIME 定时器已 armed、且 S-mode `time` 计数器可读时采集，单位是
平台 timebase tick；timer 未启用的 cooperative-only scheduler 不访问 `time` CSR。
C 层 decision 时间不包含 Trap 汇编入口、寄存器恢复和 `sret`，不能当作完整
context-switch latency。
默认 M-mode 映像仍不链接 S-mode 调度器。
