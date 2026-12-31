# zclpos

zclpos 是一个使用 GNU C23 编写的 RV64 RISC-V 内核实验项目。默认回归内核运行在 QEMU `virt` 的 M-mode；另有独立的 OpenSBI S-mode 映像，用于验证 supervisor 执行路径、Sv39 和任务调度。

## 当前进展

- **内核基础：** 已具备启动、Trap、上下文切换、系统调用、定时器抢占和基础实时任务调度。
- **内存管理：** 已实现 FDT 内存信息解析、物理页分配、Heap、Slab、Sv39 页表管理和启动映射。
- **S-mode：** 已完成 OpenSBI 交接、Trap ABI、单 hart 任务调度、FIFO wait queue、EDF 周期任务适配、SBI TIME/STIP 定时器、固件保留区处理，以及 Sv39 高半区和 direct map 启动验证。
- **正在收尾：** identity mapping 清理、统一 S-mode EDF 工作负载和 FIFO wait queue 仍需完成 GNU RISC-V GCC/QEMU/OpenSBI 运行验证。之后再评估 M-mode 与 S-mode 运行路径的整合。

## 构建与测试

```sh
make clean
make test
```

其他验证入口：

```sh
make test-host    # 只运行 Host 测试
make test-qemu    # 只运行 M-mode QEMU 回归
make test-s-mode  # 运行独立 S-mode/OpenSBI 映像
make test-stress  # 额外的高频定时器压力测试
```

`make test` 会依次执行完整 Host 测试和常规 M-mode QEMU 回归。工具链、测试覆盖和验收标准见 [开发与验证](docs/development.md)。项目进展见 [路线图](docs/project-roadmap.md)，技术专题见 [文档索引](docs/README.md)。
