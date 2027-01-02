#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "arch/irq.h"
#include "arch/s_sync.h"
#include "arch/s_task.h"
#include "arch/s_timer.h"
#include "arch/trap.h"
#include "boot_vm.h"
#include "memory.h"
#include "sv39.h"
#include "vm_layout.h"

#define S_MODE_TASK_STACK_SIZE       4096U
#define S_MODE_TRAP_STACK_SIZE       4096U
#define S_MODE_TIMER_INTERVAL_TICKS  UINT64_C(100000)
#define S_MODE_JOB_PERIOD_TICKS      (S_MODE_TIMER_INTERVAL_TICKS * UINT64_C(4))
#define S_MODE_JOB_BUDGET_TICKS      S_MODE_TIMER_INTERVAL_TICKS
#define S_MODE_JOB_COUNT             UINT64_C(8)
#define S_MODE_EDF_CAPACITY_PERMILLE UINT64_C(800)

static _Alignas(16) uint8_t trap_stack[S_MODE_TRAP_STACK_SIZE];
static _Alignas(16) uint8_t task_a_stack[S_MODE_TASK_STACK_SIZE];
static _Alignas(16) uint8_t task_b_stack[S_MODE_TASK_STACK_SIZE];
static _Alignas(16) uint8_t task_c_stack[S_MODE_TASK_STACK_SIZE];
static _Alignas(16) uint8_t idle_stack[S_MODE_TASK_STACK_SIZE];
static ArchSTask task_a;
static ArchSTask task_b;
static ArchSTask task_c;
static ArchSTask idle_task;
static ArchSWaitQueue s_mode_wait_queue;
static ArchSSemaphore s_mode_semaphore;
static ArchSMutex s_mode_mutex;
static BootVmSpace boot_vm_space;
static uintptr_t s_mode_image_physical_start;
static uint64_t s_mode_satp_expected;
static volatile uint64_t task_a_progress;
static volatile uint64_t task_b_progress;
static volatile uint64_t task_c_progress;
static volatile bool task_a_finished;
static volatile bool task_b_finished;
static volatile bool task_c_finished;
static volatile uint64_t task_a_jobs;
static volatile uint64_t task_b_jobs;
static volatile uint64_t task_c_jobs;
static volatile bool task_a_wait_resumed;
static volatile bool task_b_wait_resumed;
static volatile bool wait_queue_wake_policy_passed;
static volatile bool task_a_semaphore_acquired;
static volatile bool task_b_semaphore_acquired;
static volatile bool task_a_mutex_released;
static volatile bool task_b_mutex_released;

extern uint8_t __s_mode_image_start[];
extern uint8_t __s_mode_boot_stack_bottom[];
extern uint8_t __s_mode_boot_stack_top[];
extern uint8_t __s_mode_image_end[];
extern uint8_t __s_mode_text_start[];
extern uint8_t __s_mode_text_end[];
extern uint8_t __s_mode_rodata_start[];
extern uint8_t __s_mode_rodata_end[];
extern uint8_t __s_mode_data_start[];
extern uint8_t __s_mode_data_end[];
extern uint8_t __s_mode_bss_start[];
extern uint8_t __s_mode_bss_end[];
extern void s_trap_entry(void);
extern void s_mode_sv39_activate(uint64_t satp, uintptr_t high_entry,
                                 uintptr_t high_stack, uintptr_t high_stvec,
                                 uintptr_t high_sscratch)
        __attribute__((noreturn));
extern void s_mode_sv39_high_entry(void) __attribute__((noreturn));

/* OpenSBI legacy console_putchar (EID 0x01), used only for bring-up output. */
static void s_mode_console_putc(char character)
{
        register uintptr_t a0 __asm__("a0") = (uintptr_t)(uint8_t)character;
        register uintptr_t a7 __asm__("a7") = UINT64_C(1);
        __asm__ volatile("ecall" : "+r"(a0) : "r"(a7) : "memory");
}

static void s_mode_console_write(const char* text)
{
        while (*text != '\0') {
                if (*text == '\n')
                        s_mode_console_putc('\r');
                s_mode_console_putc(*text++);
        }
}

static void s_mode_console_hex(uint64_t value)
{
        static const char digits[] = "0123456789abcdef";
        for (unsigned int shift = 60U;; shift -= 4U) {
                s_mode_console_putc(digits[(value >> shift) & UINT64_C(0xf)]);
                if (shift == 0U)
                        break;
        }
}

static void s_mode_console_metric(const char* label, uint64_t value)
{
        s_mode_console_write(label);
        s_mode_console_hex(value);
        s_mode_console_write(" ");
}

static _Noreturn void s_mode_fail(const char* message)
{
        s_mode_console_write("zclpos S-mode boot: FAIL: ");
        s_mode_console_write(message);
        s_mode_console_write("\n");
        for (;;)
                __asm__ volatile("wfi");
}

