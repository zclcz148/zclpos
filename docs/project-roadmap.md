# 项目目标与路线图

## 项目目标

zclpos 面向 RV64 RISC-V，目标是构建一个结构清楚、行为可预测的小型内核，为实时任务和低延迟网络数据面实验提供基础。项目主要使用 GNU C23，以 Host 测试和 QEMU `virt` 作为日常开发与验证环境。

## 当前进展

### 已完成的基础能力

- M-mode 内核启动、Trap、上下文切换、系统调用、定时器抢占和同步异常处理。
- 单 hart EDF 周期任务预约原型，支持准入检查、预算核算、作业完成、周期释放和 idle 调度。
- FDT 内存信息解析、物理页分配器、Heap、Slab，以及 Sv39 页表和 Boot VM 映射管理。
- 独立 S-mode 映像已完成 OpenSBI 交接、Trap 处理、任务切换、SBI TIME/STIP 抢占、固件保留区处理和 Sv39 高半区启动验证。
- 共享 EDF 调度核心已接入 S-mode 任务生命周期和事件驱动 SBI TIME 定时器，并有 Host 测试覆盖。
- S-mode FIFO wait queue 已支持阻塞、FIFO 唤醒和 EDF deadline-miss 清理，并完成 QEMU/OpenSBI 运行验证。
- 基于 wait queue 的计数信号量和非递归互斥锁已实现，并通过 Host 与 GNU RISC-V GCC/QEMU/OpenSBI 运行验收。
- S-mode 任务在持有 Mutex 时退出或发生 EDF deadline miss 会 fail-stop，避免留下失效的 Mutex owner。

### 正在推进

- 完善 S-mode 任务退出、deadline miss、wait queue 与同步对象之间的生命周期约束及回归测试。
- 根据 S-mode 验收结果，梳理 M-mode 与 S-mode 的公共内核路径。

## 后续路线

1. 完善 S-mode task exit、deadline miss 与同步资源的生命周期约束。
2. 梳理 M-mode 与 S-mode 的启动、Trap、定时器和平台服务边界，逐步减少重复实现。
3. 基于现有同步原语增加超时等待、任务取消和资源管理，并完善实时调度分析。
4. 在基础内核稳定后，再推进 U-mode、进程地址空间、缺页处理、SMP、外部中断和设备驱动框架。
5. 进一步探索专用 packet buffer、bounded queue、DMA-safe buffer ownership 和 zero-copy 网络路径。

## 设计原则

- 优先保持实现简单，按需引入抽象。
- M-mode 与 S-mode 共用调度和内存算法，特权级差异集中在启动、Trap、CSR、定时器和 SBI 适配层。
- 物理地址所有权与虚拟地址访问保持明确区分。
- 单 hart 约束和计时范围在设计、测试与测量结果中明确记录。
- Host 测试、交叉编译、QEMU 运行验证分别记录，不互相替代。
