# Memory management and virtual memory

本文档按子系统描述从 FDT 发现、物理页分配、内核动态分配到 Sv39 页表和启动映射的实现。这里记录长期有效的接口契约和限制，不再按开发阶段拆分。

## Physical memory discovery and page allocation

### 目标

在 QEMU `virt` / RV64 M-mode / 单 hart 环境下，不再把可用 RAM 大小写死在内核中。内核从启动参数 `a1` 取得 FDT（Flattened Device Tree）地址，解析 `/memory` 节点和保留区域，建立 4 KiB 物理页帧分配器。

### 启动接口

RISC-V 启动约定中，`a0` 是启动 hart ID，`a1` 是 FDT 指针。`start.S` 在清零 `.bss` 前将 `a1` 保存到 `s0`，设置启动栈后调用 `kernel_main(fdt_blob)`。链接脚本导出 `__kernel_start` / `__kernel_end`，分配器据此排除整个内核镜像。

### FDT 解析范围

- 校验 FDT magic、总长度、版本及结构/字符串/保留表边界。
- 从根节点继承并解析 `#address-cells`、`#size-cells`。
- 收集 `device_type = "memory"` 节点的 `reg` RAM ranges。
- 收集 FDT memory reservation map。
- 收集 `/reserved-memory` 子节点的 `reg`，并将所有静态保留区排除在页分配之外。
- 对带 `no-map` 的静态保留区，同时从普通 RAM direct-map 区间中切除；`no-map` 与 `reusable` 同时出现时拒绝初始化。
- 当前 `/reserved-memory` 只接受空 `ranges`（identity mapping），不支持非空总线地址转换；遇到非空 `ranges` 会拒绝启动，避免把错误地址当作物理地址。
- 动态保留区（`size` 属性）当前不分配，遇到时 fail-fast；`/chosen` 中的 initrd 区间也尚未解析，因此此版本不应搭配 `-initrd` 使用。
- 额外排除内核镜像和 FDT blob 本身。

### 分配器

- 页大小：4 KiB。
- 两张位图分别跟踪可用页和已分配页，能检测重复释放、非 RAM 地址和未对齐释放。
- 分配采用 next-fit 扫描；`memory_page_alloc()` / `memory_page_alloc_contiguous()` 始终返回物理地址（PA），物理地址零保留为失败哨兵，因此当 RAM 覆盖 PA 0 时，第 0 页会被明确排除。
- 页面清零通过 `memory_phys_to_virt()` 访问，不再在分配器中把 PA 直接当作 C 指针。
- `memory_phys_to_virt(PA, length)` 只接受完全落在单个普通 RAM region 内的范围；RAM bank 间空洞和 `/reserved-memory` `no-map` 区域均拒绝转换。
- 在 direct map 激活前，该转换返回当前启动环境中的 identity pointer；在页表已安装且 direct map 确实可访问后，架构切换代码才可调用 `memory_direct_map_activate()`。激活后转换公式为 `VM_LAYOUT_DIRECT_MAP_BASE + (PA - physical_base)`。
- 激活前会检查整个物理跨度是否能容纳于 1 GiB direct-map window。此状态切换只更新访问转换策略，不创建页表、不写 `satp`、不执行 `SFENCE.VMA`。
- 当前实现最多管理连续物理地址跨度 4 GiB（1M 页）；RAM bank 之间的空洞保持不可分配。超过上限会拒绝初始化，不会静默截断。
- 分配器元数据位图静态放在 `.bss`，已包含在 `__kernel_end` 之前，因此不会把自身占用的页交给调用者。

### 启动自检

启动时运行两个原有内存边界测试和新页分配器自检：分配两个不同的对齐页、验证清零、写读数据、释放、拒绝重复释放和未对齐释放，并验证 free-page 计数恢复。

### 限制

这不是虚拟内存管理器，不提供页表、用户/内核隔离、DMA 约束、NUMA 或 SMP 锁。FDT 解析只覆盖当前所需的 memory 与 reservation 子集。启用多个 hart 前，必须为分配器加入锁或每 hart 分配策略。真实板卡还需验证其固件传入 FDT 的生命周期和地址映射。