static bool s_mode_kernel_alias(uintptr_t physical_address,
                                uintptr_t* virtual_address_out)
{
        const uintptr_t image_start = (uintptr_t)__s_mode_image_start;
        const uintptr_t image_end = (uintptr_t)__s_mode_image_end;
        if (virtual_address_out == NULL || physical_address < image_start ||
            physical_address >= image_end)
                return false;

        const uint64_t offset = (uint64_t)(physical_address - image_start);
        if (UINT64_MAX - VM_LAYOUT_KERNEL_BASE < offset)
                return false;
        const uint64_t virtual_address = VM_LAYOUT_KERNEL_BASE + offset;
        if (virtual_address > UINTPTR_MAX ||
            !vm_layout_is_canonical(virtual_address))
                return false;
        *virtual_address_out = (uintptr_t)virtual_address;
        return true;
}

static bool s_mode_mapping_matches(const Sv39AddressSpace* space,
                                   uint64_t virtual_address,
                                   uintptr_t expected_physical,
                                   uint64_t expected_flags)
{
        Sv39Translation translation;
        return sv39_translate(space, virtual_address, &translation) &&
               translation.physical_address == expected_physical &&
               translation.flags == expected_flags;
}

static bool s_mode_transition_preflight(uint64_t satp_value,
                                        uintptr_t high_entry,
                                        uintptr_t high_stack,
                                        uintptr_t high_stvec,
                                        uintptr_t high_sscratch)
{
        const uintptr_t boot_stack_bottom =
                (uintptr_t)__s_mode_boot_stack_bottom;
        const uintptr_t boot_stack_top = (uintptr_t)__s_mode_boot_stack_top;
        const uintptr_t trap_stack_top =
                (uintptr_t)(trap_stack + sizeof(trap_stack));
        const uintptr_t entry_physical =
                (uintptr_t)(void (*)(void))s_mode_sv39_high_entry;
        const uintptr_t trap_physical = (uintptr_t)(void (*)(void))s_trap_entry;
        const uintptr_t root_physical =
                boot_vm_space.address_space.root_physical;
        const uint64_t satp_mode = satp_value >> 60U;

        MemoryInfo memory;
        if (!memory_get_info(&memory) || memory_direct_map_is_active() ||
            satp_mode != 8U ||
            (satp_value & ((UINT64_C(1) << 44U) - 1U)) !=
                    ((uint64_t)root_physical >> 12U) ||
            ((satp_value >> 44U) & UINT64_C(0xffff)) != 0U)
                return false;

        uint64_t current_satp;
        uint64_t current_sstatus;
        __asm__ volatile("csrr %0, satp" : "=r"(current_satp));
        __asm__ volatile("csrr %0, sstatus" : "=r"(current_sstatus));
        if ((current_satp >> 60U) != 0U || (current_sstatus & 2U) != 0U)
                return false;

        if (boot_stack_bottom >= boot_stack_top ||
            trap_stack_top < (uintptr_t)sizeof(uint64_t) ||
            !s_mode_mapping_matches(&boot_vm_space.address_space,
                                    (uint64_t)entry_physical, entry_physical,
                                    SV39_FLAG_READ | SV39_FLAG_EXEC) ||
            !s_mode_mapping_matches(&boot_vm_space.address_space,
                                    (uint64_t)trap_physical, trap_physical,
                                    SV39_FLAG_READ | SV39_FLAG_EXEC) ||
            !s_mode_mapping_matches(&boot_vm_space.address_space,
                                    (uint64_t)(boot_stack_top - 8U),
                                    boot_stack_top - 8U,
                                    SV39_FLAG_READ | SV39_FLAG_WRITE) ||
            !s_mode_mapping_matches(&boot_vm_space.address_space,
                                    (uint64_t)(trap_stack_top - 8U),
                                    trap_stack_top - 8U,
                                    SV39_FLAG_READ | SV39_FLAG_WRITE))
                return false;

        uintptr_t expected_entry;
        uintptr_t expected_stvec;
        uintptr_t expected_stack;
        uintptr_t expected_sscratch;
        if (!s_mode_kernel_alias(entry_physical, &expected_entry) ||
            !s_mode_kernel_alias(trap_physical, &expected_stvec) ||
            !s_mode_kernel_alias(boot_stack_top, &expected_stack) ||
            !s_mode_kernel_alias(trap_stack_top, &expected_sscratch) ||
            high_entry != expected_entry || high_stvec != expected_stvec ||
            high_stack != expected_stack ||
            high_sscratch != expected_sscratch ||
            !s_mode_mapping_matches(&boot_vm_space.address_space, high_entry,
                                    entry_physical,
                                    SV39_FLAG_READ | SV39_FLAG_EXEC) ||
            !s_mode_mapping_matches(&boot_vm_space.address_space, high_stvec,
                                    trap_physical,
                                    SV39_FLAG_READ | SV39_FLAG_EXEC) ||
            !s_mode_mapping_matches(&boot_vm_space.address_space,
                                    high_stack - 8U, boot_stack_top - 8U,
                                    SV39_FLAG_READ | SV39_FLAG_WRITE) ||
            !s_mode_mapping_matches(&boot_vm_space.address_space,
                                    high_sscratch - 8U, trap_stack_top - 8U,
                                    SV39_FLAG_READ | SV39_FLAG_WRITE))
                return false;

        /* Every page-table page is allocator-owned RAM and therefore direct-map
     eligible. Check the root explicitly before changing the PA->VA policy. */
        if (memory_phys_to_virt(root_physical, (size_t)SV39_PAGE_4K) !=
                    (void*)root_physical ||
            root_physical < memory.physical_base ||
            root_physical >= memory.physical_limit)
                return false;
        const uint64_t root_direct =
                VM_LAYOUT_DIRECT_MAP_BASE +
                (uint64_t)(root_physical - memory.physical_base);
        return s_mode_mapping_matches(&boot_vm_space.address_space, root_direct,
                                      root_physical,
                                      SV39_FLAG_READ | SV39_FLAG_WRITE);
}

