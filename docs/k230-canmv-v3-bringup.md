# CanMV-K230 V3.0 — Board Bring-up Plan

## Target identity

The target board is confirmed by the user as the Canaan CanMV-K230 V3.0 (not
K230D). The exact PCB revision, DRAM variant, installed firmware, and matching
DTB still need to be recorded before freezing the hardware profile or using a
board-specific image.

## Facts verified from public documentation

- Canaan publishes a dedicated CanMV-K230 V3.0 schematic/PCB design package.
- The K230 SoC has two RISC-V compute cores and heterogeneous accelerator
  blocks. The official product page lists different CPU performance/cache
  configurations for the two cores.
- The official Linux SDK boot flow is BootROM → U-Boot SPL → U-Boot →
  OpenSBI-wrapped payload → Linux.
- The documented CanMV-K230 software environment supports an AMP arrangement
  with Linux on CPU0 and RT-Thread on CPU1.
- Current upstream QEMU has a `k230` machine model, but documents one C908
  little core, CLINT, PLIC, watchdogs, UARTs, and selected K230 devices. It is
  not a complete emulation of the physical board.
- K230 SDK Linux uses T-Head C9xx MAEE page-table attributes in some builds;
  upstream QEMU's generic RISC-V MMU does not implement MAEE.
- The upstream K230 Linux bring-up discussion reports that the C908 MMU on
  K230 operates in Sv39 (not Sv48) and supports both Svpbmt and T-Head MAEE.
  It reports that `CSR.MXSTATUS[21]` selects the page-attribute interpretation;
  when using standard Svpbmt, M-mode firmware must clear this bit before
  entering S-mode. Under the MAEE interpretation, an all-zero attribute field
  is reported as non-cacheable. This is an implementation report, not a
  substitute for the exact C908 manual and the firmware version on this board.
  zclpos must therefore verify the MXSTATUS handoff state and cache maintenance
  before enabling `satp`; it must not blindly assume standard PTE attributes.

## Before first custom boot

1. Boot the vendor-provided image unchanged and capture the complete serial
   log from reset through userspace.
2. Record the exact board silkscreen, DRAM type/capacity, SD-card image release,
   SDK release, and boot switch/jumper settings.
3. Obtain the exact board DTB used by U-Boot and save a copy. Record
   `/memory`, `/reserved-memory`, `/cpus`, `timebase-frequency`, chosen console,
   UART, timer, interrupt-controller, and Ethernet nodes.
4. Record the U-Boot environment and identify the actual OpenSBI payload,
   firmware memory reservation, and handoff register contract.
5. Identify the UART connector and voltage level from the board schematic;
   do not infer pin voltage or pinout from a generic USB-UART adapter.
6. Start with a non-destructive RAM-loaded test image. Do not overwrite the
   board's SD/eMMC/NAND boot image until serial recovery and a known-good
   restore path are established.

## First zclpos board milestone

The first milestone is a small S-mode image entered through a known-good SBI
firmware handoff. It should only print a banner, report `a0` hart ID and `a1`
FDT pointer, parse the DTB, report usable/reserved RAM, and halt. It must not
initialize the full allocator, timer scheduler, DMA, or KPU yet.

Only after the handoff and memory map are proven should we enable the page
allocator, standard Sv39 translation, SBI TIME, and the supervisor interrupt
controller path.

## Open questions to resolve from the actual board

- Exact PCB revision, DRAM variant/capacity, and matching vendor firmware/DTB.
- Actual core assignment and hart IDs exposed by the board firmware.
- Which core is available to zclpos without interfering with vendor AMP/Linux.
- Firmware version and SBI extension set.
- Sv39 mode confirmation and `MXSTATUS[21]` page-attribute mode; determine
  whether the installed OpenSBI sets up Svpbmt or T-Head MAEE semantics.
- Required cache clean/invalidate sequence before the first `satp` transition.
- Exact RAM banks, firmware carve-outs, DMA pools, and reserved accelerator
  memory.
- Which UART is routed to the board's accessible debug connector.
- Whether the target exposes PLIC or an AIA-based interrupt path to S-mode.
