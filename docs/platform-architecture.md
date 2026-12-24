# Privilege architecture, HAL, and platform boundary

This document records the M-mode/S-mode architecture decision, the currently implemented HAL boundary, and the constraints that must be satisfied before changing privilege mode. Design proposals and implemented behavior are explicitly distinguished.

## Current implementation status

### Scope

The initial HAL implementation establishes a boundary between generic kernel
code, RISC-V privilege-level operations, SBI calls, and the current QEMU `virt`
platform. The default runtime deliberately remains M-mode and does not install
`satp` or alter the M-mode boot protocol. A separate, minimal QEMU/OpenSBI
S-mode payload now exists for privilege/trap/scheduler bring-up; it is not the
full kernel and is not part of the default image.

### Implemented

- `include/arch/irq.h` and `src/arch/riscv/irq.c` provide
  `arch_irq_save()` / `arch_irq_restore()`.
- The interrupt-enable CSR is selected at compile time:
  - `ZCLPOS_PRIVILEGE_M`: `mstatus.MIE` (current runtime).
  - `ZCLPOS_PRIVILEGE_S`: `sstatus.SIE` (used by the independent S-mode
    payload; not yet a supported whole-kernel image).
- Heap, Slab, Sv39, and the M-mode scheduler's short critical sections use the
  architecture API instead of embedding `mstatus` instructions in each module.
- `include/sbi.h` and `src/sbi.c` implement the SBI v0.2+ calling convention,
  BASE version/extension probing, and TIME `set_timer` wrapper. Calls are not
  made by the current M-mode runtime. The API must only be invoked from a
  privilege level for which an SEE is present (normally S-mode).
- `include/platform.h` defines console, clocksource, clockevent, timebase, and
  boot-VM platform descriptor interfaces. `src/platform/qemu_virt/platform.c`
  owns the current QEMU `virt` UART/MTIME/MTIMECMP addresses and MMIO regions.
- The generic `src/boot_vm.c` no longer contains QEMU device addresses. It
  validates platform-supplied MMIO descriptors, rejects physical/virtual overlap,
  and maps them into the reserved MMIO VA window.
- `src/main.c` no longer embeds the QEMU UART, MTIME, or MTIMECMP addresses.
- **Phase 4.4.3.3 S-mode trap ABI:** `include/arch/trap.h` defines a 288-byte
  full-GPR/S-CSR trap frame; `strap.S` installs `stvec`/`sscratch`, saves and
  restores the frame, and returns with `sret`.
- **Phase 4.4.3.4 S-mode scheduler:** a single-hart round-robin scheduler with
  caller-owned TCBs/stacks, task-owned frames, delegated breakpoint yield/exit,
  and optional idle fallback. Host tests cover its selection and saved-PC rules.
- **Phase 4.4.3.5 OpenSBI payload:** a separate QEMU `virt` S-mode ELF with
  `a0/a1` handoff validation, BSS clearing, boot/trap stacks, and two tasks.
  Project QEMU/OpenSBI v1.8 logs confirm S-mode handoff, `sret`, cooperative
  switching, and idle fallback at runtime.
- **Phase 4.4.3.6 timer preemption:** `s_timer.c` probes SBI TIME, reads `time`,
  arms absolute deadlines, and handles STIP (interrupt code 5). The scheduler
  saves the interrupted task frame and round-robin selects the next READY task;
  the QEMU test tasks do not voluntarily yield. Project QEMU/OpenSBI v1.8
  runtime output confirms timer-driven preemption and task/idle completion.
- **Phase 4.4.3.7 hardening:** timer deadlines remain phase-locked to the prior
  absolute deadline; late handlers skip elapsed periods instead of repeatedly
  programming expired deadlines. Scheduler preemption requires an armed timer,
  and task SP values are checked for alignment and stack bounds before saving.
  Host tests cover late/overflow deadline arithmetic, a sole READY task, and
  invalid stack pointers. The user ran the updated GNU RISC-V GCC payload on
  QEMU/OpenSBI v1.8; Host, build, and runtime validation all passed.
