CROSS   ?= riscv64-unknown-elf-
HOST_CC ?= gcc
CC      := $(CROSS)gcc
OBJDUMP := $(CROSS)objdump
QEMU    ?= qemu-system-riscv64

TARGET  ?= kernel.elf
BUILD   ?= build
S_MODE_BUILD ?= build-s-mode
S_MODE_TARGET ?= kernel-s-mode.elf
S_MODE_CC ?= $(CC)
S_MODE_ARCH_FLAGS ?= $(ARCH_FLAGS)
STRESS_PREEMPTIONS ?= 3
TIMER_INTERVAL ?= 1000000
BUILD_TAG ?= gnu-c23-regression
PRIVILEGE ?= M
PLATFORM ?= qemu_virt
PRIVILEGE_FLAGS := -DZCLPOS_PRIVILEGE_$(PRIVILEGE)=1
ifneq ($(PRIVILEGE),M)
$(error The complete kernel runtime is still M-mode; S-mode boot is not implemented)
endif

ARCH_FLAGS := -march=rv64imac_zicsr -mabi=lp64 -mcmodel=medany -mno-relax
COMMON_FLAGS := $(ARCH_FLAGS) -std=gnu23 -ffreestanding -fno-builtin \
  -fno-stack-protector -fno-pie -fno-pic -fno-common \
  -fno-asynchronous-unwind-tables -fno-unwind-tables -msmall-data-limit=0 \
  -Wall -Wextra -Wconversion -Wshadow -Wstrict-prototypes
CFLAGS  ?= -O2 -g
CFLAGS  += $(COMMON_FLAGS) $(PRIVILEGE_FLAGS)
ASFLAGS := $(ARCH_FLAGS) -ffreestanding -fno-pie -fno-pic
LDFLAGS := -nostdlib -nostartfiles -nodefaultlibs -no-pie \
  -Wl,--no-relax -Wl,-T,linker.ld -Wl,-Map,$(BUILD)/kernel.map

.PHONY: all run test test-special test-stress test-rt test-memory \
        test-memory-host test-heap-host test-rt-scheduler-host test-sv39-host test-vm-layout-host \
        check-s-trap-handler check-s-trap-handler-link \
        test-boot-vm-host test-hal-host test-s-trap-abi-host test-s-trap-dispatch-host test-s-task-scheduler-host test-s-task-single-host test-s-task-cooperative-host test-s-scheduler-stress-host test-s-task-edf-host test-s-task-edf-deadline-host test-s-task-edf-idle-account-host test-s-task-wait-queue-host test-s-timer-math-host check-s-trap-asm \
        check-s-trap-link check-s-mode-image run-s-mode test-host test-qemu test-s-mode debug disasm clean check-tools
all: $(TARGET)

$(BUILD):
	mkdir -p $@

$(BUILD)/start.o: arch/riscv/mode_m/entry.S | $(BUILD)
	$(CC) $(ASFLAGS) -c $< -o $@

$(BUILD)/trap.o: arch/riscv/mode_m/trap.S | $(BUILD)
	$(CC) $(ASFLAGS) -c $< -o $@

$(BUILD)/switch.o: arch/riscv/mode_m/context_switch.S | $(BUILD)
	$(CC) $(ASFLAGS) -c $< -o $@

$(BUILD)/register_test.o: tests/asm/register_context.S | $(BUILD)
	$(CC) $(ASFLAGS) -c $< -o $@

$(BUILD)/interrupt_test.o: tests/asm/timer_interrupt.S | $(BUILD)
	$(CC) $(ASFLAGS) -c $< -o $@

$(BUILD)/exception_test.o: tests/asm/exception_recovery.S | $(BUILD)
	$(CC) $(ASFLAGS) -c $< -o $@


$(BUILD)/arch_irq.o: src/arch/riscv/irq.c include/arch/irq.h | $(BUILD)
	$(CC) $(CFLAGS) -Iinclude -c $< -o $@

$(BUILD)/sbi.o: src/sbi.c include/sbi.h | $(BUILD)
	$(CC) $(CFLAGS) -Iinclude -c $< -o $@

$(BUILD)/platform.o: src/platform/$(PLATFORM)/platform.c include/platform.h \
                       include/boot_vm.h include/sv39.h include/vm_layout.h | $(BUILD)
	$(CC) $(CFLAGS) -Iinclude -c $< -o $@

