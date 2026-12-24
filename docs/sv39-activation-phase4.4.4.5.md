# Phase 4.4.4.5 — S-mode Sv39 Activation Trampoline

## Status

**PASS — implementation, static checks, and user GNU RISC-V GCC/QEMU/OpenSBI v1.8 runtime acceptance complete.** The independent OpenSBI S-mode payload executes the assembly activation trampoline, verifies high-half execution, activates the direct-map policy, and completes post-activation memory/page-table, SBI, trap, and scheduler stress checks. The default M-mode runtime and its linker script are unchanged.

This phase is restricted to QEMU `virt` + OpenSBI, S-mode, hart 0, ASID 0, one address space. It does not claim CanMV-K230 V3.0 compatibility.

## Scope and invariants

The payload remains linked at its low physical/virtual address (`0x80200000` in the current QEMU profile). `boot_vm_build()` prepares three aliases for the complete S-mode image: identity, high-half kernel, and RAM direct map. The first transition deliberately retains the identity alias.

The following invariants are enforced:

- SIE is clear before preflight and remains clear through the SATP write, local fence, high-half jump, and runtime initialization.
- The current low PC, transition trampoline, boot stack, high-half target, trap entry, and trap stack have identity/high aliases with the required permissions before SATP is written.
- SATP uses Sv39 MODE, ASID 0, and the physical root-page PPN. The current SATP must still be Bare before transition.
- The trampoline does not call C and does not return. It first executes a local `sfence.vma` while translation is Bare to discard stale firmware translations, writes SATP, executes a second local `sfence.vma` to order the prepared PTEs with subsequent walks, installs high-half `stvec` and `sscratch`, changes SP to the high-half boot stack, and jumps to the high-half C entry.
- The high-half entry verifies the active SATP, executing PC, stack pointer, `stvec`, and `sscratch` before changing the software PA-to-VA policy.
- `memory_direct_map_activate()` is called only after hardware translation is active and high-half execution is confirmed.
- Identity mappings remain installed. There is no SMP, U-mode, external interrupt, identity-map removal, or M-mode paging activation in this phase.