- **Phase 4.4.3.8 stress/measurement:** timer delivery records maximum and total
  deadline lateness plus maximum observed inter-arrival deviation. Each task
  records dispatch count, accumulated run ticks, and maximum uninterrupted run
  slice. The scheduler records distinct-task switches and C decision duration
  (maximum, total, and sample count). The QEMU payload now runs three CPU-bound
  tasks without voluntary yield and checks dispatch fairness/runtime accounting
  before reporting measurements. Host stress tests and user-run GNU GCC/QEMU/OpenSBI v1.8 runtime
  validation pass.

### Build contract

The current complete kernel remains M-mode only. The Makefile defaults to
`PRIVILEGE=M` and `PLATFORM=qemu_virt`. Do not set `PRIVILEGE=S` for a complete
kernel yet: `start.S`, `trap.S`, `switch.S`, `main.c`, and the timer/interrupt
initialization still implement the existing M-mode ABI.

The S-mode timer path uses the standard SBI TIME `set_timer` call and the
architected `time` counter. `make check-s-mode-image` checks the separate payload
link; `make run-s-mode` is the runtime test target. Phases 4.4.3.5 and 4.4.3.6
were runtime-validated by the project QEMU/OpenSBI v1.8 run. The user also ran
Phase 4.4.3.7 with GNU RISC-V GCC and QEMU/OpenSBI v1.8; handoff, timer
preemption, task exit, and idle completion passed. Phase 4.4.3.8's Host stress,
GNU RISC-V GCC build, and user-run QEMU/OpenSBI v1.8 three-task runtime workload
all passed. Phase 4.4.4.4 adds S-mode memory/VM preparation and has passed the user
GNU RISC-V GCC/QEMU/OpenSBI v1.8 runtime check, including a match between the
reported `/reserved-memory` ranges and the OpenSBI Domain0 firmware regions.
Phase 4.4.4.5 implements the SATP/high-half activation path and has passed
user-run GNU RISC-V GCC/QEMU/OpenSBI v1.8 runtime acceptance, including
post-paging SBI console, trap-vector/stack checks, direct-map validation, and
three-task timer-preemption stress. The default M-mode runtime remains unchanged.

### Host tests

- `make test-hal-host`: host IRQ no-op semantics and SBI unsupported stub.
- `make test-memory-host`: regression for Sv39, boot mappings, Heap, Slab, and
  physical memory; now links the shared IRQ abstraction.
- `make test-vm-layout-host`: virtual address layout regression.

### Explicitly deferred

- Full-kernel S-mode migration remains separate from the default M-mode kernel.
  The isolated S-mode payload has passed hardware-Sv39 runtime validation.
  Phase 4.4.4.4 memory/VM preparation passed user QEMU/OpenSBI runtime validation.
  Phase 4.4.4.5 installs SATP in the S-mode
  trampoline, jumps to the high-half alias, rebases stack/Trap CSRs, activates
  the direct-map pointer policy, and has passed user-run GNU GCC/QEMU/OpenSBI v1.8
  runtime checks. This is still a separate bring-up payload, not the full default kernel.
- Nested S-mode traps and interrupt re-enablement inside the S trap handler;
  the initial scaffold detects nested traps through an `sscratch` sentinel and
  fail-stops; the handler must keep SIE disabled.
- Supervisor external interrupts (SEIP), PLIC/AIA routing, and device interrupt
  acknowledgement. Only STIP is currently handled by the isolated S-mode image.
- Generic FDT timebase-frequency discovery; the current QEMU timer smoke test
  uses a fixed 100,000-tick interval based on the checked-in QEMU `virt` DTB.
- S-mode `time` CSR access must be granted by the SEE (typically
  `mcounteren.TM`) or emulated. The SBI TIME extension being present does not by
  itself guarantee that the `time` CSR is readable; verify this separately for
  each firmware/board profile.
- S-mode UART virtual mapping and platform console initialization.
- Generic FDT device discovery, PLIC/AIA driver abstraction, and K230 MMIO.
  The current QEMU MMIO descriptor is still a static platform profile, not an
  FDT-driven device enumerator.
