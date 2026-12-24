# Phase 4.4.3.2：代码审计与最小修复记录

## 审计原则

本轮以 Phase 4.4.3.2 源码包为基线。只修改有明确语义依据、可构造回归测试、且不会改变现有运行时设计的缺陷；不为了套用 KISS/DRY/SOLID 进行大范围拆分或增加抽象层。

## 已确认并修复的问题

### 1. 物理地址零与分配失败哨兵冲突

`memory_page_alloc()` 以物理地址 `0` 表示失败。CanMV-K230 上游设备树将 DDR 描述为从物理地址 `0x0` 开始，因此第 0 页若进入可用位图，分配器可能把该页标记为已分配、清零后返回 `0`，调用者则会将其误判为失败。

修复：仅当物理地址零确实属于已发现的可用 RAM 时，将第 0 页从可用位图中排除。保留现有分配 API 和调用者约定，代价为最多 4 KiB；非零起始地址平台行为不变。

回归：新增零基址 FDT 测试，构造可映射的主机物理内存窗口，并验证第一个成功分配地址为 `0x00100000`，而不是 `0`。

### 2. `/reserved-memory` 的 `no-map` 属性未影响 direct map

此前解析器会把 `/reserved-memory` 的 `reg` 从页分配器中排除，但启动映射构建器仍会映射整个 RAM bank。设备树规范规定，带 `no-map` 的区域不得成为系统常规内存映射的一部分。

修复：解析静态 `no-map` 区域，并从普通 RAM direct-map 区间中按页边界切除；该区域仍按普通 reserved-memory 规则排除分配。`no-map` 与 `reusable` 同时出现时拒绝初始化。

动态 reserved-memory（`size` 属性）尚未实现。此前它可能被静默忽略，导致对应内存进入普通分配范围；现在改为 fail-fast，避免错误启动。

回归：合成 FDT 在 RAM bank 中间设置 `no-map` 区域，验证 RAM 区间被正确切分、页表不映射该区域；另验证动态 `size` reservation 被拒绝。

## 有意保留的设计

- 保留 `memory.c`、`heap.c`、`slab.c`、`sv39.c`、`boot_vm.c` 的职责边界；它们分别负责 FDT/物理页、通用堆、Slab、Sv39 页表和启动映射。没有证据表明进一步拆分能降低复杂度或改善性能。
- 保留当前单 hart 的中断屏蔽临界区设计。当前分配器尚不是 SMP-safe；在真正启用第二个 hart 前，必须先定义锁与 hart 所有权策略，而不是现在预先增加锁抽象。
- 保留 QEMU `virt` 平台后端与通用 HAL 的分离，不将 K230 寄存器或启动假设写入通用内存和页表模块。
- 不改动 EDF 调度算法、Trap ABI、任务切换汇编、SBI ABI 和页表 PTE 格式；本轮没有证据要求这些模块改变。

## 本轮验证证据

- `make test-hal-host`：通过。
- `make test-vm-layout-host`：通过。
- `make test-memory-host`：通过；包括零基址分配、no-map direct-map 排除、动态 reservation fail-fast、Sv39 OOM rollback、Heap/Slab 边界和 5000 次分配释放 churn。
- Host memory suite 使用 AddressSanitizer 与 UndefinedBehaviorSanitizer 重新构建并运行：通过。
- GCC `-fanalyzer`：审计涉及的 C 源文件无诊断。
- Clang `--analyze`：审计涉及的 C 源文件无诊断。
- FDT parser 使用 libFuzzer + ASan + UBSan，在有效 DTB 种子和固定、完整的输入缓冲区约束下运行约 15 秒、3649 次执行，未发现崩溃。
- Clang RV64IMAC/Zicsr、`-Werror` 完整编译并由 LLD 链接；ELF 入口为 `0x80000000`，未解析符号为空。

这些结果提高了对已覆盖路径的信心，但不构成“无任何 UB”的数学证明。GCC RISC-V 工具链和 QEMU 在本次执行环境中不可用，因此没有执行本轮源码的 GNU GCC/QEMU 回归。

## 性能与资源影响

- 零页保护只在启动时清除一个位图位，不增加分配热路径的分支或锁开销；代价是物理页零最多 4 KiB。
- `no-map` 处理只发生在 FDT 初始化和启动页表构建阶段，不进入调度或普通分配热路径。最多 32 个 RAM ranges 与 32 个 no-map carveouts 时，映射区间数组上限为 1056 项，约 16.5 KiB 静态 BSS；实际 CanMV K230 设备树通常远低于该上限。
- 不修改定时器、Trap、上下文切换或 EDF 运行路径。

## 尚未覆盖的风险

- 当前 FDT reader 仍只支持 identity `/reserved-memory/ranges`；非空总线地址转换会被拒绝。
- 动态 reserved-memory、`/chosen` initrd、完整设备树总线地址转换尚未实现。
- 本轮未验证 K230 实机上的 M-mode 固件交接、hart 所有权、串口时钟、PLIC/CLINT、C908 页属性、MAEE/Svpbmt 或 `satp` 切换。
- 当前内核仍是 QEMU `virt` M-mode、单 hart 运行路径；S-mode runtime 未实现。
