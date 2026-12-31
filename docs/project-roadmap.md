# zclpos — 项目目标与路线图

## 项目目标

构建一个小型、可审计、行为可预测的 RV64 RISC-V 内核执行底座，逐步用于低延迟网络数据面实验。重点是显式调度策略、清晰的内存所有权、可界定的分配路径和可复现的延迟测量，而不是复刻通用桌面操作系统。

主要开发语言为 GNU C23。当前唯一执行与回归平台是 QEMU `virt`，并使用 Host 测试验证可独立测试的算法与状态机。

## 当前状态

### 已实现并有回归覆盖

- M-mode 启动、Trap/context switch、系统调用、定时器抢占和同步异常恢复。
- 固定任务集的隐式截止期 EDF 周期预约原型，包括 admission、预算核算、作业完成、周期释放、idle 和 deadline-miss fail-stop。
- FDT RAM 与静态保留区发现、页位图物理分配器、Heap、Slab。
- Sv39 页表管理、地址布局、Boot VM 映射、PA/VA 转换契约和页表回收。
- 独立 S-mode payload：OpenSBI handoff、S-mode Trap ABI、任务上下文、协作调度、SBI TIME/STIP 抢占和 timer hardening。
- S-mode 固件 `/reserved-memory` 检查、内存子系统集成、Boot VM 构建。
- S-mode Sv39 SATP 激活、高半区跳转、栈与 Trap CSR 重定位、direct-map 激活；GNU RISC-V GCC/QEMU/OpenSBI v1.8 runtime 已验收。
- 共享、特权级无关的单 hart EDF policy core，以及 S-mode EDF 任务生命周期和 event-driven SBI TIME 集成；Host 覆盖已建立。

### 尚待验收或实现

- S-mode identity-map retirement 已实现；Host GCC/Clang 和 Clang RV64 编译链接检查通过，GNU RISC-V GCC/QEMU runtime 验收待完成。
- 统一 S-mode EDF workload 已集成，但完整 GNU RISC-V GCC/QEMU/OpenSBI runtime 验收待完成。
- 完整内核从 M-mode 默认路径迁移为 S-mode 尚未完成；当前两条运行路径仍独立。
- U-mode、进程地址空间、缺页处理、SMP、IPI/remote TLB shootdown、外部设备中断和设备驱动框架尚未实现。
- 专用 packet-buffer pool、IPC/同步原语和网络数据面尚未实现。

### 明确的开发边界

当前工作仅包括 Host、交叉编译和 QEMU `virt` 环境。实体开发板移植、硬件 bring-up、板级设备驱动和 SoC 特有页属性不属于当前任务。只有用户明确确认实体板状态正常并要求恢复硬件工作，才重新纳入范围。

## 路线图

1. **稳定 M-mode 内核基线：** 保持默认 `make test`、`test-memory`、`test-rt`、`test-stress` 和 `test-special` 回归通过。
2. **完成 S-mode Sv39 地址空间收敛：** 使用 GNU RISC-V GCC/QEMU 验收 identity-map retirement；确认高半区、direct map、Trap、SBI 和 timer 在撤销低地址别名后仍正常。
3. **完成统一 S-mode EDF 运行时：** 验收 admission、EDF dispatch、budget exhaustion、job completion、periodic release、deadline miss、idle 和 event-driven timer。
4. **评估 M/S runtime 收敛：** 在 S-mode 通过完整验收前，保留 M-mode 作为默认回归基线；之后再决定是否迁移完整内核服务。
5. **完善内核服务基础：** 任务生命周期、阻塞/唤醒、同步原语、资源配额和更严格的实时可调度性分析。
6. **网络数据面方向：** packet pool、bounded queue、DMA-safe ownership、zero-copy buffer path 和协议/网关实验。
7. **多核加固：** 在引入 SMP 前设计 per-hart 状态、锁、IPI、remote TLB shootdown 和 allocator/scheduler 并发协议。

## 设计原则

- 先建立可重复的 Host 与 QEMU 验收，再扩大功能范围。
- M-mode 与 S-mode 的架构差异放在 Trap、CSR、timer、SBI 和启动边界，不复制调度/内存算法。
- 分配器与页表 API 明确区分 PA 所有权和 VA 访问。
- 单 hart 假设必须显式记录；不把关中断误当作 SMP 锁。
- QEMU tick 和 scheduler C decision duration 不是硬件 WCET 或完整上下文切换延迟。