- SMP locks, per-hart state, IPI, and remote TLB shootdown.

### K230 target policy

The first real-board target is confirmed as **CanMV-K230 V3.0** by the user. The current
QEMU `virt` backend remains the regression platform. K230-specific addresses,
clock setup, interrupt routing, DDR reservations, boot firmware handoff, and
PTE attributes must come from the exact board's DTB, official SDK, and technical
reference manual. No K230 register constants are introduced in this phase.

The K230 SDK boot chain documented by Canaan is BootROM → U-Boot SPL → U-Boot
→ OpenSBI-wrapped payload → Linux. A standalone zclpos image must define its
own supported handoff point rather than assuming it can replace an arbitrary
stage in that chain.

The upstream QEMU K230 machine models one C908 little core plus CLINT, PLIC,
watchdogs, UARTs, and selected SoC devices; it is useful for an intermediate
software test, but it is not a substitute for the physical CanMV V3.0 board.
QEMU documentation also notes T-Head MAEE page-table attributes in K230 SDK
Linux kernels. An upstream K230 Linux bring-up discussion reports C908 Sv39
support and both Svpbmt/MAEE, with `CSR.MXSTATUS[21]` selecting the attribute
interpretation. The reported MAEE zero encoding is non-cacheable; using standard
Svpbmt requires M-mode firmware to clear that selector before S-mode entry.
zclpos currently emits standard Sv39 PTEs without PBMT attributes. The exact
board firmware's MXSTATUS state and cache-maintenance requirements must be
verified before any CanMV-K230 `satp` transition. The QEMU S-mode transition
does not authorize the same operation on the physical board.


## M-mode Monitor / S-mode Kernel design

**Status:** Architecture proposal and migration record. The separate QEMU S-mode
payload now implements the initial low-to-high Sv39 transition in Phase 4.4.4.5;
this document remains the broader M-mode Monitor/S-mode Kernel architecture
proposal and is not the runtime acceptance record.

### 1. Objective

Establish a stable privilege and platform boundary before changing the existing M-mode runtime. The target architecture is:

- M-mode: a small Supervisor Execution Environment (SEE) / machine monitor responsible for machine privilege, firmware services, and platform operations that must remain above S-mode.
- S-mode: the zclpos kernel, including memory management, Sv39, scheduling, real-time reservations, kernel tasks, device-driver framework, and later user-mode support.
- U-mode: optional future application/task isolation; it is not required to complete the first S-mode kernel transition.

The design must preserve the existing scheduling and allocator algorithms wherever possible. Changes to trap entry, privilege return, interrupt control, physical/virtual address handling, and device access are expected because those are architectural boundaries, not algorithmic subsystems.

### 2. Main architecture decision

#### 2.1 Use SBI as the M/S contract

The kernel must depend on a documented SBI interface rather than on private M-mode implementation details.

For the first S-mode implementation and for ordinary board bring-up, use OpenSBI or the SoC vendor's SBI-compatible firmware as the M-mode SEE. Do not immediately create a second full firmware stack inside zclpos. A small project-owned M-mode monitor may be added later for experiments or a product that explicitly requires ownership of the machine firmware, but it must implement the same kernel-facing SBI contract.

This gives two valid deployment forms without changing the S-mode kernel:

1. **Reference/production path:** Boot ROM or first-stage bootloader -> OpenSBI/vendor SBI firmware in M-mode -> zclpos in S-mode.
2. **Standalone research path:** Boot ROM/QEMU -> project M-mode monitor -> zclpos in S-mode.

The distinction is important: the M-mode Monitor is a logical responsibility boundary. It does not require that the zclpos repository immediately own all machine firmware. OpenSBI explicitly defines SBI as the interface between platform-specific M-mode firmware and S-mode software, and exposes platform-specific hooks behind a common library.

#### 2.2 SBI compatibility policy

