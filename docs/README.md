# 文档索引与维护约定

本目录采用“一个主题一个权威说明、阶段文档保留历史证据”的组织方式。当前实现状态以项目路线图为准；子系统细节以对应专题文档为准；阶段报告只记录该阶段的设计、改动和验收证据，不取代专题文档。

## 当前入口

| 文档 | 权威范围 |
|---|---|
| [项目目标与路线图](project-roadmap.md) | 最终目标、阶段状态、已实现/未实现边界 |
| [开发与验证](development.md) | 工具链、构建命令、测试覆盖、验收规则 |
| [ABI 约定](abi.md) | M-mode syscall ABI、TrapFrame、S-mode trap/task ABI |
| [内存与虚拟内存](memory-and-vm.md) | FDT、物理分配器、Heap、Slab、Sv39、PA/VA、启动映射 |
| [特权级与平台架构](platform-architecture.md) | M/S-mode 职责、HAL/SBI、平台边界、迁移策略 |
| [CanMV-K230 V3.0 bring-up](k230-canmv-v3-bringup.md) | 目标板事实、首启取证、硬件适配门槛 |

## 阶段记录

| 阶段 | 文档 | 状态/用途 |
|---|---|---|
| Phase 3 | [EDF 周期调度器](phase3-rt-scheduler.md) | 调度器原型设计与行为记录 |
| Phase 4.4.3.2 | [代码审计记录](code-audit-phase4.4.3.2.md) | 历史审计证据 |
| Phase 4.4.4.3 | [Sv39 激活设计](sv39-activation-design-phase4.4.4.3.md) | 已批准的激活约束；由 4.4.4.5 实现记录承接 |
| Phase 4.4.4.4 | [S-mode 内存/VM 集成](s-mode-memory-integration-phase4.4.4.4.md) | 已完成的实现与用户 QEMU/OpenSBI 验收记录 |
| Phase 4.4.4.5 | [Sv39 激活实现](sv39-activation-phase4.4.4.5.md) | GNU GCC/QEMU/OpenSBI v1.8 runtime 已验收通过 |
| Phase 4.4.4.6 | [Sv39 Identity Mapping Retirement](sv39-identity-retirement-phase4.4.4.6.md) | 实现完成；Host GCC/Clang 与 Clang RV64 编译链接通过；GNU GCC/QEMU runtime 待验收 |

## 文档维护规则

1. 当前状态只在 `project-roadmap.md` 维护；其他文档引用路线图，不各自维护一份完整阶段清单。
2. 子系统实现细节只在对应专题文档维护。阶段记录保留阶段特有的设计理由、变更摘要和验证日志。
3. 阶段结束时更新路线图、专题文档和阶段记录；同步修正 README 中的当前状态，删除已过期的“下一阶段”描述。
4. “编译链接通过”“Host 测试通过”“QEMU runtime 通过”“实机通过”是不同证据等级，不得互相替代。
5. 对未在当前硬件上验证的行为明确标记为待验证；QEMU `virt` 结果不能推导为 CanMV-K230 V3.0 支持。

- [Phase 5 — Unified S-mode Kernel](phase5-unified-s-mode-kernel.md): current integrated S-mode runtime milestone, architecture decisions, work packages, and acceptance criteria.