$(BUILD)/memory.o: src/memory.c include/memory.h | $(BUILD)
	$(CC) $(CFLAGS) -Iinclude -c $< -o $@

$(BUILD)/sv39.o: src/sv39.c include/sv39.h include/memory.h include/arch/irq.h | $(BUILD)
	$(CC) $(CFLAGS) -Iinclude -c $< -o $@

$(BUILD)/boot_vm.o: src/boot_vm.c include/boot_vm.h include/sv39.h \
                    include/memory.h include/vm_layout.h | $(BUILD)
	$(CC) $(CFLAGS) -Iinclude -c $< -o $@

$(BUILD)/heap.o: src/heap.c include/heap.h include/memory.h include/slab.h include/arch/irq.h | $(BUILD)
	$(CC) $(CFLAGS) -Iinclude -c $< -o $@

$(BUILD)/slab.o: src/slab.c include/slab.h include/memory.h include/arch/irq.h | $(BUILD)
	$(CC) $(CFLAGS) -Iinclude -c $< -o $@

$(BUILD)/memops.o: src/memops.c include/memops.h | $(BUILD)
	$(CC) $(CFLAGS) -Iinclude -c $< -o $@

$(BUILD)/rt_scheduler.o: src/rt_scheduler.c include/rt_scheduler.h | $(BUILD)
	$(CC) $(CFLAGS) -Iinclude -c $< -o $@

$(BUILD)/main.o: src/main.c include/memory.h include/heap.h include/memops.h \
                 include/slab.h include/sv39.h include/boot_vm.h \
                 include/arch/irq.h include/platform.h include/rt_scheduler.h | $(BUILD)
	$(CC) $(CFLAGS) -Iinclude -DOS_BUILD_TAG='"$(BUILD_TAG)"' \
	  -DOS_STRESS_PREEMPTIONS=$(STRESS_PREEMPTIONS) \
	  -DOS_TIMER_INTERVAL=$(TIMER_INTERVAL) -c $< -o $@

$(TARGET): $(BUILD)/start.o $(BUILD)/trap.o $(BUILD)/switch.o \
           $(BUILD)/register_test.o $(BUILD)/interrupt_test.o \
           $(BUILD)/exception_test.o $(BUILD)/memory.o $(BUILD)/sv39.o \
           $(BUILD)/boot_vm.o $(BUILD)/arch_irq.o $(BUILD)/sbi.o \
           $(BUILD)/platform.o $(BUILD)/heap.o $(BUILD)/slab.o $(BUILD)/memops.o $(BUILD)/rt_scheduler.o $(BUILD)/main.o linker.ld
	$(CC) $(ARCH_FLAGS) $(LDFLAGS) -o $@ \
	  $(BUILD)/start.o $(BUILD)/trap.o $(BUILD)/switch.o \
	  $(BUILD)/register_test.o $(BUILD)/interrupt_test.o \
          $(BUILD)/exception_test.o $(BUILD)/memory.o $(BUILD)/sv39.o \
          $(BUILD)/boot_vm.o $(BUILD)/arch_irq.o $(BUILD)/sbi.o \
	  $(BUILD)/platform.o $(BUILD)/heap.o $(BUILD)/slab.o $(BUILD)/memops.o $(BUILD)/rt_scheduler.o $(BUILD)/main.o -lgcc

run: $(TARGET)
	$(QEMU) -machine virt -bios none -kernel $(TARGET) -nographic

# The same deterministic boot-time regression suite, under an explicit target.
test: check-tools $(TARGET)
	$(QEMU) -machine virt -bios none -kernel $(TARGET) -nographic

# Memory-boundary, stack-guard, and synchronous-exception regression suite.
test-special:
	$(MAKE) BUILD=build-special TARGET=kernel-special.elf \
	  STRESS_PREEMPTIONS=3 TIMER_INTERVAL=1000000 \
	  BUILD_TAG=gnu-c23-special test

# 10,000 timer preemptions per task, with a 1 ms timer interval.
# Separate output paths prevent mixing stress and baseline objects.
test-stress:
	$(MAKE) BUILD=build-stress TARGET=kernel-stress.elf \
	  STRESS_PREEMPTIONS=10000 TIMER_INTERVAL=10000 \
	  BUILD_TAG=gnu-c23-stress test