- Implement a small `sbi_call()` wrapper using the standard calling convention: `a7=EID`, `a6=FID`, `a0..a5=arguments`; return `a0` as error and `a1` as value. Preserve registers according to the SBI ABI.
- Probe SBI version and each extension at runtime. Do not assume that every firmware implements every optional extension.
- Use the standard TIME extension for timer programming initially. It accepts an absolute time value and is designed to work whether the SEE uses a machine timer or Sstc internally.
- Add HSM for controlled secondary-hart startup when SMP work begins; add RFENCE and IPI services when remote TLB maintenance and inter-hart notifications are implemented; use SRST when orderly reset/poweroff is required.
- Treat SBI v3.0 as the current specification baseline for review, but keep the kernel compatible with the minimum individual extension set it actually needs. Version probing and extension probing remain mandatory.

### 3. Privilege ownership

| Responsibility | M-mode Monitor / SEE | S-mode zclpos Kernel |
|---|---|---|
| Reset/early platform setup | Owns or inherits it from Boot ROM/FSBL | Consumes handoff data |
| Machine trap vector and machine trap stack | Owns `mtvec`, `mscratch`, M trap stack | No direct ownership |
| Supervisor trap vector and supervisor trap stack | Does not own kernel traps | Owns `stvec`, `sscratch`, S trap stack |
| `medeleg` / `mideleg`, machine interrupt routing | Configures delegation and machine-level policy | Uses delegated S interrupts |
| SBI calls | Implements or provides them | Calls them through `ecall` |
| Physical memory protection | Configures PMP/Smepmp policy if implemented | Uses only memory/devices permitted to S-mode |
| Sv39 page tables and `satp` | Does not manage kernel address spaces | Owns `satp`, PTEs, `SFENCE.VMA` |
| Scheduler, EDF, task lifecycle | Not involved | Owns |
| Heap, Slab, physical-page allocator | Reserves/protects firmware-owned physical memory | Owns the remaining usable memory |
| Device drivers | Supplies platform services where needed | Owns S-mode drivers and device policy |
| Timer hardware | Owns machine timer when using SBI TIME fallback | Requests absolute deadlines via SBI TIME initially |

M-mode firmware must remain small and bounded. It must not contain the EDF scheduler, the kernel heap, the Slab allocator, or protocol/data-plane policy.

### 4. Boot handoff contract

#### 4.1 Required S-mode entry state

The initial zclpos S-mode entry contract should match the conventional RISC-V firmware handoff:

- `a0`: hart ID.
- `a1`: physical address of the FDT/DTB.
- `satp`: Bare (`MODE=0`) on entry.
- `sstatus.SIE`: disabled on entry.
- `sp`: not assumed valid; zclpos initializes its own boot stack before calling C.
- Other general registers: treated as unspecified unless a selected boot protocol explicitly defines them.

The FDT pointer is a physical address at the firmware boundary. The early entry code must preserve it before using argument registers for other work.

The current `start.S` already reads the FDT pointer from `a1`, but the current `-bios none` path enters the kernel in M-mode. The new S-mode entry must not assume that this old privilege state remains true.

The current linker places the kernel at `0x80000000`, the start of QEMU `virt` RAM. That address must not be blindly reused with an OpenSBI firmware image: the firmware has its own resident code/data/stack footprint and the kernel load address must be selected from the actual firmware/QEMU boot layout. The S-mode profile must verify non-overlap and reserve all firmware-owned RAM before the allocator starts. Do not hard-code a guessed replacement address until the selected QEMU/OpenSBI build has been inspected.

#### 4.2 First transition strategy

Do not combine the first privilege transition with a high-half linker relocation.

1. Keep the kernel image linked at a physical/low virtual address for the first S-mode boot.
2. Ensure the boot page table contains a valid identity mapping for the entry code, early stack, BSS, FDT access, and all code/data needed immediately after the transition.
3. The SEE configures PMP and machine delegation, establishes its own M-mode trap stack/vector, prepares the S-mode entry state, and performs `mret` into the low/identity-mapped S-mode entry.
4. The S-mode kernel initializes its own trap entry and per-hart data, installs the prepared Sv39 root in `satp`, and executes the required local `SFENCE.VMA` sequence.
5. Only after identity-mapped execution is verified should a separate increment jump to the kernel high-half alias and consider removing temporary identity mappings.