static uintptr_t s_mode_linker_address_to_physical(uintptr_t address)
{
        /* Linker-symbol relocations follow the active PC-relative alias. Before
     paging they are PAs; from the high-half alias convert them back to PAs
     for the generic boot-VM validator. */
        if (address >= (uintptr_t)VM_LAYOUT_KERNEL_BASE &&
            address < (uintptr_t)VM_LAYOUT_KERNEL_LIMIT)
                return s_mode_image_physical_start +
                       (address - (uintptr_t)VM_LAYOUT_KERNEL_BASE);
        return address;
}

static BootVmKernelLayout s_mode_kernel_layout(void)
{
        return (BootVmKernelLayout){
                .image_start = s_mode_linker_address_to_physical(
                        (uintptr_t)__s_mode_image_start),
                .image_end = s_mode_linker_address_to_physical(
                        (uintptr_t)__s_mode_image_end),
                .text_start = s_mode_linker_address_to_physical(
                        (uintptr_t)__s_mode_text_start),
                .text_end = s_mode_linker_address_to_physical(
                        (uintptr_t)__s_mode_text_end),
                .rodata_start = s_mode_linker_address_to_physical(
                        (uintptr_t)__s_mode_rodata_start),
                .rodata_end = s_mode_linker_address_to_physical(
                        (uintptr_t)__s_mode_rodata_end),
                .data_start = s_mode_linker_address_to_physical(
                        (uintptr_t)__s_mode_data_start),
                .data_end = s_mode_linker_address_to_physical(
                        (uintptr_t)__s_mode_data_end),
                .bss_start = s_mode_linker_address_to_physical(
                        (uintptr_t)__s_mode_bss_start),
                .bss_end = s_mode_linker_address_to_physical(
                        (uintptr_t)__s_mode_bss_end),
        };
}

static void task_a_entry(void* argument)
{
        (void)argument;
        const ArchIrqState irq_state = arch_irq_save();
        arch_s_task_block(&s_mode_wait_queue);
        arch_irq_restore(irq_state);
        task_a_wait_resumed = true;
        if (!arch_s_semaphore_wait(&s_mode_semaphore))
                s_mode_fail("task A semaphore wait");
        task_a_semaphore_acquired = true;
        if (!arch_s_mutex_lock(&s_mode_mutex))
                s_mode_fail("task A mutex lock");
        arch_s_task_yield();
        if (!arch_s_mutex_unlock(&s_mode_mutex))
                s_mode_fail("task A mutex unlock");
        task_a_mutex_released = true;

        for (uint64_t job = 0; job < S_MODE_JOB_COUNT; ++job) {
                for (uint64_t work = 0; work < UINT64_C(2000); ++work)
                        ++task_a_progress;
                ++task_a_jobs;
                arch_s_task_job_complete();
        }
        task_a_finished = true;
        s_mode_console_putc('A');
}

static void task_b_entry(void* argument)
{
        (void)argument;
        const ArchIrqState irq_state = arch_irq_save();
        arch_s_task_block(&s_mode_wait_queue);
        arch_irq_restore(irq_state);
        task_b_wait_resumed = true;
        if (!arch_s_semaphore_wait(&s_mode_semaphore))
                s_mode_fail("task B semaphore wait");
        task_b_semaphore_acquired = true;
        if (!arch_s_mutex_lock(&s_mode_mutex))
                s_mode_fail("task B mutex lock");
        if (!arch_s_mutex_unlock(&s_mode_mutex))
                s_mode_fail("task B mutex unlock");
        task_b_mutex_released = true;

        for (uint64_t job = 0; job < S_MODE_JOB_COUNT; ++job) {
                for (uint64_t work = 0; work < UINT64_C(2000); ++work)
                        ++task_b_progress;
                ++task_b_jobs;
                arch_s_task_job_complete();
        }
        task_b_finished = true;
        s_mode_console_putc('B');
}