# EDF reservation/budget/replenishment/idle-path demonstration.
test-rt:
	$(MAKE) BUILD=build-rt TARGET=kernel-rt.elf \
	  STRESS_PREEMPTIONS=3 TIMER_INTERVAL=100000 \
	  BUILD_TAG=gnu-c23-rt-scheduler test

# FDT discovery, RAM reservation, and physical page-frame allocator checks.
test-memory:
	$(MAKE) BUILD=build-memory TARGET=kernel-memory.elf \
	  STRESS_PREEMPTIONS=3 TIMER_INTERVAL=1000000 \
	  BUILD_TAG=gnu-c23-memory test

# Native host-side synthetic-DTB test for the parser and allocator invariants.
test-memory-host:
	mkdir -p build-host
	$(HOST_CC) -std=gnu23 -O2 -Wall -Wextra -Wconversion -Wshadow \
	  -Wstrict-prototypes -Werror -Iinclude src/arch/riscv/irq.c \
	  src/memory.c src/sv39.c src/boot_vm.c \
	  src/heap.c src/slab.c src/platform/qemu_virt/platform.c \
	  tests/host_memory_test.c -o build-host/memory-test
	build-host/memory-test

test-hal-host:
	mkdir -p build-host
	$(HOST_CC) -std=gnu23 -O2 -Wall -Wextra -Wconversion -Wshadow \
	  -Wstrict-prototypes -Werror -Iinclude src/arch/riscv/irq.c \
	  src/sbi.c tests/host_hal_test.c -o build-host/hal-test
	build-host/hal-test

test-heap-host: test-memory-host

test-rt-scheduler-host:
	mkdir -p build-host
	$(HOST_CC) -std=gnu23 -O2 -Wall -Wextra -Wconversion -Wshadow \
	  -Wstrict-prototypes -Werror -Iinclude src/rt_scheduler.c \
	  tests/host_rt_scheduler_test.c -o build-host/rt-scheduler-test
	build-host/rt-scheduler-test


# Host-side validation of the fixed Sv39 virtual-address reservations.
test-vm-layout-host:
	mkdir -p build-host
	$(HOST_CC) -std=gnu23 -O2 -Wall -Wextra -Wconversion -Wshadow \
	  -Wstrict-prototypes -Werror -Iinclude tests/host_vm_layout_test.c \
	  -o build-host/vm-layout-test
	build-host/vm-layout-test

# Focused entry point for the Sv39 portion of the combined memory fixture.
test-sv39-host: test-memory-host

test-boot-vm-host: test-memory-host

debug: $(TARGET)
	$(QEMU) -machine virt -bios none -kernel $(TARGET) -nographic -S -s

disasm: $(TARGET)
	$(OBJDUMP) -d -S $(TARGET) > $(BUILD)/kernel.dis
	@echo "反汇编已写入 $(BUILD)/kernel.dis"

check-tools:
	@command -v $(CC) >/dev/null || { echo "缺少交叉编译器：$(CC)"; exit 1; }
	@command -v $(QEMU) >/dev/null || { echo "缺少 QEMU：$(QEMU)"; exit 1; }

clean:
	rm -rf $(BUILD) $(TARGET) build-stress kernel-stress.elf build-special kernel-special.elf build-rt kernel-rt.elf build-memory kernel-memory.elf build-host $(S_MODE_BUILD) $(S_MODE_TARGET)

# Host-side ABI/layout check for the independent S-mode trap frame.
test-s-trap-abi-host:
	mkdir -p build-host
	$(HOST_CC) -std=gnu23 -O2 -Wall -Wextra -Wconversion -Wshadow \
	  -Wstrict-prototypes -Werror -Iinclude src/arch/riscv/strap.c \
	  tests/host_s_trap_abi_test.c -o build-host/s-trap-abi-test
	build-host/s-trap-abi-test

test-s-trap-dispatch-host:
	mkdir -p build-host
	$(HOST_CC) -std=gnu23 -O2 -Wall -Wextra -Wconversion -Wshadow \
	  -Wstrict-prototypes -Werror -Iinclude src/arch/riscv/strap.c \
	  tests/host_s_trap_dispatch_test.c -o build-host/s-trap-dispatch-test
	build-host/s-trap-dispatch-test