M-mode execution is not translated by `satp`; the M-mode monitor continues to use its own physical mapping assumptions. S-mode execution is translated once Sv39 is active.

#### 4.3 Firmware memory reservation

The M-mode firmware's code, data, stack, scratch state, and any shared buffers must not be returned by the S-mode physical allocator. They must be represented by firmware/DT reserved ranges or an explicit platform boot-memory description. The kernel must not infer that all RAM reported in `/memory` is available to it.

### 5. Trap and syscall architecture

#### 5.1 M-mode trap path

The M-mode Monitor owns:

- `mtvec` and M-mode trap dispatch;
- `mscratch` and a dedicated M-mode trap stack for every hart;
- machine timer interrupts (`MTIP`) when the timer is mediated through SBI TIME;
- SBI `ecall` requests from S-mode (S-mode ECALL cause 9);
- monitor-fatal machine exceptions and machine-level external interrupts not delegated to S-mode.

The M-mode trap entry must not use the interrupted S-mode `sp` as its trap stack. It must switch to a per-hart monitor stack before writing a trap frame. Nested-interrupt behavior must be explicit: either keep machine interrupts disabled for the entire monitor handler, or implement stack nesting and reentrancy deliberately. A simple first monitor should use the former policy and fail-stop on unexpected synchronous faults inside the monitor.

#### 5.2 S-mode trap path

The S-mode kernel owns:

- `stvec`, `scause`, `sepc`, `stval`, `sstatus`;
- S-mode timer interrupts (`STIP`), supervisor external interrupts (`SEIP`), supervisor software interrupts (`SSIP`) when delegated;
- page faults and access faults intended for kernel VM/device handling;
- user-mode system calls in the later U-mode phase.

The S-mode trap frame must be a separate ABI from the current M-mode `TrapFrame`. Its return path uses `sret`, not `mret`. The entry code must correctly handle traps originating from both S-mode and U-mode, including stack selection and nested-trap policy.

#### 5.3 Delegation policy

Delegation is an explicit allow-list, not a blanket write of all bits.

- Delegate only exception classes that zclpos S-mode is prepared to handle, such as the relevant page faults and selected illegal-instruction/breakpoint cases.
- Keep supervisor ECALL cause 9 **not delegated** so an S-mode SBI call reaches the M-mode SEE.
- Delegate user ECALL cause 8 to S-mode when U-mode tasks are introduced.
- Delegate supervisor interrupt classes (for example STIP, SEIP, SSIP) only when the matching firmware/device route has been configured and tested.
- Do not expect `MTIP` to be delegated to S-mode. It is a machine-level timer interrupt; when no Sstc direct S timer path is used, M-mode handles MTIP and delivers a supervisor timer event through the SBI timer service.
- Probe the implemented/writable delegation bits instead of assuming every hart supports every optional delegation bit.

Kernel threads running in S-mode must use normal kernel C APIs for internal operations such as yield/job completion. Reserve S-mode `ecall` for SBI calls. Future U-mode tasks use U-mode ECALL (cause 8) for the user-to-kernel syscall ABI. This avoids conflating the S-mode SBI doorbell with a kernel-thread syscall mechanism.

### 6. Timer and clock abstraction

The scheduler must stop depending on QEMU's `MTIME` and `MTIMECMP` addresses.

Introduce two conceptual interfaces:

```c
uint64_t clocksource_read(void);            /* monotonic counter ticks */
int clockevent_set_deadline(uint64_t when); /* absolute counter value */
```

The first S-mode implementation should:

1. Read the architected `time` counter where firmware has enabled S-mode access, and use FDT `timebase-frequency` to convert between ticks and time units.
2. Program the next absolute deadline through SBI TIME (`sbi_set_timer`).
3. Probe Sstc and use direct `stimecmp` only as an optional optimized backend after enablement/access controls are confirmed.
4. Keep scheduler accounting in one monotonic time domain; convert user-facing periods/budgets from nanoseconds or configured time units using the discovered frequency, with overflow-safe arithmetic.

