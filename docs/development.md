# 开发与验证

本文档是构建和测试的操作手册。子系统算法与 ABI 细节分别见 [内存与虚拟内存](memory-and-vm.md)、[ABI 约定](abi.md) 和各阶段记录；本文件不重复维护这些设计说明。

## 工具链与构建配置

- 语言：GNU C23，`-std=gnu23`。
- 交叉工具链：`riscv64-unknown-elf-gcc`，目标 ISA `rv64imac_zicsr`，ABI `lp64`，代码模型 `medany`。
- 裸机编译：`-ffreestanding -fno-builtin -fno-stack-protector -fno-pie -fno-pic`；链接不使用 libc、标准启动文件或 hosted runtime。
- 默认运行配置：QEMU `virt`、`-bios none`、M-mode、单 hart。
- 独立 S-mode 配置：QEMU `virt`、OpenSBI 默认固件、S-mode、单 hart；输出 ELF `kernel-s-mode.elf`。

每次正式验收记录实际 GCC/binutils/QEMU 版本。Clang 交叉编译可用于额外静态验证，但不能替代项目要求的 GNU RISC-V GCC 验收。

## Host 测试

```sh
make test-memory-host
make test-hal-host
make test-vm-layout-host
make test-s-trap-abi-host
make test-s-trap-dispatch-host
make test-s-task-scheduler-host
make test-s-task-single-host
make test-s-task-cooperative-host
make test-s-scheduler-stress-host
make test-s-timer-math-host
```

`make test-memory-host` 是组合内存套件，覆盖合成 FDT、物理页分配、Sv39 页表与 OOM rollback、Boot VM 映射、PA/VA contract、Heap 和 Slab。其余目标分别检查 HAL、地址布局、S-mode trap ABI/分发、任务调度状态机、压力计数和定时器 deadline 算术。

## M-mode QEMU 回归

```sh
make clean
make test
make test-memory
make test-rt
make test-stress
make test-special
```

- `make test`：默认 M-mode 启动和综合自检。
- `make test-memory`：FDT、page allocator、Sv39/Boot VM 软件建表、Heap/Slab 与既有内核自检。
- `make test-rt`：EDF 周期预约、预算、任务完成、idle 和 replenishment 路径。
- `make test-stress`：高频定时器抢占与异步寄存器保存压力测试。
- `make test-special`：内存边界、任务栈保护和受控同步异常专项测试。

QEMU 输出必须包含相应的 `PASS` 汇总行；仅成功编译或启动不构成测试通过。QEMU 功能测试不是周期精确硬件基准，不能将模拟器 tick 解释为真实 SoC 的 WCET。

## 独立 S-mode / Sv39 验收

```sh
make check-s-mode-image
make run-s-mode
```

`check-s-mode-image` 只证明 S-mode payload 编译链接成功。`run-s-mode` 才会在 OpenSBI 下运行独立 S-mode payload。当前 Phase 4.4.4.5 需要同时观察：

1. OpenSBI Domain/PMP 固件区与内核打印的 `firmware-reserved base/size` 匹配；
2. `Sv39 page tables PASS` 和 `preflight=PASS`；
3. `Sv39 active PASS`，证明 SATP MODE/root、high-half PC、栈和 trap CSR 检查通过；
4. direct-map 读写、激活后的页表软件遍历和 Boot VM 校验通过；
5. SBI console、STIP、Trap 返回和三任务抢占压力测试通过；
6. M-mode 的 `test-memory`、`test-rt` 和其他回归仍然通过。

如果输出在 `activating Sv39` 后停止或触发异常，保留完整 OpenSBI 串口日志、ELF、map 和反汇编。不要为了让测试继续而删除 preflight、放宽固件保留区检查或移除 identity mapping。

## 反汇编与构建卫生

检查 S-mode 转换例程时，确认 `s_mode_sv39_activate` 的顺序为：关闭 SIE、在 Bare 下清理本 hart 旧翻译、写 SATP、再次执行本 hart `sfence.vma`、设置高半区 `stvec`/`sscratch`、切换高半区栈、跳转高半区入口。该例程不得调用 C 函数，也不得返回到旧地址空间。

若 Make 报告源文件时间戳位于未来或 `Clock skew detected`，先校正工作树文件时间戳，再执行 `make clean` 和完整重建；不要把时间戳警告误判为源码错误，也不要忽略可能导致增量构建不完整的提示。

## 测量纪律

1. 记录工具链、QEMU、ISA、ABI 和链接参数；所有日志、ELF、map、反汇编必须来自同一次构建。
2. 一次只改变一个实验变量，保留稳定的观测锚点。
3. 区分 Host 单元测试、交叉编译/链接、QEMU runtime 和真实硬件验证。
4. QEMU 用于功能与控制流验证，不是硬件时序基线。
5. S-mode 调度器的 C 层 decision 时间不包含汇编 Trap prologue/epilogue 与 `sret`，不能称为完整上下文切换延迟。

## GNU C23 裸机约束

- TrapFrame、TaskContext 的大小和字段偏移必须由 `_Static_assert` 固定，并与汇编保持一致。
- 编译器可能隐式生成 `memcpy`/`memset`；检查未定义符号，保持 freestanding primitives 与 `-fno-builtin` 配套。
- 内联汇编必须准确声明寄存器输入/输出和内存副作用；SBI ECALL 封装需有 `memory` clobber。
- `start.S`、`trap.S`、`switch.S`、`s_mode_start.S`、`strap.S` 和 `s_mode_vm.S` 保留为独立汇编边界，不为追求“纯 C”而把关键启动/Trap/切换路径改写成脆弱的内联汇编。
