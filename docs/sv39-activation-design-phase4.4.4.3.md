# Phase 4.4.4.3 — S-mode Sv39 Activation Design

## Status and scope

**Design review complete; superseded by the Phase 4.4.4.5 implementation record.** This document remains the architectural design baseline for the first address-space transition in the independent QEMU/OpenSBI S-mode payload. The implementation status and current acceptance gate are tracked in [Phase 4.4.4.5](sv39-activation-phase4.4.4.5.md).

The target is the current S-mode payload linked at physical/low virtual address `0x80200000`, entered by OpenSBI in S-mode with translation Bare. The existing M-mode kernel at `0x80000000` remains the regression baseline and is not the activation target.

## 1. Source audit findings

The Phase 4.4.4.2 source tree has the following relevant properties:

- `s_mode_linker.ld` exports page-aligned S-mode image, text, rodata, data, and BSS boundaries. The image includes the boot stack, trap stack, and task stacks because they are in BSS.
- `s_mode_start.S` checks hart 0, disables SIE, verifies `satp.MODE == Bare`, installs a private boot stack, clears BSS, and calls `s_mode_main(hart_id, dtb)`.
- The S-mode payload currently links only its startup, trap, scheduler, SBI, and timer code. It does **not** link `memory.c`, `sv39.c`, or `boot_vm.c`; no live page-table activation path exists.
- The generic VM code already supports an identity alias for the kernel image, a high-half kernel alias at `VM_LAYOUT_KERNEL_BASE`, a RAM direct map at `VM_LAYOUT_DIRECT_MAP_BASE`, and platform MMIO windows. It deliberately only prepares page tables.
- `BootVmKernelLayout` describes a physical image and its section boundaries. The S-mode linker exports the corresponding symbols, but an S-mode adapter must populate this structure from those symbols; the M-mode linker's symbols must not be reused.
- `memory_direct_map_activate()` only changes the PA-to-VA software conversion policy. It is not evidence that a hardware mapping is installed.
- The S-mode runtime currently installs `stvec` and `sscratch` using low/identity addresses. These values must be changed to valid high-half aliases after the high-half jump, while identity mappings are still retained.
- The QEMU M-mode platform backend is intentionally unavailable to S-mode (`platform.c` has a compile-time error for `ZCLPOS_PRIVILEGE_S`). The first S-mode paging profile should use SBI console and SBI TIME and should not map or directly access UART/CLINT/PLIC MMIO.

## 2. Architectural decision

### 2.1 Activate paging only in S-mode

The first live Sv39 activation belongs in the independent S-mode payload. The RISC-V privileged architecture defines `satp` translation as active for effective S-mode and U-mode, not M-mode. Writing `satp` while the current privilege is M-mode does not make M-mode instruction/data accesses use Sv39. Therefore, the existing `-bios none` M-mode runtime must remain Bare.

### 2.2 Keep the physical/low link address initially

Do not introduce a high-half VMA linker script in this phase. Keep the S-mode ELF linked at `0x80200000` and use the existing page-table builder to create aliases:

| Mapping | Virtual address | Physical address | Purpose |
|---|---|---|---|
| Temporary identity | `PA` | `PA` | Continue fetching and using the current boot stack immediately after `satp` is written |
| Kernel high alias | `VM_LAYOUT_KERNEL_BASE + (PA - image_start)` | `PA` | Continue execution at a high canonical VA |
| RAM direct map | `VM_LAYOUT_DIRECT_MAP_BASE + (PA - physical_base)` | `PA` | Access allocator-owned pages and page-table pages after activation |
| MMIO | none in initial S-mode profile | none | Initial S-mode console/timer are SBI-mediated |

The first activation keeps the identity alias. Identity removal is a separate later change, after high-half execution, trap handling, SBI calls, and all retained pointers have been proven correct.

### 2.3 Reuse generic VM code, not the M-mode platform backend

The S-mode image should link the generic memory, Sv39, and boot-VM implementation, compiled with `ZCLPOS_PRIVILEGE_S=1`, plus the S-mode IRQ backend. It should provide an S-mode boot descriptor with zero MMIO regions. The first S-mode profile continues to use SBI legacy console output and SBI TIME; it must not call the QEMU M-mode UART/mtime/mtimecmp backend.

## 3. Memory ownership gate: OpenSBI firmware reservation

This is a hard precondition, not an optional cleanup.

The S-mode physical allocator must never allocate OpenSBI firmware text/data, firmware heap, per-hart scratch, firmware stacks, or other M-mode-owned memory. The current `memory_init()` excludes the S-mode image, FDT blob, FDT reservation-map entries, and `/reserved-memory` ranges. It does not independently discover OpenSBI's firmware footprint.