test-s-task-scheduler-host:
	mkdir -p build-host
	$(HOST_CC) -std=gnu23 -O2 -falign-functions=2 -Wall -Wextra -Wconversion -Wshadow \
	  -Wstrict-prototypes -Werror -Iinclude src/arch/riscv/irq.c \
	  src/arch/riscv/strap.c \
	  src/arch/riscv/s_task.c src/rt_scheduler.c tests/host_s_task_scheduler_test.c \
	  -o build-host/s-task-scheduler-test
	build-host/s-task-scheduler-test

test-s-task-single-host:
	mkdir -p build-host
	$(HOST_CC) -std=gnu23 -O2 -falign-functions=2 -Wall -Wextra -Wconversion -Wshadow \
	  -Wstrict-prototypes -Werror -Iinclude src/arch/riscv/irq.c \
	  src/arch/riscv/strap.c \
	  src/arch/riscv/s_task.c src/rt_scheduler.c tests/host_s_task_single_test.c \
	  -o build-host/s-task-single-test
	build-host/s-task-single-test

test-s-task-cooperative-host:
	mkdir -p build-host
	$(HOST_CC) -std=gnu23 -O2 -falign-functions=2 -Wall -Wextra -Wconversion -Wshadow \
	  -Wstrict-prototypes -Werror -Iinclude src/arch/riscv/irq.c \
	  src/arch/riscv/strap.c \
	  src/arch/riscv/s_task.c src/rt_scheduler.c tests/host_s_task_cooperative_test.c \
	  -o build-host/s-task-cooperative-test
	build-host/s-task-cooperative-test

test-s-scheduler-stress-host:
	mkdir -p build-host
	$(HOST_CC) -std=gnu23 -O2 -falign-functions=2 -Wall -Wextra -Wconversion -Wshadow \
	  -Wstrict-prototypes -Werror -Iinclude src/arch/riscv/irq.c \
	  src/arch/riscv/strap.c \
	  src/arch/riscv/s_task.c src/rt_scheduler.c tests/host_s_scheduler_stress_test.c \
	  -o build-host/s-scheduler-stress-test
	build-host/s-scheduler-stress-test

test-s-task-edf-host:
	mkdir -p build-host
	$(HOST_CC) -std=gnu23 -O2 -falign-functions=2 -Wall -Wextra -Wconversion -Wshadow \
	  -Wstrict-prototypes -Werror -Iinclude src/arch/riscv/irq.c \
	  src/arch/riscv/strap.c \
	  src/arch/riscv/s_task.c src/rt_scheduler.c tests/host_s_task_edf_test.c \
	  -o build-host/s-task-edf-test
	build-host/s-task-edf-test

test-s-task-edf-deadline-host:
	mkdir -p build-host
	$(HOST_CC) -std=gnu23 -O2 -falign-functions=2 -Wall -Wextra -Wconversion -Wshadow \
	  -Wstrict-prototypes -Werror -Iinclude src/arch/riscv/irq.c \
	  src/arch/riscv/strap.c \
	  src/arch/riscv/s_task.c src/rt_scheduler.c tests/host_s_task_edf_deadline_test.c \
	  -o build-host/s-task-edf-deadline-test
	build-host/s-task-edf-deadline-test

test-s-task-edf-idle-account-host:
	mkdir -p build-host
	$(HOST_CC) -std=gnu23 -O2 -falign-functions=2 -Wall -Wextra -Wconversion -Wshadow \
	  -Wstrict-prototypes -Werror -Iinclude src/arch/riscv/irq.c \
	  src/arch/riscv/strap.c \
	  src/arch/riscv/s_task.c src/rt_scheduler.c tests/host_s_task_edf_idle_account_test.c \
	  -o build-host/s-task-edf-idle-account-test
	build-host/s-task-edf-idle-account-test