The RISC-V privileged architecture defines `satp` translation for effective S-mode/U-mode execution. A `satp` write does not itself order page-table writes or guarantee translation-cache invalidation. The trampoline performs a local `SFENCE.VMA` before the switch to clear stale local translations and another after installing the prepared root to order the page-table writes with subsequent walks. See the official [Supervisor ISA specification](https://docs.riscv.org/reference/isa/priv/supervisor.html).

## Implementation

### 1. Preflight in `s_mode_main()`

After Phase 4.4.4.4 memory initialization and `boot_vm_build()`:

- `sv39_build_satp()` prepares the ASID-0 SATP value.
- The code verifies the current SATP MODE is Bare and SIE is clear.
- The SATP MODE/root PPN/ASID fields are checked against the live `BootVmSpace`.
- Identity and high-half mappings are checked for the high-half entry, `s_trap_entry`, boot-stack top, and trap-stack top, including RX/RW permissions.
- The root page is checked as allocator-owned RAM, is identity-accessible before activation, and has a writable direct-map translation in the prepared page tables.
- `boot_vm_validate()` has already checked all image pages, all direct-map RAM regions, RAM holes, and the no-map exclusions.

The linker-symbol adapter is deliberately alias-aware. Before activation, linker symbols resolve to low physical/identity addresses. Once executing from the high alias, PC-relative relocations resolve those same symbols to high virtual addresses; the high-half validator converts them back to physical addresses before passing a `BootVmKernelLayout` to the generic Boot VM validator.

### 2. Assembly trampoline

New file: `s_mode_vm.S`.

The C caller passes:

| Register | Value |
|---|---|
| `a0` | Prepared SATP value |
| `a1` | High-half `s_mode_sv39_high_entry` |
| `a2` | High-half boot-stack top |
| `a3` | High-half `s_trap_entry` |
| `a4` | High-half trap-stack top for `sscratch` |

The routine performs only the transition-critical operations:

```asm
csrci   sstatus, 2
sfence.vma zero, zero
csrw    satp, a0
sfence.vma zero, zero
csrw    stvec, a3
csrw    sscratch, a4
mv      sp, a2
jr      a1
```

The trampoline and its current low instruction address remain covered by the identity map across the SATP write and both fences. The target is the high alias of the same linked image, so no high-VMA linker-script conversion is introduced.

### 3. High-half validation and direct-map activation

`s_mode_sv39_high_entry()` executes only after the high-half jump. It verifies:

- SATP exactly matches the prepared value and MODE is Sv39;
- the current PC is within the high-half image;
- SP lies within the high-half boot stack;
- `stvec` points to the high-half trap entry;
- `sscratch` points to the high-half trap-stack top.

It then activates the software direct-map policy and verifies that the root page now converts to its expected direct-map VA. `sv39_validate()` and `boot_vm_validate()` run again while page-table dereferences use the active direct map. A fresh page allocation is converted to a direct-map pointer, written/read, and freed.

Only after these checks does the high-half path initialize the S-mode trap stack, TCBs, task stacks, SBI TIME timer, and round-robin scheduler. This ordering ensures the runtime does not retain low identity pointers in task frames or Trap CSRs.

## Build integration

The S-mode profile links `s_mode_vm.S` as `build-s-mode/s_mode_vm.o`. The generic memory/Sv39/Boot VM objects remain shared with the M-mode profile. The M-mode link does not include `s_mode_vm.S` and does not write SATP.

Commands:

```sh
make clean
make test-memory-host
make test-memory
make test-rt
make check-s-mode-image
make run-s-mode
```

## Validation evidence

### Implementation-environment checks

- Clang 17 RV64 freestanding S-mode compile/link: PASS.
- Static disassembly confirms the trampoline is straight-line assembly with the intended SATP/fence/CSR/SP/jump order and no C call or return.
- ELF symbol/link check confirms the trampoline and high-half entry are inside the S-mode image; no unresolved symbols remain.
- Source review confirms the default M-mode link path is unchanged.

### User GNU RISC-V GCC/QEMU/OpenSBI v1.8 acceptance

The user ran the following sequence successfully:

```text
zclpos: Sv39 page tables PASS ... preflight=PASS
zclpos: activating Sv39; identity mapping retained
zclpos: Sv39 active PASS mode=Sv39 high-half=PASS direct-map=PASS page-table-walk=PASS
zclpos: post-paging SBI console=PASS trap-vector=PASS trap-stack=PASS
zclpos: starting 3-task Sv39 preemption stress test
zclpos S-mode stress: PASS task-exit=PASS progress=PASS fairness=PASS runtime-accounting=PASS
```

Observed acceptance details:

- `make test-memory-host`: all FDT reservation, Sv39, OOM rollback, Boot VM, Slab, Heap, PA/VA, and memory tests PASS.
- `make test-memory` and `make test-rt`: both QEMU M-mode regressions report `SELFTEST RESULT: PASS`; memory/VM software checks and EDF timer-preemption paths remain intact.
- `make check-s-mode-image`: GNU RISC-V GCC compile/link PASS.
- OpenSBI Domain0 firmware regions `0x80000000-0x8003ffff` and `0x80040000-0x8005ffff` exactly match the S-mode FDT reservation records `base=0x80000000 size=0x40000` and `base=0x80040000 size=0x20000`. The payload reports `reserved-memory=2`, `reserved-in-ram=2`, and `no-map=2`.
- Sv39 activation, high-half continuation, direct-map and page-table-walk checks PASS; post-paging SBI console, trap vector, and trap stack checks PASS.
- Three-task S-mode stress: 60 timer ticks, 0 missed periods, 63 context switches (60 timer switches), 21 dispatches per task; progress, fairness, task exit, and runtime accounting PASS.

This closes the Phase 4.4.4.5 QEMU/OpenSBI acceptance gate. It does not establish CanMV-K230 compatibility or replace the default M-mode regression profile.

## Explicit non-goals

- No identity-map removal or high-VMA linker conversion.
- No M-mode SATP activation or changes to the default M-mode runtime.
- No task address spaces, U-mode, page-fault recovery, or memory isolation.
- No SMP, remote TLB shootdown, or shared-page-table mutation protocol.
- No external interrupts, PLIC/AIA, device MMIO mapping, or board-specific page attributes.
- No K230 activation until the actual firmware handoff, RAM reservations, hart ownership, C908 page-attribute mode, and cache/PMP behavior have been verified.

## Next step

Phase 4.4.4.5 is closed for the QEMU `virt` + OpenSBI v1.8 profile. The next VM increment should isolate identity-map retirement and prove that trap entry/return, SBI calls, page-table access, direct-map pointers, and scheduler execution remain correct without the low alias. Keep that work separate from K230 bring-up: the board still requires firmware/DTB/PMP/hart-ownership discovery and C908 page-attribute validation before any activation attempt.