OpenSBI's generic FDT fixup code can communicate PMP-protected M-mode ranges as `/reserved-memory` child nodes. The actual DTB passed to the S-mode payload must be inspected to confirm those nodes are present and that the existing parser consumes them. Do not assume that every OpenSBI build/platform enables this fixup, or that a QEMU `-bios none` DTB is equivalent to the DTB passed by OpenSBI.

**Fail-closed requirement:** before allocator initialization is accepted for the S-mode image, validate that all firmware-owned ranges known from the selected firmware/domain configuration are covered by FDT or an explicit trusted platform reservation descriptor. If coverage cannot be proven, stop before page allocation and before building/installing the address space. Do not hard-code the observed OpenSBI v1.8 QEMU firmware base/size as a generic platform rule.

The existing memory code subtracts `no-map` ranges from the ordinary RAM direct-map intervals. Ordinary reserved ranges are excluded from allocation but may remain in the direct map; PMP remains the hardware access control for protected M-mode regions. This distinction must be preserved and tested. A PTE does not override PMP.

## 4. Boot-time initialization protocol

All steps run on the boot hart with SIE disabled. SMP is out of scope.

1. **Firmware entry:** accept `a0=hart ID`, `a1=DTB physical address`; require the supported boot hart, non-null/aligned DTB, and `satp.MODE=0`. Preserve the DTB PA before reusing argument registers.
2. **Low boot environment:** establish the S-mode boot stack and clear BSS exactly as today. Keep SIE disabled.
3. **Early FDT parse and reservation validation:** parse the FDT while Bare/identity access is valid. Validate RAM banks, reservations, FDT lifetime/range, and the OpenSBI firmware carve-outs. Reject unsupported dynamic reserved-memory forms as today.
4. **Physical allocator:** initialize `memory_init(dtb_pa, __s_mode_image_start, __s_mode_image_end)`. Confirm the S-mode image is wholly inside one valid RAM span, the FDT is reserved, and firmware-owned pages are not allocatable.
5. **Prepare address space:** initialize `Sv39AddressSpace`; populate `BootVmKernelLayout` from the S-mode linker symbols; call `boot_vm_build()` with an empty S-mode MMIO descriptor; run `boot_vm_validate()` and `sv39_validate()`.
6. **Preflight required mappings:** software-translate and check exact PA/permissions for the current entry code, the transition trampoline, boot stack, BSS, trap code, trap stack, high-half target, direct-map coverage for allocator-managed RAM, and the root/intermediate page-table pages. Verify the DTB direct-map alias if any post-switch code will retain/read it.
7. **Build SATP value:** call `sv39_build_satp(space, 0, &satp_value)`. Use ASID 0 for this first single-address-space bring-up. Do not infer that the SATP value itself proves hardware activation.
8. **Install translation:** in a small assembly-only transition routine, keep SIE disabled; write the prepared value to `satp`; execute local `sfence.vma x0, x0`; then branch to the high-half alias of the transition target. The current PC's identity mapping must remain valid across the `csrw satp` and fence sequence.
9. **High-half entry:** execute from the high alias. Rebase `sp` to the high alias of the boot stack top. Rebase `stvec` to the high alias of `s_trap_entry` and `sscratch` to the high alias of the trap-stack top. Do this before enabling SIE or allowing any asynchronous trap.
10. **Activate software PA-to-VA policy:** call `memory_direct_map_activate()` only after execution is demonstrably in the high alias and the direct map is installed by the active page tables. From this point, allocator and page-table software accesses must use the direct-map VA returned by `memory_phys_to_virt()`.
11. **Post-paging runtime initialization:** initialize the S-mode trap stack, scheduler, task contexts, timer, and idle task only after the high-half entry. This ensures pointers created for task stacks, task frames, trap stack, and handler addresses are high virtual addresses, not stale low identity pointers.
12. **Run the existing workload:** run the three-task timer-preemption stress workload and validate task progress, dispatch/runtime accounting, timer delivery, SBI ECALL return, and trap handling under active Sv39.

## 5. Transition and trap invariants

- SIE remains clear from entry through the SATP write, local fence, high-half jump, stack rebasing, and `stvec`/`sscratch` rebasing.
- The transition code, both old and new stacks, and the initial trap vector remain mapped through the entire transition. The identity mapping is retained for the first bring-up.
- The page-table root PA is written to `satp`; PTE PPNs remain physical addresses. Software page-table dereferences after activation use the direct map.
- The active root page-table page and every intermediate table page must be in S-accessible memory and covered by the direct map. PMP must permit the S-mode page-table walker to read those pages.
- The direct-map strategy flag is switched only after the hardware translation is active. Calling `memory_direct_map_activate()` before the `satp` transition would make C dereference high addresses while Bare is still active and is forbidden.
- `stvec` and `sscratch` are low identity pointers until they are explicitly rebased. No timer interrupt may be enabled in that interval.
- S-mode SBI ECALL remains valid after activation: the S-mode instruction and return PC are mapped; M-mode firmware executes outside S-mode address translation and returns to the mapped S-mode PC.
- A page fault during the first transition is not guaranteed to be recoverable. All software preflight checks must occur before the CSR write. Unexpected post-write faults are fail-stop diagnostics, not a rollback promise.
- Do not remove identity mappings, recycle ASIDs, introduce U-mode mappings, or enable SMP in this first activation milestone.