`MemoryInfo` 另外报告 `/reserved-memory` 是否存在、其中静态 `reg` 区间数量、与 RAM 重叠的区间数量以及 `no-map` 区间数量；`memory_get_firmware_reservation()` 可读取每个原始区间的物理起点和长度，用于固件审计日志。独立 S-mode/OpenSBI payload 要求该节点至少包含一个静态 `reg` 区间；这是当前 OpenSBI 启动配置的 fail-closed 门槛。OpenSBI 可能把 PMP 保护区标为普通 reserved（`no-map` 不一定存在），这些页面仍会从分配器排除；只有 `no-map` 才会从普通 direct-map 范围剔除。节点存在并不单独证明所有 firmware/PMP 区域都已完整列出，仍需检查真实 handoff DTB。

### 本地测试命令

- `make test-memory-host`：使用合成 FDT 在主机上验证 FDT 解析、RAM/reserved ranges、分配/释放和双重释放拒绝；不需要 QEMU。
- `make test-memory`：独立交叉构建并在 QEMU `virt` 上执行启动自检，然后继续原有 A/B 与 EDF 演示。

QEMU 串口验收至少应看到 `MEMORY fdt=PASS`、`MEMORY page-allocator=PASS` 和后续的 `SELFTEST RESULT: PASS`。`MEMORY fdt-or-ram-discovery=FAIL` 表示启动参数或 FDT 布局不符合当前解析器支持范围，必须停止启动，不能退回固定 RAM 地址猜测。



## Kernel heap

### Scope

This subsystem adds a general-purpose kernel heap on top of the physical
page-frame allocator. It remains single-hart and does not add user address
spaces or SMP synchronization. Heap extents retain their physical base for
release, while all extent metadata is accessed through `memory_phys_to_virt()`.
Returned allocation pointers are kernel virtual addresses; they happen to be
identity addresses before direct-map activation.

### API

- `heap_init()` — initialize once after `memory_init()`.
- `kmalloc(size)` — allocate `size` bytes; zero-size requests return `NULL`.
- `kcalloc(count, size)` — allocate and zero the product; multiplication
overflow and zero dimensions return `NULL`.
- `kfree(pointer)` — release a valid allocation; `NULL` is a no-op.
- `kfree_checked(pointer)` — checked form used by tests; rejects foreign,
interior, unaligned, and already-freed pointers.
- `heap_get_info()` — reports extents, page use, current allocation accounting,
free block bytes, peak bytes, and failed allocations.
- `heap_validate()` — read-only consistency check for extents, block boundaries,
previous-size tags, allocation accounting, coalescing, and free-list membership.
- `heap_selftest()` — boot-time validation of alignment, data integrity, zeroing,
invalid frees, fragmentation/coalescing, multi-page extents, and overflow
rejection.

Returned pointers are 16-byte aligned. Allocations are backed by contiguous
physical page runs. The page allocator searches the usable bitmap for a complete
run before marking any page allocated, so an unsuccessful request does not
partially consume pages. Every newly allocated page is zeroed.

### Allocator design

The implementation uses a first-fit free list with in-band block headers and
boundary metadata. Free blocks are split when the remainder can hold a header
and minimum payload. On release, adjacent free blocks are coalesced in both
directions. A heap extent is returned to the physical allocator when it becomes
completely free, except for one retained root extent to avoid repeated boot-time
churn.

`free_bytes` accounts only newly released blocks. Coalescing neighbors are
already included in the free-byte total and must not be counted twice. The
`heap_validate()` diagnostic recomputes accounting from physical blocks and
checks it against allocator metadata.

Heap metadata updates temporarily clear `mstatus.MIE` and restore the previous
interrupt-enable state before returning. This is sufficient for the current
single-hart M-mode kernel; it is not an SMP lock and must be replaced or
augmented before multicore use. Allocation is not async-signal-safe and should
not be called from an interrupt handler.

### Tests

`make test-memory-host` (also `make test-heap-host`) runs the synthetic FDT and
physical allocator suite plus dedicated heap checks:

- 5,000 deterministic pseudo-random allocate/free operations across 128 slots,
with payload-pattern verification and periodic `heap_validate()` checks.
- 512 mixed-size allocations, full data verification, odd/even release order,
and invariant checks before and during coalescing.
- 16-byte alignment, `kcalloc` zeroing, zero/overflow requests, and rejection of
foreign, unaligned, interior, and double-free pointers.
- Large multi-page allocation, data checks at both ends, and extent/page return
on release.
- Out-of-memory failure against the synthetic RAM arena, verifying that extent
counts, page counts, free bytes, and allocated-byte accounting are unchanged.

