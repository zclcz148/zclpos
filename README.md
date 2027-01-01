# zclpos

zclpos 是一个使用 GNU C23 编写的 RV64 RISC-V 内核实验项目。默认回归内核运行在 QEMU `virt` 的 M-mode；另有独立的 OpenSBI S-mode 映像，用于验证 supervisor 执行路径、Sv39 和任务调度。

## 当前进展

- **内核基础：** 已具备启动、Trap、上下文切换、系统调用、定时器抢占和基础实时任务调度。
- **内存管理：** 已实现 FDT 内存信息解析、物理页分配、Heap、Slab、Sv39 页表管理和启动映射。
- **S-mode：** 已完成 OpenSBI 交接、Trap ABI、单 hart EDF 任务调度、FIFO wait queue、SBI TIME/STIP 定时器、固件保留区处理，以及 Sv39 高半区和 direct map 启动验证；wait queue 与 EDF 工作负载已有 QEMU/OpenSBI 运行验收。
- **同步原语：** 已实现基于 wait queue 的计数信号量和非递归互斥锁，Host 测试及 Clang RV64 S-mode 编译链接通过；新增的 QEMU 工作负载仍待运行验收。

## 构建与测试

```sh
make clean
make test                         # M-mode 基线 QEMU 回归
make test-host                    # 完整 Host 测试集
make test-qemu                    # M-mode 扩展 QEMU 回归
make test-s-mode                  # QEMU + OpenSBI S-mode 验证
make test-stress                  # 高频定时器压力测试
```

`make test` 运行常规 M-mode 基线回归；完整 Host、扩展 M-mode QEMU 和 S-mode 验证分别使用聚合目标。工具链、测试覆盖和验收标准见 [开发与验证](docs/development.md)。项目进展见 [路线图](docs/project-roadmap.md)，技术专题见 [文档索引](docs/README.md)。