## 6. RISC-V ordering requirements

The privileged architecture specifies that changing `satp.MODE` from Bare to a supported translation mode takes effect immediately; it does not require an `SFENCE.VMA` merely to make the mode change effective. However, writing `satp` does not itself order page-table writes with subsequent implicit page-table reads and does not guarantee translation-cache invalidation. The first implementation therefore performs `sfence.vma x0, x0` after installing the new SATP value. With ASID 0 and no global PTEs in the initial mappings, this is the conservative local-hart fence for the first address space.

The current system is single-hart. A future SMP implementation must add the required remote TLB shootdown protocol; a local `SFENCE.VMA` is not a remote-hart fence. PTE modifications after activation must follow the architecture's page-table update/fence rules. `SFENCE.VMA` is not a substitute for cache maintenance on non-coherent DMA or platform-specific page-attribute requirements.

## 7. Platform-specific constraints

### QEMU `virt` / OpenSBI

The first activation target is QEMU `virt` with the exact OpenSBI firmware used by `make run-s-mode`. Capture and inspect the actual handoff DTB, not only the checked-in `virt.dtb`. Record `/reserved-memory` entries and prove that OpenSBI firmware memory is excluded from the allocator. Keep the current image address only while the actual OpenSBI image/region layout confirms no overlap.

### CanMV-K230 V3.0

Do not carry QEMU's page-attribute assumptions over to C908. Before activation on K230, confirm the actual hart ownership, OpenSBI/bootloader handoff, Sv39 support, `MXSTATUS` page-attribute mode, Svpbmt versus T-Head MAEE interpretation, cache-maintenance requirements, RAM banks, firmware carve-outs, and device mappings from the exact board firmware and DTB. No K230 `satp` activation is authorized by this design document.

## 8. Implementation sequence after design approval

The following was the planned coding sequence at the time of this design review; implementation details and deviations are recorded in Phase 4.4.4.5:

1. Add S-mode linker-symbol-to-`BootVmKernelLayout` adapter and S-mode memory/VM objects to a separate build profile. Keep M-mode object lists unchanged.
2. Add FDT/firmware-reservation validation and a negative test where firmware ranges are missing or overlap allocator-eligible pages.
3. Add a pure transition-plan/preflight test for identity/high/direct-map aliases and stack/trap mapping coverage.
4. Add a minimal assembly transition trampoline with SIE disabled, SATP write, local `SFENCE.VMA`, and high-half branch. Do not remove identity mappings.
5. Rebase stack, `stvec`, and `sscratch`; activate the direct-map software policy; initialize scheduler/timer after the transition.
6. Add QEMU/OpenSBI runtime assertions proving execution is in high VA, direct-map reads/writes work, page-table walks work after activation, SBI TIME still works, and all existing scheduler stress invariants pass.
7. Only after these pass, consider a later phase to remove identity aliases. Do not combine identity removal with first activation.

## 9. Acceptance gates

This design phase is complete when the source/linker/boot audit and protocol above are reviewed. The following are **not** claimed as complete:

- S-mode image linked with the memory/VM subsystem;
- OpenSBI firmware carve-outs validated from the actual handoff DTB;
- `satp` written by zclpos;
- execution from high-half VA;
- direct-map policy activated under live translation;
- trap/timer/SBI/scheduler operation under Sv39;
- K230 hardware validation.

The first implementation phase must not be marked PASS until GNU RISC-V GCC build, existing M-mode regression suite, S-mode OpenSBI runtime with Sv39 enabled, and all post-activation invariants pass.

## References

- RISC-V Privileged Architecture, supervisor address translation (`satp`), `SFENCE.VMA`, and Sv39: <https://docs.riscv.org/reference/isa/v20240411/_attachments/riscv-privileged.pdf>
- OpenSBI firmware boot arguments and firmware types: <https://github.com/riscv-software-src/opensbi/blob/master/docs/firmware/fw.md>
- OpenSBI domain memory-region contract: <https://github.com/riscv-software-src/opensbi/blob/master/docs/domain_support.md>
- OpenSBI reserved-memory FDT fixup implementation: <https://github.com/riscv-software-src/opensbi/blob/master/lib/utils/fdt/fdt_fixup.c>
