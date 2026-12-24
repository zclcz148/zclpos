# Phase 4.4.4.4 — S-mode Memory/VM Integration & Firmware Reservation Validation

## Status

Implementation, Host validation, and user GNU GCC/QEMU runtime acceptance are complete. The S-mode payload now links the physical-memory allocator, Sv39 page-table manager, boot mapping builder, S-mode IRQ abstraction, and freestanding memory primitives. It parses the actual DTB pointer supplied by the OpenSBI handoff, requires a non-empty `/reserved-memory` description, initializes the allocator, builds and validates identity/high-half/direct-map mappings, and computes a SATP value.

The page tables are **not installed**. No `satp` write, `SFENCE.VMA`, high-half jump, direct-map activation, identity-map removal, or change to scheduler execution addresses is part of this phase. The existing M-mode runtime remains the default profile.

## Implementation

### 1. Firmware reservation reporting

`MemoryInfo` now reports:

- whether `/reserved-memory` was present;
- the number of static `/reserved-memory` `reg` ranges parsed;
- the number of those ranges that overlap discovered RAM;
- the number of those ranges marked `no-map`;
- the raw base and size of each static range, exposed for serial audit output.

The FDT parser still adds all static `/reserved-memory` `reg` ranges to the allocator's reserved set. `no-map` ranges are also excluded from ordinary RAM direct-map regions. Dynamic `size` reservations and unsupported non-empty `/reserved-memory/ranges` continue to fail fast.

The S-mode entry rejects initialization if `/reserved-memory` is absent, contains no non-empty static `reg` range, or none of those ranges overlaps discovered RAM. This is a fail-closed bring-up policy for the OpenSBI profile, not a claim that the parser can independently prove every firmware/PMP region has been represented. That must be confirmed against the actual handoff DTB and firmware configuration.

OpenSBI's FDT fixup code documents the use of `/reserved-memory` child nodes to communicate firmware/domain memory regions protected from S-mode. Depending on PMP availability, such nodes are not necessarily marked `no-map`; they are still reserved from allocation. See the OpenSBI source references in the phase review notes.

### 2. S-mode memory initialization

After validating `hart_id == 0`, the DTB pointer, and the Bare-mode handoff, `s_mode_main()` calls:

```c
memory_init((uintptr_t)dtb,
            (uintptr_t)__s_mode_image_start,
            (uintptr_t)__s_mode_image_end);
```

The DTB is read through the current identity mapping before paging is enabled. The complete S-mode image, including its boot/trap/task stacks and static allocator metadata, is excluded from physical allocation using linker symbols. The DTB blob and all parsed reservations are also excluded.

The S-mode profile requires at least one parsed `/reserved-memory` static region before proceeding. It prints RAM bank count, firmware reservation count, reservation/RAM overlap count, `no-map` count, managed pages, and free pages. It also prints every parsed reservation's physical base and size so the output can be compared with the OpenSBI firmware/domain map.

### 3. Sv39 and Boot VM integration

The S-mode linker script exports image, text, rodata, data, and BSS boundaries. Those symbols populate `BootVmKernelLayout`.

The S-mode platform descriptor intentionally contains no MMIO ranges. Early console and timer services remain SBI-backed; this payload does not access QEMU UART, CLINT, PLIC, or VirtIO registers directly.

`boot_vm_build()` creates and validates:

- the low identity alias of the S-mode image;
- the kernel high-half alias;
- the RAM direct map, excluding `no-map` ranges and RAM holes.

Page-table pages are allocated by the physical page allocator and accessed using the Phase 4.4.4.2 PA-to-VA contract. The `BootVmSpace` remains resident in S-mode BSS. `sv39_build_satp()` computes the future SATP value for diagnostics only.

### 4. Freestanding memory primitives

`memcpy()` and `memset()` were moved from `src/main.c` into `src/memops.c` so both the existing M-mode image and the new S-mode profile can link the shared memory/VM implementation without libc. Both builds remain freestanding and compile with `-fno-builtin`.

## Validation

### Host

`make test-memory-host` passes. The synthetic FDT now includes:

- one ordinary firmware-style `/reserved-memory` region without `no-map`;
- one `no-map` carveout;
- a separate FDT reservation-map entry.

The test verifies the firmware-style reserved ranges overlap RAM, their raw base/size is queryable, they are excluded from page allocation while remaining eligible for direct mapping, and that `no-map` remains excluded from direct-map access. A fixture without `/reserved-memory` confirms the parser reports that the node is absent.

### Cross compilation

The complete S-mode image compiles and links with Clang 17 targeting `riscv64-unknown-elf`, including `memory.c`, `sv39.c`, `boot_vm.c`, and `irq.c` built with `ZCLPOS_PRIVILEGE_S=1`.

### User runtime acceptance

The user ran the complete GNU RISC-V GCC/QEMU sequence successfully:

```sh
make clean
make test-memory-host
make test-memory
make test-rt
make check-s-mode-image
make run-s-mode
```

Observed results:

- Host memory suite: FDT firmware reservation, Sv39, Boot VM, Heap, Slab, and PA/VA contract all PASS.
- M-mode `test-memory` and `test-rt`: both report `SELFTEST RESULT: PASS`; EDF scheduling, timer preemption, and memory/VM software checks remain intact.
- S-mode image: GNU RISC-V GCC compile/link PASS.
- OpenSBI v1.8 reports Domain0 firmware regions `0x80000000-0x8003ffff` and `0x80040000-0x8005ffff`; the payload reports matching `/reserved-memory` ranges `base=0x80000000 size=0x40000` and `base=0x80040000 size=0x20000`.
- S-mode memory init reports `reserved-memory=2`, `reserved-in-ram=2`, and `no-map=2`; page tables are built and SATP is prepared only.
- The three-task S-mode stress test reports `PASS`, 96 timer ticks, 0 missed periods, 63 context switches, and 33 dispatches per task.

This verifies the current QEMU/OpenSBI handoff inventory and Phase 4.4.4.4 runtime. It does not establish that another OpenSBI build or CanMV-K230 firmware exposes the same regions.

## Explicit non-goals

- No `satp` CSR write or `SFENCE.VMA`.
- No high-half execution transition or stack rebasing.
- No `memory_direct_map_activate()` call.
- No identity-map removal.
- No S-mode Heap/Slab initialization.
- No external interrupt, SMP, U-mode, K230-specific page-attribute, or board-driver work.

## Next phase

Phase 4.4.4.5 implements and has passed user GNU GCC/QEMU/OpenSBI v1.8 runtime validation of the separate S-mode activation trampoline. See [the activation implementation record](sv39-activation-phase4.4.4.5.md). Identity-map removal remains a later isolated phase; the M-mode regression image remains unchanged.