static void task_c_entry(void* argument)
{
        (void)argument;

        /* Equal-deadline EDF ties follow task registration order: A, then B. */
        const ArchIrqState wake_test_irq_state = arch_irq_save();
        const bool blocked_count_valid =
                arch_s_wait_queue_waiter_count(&s_mode_wait_queue) == 2U;
        const size_t wake_one_count =
                arch_s_wait_queue_wake_one(&s_mode_wait_queue);
        const bool wake_one_valid =
                wake_one_count == 1U &&
                arch_s_wait_queue_waiter_count(&s_mode_wait_queue) == 1U &&
                task_a.state == ARCH_S_TASK_READY &&
                task_b.state == ARCH_S_TASK_BLOCKED;
        const size_t wake_all_count =
                arch_s_wait_queue_wake_all(&s_mode_wait_queue);
        const bool wake_all_valid =
                wake_all_count == 1U &&
                arch_s_wait_queue_waiter_count(&s_mode_wait_queue) == 0U &&
                task_a.state == ARCH_S_TASK_READY &&
                task_b.state == ARCH_S_TASK_READY;
        wait_queue_wake_policy_passed = blocked_count_valid && wake_one_valid &&
                                        wake_all_valid;
        arch_irq_restore(wake_test_irq_state);
        if (!wait_queue_wake_policy_passed)
                s_mode_fail("wait queue FIFO wake-one/wake-all");
        arch_s_task_yield();
        if (!arch_s_semaphore_post(&s_mode_semaphore) ||
            !arch_s_semaphore_post(&s_mode_semaphore) ||
            arch_s_semaphore_waiter_count(&s_mode_semaphore) != 0U)
                s_mode_fail("semaphore post/wake");

        for (uint64_t job = 0; job < S_MODE_JOB_COUNT; ++job) {
                for (uint64_t work = 0; work < UINT64_C(2000); ++work)
                        ++task_c_progress;
                ++task_c_jobs;
                arch_s_task_job_complete();
        }
        task_c_finished = true;
        s_mode_console_putc('C');
}

