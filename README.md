# zclpos — GNU C23 RISC-V kernel

zclpos is a freestanding RV64 kernel project. The default regression runtime remains QEMU `virt` in M-mode; an independent QEMU/OpenSBI S-mode payload is used to develop the supervisor execution path without destabilizing that baseline.

The project objective, milestones, and current acceptance state are maintained in [the project roadmap](docs/project-roadmap.md). The documentation index is [docs/README.md](docs/README.md).

## Current state

- M-mode baseline: boot, traps, context switching, syscalls, timer preemption, EDF periodic-task prototype, FDT memory discovery, page allocator, Heap, Slab, and software Sv39 preparation.
- S-mode path: OpenSBI handoff, single-hart scheduler, SBI TIME/STIP preemption, firmware reservation validation, and boot page-table construction have passed the user's GNU RISC-V GCC/QEMU tests.
- Phase 4.4.4.5: the separate S-mode payload has passed GNU RISC-V GCC build and QEMU/OpenSBI v1.8 runtime validation of SATP activation, high-half execution, stack/`stvec`/`sscratch` rebasing, direct-map activation, post-paging SBI/trap paths, and three-task timer-preemption stress.
- Phase 4.4.4.6: identity-map retirement is implemented; Host GCC/Clang tests and Clang RV64 compile/link pass. GNU RISC-V GCC/QEMU runtime acceptance is pending. The default M-mode regression path remains unchanged.
- Hardware target: CanMV-K230 V3.0. Board support is not claimed; the actual firmware handoff, hart ownership, DTB reservations, and C908 page-attribute behavior must be inspected first.

## Build and validation

```sh
make clean
make test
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
make test-memory
make test-rt
make test-stress
make test-special
make check-s-mode-image
make run-s-mode
```

See [development and validation](docs/development.md) for target coverage and acceptance criteria. `make run-s-mode` uses QEMU `virt` with the default OpenSBI firmware. Do not infer K230 compatibility from QEMU results.