Sstc adds the supervisor `stimecmp` CSR. Without it, M-mode must provide S-mode timer service, typically by multiplexing supervisor deadlines onto the machine timer and delivering STIP. The SBI TIME API preserves one kernel interface across those implementations.

### 7. External interrupt abstraction

Do not make the S-mode kernel depend on PLIC register offsets.

Define an interrupt-controller interface for initialization, source enable/disable, priority/target configuration, claim/complete (or equivalent pending/ack/eoi operations), and interrupt dispatch. Implement the following in separate drivers:

- QEMU `virt` baseline: PLIC, using its supervisor interrupt context where available.
- Future AIA systems: APLIC for wired sources and IMSIC for per-hart MSI delivery where the platform implements them.
- Firmware-routed interrupts: use the documented SBI/platform mechanism when the SEE owns the physical interrupt controller.

The AIA specification defines APLIC and IMSIC as distinct standard components. APLIC/IMSIC support must therefore be a separate driver family rather than a set of PLIC register special cases.

### 8. Device-tree and platform abstraction

#### 8.1 Preserve generic memory discovery

Keep the existing generic FDT RAM-bank and reserved-range discovery. Extend it incrementally to expose platform resources rather than teaching generic memory management about QEMU addresses.

The platform-discovery layer should eventually parse:

- `/cpus`: hart IDs, `timebase-frequency`, ISA/extension descriptions and `mmu-type`;
- `/chosen/stdout-path`: early console selection;
- device `compatible` strings and `reg` ranges;
- `interrupt-parent`, `interrupts`, `interrupts-extended`, controller phandles and controller-specific interrupt cells;
- clocks/resets and reserved-memory nodes where the platform requires them.

`reg` uses the address/size cell counts of its parent bus. Nested buses may translate addresses through `ranges`; parsing a `reg` tuple as an unqualified 64-bit absolute address is not generally correct.

Drivers bind by `compatible` strings and validate resource sizes/alignment before mapping registers. The generic page-table builder receives a list of platform-provided MMIO ranges and permissions; it must not embed CLINT/PLIC/UART/VirtIO physical addresses.

#### 8.2 Suggested source boundaries

The directory layout can be introduced gradually; no mass file move is required in the first implementation:

```text
arch/riscv/
  include/csr.h
  include/irq.h
  include/sbi.h
  mtrap.S
  strap.S
  switch.S
  privilege.c
  sbi.c
  vm.c

platform/qemu_virt/
  platform.c
  platform_fdt.c
  platform_memory.c

 drivers/clock/
  clocksource.h
  clockevent.h
  riscv_time.c
  sstc.c                 # optional backend

 drivers/irqchip/
  irqchip.h
  plic.c
  aplic.c                # future
  imsic.c                # future

 drivers/serial/
  uart.h
  ns16550.c

 kernel/
  scheduler, memory allocator, heap, slab, VM policy, task runtime
```

Initially, existing public subsystem APIs can remain stable while their privileged instructions and hardware calls are routed through the new architecture/platform interfaces.

### 9. Physical/virtual address ownership

The page allocator returns physical addresses, but page zeroing, Heap/Slab
metadata, and Sv39 page-table walks now access RAM through
`memory_phys_to_virt(PA, length)`. Heap extents and slab headers retain their
physical base so release operations continue to use PA. PTEs also retain PA.

Before direct-map activation, the conversion uses the boot identity mapping.
After the direct-map page-table entries are installed and active, the
architecture transition must call `memory_direct_map_activate()`; subsequent
conversions use `VM_LAYOUT_DIRECT_MAP_BASE + (PA - physical_base)`. The helper
rejects ranges outside one eligible RAM region, including bank holes and
`no-map` carveouts. The DTB parser is the documented early-boot exception: it
reads the physical DTB through the firmware-provided identity mapping before
RAM regions or page tables are available.