static _Noreturn void idle_entry(void* argument)
{
        (void)argument;
        /* Stay idle across periodic releases; stop only after every task exits. */
        while (task_a.state != ARCH_S_TASK_DEAD ||
               task_b.state != ARCH_S_TASK_DEAD ||
               task_c.state != ARCH_S_TASK_DEAD)
                __asm__ volatile("wfi" ::: "memory");

        /* Freeze the measurement window before printing a consistent snapshot. */
        if (arch_s_timer_is_armed() && !arch_s_timer_stop())
                s_mode_fail("timer stop after stress workload");

        const bool tasks_finished = task_a_finished && task_b_finished &&
                                    task_c_finished;
        const bool wait_queue_valid =
                task_a_wait_resumed && task_b_wait_resumed &&
                wait_queue_wake_policy_passed &&
                arch_s_wait_queue_waiter_count(&s_mode_wait_queue) == 0U;
        const bool semaphore_valid =
                task_a_semaphore_acquired && task_b_semaphore_acquired &&
                arch_s_semaphore_waiter_count(&s_mode_semaphore) == 0U;
        const bool mutex_valid = task_a_mutex_released &&
                                 task_b_mutex_released &&
                                 arch_s_mutex_owner(&s_mode_mutex) == NULL &&
                                 arch_s_mutex_waiter_count(&s_mode_mutex) == 0U;
        const bool progress_valid = task_a_progress != 0U &&
                                    task_b_progress != 0U &&
                                    task_c_progress != 0U;
        const bool dispatch_coverage = task_a.dispatch_count != 0U &&
                                       task_b.dispatch_count != 0U &&
                                       task_c.dispatch_count != 0U;
        const bool runtime_valid =
                task_a.runtime_ticks != 0U && task_b.runtime_ticks != 0U &&
                task_c.runtime_ticks != 0U && task_a.max_run_ticks != 0U &&
                task_b.max_run_ticks != 0U && task_c.max_run_ticks != 0U;
        const bool scheduler_valid = arch_s_timer_ticks() != 0U &&
                                     arch_s_scheduler_context_switch_count() !=
                                             0U;
        RtReservation reservation_a = { 0 };
        RtReservation reservation_b = { 0 };
        RtReservation reservation_c = { 0 };
        const bool reservation_stats_valid =
                arch_s_scheduler_get_reservation(&task_a, &reservation_a) &&
                arch_s_scheduler_get_reservation(&task_b, &reservation_b) &&
                arch_s_scheduler_get_reservation(&task_c, &reservation_c);
        const bool jobs_valid =
                reservation_stats_valid &&
                reservation_a.completed_jobs == S_MODE_JOB_COUNT &&
                reservation_b.completed_jobs == S_MODE_JOB_COUNT &&
                reservation_c.completed_jobs == S_MODE_JOB_COUNT &&
                reservation_a.deadline_misses == 0U &&
                reservation_b.deadline_misses == 0U &&
                reservation_c.deadline_misses == 0U &&
                reservation_a.budget_exhaustions == 0U &&
                reservation_b.budget_exhaustions == 0U &&
                reservation_c.budget_exhaustions == 0U;
        const bool pass = tasks_finished && wait_queue_valid &&
                          semaphore_valid && mutex_valid && progress_valid &&
                          dispatch_coverage && runtime_valid &&
                          scheduler_valid && jobs_valid;

        s_mode_console_write("\nzclpos S-mode EDF: ");
        s_mode_console_write(pass ? "PASS" : "FAIL");
        s_mode_console_write(" wait-queue=");
        s_mode_console_write(wait_queue_valid ? "PASS" : "FAIL");
        s_mode_console_write(" semaphore=");
        s_mode_console_write(semaphore_valid ? "PASS" : "FAIL");
        s_mode_console_write(" mutex=");
        s_mode_console_write(mutex_valid ? "PASS" : "FAIL");
        s_mode_console_write(" task-exit=");
        s_mode_console_write(tasks_finished ? "PASS" : "FAIL");
        s_mode_console_write(" progress=");
        s_mode_console_write(progress_valid ? "PASS" : "FAIL");
        s_mode_console_write(" job-lifecycle=");
        s_mode_console_write(jobs_valid ? "PASS" : "FAIL");
        s_mode_console_write(" dispatch-coverage=");
        s_mode_console_write(dispatch_coverage ? "PASS" : "FAIL");
        s_mode_console_write(" runtime-accounting=");
        s_mode_console_write(runtime_valid ? "PASS\n" : "FAIL\n");

        s_mode_console_metric("timer-ticks=", arch_s_timer_ticks());
        s_mode_console_metric("missed-periods=", arch_s_timer_missed_periods());
        s_mode_console_metric("max-lateness=", arch_s_timer_max_lateness());
        s_mode_console_metric("total-lateness=", arch_s_timer_total_lateness());
        s_mode_console_metric("max-jitter=", arch_s_timer_max_jitter());
        s_mode_console_metric("switches=",
                              arch_s_scheduler_context_switch_count());
        s_mode_console_metric("timer-switches=",
                              arch_s_scheduler_preemption_count());
        s_mode_console_metric("max-decision=",
                              arch_s_scheduler_max_decision_ticks());
        s_mode_console_metric("total-decision=",
                              arch_s_scheduler_total_decision_ticks());
        s_mode_console_metric("decision-samples=",
                              arch_s_scheduler_decision_count());
        s_mode_console_write("\n");

        s_mode_console_metric("utilization-permille=",
                              arch_s_scheduler_edf_utilization_permille());
        s_mode_console_metric("release-A=", reservation_a.released_jobs);
        s_mode_console_metric("complete-A=", reservation_a.completed_jobs);
        s_mode_console_metric("budget-exhaust-A=",
                              reservation_a.budget_exhaustions);
        s_mode_console_metric("deadline-miss-A=",
                              reservation_a.deadline_misses);
        s_mode_console_write("\n");
        s_mode_console_metric("release-B=", reservation_b.released_jobs);
        s_mode_console_metric("complete-B=", reservation_b.completed_jobs);
        s_mode_console_metric("budget-exhaust-B=",
                              reservation_b.budget_exhaustions);
        s_mode_console_metric("deadline-miss-B=",
                              reservation_b.deadline_misses);
        s_mode_console_write("\n");
        s_mode_console_metric("release-C=", reservation_c.released_jobs);
        s_mode_console_metric("complete-C=", reservation_c.completed_jobs);
        s_mode_console_metric("budget-exhaust-C=",
                              reservation_c.budget_exhaustions);
        s_mode_console_metric("deadline-miss-C=",
                              reservation_c.deadline_misses);
        s_mode_console_write("\n");
        s_mode_console_metric("dispatch-A=", task_a.dispatch_count);
        s_mode_console_metric("dispatch-B=", task_b.dispatch_count);
        s_mode_console_metric("dispatch-C=", task_c.dispatch_count);
        s_mode_console_write("\n");
        s_mode_console_metric("jobs-A=", task_a_jobs);
        s_mode_console_metric("jobs-B=", task_b_jobs);
        s_mode_console_metric("jobs-C=", task_c_jobs);
        s_mode_console_write("\n");
        s_mode_console_metric("runtime-A=", task_a.runtime_ticks);
        s_mode_console_metric("runtime-B=", task_b.runtime_ticks);
        s_mode_console_metric("runtime-C=", task_c.runtime_ticks);
        s_mode_console_write("\n");
        s_mode_console_metric("max-slice-A=", task_a.max_run_ticks);
        s_mode_console_metric("max-slice-B=", task_b.max_run_ticks);
        s_mode_console_metric("max-slice-C=", task_c.max_run_ticks);
        s_mode_console_write("\n");

        for (;;)
                __asm__ volatile("wfi");
}