test-s-task-wait-queue-host:
	mkdir -p build-host
	$(HOST_CC) -std=gnu23 -O2 -falign-functions=2 -Wall -Wextra -Wconversion -Wshadow \
	  -Wstrict-prototypes -Werror -Iinclude src/arch/riscv/irq.c \
	  src/arch/riscv/strap.c src/arch/riscv/s_task.c src/rt_scheduler.c \
	  tests/host_s_task_wait_queue_test.c -o build-host/s-task-wait-queue-test
	$(HOST_CC) -std=gnu23 -O2 -falign-functions=2 -Wall -Wextra -Wconversion -Wshadow \
	  -Wstrict-prototypes -Werror -Iinclude src/arch/riscv/irq.c \
	  src/arch/riscv/strap.c src/arch/riscv/s_task.c src/arch/riscv/s_sync.c \
	  src/rt_scheduler.c tests/host_s_sync_test.c -o build-host/s-sync-test
	$(HOST_CC) -std=gnu23 -O2 -falign-functions=2 -Wall -Wextra -Wconversion -Wshadow \
	  -Wstrict-prototypes -Werror -Iinclude src/arch/riscv/irq.c \
	  src/arch/riscv/strap.c src/arch/riscv/s_task.c src/rt_scheduler.c \
	  tests/host_s_task_edf_wait_queue_test.c -o build-host/s-task-edf-wait-queue-test
	build-host/s-task-wait-queue-test
	build-host/s-task-edf-wait-queue-test
	build-host/s-sync-test

test-s-timer-math-host:
	mkdir -p build-host
	$(HOST_CC) -std=gnu23 -O2 -Wall -Wextra -Wconversion -Wshadow \
	  -Wstrict-prototypes -Werror -Iinclude tests/host_s_timer_math_test.c \
	  -o build-host/s-timer-math-test
	build-host/s-timer-math-test

# Aggregate Host suite; individual targets remain available for focused runs.
test-host: test-memory-host test-hal-host test-rt-scheduler-host test-vm-layout-host \
           test-s-trap-abi-host test-s-trap-dispatch-host \
           test-s-task-scheduler-host test-s-task-single-host \
           test-s-task-cooperative-host test-s-scheduler-stress-host \
           test-s-task-edf-host test-s-task-edf-deadline-host \
           test-s-task-edf-idle-account-host test-s-task-wait-queue-host \
           test-s-timer-math-host

# Full M-mode QEMU regression set; high-frequency stress remains separate.
test-qemu:
	$(MAKE) test-memory
	$(MAKE) test-rt
	$(MAKE) test-special

# Assemble and link-smoke-test the S-mode trap entry without adding it to M-mode.
$(BUILD)/strap.o: arch/riscv/mode_s/trap.S | $(BUILD)
	$(CC) $(ASFLAGS) -c $< -o $@

$(BUILD)/s_trap_link_stub.o: tests/s_trap_link_stub.c include/arch/trap.h | $(BUILD)
	$(CC) $(CFLAGS) -Iinclude -c $< -o $@

check-s-trap-asm: $(BUILD)/strap.o

# Compile the real S-mode C dispatcher separately; it is not part of M-mode.
$(BUILD)/strap_handler.o: src/arch/riscv/strap.c include/arch/trap.h | $(BUILD)
	$(CC) $(CFLAGS) -Iinclude -c $< -o $@

$(BUILD)/s_task.o: src/arch/riscv/s_task.c include/arch/s_task.h include/arch/s_timer.h include/arch/trap.h include/rt_scheduler.h | $(BUILD)
	$(CC) $(CFLAGS) -Iinclude -c $< -o $@

$(BUILD)/s_timer.o: src/arch/riscv/s_timer.c include/arch/s_timer.h include/sbi.h | $(BUILD)
	$(CC) $(CFLAGS) -Iinclude -c $< -o $@

check-s-trap-handler: $(BUILD)/strap_handler.o $(BUILD)/s_task.o $(BUILD)/s_timer.o $(BUILD)/sbi.o $(BUILD)/strap.o
	@echo "S-mode trap dispatcher, timer backend, scheduler, and assembly compile: PASS (run-s-mode required for runtime)"

check-s-trap-handler-link: $(BUILD)/strap.o $(BUILD)/strap_handler.o $(BUILD)/s_task.o $(BUILD)/s_timer.o $(BUILD)/sbi.o
	$(CC) $(ARCH_FLAGS) -nostdlib \
	  -Wl,--no-relax -Wl,-Ttext=0x80200000 -Wl,-e,arch_s_trap_init \
	  -o $(BUILD)/s-trap-handler-link.elf $^

check-s-trap-link: $(BUILD)/strap.o $(BUILD)/s_trap_link_stub.o
	$(CC) $(ARCH_FLAGS) -nostdlib \
	  -Wl,--no-relax -Wl,-Ttext=0x80200000 -Wl,-e,arch_s_trap_init \
	  -o $(BUILD)/s-trap-link.elf $^