The generic memory and page-table modules implement the software contract and
Host arithmetic tests. The separate S-mode path now installs SATP through
`s_mode_vm.S`, verifies high-half execution, and activates the direct-map policy
(Phase 4.4.4.5); GNU GCC/QEMU runtime acceptance for that transition is still
pending. The default M-mode runtime remains Bare. Physical addresses remain the
allocator's ownership/accounting currency; virtual pointers are CPU access
addresses.

MMIO mapping must be created from the platform resource list and use appropriate page permissions. PTE bits must not be repurposed as generic cacheability controls. Device attributes and DMA coherency are platform/PMA/IOMMU responsibilities; optional PBMT support must be detected and handled only by a separately reviewed implementation.

### 10. Platform interfaces to introduce before board porting

Minimum kernel-facing interfaces:

```c
/* Interrupt state */
uintptr_t arch_irq_save(void);
void arch_irq_restore(uintptr_t state);

/* Firmware */
struct SbiRet sbi_call(uint32_t eid, uint32_t fid,
                       unsigned long a0, unsigned long a1,
                       unsigned long a2, unsigned long a3,
                       unsigned long a4, unsigned long a5);

/* Time */
uint64_t clocksource_read(void);
uint64_t clocksource_frequency(void);
int clockevent_set_deadline(uint64_t absolute_ticks);

/* Console */
int console_early_init(const void *fdt);
void console_putc(char ch);

/* Address conversion */
void *phys_to_virt(uintptr_t pa);
bool virt_to_phys(const void *va, uintptr_t *pa_out);

/* Interrupt-controller abstraction */
int irqchip_init(const PlatformDescription *platform);
int irq_enable(unsigned int irq);
int irq_disable(unsigned int irq);
```

The first pass can implement only QEMU `virt`. The point is to make all other kernel code call the interface, not to support every SoC immediately.

### 11. SMP policy

The existing test profile is effectively single-hart. Multi-hart support must be treated as its own explicit engineering step rather than assumed to arrive automatically with S-mode.

Before enabling `-smp > 1` in the supported baseline, move hart-local state into per-hart structures:

- M-mode and S-mode trap stacks;
- current task, scheduler state, timer deadline, interrupt-controller context;
- per-hart boot state and idle stack.

Shared allocators, page tables, task queues and RT reservations need defined locking/atomic ownership. Remote TLB invalidation requires a data-publication step, IPI/remote-fence service, local `SFENCE.VMA` on target harts, and completion acknowledgement. A local `SFENCE.VMA` is not a system-wide TLB shootdown.

This is more than a device port. If the eventual chip is multicore, SMP correctness is a separate work package and should be tested before the data plane is spread across cores.

### 12. Migration impact assessment

#### 12.1 Reusable with little or no algorithmic change

- EDF selection, admission arithmetic, periodic release and budget state machines;
- physical page allocation policy and ownership checks, after address conversion and firmware reservations are corrected;
- Heap free-list/splitting/coalescing algorithm;
- Slab size classes and object ownership validation;
- Sv39 page-table walk and PTE validation logic;
- task scheduling policy and most regression specifications.

#### 12.2 Requires architectural adaptation

- M-mode `TrapFrame` -> separate M/S trap frames;
- `mret`/`mstatus` task restore -> S-mode `sret`/`sstatus` task restore;
- direct `mstatus.MIE` masking -> `arch_irq_save/restore`;
- direct CLINT accesses -> `clocksource`/`clockevent` plus SBI TIME;
- hard-coded UART -> console driver selected from platform description;
- hard-coded PLIC/CLINT MMIO -> IRQ-chip and timer backends;
- remaining identity-pointer assumptions -> `memory_phys_to_virt()`; the DTB read during pre-paging boot remains an explicit identity-mapped exception;
- memory reservations must exclude resident M-mode firmware;
- boot entry/linker must follow the selected firmware's S-mode handoff contract.

These are expected changes to narrow low-level modules. They should not require replacing the scheduler or allocator algorithms.

#### 12.3 Porting difficulty by target class

