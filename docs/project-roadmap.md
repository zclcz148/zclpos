# zclpos — 项目目标与路线图

## 最终目标

构建一个小型、可审计、行为可预测的 RISC-V 内核执行底座，逐步用于低延迟网络数据面实验。目标不是复刻通用桌面操作系统，而是提供资源受控的运行时：显式调度策略、清晰的内存所有权、可界定的分配路径和可测量的延迟。

主要开发语言为 GNU C23，初始验证平台为 RV64 QEMU `virt`。第一块实体目标板已确认是 **CanMV-K230 V3.0**，但任何板级支持都必须以原厂固件、真实 DTB、hart 归属和 C908 内存属性的实测结果为依据。

## 当前状态摘要

- **默认回归内核：** QEMU `virt`、M-mode、单 hart；保持 Bare 地址转换，不因 S-mode 实验改变默认启动路径。
- **独立 S-mode 路径：** QEMU/OpenSBI 单 hart；Phase 4.4.4.4 的固件保留区解析和页表准备、Phase 4.4.4.5 的 Sv39 激活与高半区运行时均已由用户使用 GNU RISC-V GCC/QEMU/OpenSBI v1.8 实际验收。Phase 4.4.4.6 已实现低地址 identity mapping 撤销，Host GCC/Clang 和 Clang RV64 编译链接检查通过；GNU RISC-V GCC/QEMU runtime 验收待用户执行。该结果仅覆盖 QEMU `virt`，不代表实体板支持。
- **实体板：** CanMV-K230 V3.0 尚未启动自定义镜像；当前 QEMU 结果不代表板级支持。

## 路线图

1. **CPU 执行与 GNU C23 基线 — 已实现。** Boot、Trap/context switch、syscall、timer、同步异常恢复和回归测试。
2. **周期实时调度 — 原型已实现。** 隐式截止期预约、EDF 选择、预算结算、replenishment 和 idle。调度开销计入、deadline miss 策略完善和更完整的可调度性分析仍属后续工作。
3. **物理内存管理 — 已实现。** FDT RAM 发现、保留区处理、页位图分配器、清零分配和连续页分配。
4. **内核动态内存 — 已实现。** `kmalloc`/`kfree`、边界标签、合并、校验和 Slab size classes。专用 packet-buffer pool 尚未实现。
5. **虚拟内存基础设施 — 软件层已实现。** Sv39 页表管理、地址布局、Boot VM 映射、PA/VA contract 和页表回收均有 Host 测试。默认 M-mode 运行路径仍不启用 SATP；独立 S-mode 路径的首次硬件激活由 Phase 4.4.4.5 单独验证。用户地址空间、隔离和缺页处理尚未实现。
6. **架构 HAL/SBI 边界 — 初版已实现。** IRQ save/restore、SBI BASE/TIME wrapper、平台描述和 QEMU `virt` backend 已存在；S-mode 使用 SBI TIME，不直接复用 M-mode MMIO backend。
7. **S-mode、固件交接与 VM — 分阶段实现。** S-mode Trap ABI、任务上下文、单 hart round-robin、SBI TIME/STIP 抢占、timer hardening 和三任务压力测量已通过用户 GNU GCC/QEMU/OpenSBI 验证。Phase 4.4.4.4 的 FDT 固件保留区解析、分配器集成和 Boot VM 页表准备也已由用户实测通过。Phase 4.4.4.5 的 SATP 安装、local `SFENCE.VMA`、高半区跳转、栈/Trap CSR rebasing、direct-map 激活和 post-paging 检查已通过用户 GNU GCC/QEMU/OpenSBI v1.8 runtime 验收。Phase 4.4.4.6 已实现高半区运行期间逐页撤销 S-mode 镜像的低地址 identity aliases，并在撤销后执行 `SFENCE.VMA`、验证高半区/direct-map 保持有效；Host GCC/Clang 和 Clang RV64 编译链接通过，GNU GCC/QEMU runtime 验收仍待执行。默认 M-mode 路径仍保持 Bare；S-mode 当前仍是独立单 hart bring-up payload，不等同于完整内核迁移。S-mode ECALL 保留给 SBI，内部 yield/exit 使用委托的 32-bit EBREAK。外部中断、SMP、U-mode、动态任务创建和同步原语尚未实现。
8. **CanMV-K230 V3.0 bring-up — 计划中，依赖实机。** 先确认 hart ownership、boot firmware handoff、DTB、RAM/reserved-memory、UART、interrupt controller、timebase 和 C908 page attributes。
9. **任务服务与网络数据面 — 未来。** 进程生命周期、IPC、同步、资源配额、VirtIO/network device、DMA-safe buffer ownership、zero-copy packet path、bounded queue 和确定性内存池。
10. **协议/网关实验与多核加固 — 未来。** L4S/ECN queueing、IP-TFS/IPsec、QUIC 高可用网关、故障切换/延迟测试，以及 SMP-safe allocator/scheduler。

## 工程创新方向

- **时间资源控制：** 将周期预约和 EDF 作为内核一等概念，而不只依赖静态优先级。
- **内存所有权与延迟：** 通过页分配器、Heap、Slab 和未来 packet pool 明确分配成本与所有权转换。
- **面向零拷贝的网络路径：** 未来的 buffer ownership 和 queue interface 尽量减少 payload copy。
- **故障感知执行：** 对上下文恢复、同步异常、栈边界和分配器不变量建立回归。
- **可复现验证：** 将 Host 测试、交叉编译、QEMU runtime 和实机验证作为不同证据等级记录。

以上是项目方向和集成机会，不意味着所有能力已经实现，也不主张这些方向本身具有学术首创性。

## 文档入口

完整文档索引和维护约定见 [docs/README.md](README.md)。当前状态以本路线图为准；子系统事实以专题文档为准；阶段文档用于保留历史设计和验收证据。

## Current milestone

**Phase 5 — Unified S-mode Kernel (in progress).** The shared EDF policy core, S-mode periodic task lifecycle, event-driven SBI TIME path, and periodic-job boot workload are implemented with Host coverage; QEMU/OpenSBI runtime acceptance remains pending. See [phase5-unified-s-mode-kernel.md](phase5-unified-s-mode-kernel.md) for the implementation and acceptance plan.