static _Noreturn void s_mode_start_scheduler(void)
{
        const uintptr_t trap_stack_top =
                (uintptr_t)(trap_stack + sizeof(trap_stack));
        /* All runtime pointers are created here, after high-half execution. */
        arch_s_trap_init(trap_stack_top);
        if (!arch_s_scheduler_init())
                s_mode_fail("scheduler init");
        if (!arch_s_wait_queue_init(&s_mode_wait_queue) ||
            !arch_s_semaphore_init(&s_mode_semaphore, 0U) ||
            !arch_s_mutex_init(&s_mode_mutex))
                s_mode_fail("synchronization primitive init");
        if (!arch_s_task_init(&task_a, task_a_stack, sizeof(task_a_stack),
                              task_a_entry, NULL) ||
            !arch_s_task_init(&task_b, task_b_stack, sizeof(task_b_stack),
                              task_b_entry, NULL) ||
            !arch_s_task_init(&task_c, task_c_stack, sizeof(task_c_stack),
                              task_c_entry, NULL) ||
            !arch_s_task_init(&idle_task, idle_stack, sizeof(idle_stack),
                              idle_entry, NULL))
                s_mode_fail("task frame init");
        if (!arch_s_scheduler_add_task(&task_a) ||
            !arch_s_scheduler_add_task(&task_b) ||
            !arch_s_scheduler_add_task(&task_c) ||
            !arch_s_scheduler_set_idle_task(&idle_task))
                s_mode_fail("scheduler task registration");

        if (!arch_s_scheduler_enable_edf(S_MODE_EDF_CAPACITY_PERMILLE,
                                         S_MODE_JOB_PERIOD_TICKS))
                s_mode_fail("EDF scheduler init");
        if (!arch_s_task_set_reservation(&task_a, S_MODE_JOB_PERIOD_TICKS,
                                         S_MODE_JOB_BUDGET_TICKS) ||
            !arch_s_task_set_reservation(&task_b, S_MODE_JOB_PERIOD_TICKS,
                                         S_MODE_JOB_BUDGET_TICKS) ||
            !arch_s_task_set_reservation(&task_c, S_MODE_JOB_PERIOD_TICKS,
                                         S_MODE_JOB_BUDGET_TICKS))
                s_mode_fail("EDF reservation admission");
        uint64_t now;
        if (!arch_s_timer_read_time(&now) ||
            now > UINT64_MAX - S_MODE_TIMER_INTERVAL_TICKS ||
            !arch_s_timer_init_deadline(now + S_MODE_TIMER_INTERVAL_TICKS))
                s_mode_fail("SBI TIME event-driven init");
        if (!arch_s_scheduler_enable_timer_preemption())
                s_mode_fail("scheduler timer-preemption enable");

        s_mode_console_write(
                "zclpos: starting S-mode EDF and synchronization test\n");
        arch_s_scheduler_start();
}

