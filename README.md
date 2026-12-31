# zclpos — GNU C23 RISC-V kernel

zclpos 是一个 freestanding RV64 RISC-V 内核实验项目，主要使用 GNU C23。当前以 QEMU `virt` 作为唯一执行与回归平台；默认内核运行在 M-mode，另有独立的 OpenSBI S-mode 路径用于验证 supervisor、Sv39 与调度集成。

## 当前状态

- **M-mode 基线：** 启动、Trap/context switch、系统调用、定时器抢占、同步异常恢复、EDF 周期预约原型。
- **内存子系统：** FDT RAM/reserved-memory 解析、物理页分配器、Heap、Slab、Sv39 页表管理、Boot VM、PA/VA 访问契约。
- **S-mode 路径：** OpenSBI handoff、Trap ABI、单 hart 任务调度、SBI TIME/STIP、固件内存保留验证、Sv39 激活、高半区执行与 direct map 已完成 QEMU/OpenSBI 验收。
- **Identity-map retirement：** 实现和 Host 测试已完成；GNU RISC-V GCC/QEMU runtime 验收仍待执行。
- **统一 S-mode EDF：** 共享 EDF policy、S-mode 任务周期生命周期和 event-driven SBI TIME 已集成；完整 QEMU/OpenSBI 验收仍在进行。
- **硬件移植：** 当前不在开发范围内。除非用户明确确认实体板状态正常并要求恢复硬件工作，否则不开展实体板 bring-up 或移植。

## 构建与验证

```sh
make clean
make test
make test-memory-host
make test-hal-host
make test-vm-layout-host
make test-rt-scheduler-host
make test-s-trap-abi-host
make test-s-trap-dispatch-host
make test-s-task-scheduler-host
make test-s-task-single-host
make test-s-task-cooperative-host
make test-s-scheduler-stress-host
make test-s-task-edf-host
make test-s-task-edf-deadline-host
make test-s-task-edf-idle-account-host
make test-s-timer-math-host
make test-memory
make test-rt
make test-stress
make test-special
make check-s-mode-image
make run-s-mode
```

详细命令、证据等级和验收条件见 [开发与验证](docs/development.md)。项目状态见 [路线图](docs/project-roadmap.md)，专题文档见 [文档索引](docs/README.md)。