`heap_selftest()` runs a smaller deterministic subset during every QEMU kernel
boot, before task scheduling starts. It verifies metadata invariants after the
major allocation/free phases. `make test-memory` and `make test-rt` therefore
exercise these checks on the target kernel when run on the project's
RISC-V GNU GCC/QEMU toolchain.

The host test suite is executable with native GNU C23 and was also exercised
under AddressSanitizer and UndefinedBehaviorSanitizer. RV64 object compilation
was checked with Clang in this environment. QEMU execution with the project's
RISC-V GNU GCC toolchain remains a required local acceptance step.



## Slab allocator

### Scope

This subsystem adds a small-object allocation layer in front of the kernel heap. The public `kmalloc` / `kcalloc` / `kfree` interface is unchanged.
The allocator remains M-mode and single-hart. It does not provide SMP
synchronization, per-CPU caches, user address spaces, or user isolation.

### Size classes and backing

The seven size classes are 16, 32, 64, 128, 256, 512, and 1024 bytes. Requests
up to 1024 bytes are rounded up to the first fitting class. Each slab occupies
one 4 KiB physical page obtained directly from `memory_page_alloc()`; the slab
allocator never calls `kmalloc`, avoiding allocator recursion. The physical
page address is retained in the slab header for release, and the header/object
slots are accessed through `memory_phys_to_virt()`. The page header contains
the class, capacity, allocation count, bitmap, and free-object head.
Object slots begin at a 16-byte-aligned offset. The largest class is one page;
requests above 1024 bytes continue through the existing boundary-tag heap.

An empty slab page is immediately returned through `memory_page_free()`. If a
slab-page allocation fails, `kmalloc` falls back to the general heap allocator.
`kfree_checked` first checks whether the pointer's page is currently registered
as a slab; if so, it validates the exact slot boundary and allocation bitmap.
Otherwise it follows the existing heap validation path. This rejects interior
pointers and double frees without trusting an arbitrary in-band free-list node.

### Accounting and invariants

`SlabInfo` reports live slab pages, total capacity, live objects, and slab-page
allocation failures. These counters are separate from `HeapInfo`: the latter
continues to describe only boundary-tag heap extents and blocks. `heap_validate`
validates both allocator layers. `slab_validate` checks page alignment, magic,
class/capacity, bitmap population, free-list slot boundaries, free-list
uniqueness/cycle bounds, and `free + allocated == capacity`.

The metadata critical section temporarily clears `mstatus.MIE` and restores
its prior state. This is only a single-hart interrupt exclusion mechanism, not
an SMP lock. Allocation/free operations must not be called from interrupt
handlers.

### Tests

`heap_selftest()` invokes `slab_selftest()` during boot. It exercises every size
class, 16-byte alignment, object writes, foreign-pointer rejection, interior
pointer rejection, release, and invariants. The existing heap regression suite
continues to cover mixed-size churn, `kcalloc`, invalid and duplicate frees,
large allocations, and OOM rollback. Host output includes `HOST SLAB TEST` and
checks that all test slab pages have been reclaimed before exit.

Run `make test-memory-host` for native Host validation. On the target toolchain,
run `make test-memory`, `make test-rt`, and `make test-stress` to cover boot-time
Slab validation and regressions in memory, EDF scheduling, and timer preemption.



## Sv39 page-table manager

### Scope and execution-mode boundary

This subsystem introduces a reusable Sv39 page-table manager while preserving
zclpos's default RV64 M-mode execution path. The default kernel, timer
interrupts, trap entry, task contexts, EDF scheduler, Heap, and Slab continue to
run with the existing identity-mapped physical addresses. A separate S-mode
payload consumes the same generic page-table manager and has its own activation
trampoline, documented below.