# Separate QEMU virt + OpenSBI S-mode payload. This never changes the M-mode default.
$(S_MODE_BUILD):
	mkdir -p $@

$(S_MODE_BUILD)/s_mode_start.o: arch/riscv/mode_s/entry.S | $(S_MODE_BUILD)
	$(S_MODE_CC) $(S_MODE_ARCH_FLAGS) -ffreestanding -fno-pie -fno-pic -c $< -o $@

$(S_MODE_BUILD)/s_mode_trap.o: arch/riscv/mode_s/trap.S | $(S_MODE_BUILD)
	$(S_MODE_CC) $(S_MODE_ARCH_FLAGS) -ffreestanding -fno-pie -fno-pic -c $< -o $@

$(S_MODE_BUILD)/s_mode_vm.o: arch/riscv/mode_s/vm_transition.S | $(S_MODE_BUILD)
	$(S_MODE_CC) $(S_MODE_ARCH_FLAGS) -ffreestanding -fno-pie -fno-pic -c $< -o $@

$(S_MODE_BUILD)/s_mode_boot.o: src/arch/riscv/s_mode_boot.c include/arch/s_task.h include/arch/s_sync.h include/arch/s_timer.h include/arch/trap.h include/boot_vm.h include/memory.h include/sv39.h include/vm_layout.h | $(S_MODE_BUILD)
	$(S_MODE_CC) $(S_MODE_ARCH_FLAGS) $(COMMON_FLAGS) -DZCLPOS_PRIVILEGE_S=1 -Iinclude -c $< -o $@

$(S_MODE_BUILD)/s_mode_sbi.o: src/sbi.c include/sbi.h | $(S_MODE_BUILD)
	$(S_MODE_CC) $(S_MODE_ARCH_FLAGS) $(COMMON_FLAGS) -DZCLPOS_PRIVILEGE_S=1 -Iinclude -c $< -o $@

$(S_MODE_BUILD)/s_mode_timer.o: src/arch/riscv/s_timer.c src/arch/riscv/s_timer_math.h include/arch/s_timer.h include/sbi.h | $(S_MODE_BUILD)
	$(S_MODE_CC) $(S_MODE_ARCH_FLAGS) $(COMMON_FLAGS) -DZCLPOS_PRIVILEGE_S=1 -Iinclude -c $< -o $@

$(S_MODE_BUILD)/s_mode_dispatch.o: src/arch/riscv/strap.c include/arch/trap.h | $(S_MODE_BUILD)
	$(S_MODE_CC) $(S_MODE_ARCH_FLAGS) $(COMMON_FLAGS) -DZCLPOS_PRIVILEGE_S=1 -Iinclude -c $< -o $@

$(S_MODE_BUILD)/s_mode_task.o: src/arch/riscv/s_task.c include/arch/s_task.h include/arch/s_timer.h include/arch/trap.h include/rt_scheduler.h | $(S_MODE_BUILD)
	$(S_MODE_CC) $(S_MODE_ARCH_FLAGS) $(COMMON_FLAGS) -DZCLPOS_PRIVILEGE_S=1 -Iinclude -c $< -o $@

$(S_MODE_BUILD)/s_mode_sync.o: src/arch/riscv/s_sync.c include/arch/s_sync.h include/arch/s_task.h include/arch/irq.h | $(S_MODE_BUILD)
	$(S_MODE_CC) $(S_MODE_ARCH_FLAGS) $(COMMON_FLAGS) -DZCLPOS_PRIVILEGE_S=1 -Iinclude -c $< -o $@

$(S_MODE_BUILD)/s_mode_irq.o: src/arch/riscv/irq.c include/arch/irq.h | $(S_MODE_BUILD)
	$(S_MODE_CC) $(S_MODE_ARCH_FLAGS) $(COMMON_FLAGS) -DZCLPOS_PRIVILEGE_S=1 -Iinclude -c $< -o $@

$(S_MODE_BUILD)/s_mode_memory.o: src/memory.c include/memory.h include/vm_layout.h | $(S_MODE_BUILD)
	$(S_MODE_CC) $(S_MODE_ARCH_FLAGS) $(COMMON_FLAGS) -DZCLPOS_PRIVILEGE_S=1 -Iinclude -c $< -o $@