_Noreturn void s_mode_sv39_high_entry(void)
{
        uintptr_t current_pc;
        uintptr_t current_sp;
        uintptr_t current_stvec;
        uintptr_t current_sscratch;
        uint64_t current_satp;
        __asm__ volatile("auipc %0, 0" : "=r"(current_pc));
        __asm__ volatile("mv %0, sp" : "=r"(current_sp));
        __asm__ volatile("csrr %0, stvec" : "=r"(current_stvec));
        __asm__ volatile("csrr %0, sscratch" : "=r"(current_sscratch));
        __asm__ volatile("csrr %0, satp" : "=r"(current_satp));

        /* These linker/static addresses are already high aliases in this
     function: PC-relative relocations inherit the executing alias. */
        const uintptr_t high_boot_bottom =
                (uintptr_t)__s_mode_boot_stack_bottom;
        const uintptr_t high_boot_top = (uintptr_t)__s_mode_boot_stack_top;
        const uintptr_t high_trap_top =
                (uintptr_t)(trap_stack + sizeof(trap_stack));
        const uintptr_t high_trap_entry =
                (uintptr_t)(void (*)(void))s_trap_entry;
        const uintptr_t high_image_start = (uintptr_t)__s_mode_image_start;
        const uintptr_t high_image_end = (uintptr_t)__s_mode_image_end;
        if (current_satp != s_mode_satp_expected ||
            (current_satp >> 60U) != 8U || current_pc < high_image_start ||
            current_pc >= high_image_end || current_sp <= high_boot_bottom ||
            current_sp > high_boot_top || current_stvec != high_trap_entry ||
            current_sscratch != high_trap_top)
                s_mode_fail("Sv39 high-half transition verification");

        if (!memory_direct_map_activate() || !memory_direct_map_is_active())
                s_mode_fail("direct-map activation");

        MemoryInfo memory;
        if (!memory_get_info(&memory))
                s_mode_fail("post-paging memory info");
        const uintptr_t root_physical =
                boot_vm_space.address_space.root_physical;
        const uintptr_t root_virtual_expected =
                (uintptr_t)VM_LAYOUT_DIRECT_MAP_BASE +
                (root_physical - memory.physical_base);
        void* root_virtual =
                memory_phys_to_virt(root_physical, (size_t)SV39_PAGE_4K);
        if ((uintptr_t)root_virtual != root_virtual_expected ||
            !sv39_validate(&boot_vm_space.address_space))
                s_mode_fail("post-paging page-table direct-map access");

        const BootVmKernelLayout kernel_layout = s_mode_kernel_layout();
        const BootVmPlatform platform = { 0 };
        if (!boot_vm_validate(&boot_vm_space, &kernel_layout, &platform))
                s_mode_fail("post-paging boot-map validation");

        const uintptr_t probe_page = memory_page_alloc();
        if (probe_page == 0U)
                s_mode_fail("post-paging page allocation");
        volatile uint64_t* probe = (volatile uint64_t*)memory_phys_to_virt(
                probe_page, sizeof(uint64_t));
        const uint64_t probe_value = UINT64_C(0x5356394143544956);
        if (probe == NULL)
                s_mode_fail("post-paging PA-to-VA conversion");
        *probe = probe_value;
        if (*probe != probe_value || !memory_page_free(probe_page))
                s_mode_fail("post-paging direct-map read/write");

        /* Retire low aliases only after all runtime state has moved high and the
     physical allocator/page-table walker use the active direct map. */
        if (!boot_vm_retire_identity(&boot_vm_space, &kernel_layout))
                s_mode_fail("identity-map retirement");
        __asm__ volatile("sfence.vma zero, zero" ::: "memory");

        uintptr_t retired_pc;
        uintptr_t retired_sp;
        uintptr_t retired_stvec;
        uintptr_t retired_sscratch;
        uint64_t retired_satp;
        uint64_t retired_sstatus;
        __asm__ volatile("auipc %0, 0" : "=r"(retired_pc));
        __asm__ volatile("mv %0, sp" : "=r"(retired_sp));
        __asm__ volatile("csrr %0, stvec" : "=r"(retired_stvec));
        __asm__ volatile("csrr %0, sscratch" : "=r"(retired_sscratch));
        __asm__ volatile("csrr %0, satp" : "=r"(retired_satp));
        __asm__ volatile("csrr %0, sstatus" : "=r"(retired_sstatus));
        if (retired_satp != s_mode_satp_expected ||
            (retired_sstatus & 2U) != 0U || retired_pc < high_image_start ||
            retired_pc >= high_image_end || retired_sp <= high_boot_bottom ||
            retired_sp > high_boot_top ||
            retired_stvec != (uintptr_t)(void (*)(void))s_trap_entry ||
            retired_sscratch != (uintptr_t)(trap_stack + sizeof(trap_stack)) ||
            !boot_vm_validate_retired(&boot_vm_space, &kernel_layout,
                                      &platform))
                s_mode_fail(
                        "post-retirement high-half or page-table validation");

        const uintptr_t retired_probe_page = memory_page_alloc();
        if (retired_probe_page == 0U)
                s_mode_fail("post-retirement page allocation");
        volatile uint64_t* retired_probe =
                (volatile uint64_t*)memory_phys_to_virt(retired_probe_page,
                                                        sizeof(uint64_t));
        if (retired_probe == NULL) {
                (void)memory_page_free(retired_probe_page);
                s_mode_fail("post-retirement PA-to-VA conversion");
        }
        *retired_probe = UINT64_C(0x5245544952454456);
        if (*retired_probe != UINT64_C(0x5245544952454456) ||
            !memory_page_free(retired_probe_page))
                s_mode_fail("post-retirement direct-map read/write");

        s_mode_console_write(
                "zclpos: Sv39 active PASS mode=Sv39 high-half=PASS ");
        s_mode_console_write("direct-map=PASS page-table-walk=PASS\n");
        s_mode_console_write(
                "zclpos: identity-map retirement PASS low-aliases=0 ");
        s_mode_console_write("high-half=PASS direct-map=PASS sfence=PASS\n");
        s_mode_console_write("zclpos: post-retirement SBI console=PASS ");
        s_mode_console_write("trap-vector=PASS trap-stack=PASS\n");
        s_mode_start_scheduler();
}

