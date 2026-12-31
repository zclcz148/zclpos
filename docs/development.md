# 开发与验证

本文档说明项目的构建环境、测试入口和验收方式。调度设计见 [调度与实时策略](scheduling.md)，Trap 和系统调用布局见 [ABI 约定](abi.md)，内存实现见 [内存与虚拟内存](memory-and-vm.md)。

## 1. 工具链

- 语言：GNU C23，使用 `-std=gnu23`。
- RISC-V 交叉编译器：`riscv64-unknown-elf-gcc`。
- ISA/ABI：`rv64imac_zicsr` / `lp64`，代码模型为 `medany`。
- 内核采用 freestanding 构建，不依赖宿主机 C 运行库。
- 默认运行环境：QEMU `virt`、单 hart、M-mode。
- 独立 S-mode 映像：QEMU `virt` + OpenSBI，输出 `kernel-s-mode.elf`。

记录完整验收结果时，同时记录 GCC/binutils、QEMU 和 OpenSBI 版本。Clang RV64 编译可作为额外检查，不能替代 GNU RISC-V GCC/QEMU 运行验证。

## 2. 常用命令

```sh
make clean
make test
```

`make test` 会先运行全部 Host 测试，再运行常规 M-mode QEMU 回归。需要单独运行某一层时，使用：

| 命令 | 用途 |
|---|---|
| `make test-host` | 运行内存、HAL、VM、EDF、S-mode Trap/任务和定时器 Host 测试 |
| `make test-qemu` | 运行 M-mode 基线、内存、实时调度和边界条件 QEMU 回归 |
| `make test-s-mode` | 在 QEMU `virt` + OpenSBI 中运行独立 S-mode 映像 |
| `make test-stress` | 运行高频定时器和任务抢占压力测试 |

## 3. 测试覆盖

Host 测试覆盖 FDT 与固件保留区、物理页分配、OOM 回滚、Heap/Slab、Sv39、Boot VM、PA/VA 契约、HAL/SBI stub、EDF 调度策略、S-mode Trap ABI、任务生命周期、FIFO wait queue、EDF 阻塞/唤醒和定时器边界。

M-mode QEMU 回归覆盖启动、Trap、上下文切换、系统调用、定时器抢占、内存子系统、EDF 周期任务和栈/异常边界。扩展压力测试单独运行，避免把高频压力负载放进每次常规回归。

Host 测试主要验证 C 逻辑和数据结构；真实 CSR、Trap 返回、页表硬件 walk 和 SBI firmware 行为需要通过交叉编译及 QEMU 运行验证。

## 4. S-mode / OpenSBI 验收

```sh
make test-s-mode
```

`make check-s-mode-image` 只检查独立 S-mode ELF 的编译和链接；`make run-s-mode` 在 QEMU `virt` + OpenSBI 中执行该映像；`make test-s-mode` 是对应的统一测试入口。

目前已经验证 OpenSBI handoff、固件 `/reserved-memory`、S-mode 内存初始化、Boot VM、Sv39 SATP 激活、高半区跳转、栈与 Trap CSR 重定位、direct map、SBI console、Trap 和定时器抢占。

接下来需要完成三项运行验收：

- **Identity mapping 清理：** Host GCC/Clang 和 Clang RV64 编译链接检查已通过，仍需 GNU RISC-V GCC/QEMU 运行验证。
- **统一 S-mode EDF：** 共享调度核心、S-mode 任务周期生命周期和事件驱动 SBI TIME 已集成并有 Host 覆盖，仍需完成 GNU RISC-V GCC/QEMU/OpenSBI 工作负载验收。
- **FIFO wait queue：** 阻塞、唤醒和 EDF deadline-miss 清理已有 Host 覆盖，仍需在 QEMU/OpenSBI 下验证任务切换与等待恢复。

## 5. 汇编与 ABI 检查

S-mode Sv39 trampoline `arch/riscv/mode_s/vm_transition.S` 的执行顺序为：关闭 SIE；在 Bare 状态执行本 hart `sfence.vma`；写入 SATP；再次执行 `sfence.vma`；设置高半区 `stvec` / `sscratch`；切换高半区启动栈；跳转到高半区 C entry。

trampoline 不调用 C，也不返回旧地址空间。TrapFrame 和 TaskContext 的大小、字段偏移由 `_Static_assert` 固定，并与汇编布局保持一致。

## 6. 构建与测量

- 一次只改变一个实验变量，日志、ELF、map 和反汇编应来自同一次构建。
- 区分 Host 测试、交叉编译/链接和 QEMU 运行验证。
- 遇到 `Clock skew detected` 或源文件时间戳异常时，先校正时间戳，再执行 `make clean` 完整重建。
- freestanding 构建需要留意编译器生成的 `memcpy`/`memset` 调用，并保持 `memops.c` 与 `-fno-builtin` 的实现约定。
- 内联汇编应准确声明寄存器和内存副作用；SBI ECALL wrapper 应包含 `memory` clobber。
- QEMU tick 不是硬件物理时间。S-mode scheduler C decision duration 不包含 Trap 汇编入口、寄存器恢复和 `sret`，不能当作完整上下文切换延迟。