$(S_MODE_BUILD)/s_mode_sv39.o: src/sv39.c include/sv39.h include/memory.h include/arch/irq.h | $(S_MODE_BUILD)
	$(S_MODE_CC) $(S_MODE_ARCH_FLAGS) $(COMMON_FLAGS) -DZCLPOS_PRIVILEGE_S=1 -Iinclude -c $< -o $@

$(S_MODE_BUILD)/s_mode_boot_vm.o: src/boot_vm.c include/boot_vm.h include/sv39.h include/memory.h include/vm_layout.h | $(S_MODE_BUILD)
	$(S_MODE_CC) $(S_MODE_ARCH_FLAGS) $(COMMON_FLAGS) -DZCLPOS_PRIVILEGE_S=1 -Iinclude -c $< -o $@

$(S_MODE_BUILD)/s_mode_memops.o: src/memops.c include/memops.h | $(S_MODE_BUILD)
	$(S_MODE_CC) $(S_MODE_ARCH_FLAGS) $(COMMON_FLAGS) -DZCLPOS_PRIVILEGE_S=1 -Iinclude -c $< -o $@


$(S_MODE_BUILD)/s_mode_rt_scheduler.o: src/rt_scheduler.c include/rt_scheduler.h | $(S_MODE_BUILD)
	$(S_MODE_CC) $(S_MODE_ARCH_FLAGS) $(COMMON_FLAGS) -DZCLPOS_PRIVILEGE_S=1 -Iinclude -c $< -o $@

$(S_MODE_TARGET): $(S_MODE_BUILD)/s_mode_start.o $(S_MODE_BUILD)/s_mode_trap.o \
                  $(S_MODE_BUILD)/s_mode_vm.o \
                  $(S_MODE_BUILD)/s_mode_boot.o $(S_MODE_BUILD)/s_mode_dispatch.o \
                  $(S_MODE_BUILD)/s_mode_task.o $(S_MODE_BUILD)/s_mode_sync.o $(S_MODE_BUILD)/s_mode_sbi.o \
                  $(S_MODE_BUILD)/s_mode_timer.o $(S_MODE_BUILD)/s_mode_irq.o \
                  $(S_MODE_BUILD)/s_mode_memory.o $(S_MODE_BUILD)/s_mode_sv39.o \
                  $(S_MODE_BUILD)/s_mode_boot_vm.o $(S_MODE_BUILD)/s_mode_memops.o \
                  $(S_MODE_BUILD)/s_mode_rt_scheduler.o s_mode_linker.ld
	$(S_MODE_CC) $(S_MODE_ARCH_FLAGS) -nostdlib -nostartfiles -nodefaultlibs -no-pie \
	  -Wl,--no-relax -Wl,-T,s_mode_linker.ld \
	  -Wl,-Map,$(S_MODE_BUILD)/kernel-s-mode.map -o $@ \
	  $(S_MODE_BUILD)/s_mode_start.o $(S_MODE_BUILD)/s_mode_trap.o \
	  $(S_MODE_BUILD)/s_mode_vm.o $(S_MODE_BUILD)/s_mode_boot.o $(S_MODE_BUILD)/s_mode_dispatch.o \
	  $(S_MODE_BUILD)/s_mode_task.o $(S_MODE_BUILD)/s_mode_sync.o $(S_MODE_BUILD)/s_mode_sbi.o \
	  $(S_MODE_BUILD)/s_mode_timer.o $(S_MODE_BUILD)/s_mode_irq.o \
	  $(S_MODE_BUILD)/s_mode_memory.o $(S_MODE_BUILD)/s_mode_sv39.o \
	  $(S_MODE_BUILD)/s_mode_boot_vm.o $(S_MODE_BUILD)/s_mode_memops.o \
	  $(S_MODE_BUILD)/s_mode_rt_scheduler.o

check-s-mode-image: $(S_MODE_TARGET)
	@echo "S-mode OpenSBI payload compile/link: PASS (Sv39 activation trampoline linked; run-s-mode required for runtime validation)"

run-s-mode: check-s-mode-image
	$(QEMU) -machine virt -bios default -kernel $(S_MODE_TARGET) -nographic

test-s-mode: run-s-mode