RISC-V `satp` translation is applied to S-mode and U-mode accesses; it does not
translate M-mode accesses. Therefore, writing `satp` from the current M-mode
kernel would not enable paging for the kernel. The generic page-table manager builds and validates an Sv39 root and produces
the corresponding SATP value; it does not itself install SATP or perform a
privilege transition. The separate S-mode architecture path installs the
prepared root only after mapping preflight and keeps the default M-mode path
unchanged. The S-mode activation contract and runtime gate are described in
[S-mode Sv39 activation](#live-s-mode-sv39-activation).

### Page-table representation

Sv39 uses three levels with 512 64-bit entries per table. The implementation
supports all standard leaf sizes:

| Leaf level | Virtual page size | PTE index |
|---|---:|---|
| 2 | 1 GiB | VPN[2] |
| 1 | 2 MiB | VPN[1] |
| 0 | 4 KiB | VPN[0] |

Virtual addresses must be canonical Sv39 addresses: bits 63:39 must all equal
bit 38. Physical page numbers are encoded in PTE bits 53:10, providing the
Sv39 56-bit physical-address range. Superpage physical bases and virtual bases
must be aligned to their leaf size.

The public mapping flags are `READ`, `WRITE`, `EXEC`, `USER`, and `GLOBAL`.
`WRITE` without `READ`, permission-less mappings, reserved flag bits, misaligned
addresses, and unsupported leaf sizes are rejected. The manager sets `V` and
`A` on each leaf PTE, and sets `D` for writable leaves, avoiding an initial
access/dirty-bit fault for these mappings.

### Ownership and API behavior

Page-table pages are obtained as physical addresses from `memory_page_alloc()`
and returned with `memory_page_free()`. Every page-table dereference converts
its PA through `memory_phys_to_virt()`; PTEs and `Sv39AddressSpace` continue to
store physical addresses. The manager does not depend on `kmalloc`, `kfree`, or
Slab, and it does not own or release the physical pages mapped by leaf PTEs.

`sv39_map()` allocates intermediate tables lazily. If an allocation fails,
intermediate tables created by that mapping attempt are rolled back. Existing
mappings are not overwritten. `sv39_unmap()` removes the leaf containing the
requested address; for a superpage, the entire superpage leaf is removed. Empty
intermediate tables are pruned and returned to the page allocator.

`sv39_translate()` is a software page-table walk and returns the translated
physical address, leaf size, and protection flags. When `sv39_unmap()` is passed
an address inside a leaf, its optional result reports the physical address
corresponding to that exact virtual address, while the entire leaf is removed. `sv39_validate()` checks
PTE encodings, leaf alignment, table topology, and internal accounting.
`sv39_build_satp()` only composes `MODE=8`, ASID, and root PPN fields; it does
not execute a CSR write or a TLB flush.

The address-space object must be zero-initialized before its first
`sv39_address_space_init()` call. It is single-hart code; mutating operations
briefly mask M-mode interrupts but do not provide SMP synchronization. Do not
call the APIs from interrupt handlers or mutate a page table installed in SATP.
TLB invalidation is intentionally deferred until the later S-mode activation
step; the current M-mode self-tests never install these tables.

### Integration constraints

The module is intentionally additive. It does not change `start.S`, `trap.S`,
`switch.S`, `linker.ld`, the page allocator, the Heap/Slab interfaces, or the
scheduler. Boot executes the Sv39 self-test after physical page allocator
initialization and before Heap/Slab initialization. The self-test creates and
destroys a temporary address space and verifies that the page allocator's
free-page count is restored.

The boot diagnostic `satp=prepared-only (M-mode)` is deliberate: page tables
are tested, but the existing M-mode kernel is not running under Sv39.

### Tests

`make test-sv39-host` runs the combined Host memory suite, including:

- canonical low- and high-half virtual addresses;
- 4 KiB, 2 MiB, and 1 GiB leaf mappings and address offsets;
- permission validation, duplicate mappings, and parent/child overlap;
- unmap, empty-table reclamation, SATP value construction, and invariants;
- partial page-table allocation failure with rollback and free-page accounting.

`make test-memory` runs the same deterministic Sv39 self-test at QEMU boot.
The existing `make test-rt` and `make test-stress` targets remain regression
tests for the unchanged EDF, trap, and timer-preemption paths.



## Virtual-address layout and linker boundaries

### Scope

This increment defines the virtual-address reservations and exports page-aligned
ELF section boundaries for a later Sv39 boot mapper. It does not create mappings,
write `satp`, change privilege level, or alter the current M-mode startup path.

### Sv39 layout reservations

Sv39 uses 39-bit virtual addresses sign-extended to 64 bits. The low canonical
half is reserved for U-mode, beginning at `0x0000000000010000`; the exclusive
upper bound is `0x0000004000000000`. The high canonical half reserves three
non-overlapping 1-GiB windows:

| Window | Base | Exclusive limit | Intended use |
|---|---:|---:|---|
| Kernel image | `0xffffffc000000000` | `0xffffffc040000000` | S-mode kernel image and stacks |
| Direct map | `0xffffffd000000000` | `0xffffffd040000000` | RAM physical-map window |
| MMIO | `0xffffffE000000000` | `0xffffffE040000000` | Device register mappings |

These are address-space reservations. The direct-map window is limited to
1 GiB. 当前实现使用以下 offset convention:
`VA = VM_LAYOUT_DIRECT_MAP_BASE + (PA - MemoryInfo.physical_base)`. The mapper
rejects a discovered physical span larger than this window and leaves holes
between RAM banks unmapped. The default M-mode image keeps these tables
prepared-only; the separate S-mode payload installs its independently prepared
root through the S-mode Sv39 activation trampoline.

### Linker symbols

The linker script retains the existing `__kernel_start`, `__kernel_end`,
`__bss_start`, and `__bss_end` symbols. It additionally exports
`__kernel_image_start`, `__kernel_image_end`, and page-aligned start/end symbols
for `.text`, `.rodata`, `.data`, and `.bss`.

Each section boundary is rounded to 4 KiB. This gives the boot mapper clean
permission boundaries: text R-X, rodata R--, and data/BSS RW-. The existing
boot code continues to clear exactly `[__bss_start, __bss_end)`.

### Validation

`make test-vm-layout-host` checks Sv39 canonical-address sign extension,
page alignment, ordered/non-overlapping reservations, and expected 1-GiB
window sizes. The RISC-V link itself checks all exported section boundaries
with linker `ASSERT`s. The boot mapper and RAM-bank enumeration are exercised by the map builder.

### Explicit non-goals

- The generic manager does not write `satp` or execute `SFENCE.VMA`; the separate S-mode activation routine owns that architecture-specific transition.
- No M-mode to S-mode transition in the default M-mode runtime.
- No MMIO cacheability/PBMT policy.
- No changes to trap, context-switch, scheduler, Heap, Slab, or page allocator.



## PA/VA access contract

The physical page allocator API is explicitly PA-based. Callers must not cast a
returned `uintptr_t` to a pointer. They must obtain an access pointer with
`memory_phys_to_virt(PA, length)` and retain the PA separately whenever the
page must later be returned to `memory_page_free()`.

The contract is applied to all current consumers:

- Page allocator zeroing and its self-test use the conversion API.
- Heap extents store `physical_base`; their metadata and returned allocations
  use the converted kernel virtual address.
- Slab headers store `physical_address`; slab metadata and objects use the
  converted virtual page.
- Sv39 page-table walks convert each root/intermediate table PA before
  dereferencing it. PTE PPN fields and public translation results remain PA.
- `memory_init()` now accepts the DTB physical address as `uintptr_t`. DTB
  parsing is an explicit early-boot exception: it requires the boot identity
  mapping because RAM ranges and the ordinary direct map are not known yet.

`memory_direct_map_activate()` is a one-way runtime state transition and must
only be called after the direct-map entries are installed and active. The
default M-mode runtime does not call it. The independent S-mode payload now calls
it only after the S-mode Sv39 activation SATP transition has reached the high-half entry.

Host regression checks both identity conversion before activation and the
non-identity direct-map address formula after activation. It also verifies
that a RAM hole and a `no-map` carveout cannot be translated. Host checks
validate address arithmetic and range policy; they do not emulate hardware
Sv39 translation. The separate QEMU/OpenSBI S-mode runtime is the hardware-page-
walk and high-half execution check for S-mode Sv39 activation.

## Boot mapping construction

### Scope and execution-mode boundary

This increment constructs and software-validates the initial Sv39 mapping set
using the page-table manager from the initial Sv39 implementation. The existing kernel remains in
M-mode. The builder does not write `satp`, execute `SFENCE.VMA`, change
privilege level, or change the runtime address used by the current kernel.

The page tables are retained in a static `BootVmSpace`. The default M-mode
image uses them for software validation only; the independent S-mode payload
uses its separately reviewed activation trampoline.

### Mapping policy

| Mapping | Virtual address | Physical address | Permissions |
|---|---|---|---|
| Kernel identity alias | `VA = PA` | Kernel image | Section-specific |
| Kernel high-half alias | `VM_LAYOUT_KERNEL_BASE + (PA - image_start)` | Kernel image | Section-specific |
| RAM direct map | `VM_LAYOUT_DIRECT_MAP_BASE + (PA - physical_base)` | Discovered RAM banks | Kernel image section-specific; other RAM RW, NX |
| CLINT | `BOOT_VM_CLINT_VA` | `0x02000000..0x02010000` | RW, NX |
| PLIC | `BOOT_VM_PLIC_VA` | `0x0c000000..0x0c600000` | RW, NX |
| UART | `BOOT_VM_UART_VA` | `0x10000000..0x10001000` | RW, NX |
| VirtIO-MMIO | `BOOT_VM_VIRTIO_VA` | `0x10001000..0x10009000` | RW, NX |

The MMIO physical ranges correspond to the QEMU `virt.dts` included with this
project. They are platform constants for the current target, not a general
FDT-driven device mapper. The MMIO window uses stable virtual offsets so a
future S-mode device layer can use virtual pointers without relying on the
physical address layout.

### RAM-bank handling and direct-map bound

The memory subsystem now exposes page-aligned, fully backed RAM ranges through
`memory_get_ram_region_count()` and `memory_get_ram_region()`. Ranges are sorted
and overlapping/adjacent banks are merged. Static `/reserved-memory` entries
remain excluded from allocation; `no-map` entries are additionally subtracted
from these ordinary direct-map ranges. Unsupported dynamic `size` reservations
fail FDT initialization rather than being silently treated as free RAM. The
page-table builder maps the resulting ranges individually; holes between banks
and `no-map` carveouts are not mapped, even though the allocator's
`physical_base..physical_limit` envelope includes them.

The direct-map base denotes `MemoryInfo.physical_base`, not physical address
zero. This keeps a 1-GiB virtual window useful for RAM located above 1 GiB (for
example, QEMU `virt` RAM at `0x80000000`). The builder rejects a physical span
larger than `VM_LAYOUT_DIRECT_MAP_SIZE`; it does not truncate or wrap the
mapping.

The builder uses 2-MiB leaves when both addresses are correctly aligned and a
whole superpage does not overlap the kernel image. It uses 4-KiB leaves around
kernel section boundaries and for smaller ranges. Kernel text is R-X, rodata
is R--, and data/BSS are RW-. The identity, high-half, and direct-map aliases
all use the same permissions, avoiding a writable alias of executable or
read-only kernel pages. Other RAM is RW and non-executable. No U bit is set on
these supervisor mappings.

The current PTE interface does not assign a cacheability attribute to MMIO.
The mapper leaves extension/reserved PTE bits clear; it does not assume Svpbmt
support or invent a generic uncached bit. Device memory attributes remain a
platform/PMA concern.

### Ownership and validation

Page-table pages are allocated directly from the physical page allocator. A
failed build destroys the partially constructed address space and returns its
table pages. `boot_vm_destroy()` destroys a successfully built map but does not
free any physical RAM or MMIO frame referenced by leaf PTEs.

`boot_vm_validate()` checks the Sv39 page-table structure, every kernel-image
page through its identity/high-half/direct-map aliases, both ends of every RAM
bank, that holes between banks remain unmapped, and representative endpoints
of each MMIO range. It also confirms the null page is not mapped. The Host
fixture checks two separated RAM banks and verifies free-page accounting is
restored after destroying the constructed address space.

### Tests

- `make test-boot-vm-host` runs the combined Host memory suite, including
  identity/high-half/direct-map aliases, split-bank hole rejection, MMIO
  endpoints, SATP-value preparation, and page-table reclamation.
- `make test-memory` adds the same mapping build and validation to QEMU boot.
- `make test-rt` and `make test-stress` remain regression tests for the
  scheduler, trap, and timer paths with the new page-table builder linked in.

A successful boot diagnostic reports `MEMORY boot-vm-mappings=PASS` and
`satp=prepared-only (M-mode)`. This is proof of software page-table construction
and page-walk validation only; it is not proof that hardware virtual memory is
active.

### Deferred work

- Parse device `reg` ranges from FDT instead of using the current QEMU `virt`
  constants.
- Define device memory attributes using platform capabilities/PMA and any
  detected, supported extensions.
- The S-mode image identity aliases are retired after the high-half/direct-map transition. The implementation and Host coverage exist; GNU RISC-V GCC/QEMU runtime acceptance remains pending. This does not remove arbitrary low mappings or change M-mode.
- Add per-task address spaces, page-fault policy, and isolation only after the
  single-address-space S-mode activation is stable.
- Add SMP TLB shootdown and page-table synchronization before multi-hart use.


### Platform MMIO ownership update

The original QEMU `virt` MMIO ranges are now supplied through `BootVmPlatform`
by `src/platform/qemu_virt/platform.c`. The generic boot mapping constructor
validates and maps descriptors without embedding UART/CLINT/PLIC/VirtIO physical
addresses. Device discovery is still static for QEMU and is not yet parsed from FDT. No non-QEMU platform descriptor is part of the current scope.


## Correctness decisions and ownership invariants

- Physical address zero is reserved as the page-allocation failure sentinel. If FDT reports RAM beginning at PA 0, page zero is deliberately excluded from the usable allocation bitmap so a successful allocation can never be confused with failure.
- All static `/reserved-memory` ranges are excluded from allocation. `no-map` ranges are additionally excluded from ordinary direct-map RAM mappings; a firmware reservation without `no-map` remains reserved from allocation but may be mapped when the firmware contract permits it.
- Unsupported dynamic `/reserved-memory` `size` reservations and non-empty `/reserved-memory/ranges` fail initialization rather than being guessed.
- Page allocator APIs return PA; callers retain PA for ownership/free and use `memory_phys_to_virt()` for CPU access. Heap and Slab metadata retain physical backing addresses separately from virtual access pointers.
- A page-table builder failure rolls back intermediate page-table pages. Unmapping prunes empty page-table branches. The generic page-table code does not perform architectural TLB fencing.
- The QEMU `virt` MMIO list is supplied by the platform descriptor, not embedded in generic VM code. Device discovery remains static for this platform profile.

## Live S-mode Sv39 activation

The generic `sv39.c` and `boot_vm.c` modules remain privilege-neutral: they
allocate page tables, install PTEs, validate translations, and build a SATP
value, but do not perform the hardware transition. The independent S-mode
architecture layer owns the transition in `s_mode_vm.S`.

Before the transition, the S-mode boot path validates the SATP MODE/ASID/root,
confirms SIE is clear and the current SATP is Bare, and software-checks the
identity/high-half aliases of the transition target, boot stack, trap entry,
and trap stack. It also checks the root page's direct-map translation. The
trampoline then writes SATP, executes local `sfence.vma`, rebases `stvec` and
`sscratch`, switches SP to the high-half boot stack, and jumps to the high-half
C entry. Identity mappings remain installed.

The high-half entry verifies the active SATP and runtime PC/SP/Trap CSR values
before calling `memory_direct_map_activate()`. It then revalidates the page
tables through the active direct map, validates the Boot VM, and performs a
page-allocation plus direct-map read/write probe. Only after these checks does
it initialize the S-mode trap stack, tasks, timer, and scheduler. The first
activation does not remove identity mappings, enable SMP, or alter the default
M-mode image. This transition has passed GNU RISC-V GCC/QEMU/OpenSBI v1.8 runtime acceptance.


## S-mode identity-map retirement

After the high-half entry has activated the direct-map PA-to-VA policy and
revalidated the prepared page tables, `boot_vm_retire_identity()` preflights
and removes each 4 KiB low identity alias of the S-mode image. It checks each
removed physical translation and lets `sv39_unmap()` reclaim empty identity-
only page-table branches. The generic helper edits page tables but does not
issue architectural TLB fences.

The S-mode caller executes local `sfence.vma x0, x0` immediately after the unmap sequence. It then uses `boot_vm_validate_retired()` to prove that image
identity aliases are absent while high-half kernel aliases, RAM direct-map
aliases, MMIO mappings, RAM-hole exclusions, and no-map exclusions remain
correct. A fresh direct-map allocation/read-write/free probe follows. SBI
console output and the existing SBI TIME timer-preemption stress execute only
after retirement, exercising the post-retirement ECALL and Trap paths.

The Host memory suite tests the page-table mutation and table reclamation. It cannot emulate a hardware TLB or prove the architectural fence; GNU RISC-V GCC/QEMU runtime acceptance remains required.
