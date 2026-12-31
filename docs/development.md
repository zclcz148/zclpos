# 开发与验证

本文档是项目操作手册。调度语义见 [调度与实时策略](scheduling.md)，系统调用和 Trap 二进制布局见 [ABI 约定](abi.md)，内存实现见 [内存与虚拟内存](memory-and-vm.md)。

## 1. 工具链与构建配置

- 语言：GNU C23，`-std=gnu23`。
- RISC-V 交叉编译器：`riscv64-unknown-elf-gcc`。
- ISA：`rv64imac_zicsr`；ABI：`lp64`；代码模型：`medany`。
- freestanding/no-libc；关键选项包括 `-ffreestanding -fno-builtin -fno-stack-protector -fno-pie -fno-pic`。
- 默认目标：QEMU `virt`、`-bios none`、M-mode、单 hart。
- 独立 supervisor 目标：QEMU `virt` + OpenSBI、S-mode、单 hart，输出 `kernel-s-mode.elf`。

正式验收应记录 GCC/binutils/QEMU/OpenSBI 版本及实际构建参数。Clang RV64 交叉编译可作额外静态检查，不能代替 GNU RISC-V GCC/QEMU runtime 验收。

## 2. Host 测试

推荐先运行所有 Host 目标：

```sh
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
```

覆盖范围：

- `test-memory-host`：合成 FDT、RAM/reserved-memory、物理页分配、OOM rollback、Sv39、Boot VM、PA/VA、Heap、Slab 和 identity-map page-table mutation。
- `test-hal-host`：IRQ abstraction 与 SBI stub。
- `test-vm-layout-host`：Sv39 canonical address 和固定 VA window。
- `test-rt-scheduler-host`：共享 EDF policy 状态机和算术边界。
- `test-s-*`：S-mode Trap ABI/dispatch、任务生命周期、协作与 EDF 调度、idle accounting、timer deadline 数学。

Host 测试验证 C 逻辑和数据结构；不能模拟硬件页表 walker、CSR、真实 Trap 或 SBI firmware。

## 3. M-mode QEMU 回归

```sh
make clean
make test
make test-memory
make test-rt
make test-stress
make test-special
```

| 目标 | 验证内容 |
|---|---|
| `make test` | 默认 M-mode 启动、Trap、上下文切换、syscall 和综合自检 |
| `make test-memory` | FDT、page allocator、Sv39 软件建表、Boot VM、Heap/Slab |
| `make test-rt` | EDF admission、budget、job completion、idle、replenishment |
| `make test-stress` | 高频 timer preemption 和异步寄存器保存 |
| `make test-special` | 内存边界、任务栈保护和受控同步异常 |

QEMU 输出必须包含对应 `PASS` 汇总行。仅成功编译或进入启动代码不构成测试通过。M-mode 默认路径保持 Bare；`satp=prepared-only (M-mode)` 表示页表已构建并软件验证，不表示 M-mode 正在使用 Sv39。

## 4. 独立 S-mode / OpenSBI 验收

```sh
make check-s-mode-image
make run-s-mode
```

- `check-s-mode-image`：只证明 S-mode ELF 编译、汇编和链接成功。
- `run-s-mode`：在 QEMU `virt` + OpenSBI 下执行独立 S-mode payload。

现有已验收能力包括：

1. OpenSBI handoff、hart/DTB 参数和 firmware `/reserved-memory` 校验；
2. S-mode 内存初始化、页分配、Boot VM 建表和映射预检；
3. SATP Sv39 安装、local `SFENCE.VMA`、高半区跳转；
4. 高半区栈、`stvec`、`sscratch` 重定位和 direct-map policy 激活；
5. post-paging 页表/PA-VA 验证、SBI console、Trap 和 timer preemption stress。

当前仍需完成的 runtime gate：

- identity-map retirement：Host 与 Clang RV64 compile/link 已通过，GNU RISC-V GCC/QEMU runtime 待验收。预期输出包括 `identity-map retirement PASS low-aliases=0` 和 post-retirement SBI/Trap 检查。
- unified S-mode EDF workload：共享 policy、task lifecycle 和 event-driven SBI TIME 已集成并有 Host 覆盖；完整 GNU RISC-V GCC/QEMU/OpenSBI workload acceptance 待执行。

不能把上述待验收项写成已经 runtime PASS。若在 SATP transition、identity retirement 或 EDF workload 处异常，保留完整串口输出、ELF、map 和反汇编。

## 5. 汇编与 ABI 检查

S-mode Sv39 trampoline `s_mode_vm.S` 的顺序必须保持为：

1. 清除 SIE；
2. 在 Bare 状态执行本 hart `sfence.vma`，清除可能遗留的本地翻译；
3. 写入准备好的 SATP；
4. 再执行本 hart `sfence.vma`，使后续页表 walk 与 PTE 写入有序；
5. 设置高半区 `stvec` / `sscratch`；
6. 切换高半区 boot stack；
7. 跳转到高半区 C entry。

该 trampoline 不得调用 C，也不得返回到旧地址空间。TrapFrame/TaskContext 大小和字段偏移必须由 `_Static_assert` 固定，并与汇编布局一致。

## 6. 构建与测量纪律

- 一次只改变一个实验变量；日志、ELF、map、反汇编必须来自同一次构建。
- 区分 Host test、交叉编译/链接、QEMU runtime 三种证据等级。
- 若出现 `Clock skew detected` 或源文件时间戳在未来，先校正工作树时间戳，再 `make clean` 完整重建。
- 检查编译器是否隐式生成 `memcpy`/`memset`；freestanding 构建保持 `memops.c` 与 `-fno-builtin` 契约。
- 内联汇编必须准确声明寄存器和内存副作用；SBI ECALL wrapper 需声明 `memory` clobber。
- QEMU tick 不是物理时间基准；S-mode scheduler C decision duration 不包含 Trap prologue/epilogue 与 `sret`，不能称为完整上下文切换延迟。
- 当前项目不包含实体硬件验证或移植步骤。