_Noreturn void s_mode_main(uintptr_t hart_id, const void* dtb)
{
        if (hart_id != 0U)
                s_mode_fail("unsupported hart id");
        if (dtb == NULL || (((uintptr_t)dtb & 7U) != 0U))
                s_mode_fail("missing or unaligned DTB pointer");

        s_mode_console_write("zclpos: OpenSBI S-mode entry\n");

        const uintptr_t image_start = (uintptr_t)__s_mode_image_start;
        const uintptr_t image_end = (uintptr_t)__s_mode_image_end;
        s_mode_image_physical_start = image_start;
        if (!memory_init((uintptr_t)dtb, image_start, image_end))
                s_mode_fail("FDT or physical memory initialization");

        MemoryInfo memory;
        if (!memory_get_info(&memory))
                s_mode_fail("memory info unavailable");
        if (!memory.fdt_reserved_memory_present ||
            memory.fdt_reserved_memory_regions == 0U ||
            memory.fdt_reserved_memory_ram_regions == 0U)
                s_mode_fail("OpenSBI firmware reservations missing from FDT");

        s_mode_console_write("zclpos: memory init PASS banks=");
        s_mode_console_hex(memory.memory_banks);
        s_mode_console_write(" reserved-memory=");
        s_mode_console_hex(memory.fdt_reserved_memory_regions);
        s_mode_console_write(" reserved-in-ram=");
        s_mode_console_hex(memory.fdt_reserved_memory_ram_regions);
        s_mode_console_write(" no-map=");
        s_mode_console_hex(memory.fdt_reserved_memory_no_map_regions);
        s_mode_console_write(" managed-pages=");
        s_mode_console_hex(memory.managed_pages);
        s_mode_console_write(" free-pages=");
        s_mode_console_hex(memory.free_pages);
        s_mode_console_write("\n");
        for (size_t index = 0; index < memory_get_firmware_reservation_count();
             ++index) {
                MemoryReservation reservation;
                if (!memory_get_firmware_reservation(index, &reservation))
                        s_mode_fail("firmware reservation query");
                s_mode_console_write("zclpos: firmware-reserved base=");
                s_mode_console_hex((uint64_t)reservation.physical_base);
                s_mode_console_write(" size=");
                s_mode_console_hex(reservation.size);
                s_mode_console_write("\n");
        }

        const BootVmKernelLayout kernel_layout = s_mode_kernel_layout();
        const BootVmPlatform platform = { 0 };
        if (!boot_vm_build(&boot_vm_space, &kernel_layout, &platform))
                s_mode_fail("Sv39 boot page-table construction");

        BootVmInfo vm_info;
        uint64_t satp_value;
        if (!boot_vm_get_info(&boot_vm_space, &vm_info) ||
            !sv39_build_satp(&boot_vm_space.address_space, 0U, &satp_value))
                s_mode_fail("Sv39 page-table validation or SATP preparation");

        uintptr_t high_entry;
        uintptr_t high_stack;
        uintptr_t high_stvec;
        uintptr_t high_sscratch;
        if (!s_mode_kernel_alias(
                    (uintptr_t)(void (*)(void))s_mode_sv39_high_entry,
                    &high_entry) ||
            !s_mode_kernel_alias((uintptr_t)__s_mode_boot_stack_top,
                                 &high_stack) ||
            !s_mode_kernel_alias((uintptr_t)(void (*)(void))s_trap_entry,
                                 &high_stvec) ||
            !s_mode_kernel_alias((uintptr_t)(trap_stack + sizeof(trap_stack)),
                                 &high_sscratch) ||
            !s_mode_transition_preflight(satp_value, high_entry, high_stack,
                                         high_stvec, high_sscratch))
                s_mode_fail("Sv39 activation preflight");

        s_mode_console_write("zclpos: Sv39 page tables PASS identity-pages=");
        s_mode_console_hex(vm_info.identity_pages);
        s_mode_console_write(" kernel-pages=");
        s_mode_console_hex(vm_info.kernel_pages);
        s_mode_console_write(" direct-map-pages=");
        s_mode_console_hex(vm_info.direct_map_pages);
        s_mode_console_write(" table-pages=");
        s_mode_console_hex(vm_info.page_table_pages);
        s_mode_console_write(" leaves=");
        s_mode_console_hex(vm_info.leaf_entries);
        s_mode_console_write(" satp=");
        s_mode_console_hex(satp_value);
        s_mode_console_write(" preflight=PASS\n");
        s_mode_satp_expected = satp_value;
        s_mode_console_write(
                "zclpos: activating Sv39; identity mapping retained\n");

        s_mode_sv39_activate(satp_value, high_entry, high_stack, high_stvec,
                             high_sscratch);
}