| Target class | Expected work | Main risks |
|---|---|---|
| Single-hart SoC, OpenSBI, FDT, standard PLIC/ACLINT or compatible timer, ordinary UART | Moderate bring-up; mostly platform description and a few drivers | Clock frequency, memory map, firmware reservation, PMP, UART/IRQ wiring |
| Single-hart SoC with AIA (APLIC/IMSIC) or Sstc-specific timer path | Moderate; add the corresponding standard driver/backend | Interrupt routing and extension enablement |
| Multi-hart SoC with standard SBI/FDT | Substantial SMP validation in addition to board bring-up | Per-hart state, locks, IPI, TLB shootdown, cache coherency |
| Proprietary boot firmware, non-standard interrupt controller, no usable DTB/SBI, protected memory or non-coherent DMA | High platform integration; possibly additional firmware work | Boot contract, PMP/security domains, DMA/IOMMU/cache maintenance, device-specific drivers |

The largest future risk is not the RISC-V ISA itself. It is allowing board-specific assumptions, privilege assumptions, and single-hart assumptions to spread through core kernel code.

### 13. Project phase status

The phase-by-phase implementation status is maintained only in the [project roadmap](project-roadmap.md). This architecture document records privilege boundaries, platform constraints, and migration invariants; it does not maintain a second milestone list.

### 14. Full-kernel S-mode migration gates (future)

A future full-kernel S-mode migration requires more than the isolated Sv39 payload acceptance. Its integration gate must demonstrate:

- Confirmed S-mode execution and correct hartid/FDT handoff;
- M-mode SBI call round-trip and S-mode ECALL cause 9 routing to the SEE;
- S-mode synchronous exception and trap return using `sepc`/`sstatus`/`sret`;
- Supervisor timer event delivered through SBI TIME and handled as STIP;
- No S-mode access to M-only CSRs;
- Heap/Slab/page allocator and Sv39 regression pass after switching the critical-section implementation;
- Page-table access works through the selected physical-to-virtual conversion;
- M-mode firmware memory remains reserved from the kernel allocator;
- Existing RT and stress tests pass with their semantics unchanged.

These checks accept the isolated S-mode Sv39 bring-up payload; they do not automatically promote it to the default QEMU profile. A full-kernel privilege migration is a separate project decision requiring integration of the complete kernel services and a dedicated regression plan. Keep the existing M-mode path as the default regression profile.

### 15. Reference specifications

- [RISC-V Privileged Architecture, official release 20260120](https://docs.riscv.org/reference/isa/_attachments/riscv-privileged.pdf): machine trap delegation, interrupt routing, supervisor trap CSRs, PMP, and `SFENCE.VMA`.
- [RISC-V SBI Specification v3.0](https://docs.riscv.org/reference/sbi/): SBI call encoding and standard extensions such as TIME/HSM/SRST/RFENCE.
- [RISC-V Sstc extension](https://docs.riscv.org/reference/isa/v20250508/priv/sstc.html): supervisor `stimecmp` and STIP behavior.
- [Devicetree Specification](https://devicetree.org/specifications/): `reg`, `ranges`, `interrupts`, `interrupt-parent`, `/memory`, `/reserved-memory`, `/chosen`.
- [QEMU `virt` documentation](https://www.qemu.org/docs/master/system/riscv/virt.html): supported virtual devices, generated DTB, boot options, CLINT/ACLINT and PLIC/AIA variants.
- [OpenSBI Platform Support Guideline](https://github.com/riscv-software-src/opensbi/blob/master/docs/platform_guide.md): platform-specific hooks behind the platform-independent SBI library.

### OpenSBI delegation constraint discovered in Phase 4.4.3.5

S-mode ECALL (exception cause 9) is the SBI call path into the M-mode SEE and is
not delegated by the standard OpenSBI delegation policy. The cooperative scheduler
therefore uses a marked `EBREAK` (breakpoint cause 3), which OpenSBI's default
delegation policy routes to S-mode. This is an OpenSBI boot-profile assumption;
other firmware must be checked for breakpoint delegation before using this
scheduler trigger. SBI console output in the current smoke image uses legacy
`console_putchar` only as a bring-up aid.
