# Phase 4.4.4.6 — Sv39 Identity Mapping Retirement

## Status

**IMPLEMENTED — Host GCC/Clang tests and Clang RV64 S-mode compile/link pass; GNU RISC-V GCC/QEMU runtime acceptance remains pending.** The current execution environment does not contain `riscv64-unknown-elf-gcc` or `qemu-system-riscv64`, so this phase is not marked runtime-accepted.

Scope is limited to the independent QEMU `virt` + OpenSBI S-mode payload, hart 0, ASID 0. The default M-mode Bare runtime and its linker script are unchanged. No CanMV-K230 compatibility is claimed.

## Design and invariants

Phase 4.4.4.5 intentionally retained low identity aliases while switching to Sv39. This phase removes only the identity aliases created for the S-mode image by `boot_vm_build()`; the image remains linked at its low physical address and continues executing through its high-half alias.

Retirement is permitted only after:

- SATP is active in Sv39 and execution has reached the high-half entry.
- SP, `stvec`, and `sscratch` refer to high-half addresses.
- `memory_direct_map_activate()` has switched PA-to-VA conversion to the RAM direct map.
- `sv39_validate()` and the pre-retirement `boot_vm_validate()` pass using direct-map page-table access.
- A direct-map allocation/write/read/free probe succeeds.

The retirement path preflights every image identity PTE before changing any mapping. It then unmaps each 4 KiB identity page using `sv39_unmap()`, allowing empty identity-only page-table branches to be reclaimed. The caller immediately executes local `SFENCE.VMA x0, x0` before relying on the absence of those translations.

After the fence, the S-mode path checks that SATP is unchanged, PC and SP remain in the high-half kernel window, `stvec` and `sscratch` still point to high-half trap state, and `boot_vm_validate_retired()` confirms:

- every image low identity alias is absent;
- every high-half kernel alias remains mapped with its section permissions;
- RAM direct-map aliases remain valid, including kernel section permissions;
- RAM holes and no-map ranges remain unmapped;
- configured platform MMIO mappings remain valid;
- the page-table topology remains internally valid.

A second page allocation/direct-map read-write/free probe runs after retirement. The subsequent SBI console output exercises an SBI ECALL after retirement. The existing timer-preemption stress then exercises Trap entry/return, `stvec`, `sscratch`, task stacks, scheduler state, and SBI TIME after retirement.

## Code changes

- `include/boot_vm.h`: declares `boot_vm_retire_identity()` and `boot_vm_validate_retired()`.
- `src/boot_vm.c`:
  - validates the complete image identity range before the first unmap;
  - removes each 4 KiB identity mapping and checks the removed translation;
  - updates `identity_pages` to zero;
  - validates the post-retirement high-half/direct-map topology and absence of low aliases.
- `src/arch/riscv/s_mode_boot.c`:
  - invokes retirement only after high-half/direct-map activation and pre-retirement validation;
  - executes a local global `SFENCE.VMA` after unmapping;
  - validates high-half PC/SP and Trap CSRs after the fence;
  - runs post-retirement page allocation and direct-map access checks;
  - emits explicit identity-retirement acceptance markers before starting the timer stress test.
- `tests/host_memory_test.c`: adds Boot VM retirement coverage, verifies zero remaining identity pages, exact leaf-entry reduction, page-table branch reclamation, and preservation of high-half/direct-map mappings.

The generic Boot VM helper does not execute `SFENCE.VMA`; this remains an architecture/runtime responsibility. The S-mode runtime calls it immediately after retirement. Host tests exercise the page-table mutation without requiring hardware translation.

## Validation performed in this environment

- `make test-memory-host` with GCC: PASS, including `identity-retirement=PASS`.
- `make HOST_CC=clang test-memory-host`: PASS, including `identity-retirement=PASS`.
- Clang RV64 freestanding S-mode compile/link:

  ```sh
  make S_MODE_CC=clang \
    S_MODE_ARCH_FLAGS='--target=riscv64-unknown-elf -march=rv64imac_zicsr -mabi=lp64 -mcmodel=medany -mno-relax -fuse-ld=lld' \
    check-s-mode-image
  ```

  Result: PASS.
- ELF inspection confirms an RV64 RISC-V executable with entry `0x80200000`, and the S-mode activation/high-entry/trap symbols are linked inside the image.
- Disassembly confirms the activation trampoline remains the intended straight-line SATP/fence/CSR/SP/jump sequence. The retirement path calls `boot_vm_retire_identity`, then executes `sfence.vma` before post-retirement validation.

## Required user-side acceptance

Run with the project's GNU RISC-V toolchain and QEMU environment:

```sh
make clean
make test-memory-host
make test-memory
make test-rt
make check-s-mode-image
make run-s-mode
```

Expected new S-mode markers:

```text
zclpos: identity-map retirement PASS low-aliases=0 high-half=PASS direct-map=PASS sfence=PASS
zclpos: post-retirement SBI console=PASS trap-vector=PASS trap-stack=PASS
zclpos S-mode stress: PASS ...
```

The S-mode stress should retain the established acceptance criteria: at least 96 timer ticks, zero missed periods, task exit/progress/fairness/runtime-accounting PASS, and timer-driven context switches. The exact measured values may vary by run.

M-mode `test-memory` and `test-rt` must continue to pass unchanged. Any failure in those regressions blocks phase acceptance even if the S-mode payload compiles.

## Explicit non-goals

- No high-VMA linker-script conversion; the image remains linked at the low physical address.
- No M-mode SATP activation or change to the default M-mode runtime.
- No user address spaces, U-mode, page-fault recovery, or memory isolation.
- No SMP, remote TLB shootdown, or concurrent page-table mutation.
- No K230-specific page attributes, MMIO, PMP, firmware, or hart-ownership assumptions.

## Exit criteria

Phase 4.4.4.6 closes only after the required GNU RISC-V GCC/QEMU runtime commands pass and the user confirms the resulting logs. Until then, the implementation is present but runtime acceptance remains pending.
