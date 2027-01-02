#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "arch/irq.h"
#include "boot_vm.h"
#include "heap.h"
#include "memops.h"
#include "memory.h"
#include "platform.h"
#include "rt_scheduler.h"
#include "slab.h"
#include "sv39.h"

/* zclpos: ISO C23 freestanding kernel for QEMU virt / RV64 M-mode. */

#ifndef OS_TIMER_INTERVAL
#define OS_TIMER_INTERVAL UINT64_C(1000000)
#endif
#define INTERVAL OS_TIMER_INTERVAL

#ifndef OS_STRESS_PREEMPTIONS
#define OS_STRESS_PREEMPTIONS UINT64_C(3)
#endif
#define MSTATUS_TASK  UINT64_C(0x0000000a00001880)
#define CAUSE_M_ECALL UINT64_C(0xb)
#define MSTATUS_MIE   (UINT64_C(1) << 3)

#ifndef OS_BUILD_TAG
#define OS_BUILD_TAG "manual"
#endif
static const char build_tag[] = OS_BUILD_TAG;

enum : uint64_t {
        SYS_YIELD = 0,
        SYS_TICKS = 1,
        SYS_RESERVE_WINDOW = 2,
        SYS_RESERVE_RT = 3,
        SYS_RT_COMPLETE = 4,
};

#define ARG_SENTINEL UINT64_C(0xDEAD)
#define EBUSY        ((uint64_t)(int64_t)-16)
#define EINVAL       ((uint64_t)(int64_t)-22)

enum { WINDOW_SLOTS = 3, TASK_COUNT = 2, IDLE_TASK = TASK_COUNT };

#define BW_CAPACITY       UINT64_C(1000)
#define PERIOD_MAX        (UINT64_C(1) << 32)
#define STACK_WORDS       1024
#define STACK_GUARD_WORDS 2
#define IDLE_STACK_WORDS  256
#define IDLE_CANARY_LOW   UINT64_C(0x5a434c504f534944)
#define IDLE_CANARY_HIGH  UINT64_C(0x5a434c504f534945)
#define RT_PERIOD_A       (INTERVAL * UINT64_C(10))
#define RT_BUDGET_A       (INTERVAL * UINT64_C(2))
#define RT_PERIOD_B       (INTERVAL * UINT64_C(8))
#define RT_BUDGET_B       (INTERVAL * UINT64_C(3))
_Static_assert(INTERVAL > 0, "timer interval must be non-zero");
_Static_assert(INTERVAL <= PERIOD_MAX / 10, "RT period exceeds PERIOD_MAX");
#define STACK_CANARY_A0 UINT64_C(0x5a434c504f534130)
#define STACK_CANARY_A1 UINT64_C(0x5a434c504f534131)
#define STACK_CANARY_A2 UINT64_C(0x5a434c504f534132)
#define STACK_CANARY_A3 UINT64_C(0x5a434c504f534133)
#define STACK_CANARY_B0 UINT64_C(0x5a434c504f534230)
#define STACK_CANARY_B1 UINT64_C(0x5a434c504f534231)
#define STACK_CANARY_B2 UINT64_C(0x5a434c504f534232)
#define STACK_CANARY_B3 UINT64_C(0x5a434c504f534233)

typedef struct {
        uint64_t period;
        uint64_t budget;
        uint64_t deadline;
} Window;

_Static_assert(sizeof(Window) == 24, "Window ABI must be 24 bytes");

static Window windows[WINDOW_SLOTS];

/* Privilege-specific adapter state around the shared EDF policy core. */
static RtScheduler runtime_scheduler;
static bool runtime_initialized;
static uint64_t runtime_dispatches;
static uint64_t runtime_idle_entries;

#define CHARGE_BW_CONST(budget, period) \
        (((budget) * BW_CAPACITY + (period) - 1) / (period))
_Static_assert(CHARGE_BW_CONST(300, 1000) == 300, "bandwidth rounding 1");
_Static_assert(CHARGE_BW_CONST(1, 2000) == 1, "bandwidth rounds upward");
_Static_assert(CHARGE_BW_CONST(1999, 2000) == 1000, "bandwidth cap");

static inline uint64_t charge_bw(uint64_t budget, uint64_t period)
{
        return (budget * BW_CAPACITY + period - 1) / period;
}

/* Called only from trap context with MIE=0; windows is exclusive. */
static uint64_t admit(uint64_t period, uint64_t budget, uint64_t deadline)
{
        if (period == 0 || budget == 0 || deadline == 0)
                return EINVAL;
        if (budget > deadline || deadline > period)
                return EINVAL;
        if (period > PERIOD_MAX)
                return EINVAL;

        uint64_t used = 0;
        size_t free_slot = WINDOW_SLOTS;
        for (size_t i = 0; i < WINDOW_SLOTS; ++i) {
                const Window w = windows[i];
                if (w.period == 0) {
                        if (free_slot == WINDOW_SLOTS)
                                free_slot = i;
                } else {
                        used += charge_bw(w.budget, w.period);
                }
        }
        if (free_slot == WINDOW_SLOTS)
                return EBUSY;

        const uint64_t need = charge_bw(budget, period);
        if (used + need > BW_CAPACITY)
                return EBUSY;

        windows[free_slot] = (Window){ .period = period,
                                       .budget = budget,
                                       .deadline = deadline };
        return 0;
}

/* Assembly-visible trap frame. Keep field order and offsets in sync with
 * trap.S. */
typedef struct {
        uint64_t ra, t0, t1, t2;
        uint64_t a0, a1, a2, a3, a4, a5, a6, a7;
        uint64_t t3, t4, t5, t6;
        uint64_t mepc, mstatus;
} TrapFrame;

_Static_assert(sizeof(TrapFrame) == 144, "TrapFrame size mismatch");
_Static_assert(offsetof(TrapFrame, a0) == 32, "TrapFrame.a0 offset mismatch");
_Static_assert(offsetof(TrapFrame, a1) == 40, "TrapFrame.a1 offset mismatch");
_Static_assert(offsetof(TrapFrame, a2) == 48, "TrapFrame.a2 offset mismatch");
_Static_assert(offsetof(TrapFrame, a7) == 88, "TrapFrame.a7 offset mismatch");
_Static_assert(offsetof(TrapFrame, mepc) == 128,
               "TrapFrame.mepc offset mismatch");
_Static_assert(offsetof(TrapFrame, mstatus) == 136,
               "TrapFrame.mstatus offset mismatch");

typedef struct {
        uint64_t ra, sp;
        uint64_t s0, s1, s2, s3, s4, s5;
        uint64_t s6, s7, s8, s9, s10, s11;
} TaskContext;

_Static_assert(sizeof(TaskContext) == 112, "TaskContext size mismatch");

static _Alignas(16) uint64_t task0_stack[STACK_WORDS];
static _Alignas(16) uint64_t task1_stack[STACK_WORDS];
static _Alignas(16) uint64_t idle_stack[IDLE_STACK_WORDS];
static uint64_t bss_zero_probe[8];
static bool memory_layout_passed;
static BootVmSpace boot_vm_space;
static TaskContext contexts[TASK_COUNT + 1];
static TaskContext boot_context;
static _Atomic uint64_t ticks;
static _Atomic size_t current_task;

/* Read directly by interrupt_test.S; aligned 64-bit loads are atomic on RV64.
 */
_Atomic uint64_t timer_preemptions[TASK_COUNT];
static _Atomic bool task_finished[TASK_COUNT];
static _Atomic bool task_passed[TASK_COUNT];
static _Atomic bool summary_printed;
static _Atomic uint64_t exception_probe_armed[TASK_COUNT];
static _Atomic uint64_t exception_probe_seen[TASK_COUNT];
static _Atomic uint64_t exception_probe_cause[TASK_COUNT];
static _Atomic uint64_t exception_probe_pc[TASK_COUNT];
static _Atomic uint64_t exception_probe_length[TASK_COUNT];
static _Atomic uint64_t exception_probe_expected_cause[TASK_COUNT];
static _Atomic uintptr_t exception_probe_expected_pc[TASK_COUNT];
static _Atomic bool fatal_trap_seen;

/* Internal kernel services are called directly by kernel threads. */
static uint64_t kernel_service_yield(void);
static uint64_t kernel_service_ticks(void);
static uint64_t kernel_service_reserve_window(uint64_t period, uint64_t budget,
                                              uint64_t deadline);
static uint64_t kernel_service_reserve_rt(uint64_t period, uint64_t budget,
                                          uint64_t deadline);
static uint64_t kernel_service_rt_complete(void);
static void schedule(bool voluntary_yield);

extern void trap_entry(void);
extern void trap_restore(void);
extern void switch_to(TaskContext* from, const TaskContext* to);
extern uint64_t test_callee_saved(void);
extern uint64_t test_interrupt_saved(uint64_t task_id,
                                     uint64_t required_preemptions);
extern void test_illegal_instruction16(void);
extern void test_load_access_fault(void);
extern void test_store_access_fault(void);
extern const char exception_probe_fault_pc16[];
extern const char exception_probe_resume_pc16[];
extern const char exception_probe_load_fault_pc[];
extern const char exception_probe_load_resume_pc[];
extern const char exception_probe_store_fault_pc[];
extern const char exception_probe_store_resume_pc[];
extern char __bss_start[];
extern char __bss_end[];
extern char __kernel_start[];
extern char __kernel_end[];
extern char __kernel_image_start[];
extern char __kernel_image_end[];
extern char __text_start[];
extern char __text_end[];
extern char __rodata_start[];
extern char __rodata_end[];
extern char __data_start[];
extern char __data_end[];
extern _Noreturn void task_a_start(void);
extern _Noreturn void task_b_start(void);

static inline void kputc(uint8_t c)
{
        platform_console_putc(c);
}

static void kputs(const char* s)
{
        while (*s != '\0')
                kputc((uint8_t)*s++);
}

static void kputhex(uint64_t value)
{
        static const char digits[] = "0123456789abcdef";
        kputs("0x");
        for (int shift = 60; shift >= 0; shift -= 4)
                kputc((uint8_t)digits[(value >> (unsigned)shift) & 0x0f]);
}

static bool runtime_all_reserved(void)
{
        return rt_scheduler_all_reserved(&runtime_scheduler);
}

/* Runtime state is owned by the shared policy core; this adapter supplies the
 * platform clock and retains the existing M-mode diagnostic contract.
 */
static uint64_t runtime_reserve(size_t task_id, uint64_t period,
                                uint64_t budget, uint64_t deadline)
{
        if (!runtime_initialized) {
                rt_scheduler_init(&runtime_scheduler, TASK_COUNT, BW_CAPACITY,
                                  PERIOD_MAX);
                runtime_initialized = true;
        }

        const RtSchedulerResult result = rt_scheduler_reserve(
                &runtime_scheduler, task_id, period, budget, deadline);
        if (result != RT_SCHEDULER_OK)
                return (uint64_t)(int64_t)result;

        if (runtime_all_reserved() && !runtime_scheduler.active) {
                const uint64_t now = platform_clocksource_read();
                if (rt_scheduler_start(&runtime_scheduler, now) !=
                    RT_SCHEDULER_OK)
                        return EINVAL;
                runtime_dispatches = 0;
                runtime_idle_entries = 0;

                const uint64_t util_a = rt_scheduler_charge_permille(
                        runtime_scheduler.tasks[0].budget,
                        runtime_scheduler.tasks[0].period);
                const uint64_t util_b = rt_scheduler_charge_permille(
                        runtime_scheduler.tasks[1].budget,
                        runtime_scheduler.tasks[1].period);
                kputs("RT scheduler=EDF ACTIVE utilization-permille=");
                kputhex(util_a + util_b);
                kputs(" (A=");
                kputhex(util_a);
                kputs(" B=");
                kputhex(util_b);
                kputs(")\n");
                kputs("RT policy=implicit-deadline one-reservation-per-task\n");
        }
        return 0;
}

static void runtime_account_current(size_t current, uint64_t now)
{
        if (!runtime_scheduler.active)
                return;
        const uint64_t previous_budget =
                current < TASK_COUNT ?
                        runtime_scheduler.tasks[current].remaining_budget :
                        0;
        rt_scheduler_account(&runtime_scheduler, current, now);
        if (current < TASK_COUNT && previous_budget != 0 &&
            runtime_scheduler.tasks[current].remaining_budget == 0 &&
            runtime_scheduler.tasks[current].budget_exhaustions == 1) {
                kputs("RT budget-exhausted task=");
                kputc(current == 0 ? 'A' : 'B');
                kputc('\n');
        }
}

/* A completed job retains its task context and waits for periodic release. */
static uint64_t runtime_complete_current(size_t task_id, uint64_t now)
{
        const RtSchedulerResult result =
                rt_scheduler_complete(&runtime_scheduler, task_id, now);
        if (result != RT_SCHEDULER_OK)
                return (uint64_t)(int64_t)result;
        if (runtime_scheduler.tasks[task_id].completed_jobs == 1) {
                kputs("RT job-complete task=");
                kputc(task_id == 0 ? 'A' : 'B');
                kputc('\n');
        }
        return 0;
}

/* Deadline misses remain fail-stop, matching the established M-mode policy. */
static void runtime_refresh_releases(uint64_t now)
{
        uint64_t released_before[TASK_COUNT];
        for (size_t i = 0; i < TASK_COUNT; ++i)
                released_before[i] = runtime_scheduler.tasks[i].released_jobs;

        const uint64_t missed = rt_scheduler_refresh(&runtime_scheduler, now);
        for (size_t i = 0; i < TASK_COUNT; ++i) {
                if ((missed & (UINT64_C(1) << i)) != 0) {
                        kputs("RT deadline-miss task=");
                        kputc(i == 0 ? 'A' : 'B');
                        kputs(" action=disabled\n");
                } else if (runtime_scheduler.tasks[i].released_jobs >
                                   released_before[i] &&
                           released_before[i] == 1) {
                        kputs("RT replenished task=");
                        kputc(i == 0 ? 'A' : 'B');
                        kputc('\n');
                }
        }
}

static size_t runtime_pick_next(size_t current, bool voluntary_yield)
{
        return rt_scheduler_pick(&runtime_scheduler, current, voluntary_yield);
}

/* Multiplex budget-end and period-release events onto the single mtimecmp. */
static void runtime_rearm_timer(uint64_t now, size_t next_task)
{
        const uint64_t next_event = rt_scheduler_next_event(
                &runtime_scheduler, now, next_task, INTERVAL);
        platform_clockevent_set_deadline(next_event);
}

/* Keep a complete report line together if a timer interrupt arrives. */
static uintptr_t irq_save(void)
{
        return arch_irq_save();
}

static void irq_restore(uintptr_t old_status)
{
        arch_irq_restore(old_status);
}

static uint64_t read_mstatus(void)
{
        uint64_t value;
        __asm__ volatile("csrr %0, mstatus" : "=r"(value));
        return value;
}

static uintptr_t stack_top(const uint64_t* base)
{
        const uintptr_t end = (uintptr_t)base + STACK_WORDS * sizeof(uint64_t);
        const uintptr_t guard_bytes = STACK_GUARD_WORDS * sizeof(uint64_t);
        return (end - guard_bytes) & ~(uintptr_t)0x0f;
}

static uintptr_t idle_stack_top(void)
{
        const uintptr_t end =
                (uintptr_t)idle_stack + IDLE_STACK_WORDS * sizeof(uint64_t);
        return (end - 2U * sizeof(uint64_t)) & ~(uintptr_t)0x0f;
}

static bool stack_guards_ok(size_t task_id)
{
        if (task_id == IDLE_TASK)
                return idle_stack[0] == IDLE_CANARY_LOW &&
                       idle_stack[IDLE_STACK_WORDS - 1] == IDLE_CANARY_HIGH;
        if (task_id >= TASK_COUNT)
                return false;
        const uint64_t* stack = task_id == 0 ? task0_stack : task1_stack;
        if (task_id == 0) {
                return stack[0] == STACK_CANARY_A0 &&
                       stack[1] == STACK_CANARY_A1 &&
                       stack[STACK_WORDS - 2] == STACK_CANARY_A2 &&
                       stack[STACK_WORDS - 1] == STACK_CANARY_A3;
        }
        return stack[0] == STACK_CANARY_B0 && stack[1] == STACK_CANARY_B1 &&
               stack[STACK_WORDS - 2] == STACK_CANARY_B2 &&
               stack[STACK_WORDS - 1] == STACK_CANARY_B3;
}

static bool task_stack_pointer_ok(size_t task_id, uintptr_t sp)
{
        if (task_id == IDLE_TASK) {
                const uintptr_t low = (uintptr_t)idle_stack + sizeof(uint64_t);
                const uintptr_t high = idle_stack_top();
                return (sp & (uintptr_t)0x0f) == 0 && sp >= low && sp <= high;
        }
        if (task_id >= TASK_COUNT)
                return false;
        const uint64_t* stack = task_id == 0 ? task0_stack : task1_stack;
        const uintptr_t low =
                (uintptr_t)stack + STACK_GUARD_WORDS * sizeof(uint64_t);
        const uintptr_t high = stack_top(stack);
        return (sp & (uintptr_t)0x0f) == 0 && sp >= low && sp <= high;
}

static bool trap_frame_ok(size_t task_id, const TrapFrame* frame)
{
        uintptr_t low;
        uintptr_t high;
        if (task_id == IDLE_TASK) {
                low = (uintptr_t)idle_stack + sizeof(uint64_t);
                high = idle_stack_top();
        } else {
                if (task_id >= TASK_COUNT)
                        return false;
                const uint64_t* stack = task_id == 0 ? task0_stack :
                                                       task1_stack;
                low = (uintptr_t)stack + STACK_GUARD_WORDS * sizeof(uint64_t);
                high = stack_top(stack);
        }
        const uintptr_t address = (uintptr_t)frame;
        return (address & (uintptr_t)0x0f) == 0 && address >= low &&
               address <= high && sizeof(*frame) <= high - address;
}

/* Verify BSS clearing, stack separation, and writable usable-edge words. */
static bool test_memory_boundaries(void)
{
        const uintptr_t bss_begin = (uintptr_t)__bss_start;
        const uintptr_t bss_end = (uintptr_t)__bss_end;
        if (bss_begin > bss_end || (bss_begin & 7U) != 0 || (bss_end & 7U) != 0)
                return false;

        volatile uint64_t* zero_probe = bss_zero_probe;
        for (size_t i = 0; i < 8; ++i)
                if (zero_probe[i] != 0)
                        return false;

        const uintptr_t a_begin = (uintptr_t)task0_stack;
        const uintptr_t b_begin = (uintptr_t)task1_stack;
        const uintptr_t idle_begin = (uintptr_t)idle_stack;
        const uintptr_t bytes = sizeof(task0_stack);
        const uintptr_t idle_bytes = sizeof(idle_stack);
        if ((a_begin & 15U) != 0 || (b_begin & 15U) != 0 ||
            (idle_begin & 15U) != 0 ||
            (a_begin < b_begin + bytes && b_begin < a_begin + bytes) ||
            (a_begin < idle_begin + idle_bytes &&
             idle_begin < a_begin + bytes) ||
            (b_begin < idle_begin + idle_bytes && idle_begin < b_begin + bytes))
                return false;

        /* Probe the first and last usable words without touching guard words. */
        volatile uint64_t* a_low = &task0_stack[STACK_GUARD_WORDS];
        volatile uint64_t* a_high =
                &task0_stack[STACK_WORDS - STACK_GUARD_WORDS - 1];
        volatile uint64_t* b_low = &task1_stack[STACK_GUARD_WORDS];
        volatile uint64_t* b_high =
                &task1_stack[STACK_WORDS - STACK_GUARD_WORDS - 1];
        const uint64_t old_a_low = *a_low, old_a_high = *a_high;
        const uint64_t old_b_low = *b_low, old_b_high = *b_high;
        *a_low = UINT64_C(0xa11ce001);
        *a_high = UINT64_C(0xa11ce002);
        *b_low = UINT64_C(0xb11ce001);
        *b_high = UINT64_C(0xb11ce002);
        const bool ok = *a_low == UINT64_C(0xa11ce001) &&
                        *a_high == UINT64_C(0xa11ce002) &&
                        *b_low == UINT64_C(0xb11ce001) &&
                        *b_high == UINT64_C(0xb11ce002);
        volatile uint64_t* idle_low = &idle_stack[1];
        volatile uint64_t* idle_high = &idle_stack[IDLE_STACK_WORDS - 2];
        const uint64_t old_idle_low = *idle_low, old_idle_high = *idle_high;
        *idle_low = UINT64_C(0x1d1e0001);
        *idle_high = UINT64_C(0x1d1e0002);
        const bool idle_ok = *idle_low == UINT64_C(0x1d1e0001) &&
                             *idle_high == UINT64_C(0x1d1e0002);
        *idle_low = old_idle_low;
        *idle_high = old_idle_high;
        *a_low = old_a_low;
        *a_high = old_a_high;
        *b_low = old_b_low;
        *b_high = old_b_high;
        return ok && idle_ok;
}

static void stack_guards_init(void)
{
        idle_stack[0] = IDLE_CANARY_LOW;
        idle_stack[IDLE_STACK_WORDS - 1] = IDLE_CANARY_HIGH;
        task0_stack[0] = STACK_CANARY_A0;
        task0_stack[1] = STACK_CANARY_A1;
        task0_stack[STACK_WORDS - 2] = STACK_CANARY_A2;
        task0_stack[STACK_WORDS - 1] = STACK_CANARY_A3;
        task1_stack[0] = STACK_CANARY_B0;
        task1_stack[1] = STACK_CANARY_B1;
        task1_stack[STACK_WORDS - 2] = STACK_CANARY_B2;
        task1_stack[STACK_WORDS - 1] = STACK_CANARY_B3;
}

static uintptr_t cur_sp(void)
{
        uintptr_t value;
        __asm__ volatile("mv %0, sp" : "=r"(value));
        return value;
}

static void spin_cpu(uint64_t count)
{
        for (volatile uint64_t i = 0; i < count; ++i)
                __asm__ volatile("" ::: "memory");
}

/* memory clobber is essential: trap handling reads/writes memory and MMIO. */
static uint64_t syscall1(uint64_t number, uint64_t arg)
{
        register uint64_t a0 __asm__("a0") = arg;
        register uint64_t a7 __asm__("a7") = number;
        __asm__ volatile("ecall" : "+r"(a0) : "r"(a7) : "memory");
        return a0;
}

static uint64_t syscall3(uint64_t number, uint64_t arg0, uint64_t arg1,
                         uint64_t arg2)
{
        register uint64_t a0 __asm__("a0") = arg0;
        register uint64_t a1 __asm__("a1") = arg1;
        register uint64_t a2 __asm__("a2") = arg2;
        register uint64_t a7 __asm__("a7") = number;
        __asm__ volatile("ecall"
                         : "+r"(a0)
                         : "r"(a1), "r"(a2), "r"(a7)
                         : "memory");
        return a0;
}

static bool test_admission_abi(void)
{
        static const uint64_t requests[6][3] = {
                { 0, 0, 0 },         { 1000, 300, 1000 }, { 1000, 800, 1000 },
                { 1000, 500, 2000 }, { 1000, 700, 1000 }, { 1000, 1, 1000 },
        };
        static const uint64_t expected[6] = {
                EINVAL, 0, EBUSY, EINVAL, 0, EBUSY
        };
        for (size_t i = 0; i < 6; ++i) {
                const uint64_t actual =
                        i == 1 ? kernel_service_reserve_window(requests[i][0],
                                                               requests[i][1],
                                                               requests[i][2]) :
                                 syscall3(SYS_RESERVE_WINDOW, requests[i][0],
                                          requests[i][1], requests[i][2]);
                if (actual != expected[i])
                        return false;
        }
        return true;
}

static bool test_syscall_abi(void)
{
        const uint64_t before = syscall1(SYS_TICKS, ARG_SENTINEL);
        const uint64_t yield_result = syscall1(SYS_YIELD, 0);
        const uint64_t after = syscall1(SYS_TICKS, ARG_SENTINEL);
        const uint64_t direct_before = kernel_service_ticks();
        const uint64_t direct_yield = kernel_service_yield();
        const uint64_t direct_after = kernel_service_ticks();
        const uint64_t invalid_rt = syscall3(SYS_RESERVE_RT, 0, 0, 0);
        const uint64_t inactive_complete = syscall1(SYS_RT_COMPLETE, 0);
        const uint64_t unknown = syscall1(UINT64_C(999), 0);
        return yield_result == 0 && after >= before && direct_yield == 0 &&
               direct_after >= direct_before && invalid_rt == EINVAL &&
               inactive_complete == EINVAL && unknown == EINVAL;
}

static bool test_one_exception_probe(size_t task_id, void (*probe)(void),
                                     uintptr_t fault_pc, uintptr_t resume_pc,
                                     uint64_t expected_cause,
                                     uint64_t instruction_length)
{
        atomic_store_explicit(&exception_probe_seen[task_id], 0,
                              memory_order_relaxed);
        atomic_store_explicit(&exception_probe_cause[task_id], 0,
                              memory_order_relaxed);
        atomic_store_explicit(&exception_probe_pc[task_id], 0,
                              memory_order_relaxed);
        atomic_store_explicit(&exception_probe_length[task_id], 0,
                              memory_order_relaxed);
        atomic_store_explicit(&exception_probe_expected_cause[task_id],
                              expected_cause, memory_order_relaxed);
        atomic_store_explicit(&exception_probe_expected_pc[task_id], fault_pc,
                              memory_order_relaxed);
        atomic_store_explicit(&exception_probe_armed[task_id], 1,
                              memory_order_release);
        probe();
        atomic_store_explicit(&exception_probe_armed[task_id], 0,
                              memory_order_release);

        const uint64_t seen = atomic_load_explicit(
                &exception_probe_seen[task_id], memory_order_acquire);
        const uint64_t cause = atomic_load_explicit(
                &exception_probe_cause[task_id], memory_order_relaxed);
        const uint64_t pc = atomic_load_explicit(&exception_probe_pc[task_id],
                                                 memory_order_relaxed);
        const uint64_t length = atomic_load_explicit(
                &exception_probe_length[task_id], memory_order_relaxed);
        return seen == 1 && cause == expected_cause && pc == fault_pc &&
               length == instruction_length && pc + length == resume_pc;
}

static bool test_exception_recovery(size_t task_id)
{
        /* Exercise three architecturally distinct synchronous exception classes. */
        const bool illegal_ok = test_one_exception_probe(
                task_id, test_illegal_instruction16,
                (uintptr_t)exception_probe_fault_pc16,
                (uintptr_t)exception_probe_resume_pc16, 2, 2);
        const bool load_ok = test_one_exception_probe(
                task_id, test_load_access_fault,
                (uintptr_t)exception_probe_load_fault_pc,
                (uintptr_t)exception_probe_load_resume_pc, 5, 4);
        const bool store_ok = test_one_exception_probe(
                task_id, test_store_access_fault,
                (uintptr_t)exception_probe_store_fault_pc,
                (uintptr_t)exception_probe_store_resume_pc, 7, 4);
        return illegal_ok && load_ok && store_ok;
}

static void print_task_report(char task, bool memory_ok, bool stack_ok,
                              bool guards_ok, bool privilege_ok, bool callee_ok,
                              bool async_ok, uint64_t async_result,
                              bool exception_ok, bool syscall_ok,
                              bool admission_ok, bool has_admission_test)
{
        const uintptr_t flags = irq_save();
        kputc((uint8_t)task);
        kputs(" TEST memory-boundaries=");
        kputs(memory_ok ? "PASS" : "FAIL");
        kputs(" stack-bounds=");
        kputs(stack_ok ? "PASS" : "FAIL");
        kputs(" stack-guards=");
        kputs(guards_ok ? "PASS" : "FAIL");
        kputs(" mstatus-MIE=");
        kputs(privilege_ok ? "PASS" : "FAIL");
        kputs(" s0-s11/yield=");
        kputs(callee_ok ? "PASS" : "FAIL");
        kputs(" async-GPR/timer=");
        kputs(async_ok ? "PASS" : "FAIL");
        if (!async_ok) {
                kputs("(code=");
                kputhex(async_result);
                kputc(')');
        }
        kputs(" exception-recovery=");
        kputs(exception_ok ? "PASS" : "FAIL");
        kputs(" syscall-ABI=");
        kputs(syscall_ok ? "PASS" : "FAIL");
        if (has_admission_test) {
                kputs(" admission=");
                kputs(admission_ok ? "PASS" : "FAIL");
        }
        kputc('\n');
        irq_restore(flags);
}

static void maybe_print_summary(void)
{
        if (!atomic_load_explicit(&task_finished[0], memory_order_acquire) ||
            !atomic_load_explicit(&task_finished[1], memory_order_acquire))
                return;

        bool expected = false;
        if (!atomic_compare_exchange_strong_explicit(
                    &summary_printed, &expected, true, memory_order_acq_rel,
                    memory_order_relaxed))
                return;

        const bool passed =
                atomic_load_explicit(&task_passed[0], memory_order_acquire) &&
                atomic_load_explicit(&task_passed[1], memory_order_acquire);
        const uintptr_t flags = irq_save();
        kputs("\nSELFTEST RESULT: ");
        kputs(passed ? "PASS" : "FAIL");
        kputs(" ticks=");
        kputhex(atomic_load_explicit(&ticks, memory_order_relaxed));
        kputs(" timer-preemptions-A=");
        kputhex(atomic_load_explicit(&timer_preemptions[0],
                                     memory_order_relaxed));
        kputs(" timer-preemptions-B=");
        kputhex(atomic_load_explicit(&timer_preemptions[1],
                                     memory_order_relaxed));
        kputs("\n\n");
        irq_restore(flags);
}

static void run_task_tests(size_t task_id)
{
        const uintptr_t initial_sp = cur_sp();
        const bool initial_privilege_ok = (read_mstatus() & MSTATUS_MIE) != 0;
        const bool callee_ok = test_callee_saved() == 1;
        const uint64_t async_result =
                test_interrupt_saved((uint64_t)task_id, OS_STRESS_PREEMPTIONS);
        const bool async_ok = async_result == 1 &&
                              atomic_load_explicit(&timer_preemptions[task_id],
                                                   memory_order_relaxed) >=
                                      OS_STRESS_PREEMPTIONS;
        const bool exception_ok = test_exception_recovery(task_id);
        const bool syscall_ok = test_syscall_abi();
        const bool has_admission_test = task_id == 0;
        const bool admission_ok = has_admission_test ? test_admission_abi() :
                                                       true;
        const uint64_t* own_stack = task_id == 0 ? task0_stack : task1_stack;
        const bool stack_ok =
                task_stack_pointer_ok(task_id, initial_sp) &&
                task_stack_pointer_ok(task_id, cur_sp()) &&
                cur_sp() == initial_sp &&
                task_stack_pointer_ok(task_id,
                                      (uintptr_t)own_stack +
                                              STACK_WORDS * sizeof(uint64_t) -
                                              16U - sizeof(TrapFrame));
        const bool guards_ok = stack_guards_ok(task_id);
        const bool privilege_ok = initial_privilege_ok &&
                                  (read_mstatus() & MSTATUS_MIE) != 0;
        const bool passed = memory_layout_passed && stack_ok && guards_ok &&
                            privilege_ok && callee_ok && async_ok &&
                            exception_ok && syscall_ok && admission_ok;

        print_task_report(task_id == 0 ? 'A' : 'B', memory_layout_passed,
                          stack_ok, guards_ok, privilege_ok, callee_ok,
                          async_ok, async_result, exception_ok, syscall_ok,
                          admission_ok, has_admission_test);
        atomic_store_explicit(&task_passed[task_id], passed,
                              memory_order_release);
        atomic_store_explicit(&task_finished[task_id], true,
                              memory_order_release);
        maybe_print_summary();
}

static _Noreturn void runtime_task_loop(size_t task_id)
{
        const uint64_t period = task_id == 0 ? RT_PERIOD_A : RT_PERIOD_B;
        const uint64_t budget = task_id == 0 ? RT_BUDGET_A : RT_BUDGET_B;
        const bool bad_deadline =
                kernel_service_reserve_rt(period, budget, period - 1) == EINVAL;
        const bool bad_budget =
                syscall3(SYS_RESERVE_RT, period, period + 1, period) == EINVAL;
        /* Task A covers the direct API; task B keeps the legacy ECALL success
   * path covered in the M-mode regression profile. */
        const uint64_t result =
                task_id == 0 ?
                        kernel_service_reserve_rt(period, budget, period) :
                        syscall3(SYS_RESERVE_RT, period, budget, period);
        const uint64_t duplicate =
                result == 0 ? (task_id == 0 ? syscall3(SYS_RESERVE_RT, period,
                                                       budget, period) :
                                              kernel_service_reserve_rt(
                                                      period, budget, period)) :
                              EINVAL;
        const bool validation_ok = bad_deadline && bad_budget &&
                                   duplicate == EBUSY;

        const uintptr_t flags = irq_save();
        kputs("RT reserve task=");
        kputc(task_id == 0 ? 'A' : 'B');
        kputs(" result=");
        kputhex(result);
        kputs(" validation=");
        kputs(validation_ok ? "PASS" : "FAIL");
        kputs(" period=");
        kputhex(period);
        kputs(" budget=");
        kputhex(budget);
        kputc('\n');
        irq_restore(flags);

        bool legacy_complete_pending = task_id == 0;
        for (;;) {
                /* Bounded work, followed by completion. Exercise the legacy ECALL
     * success path once in the M-mode regression profile; all subsequent
     * completions use the direct kernel-internal API. */
                spin_cpu(10000);
                if (legacy_complete_pending && runtime_scheduler.active) {
                        if (syscall1(SYS_RT_COMPLETE, 0) == 0)
                                legacy_complete_pending = false;
                } else {
                        (void)kernel_service_rt_complete();
                }
        }
}

_Noreturn void task_a_start(void)
{
        run_task_tests(0);
        runtime_task_loop(0);
}

_Noreturn void task_b_start(void)
{
        run_task_tests(1);
        runtime_task_loop(1);
}

static _Noreturn void idle_task_start(void)
{
        for (;;)
                __asm__ volatile("wfi" ::: "memory");
}

static void task_birth(TaskContext* ctx, uintptr_t stack_high,
                       void (*entry)(void))
{
        const uintptr_t frame_addr = stack_high - sizeof(TrapFrame);
        TrapFrame* frame = (TrapFrame*)frame_addr;
        *frame = (TrapFrame){ 0 };
        frame->mepc = (uintptr_t)entry;
        frame->mstatus = MSTATUS_TASK;
        ctx->ra = (uintptr_t)trap_restore;
        ctx->sp = frame_addr;
}

static void tasks_init(void)
{
        stack_guards_init();
        task_birth(&contexts[0], stack_top(task0_stack), task_a_start);
        task_birth(&contexts[1], stack_top(task1_stack), task_b_start);
        task_birth(&contexts[IDLE_TASK], idle_stack_top(), idle_task_start);
}

static void interrupt_init(void)
{
        const uintptr_t vector = (uintptr_t)trap_entry;
        __asm__ volatile("csrw mtvec, %0" ::"r"(vector) : "memory");
        platform_clockevent_set_deadline(platform_clocksource_read() +
                                         INTERVAL);
        const uint64_t timer_enable = UINT64_C(1) << 7;
        __asm__ volatile("csrs mie, %0" ::"r"(timer_enable) : "memory");
        /* Keep global MIE clear on the boot stack. MRET enables it for task 0. */
}

static void schedule(bool voluntary_yield)
{
        const size_t cur =
                atomic_load_explicit(&current_task, memory_order_relaxed);
        const uint64_t now = platform_clocksource_read();
        size_t next;

        if (runtime_scheduler.active) {
                runtime_account_current(cur, now);
                runtime_refresh_releases(now);
                next = runtime_pick_next(cur, voluntary_yield);
                if (next == IDLE_TASK && cur != IDLE_TASK) {
                        ++runtime_idle_entries;
                        if (runtime_idle_entries == 1)
                                kputs("RT idle=entered (no runnable periodic jobs)\n");
                }
                if (next < TASK_COUNT && next != cur) {
                        ++runtime_dispatches;
                        if (runtime_dispatches == 1) {
                                kputs("RT EDF first-dispatch task=");
                                kputc(next == 0 ? 'A' : 'B');
                                kputc('\n');
                        }
                }
                runtime_rearm_timer(now, next);
        } else {
                next = cur == IDLE_TASK ? 0 : (cur + 1) % TASK_COUNT;
                platform_clockevent_set_deadline(now + INTERVAL);
        }

        atomic_store_explicit(&current_task, next, memory_order_relaxed);
        if (next != cur)
                switch_to(&contexts[cur], &contexts[next]);
}

/*
 * These functions are the kernel-internal service boundary. They deliberately
 * contain no privilege-transition instruction: kernel threads call them
 * directly, while the M-mode ECALL dispatcher adapts the legacy syscall ABI
 * to the same implementation. Interrupt state is preserved across a possible
 * context switch, because each caller resumes on its own task stack.
 */
static uint64_t kernel_service_yield(void)
{
        const uintptr_t irq_state = irq_save();
        schedule(true);
        irq_restore(irq_state);
        return 0;
}

static uint64_t kernel_service_ticks(void)
{
        return atomic_load_explicit(&ticks, memory_order_relaxed);
}

static uint64_t kernel_service_reserve_window(uint64_t period, uint64_t budget,
                                              uint64_t deadline)
{
        const uintptr_t irq_state = irq_save();
        const uint64_t result = admit(period, budget, deadline);
        irq_restore(irq_state);
        return result;
}

static uint64_t kernel_service_reserve_rt(uint64_t period, uint64_t budget,
                                          uint64_t deadline)
{
        const uintptr_t irq_state = irq_save();
        const size_t current =
                atomic_load_explicit(&current_task, memory_order_relaxed);
        uint64_t result = EINVAL;
        if (current < TASK_COUNT) {
                result = runtime_reserve(current, period, budget, deadline);
                if (result == 0 && runtime_scheduler.active)
                        schedule(false);
        }
        irq_restore(irq_state);
        return result;
}

static uint64_t kernel_service_rt_complete(void)
{
        const uintptr_t irq_state = irq_save();
        const size_t current =
                atomic_load_explicit(&current_task, memory_order_relaxed);
        const uint64_t result =
                runtime_scheduler.active ?
                        runtime_complete_current(current,
                                                 platform_clocksource_read()) :
                        EINVAL;
        if (result == 0)
                schedule(false);
        irq_restore(irq_state);
        return result;
}

void trap_handler(TrapFrame* frame)
{
        uint64_t cause;
        __asm__ volatile("csrr %0, mcause" : "=r"(cause));
        const bool is_irq = (cause >> 63) != 0;
        const uint64_t code = cause & UINT64_C(0xff);
        const size_t cur =
                atomic_load_explicit(&current_task, memory_order_relaxed);

        if (!trap_frame_ok(cur, frame) || !stack_guards_ok(cur)) {
                atomic_store_explicit(&fatal_trap_seen, true,
                                      memory_order_release);
                kputs("FATAL stack/trap-frame corruption task=");
                kputhex(cur);
                kputs(" frame=");
                kputhex((uintptr_t)frame);
                kputc('\n');
                for (;;)
                        __asm__ volatile("wfi");
        }

        if (is_irq && code == 7) {
                (void)atomic_fetch_add_explicit(&ticks, 1,
                                                memory_order_relaxed);
                if (cur < TASK_COUNT)
                        (void)atomic_fetch_add_explicit(&timer_preemptions[cur],
                                                        1,
                                                        memory_order_relaxed);
                schedule(false);
        } else if (!is_irq && code == CAUSE_M_ECALL) {
                frame->mepc += 4;
                switch (frame->a7) {
                case SYS_YIELD:
                        frame->a0 = kernel_service_yield();
                        break;
                case SYS_TICKS:
                        frame->a0 = kernel_service_ticks();
                        break;
                case SYS_RESERVE_WINDOW:
                        frame->a0 = kernel_service_reserve_window(
                                frame->a0, frame->a1, frame->a2);
                        break;
                case SYS_RESERVE_RT:
                        frame->a0 = kernel_service_reserve_rt(
                                frame->a0, frame->a1, frame->a2);
                        break;
                case SYS_RT_COMPLETE:
                        frame->a0 = kernel_service_rt_complete();
                        break;
                default:
                        frame->a0 = EINVAL;
                        break;
                }
        } else if (!is_irq && cur < TASK_COUNT &&
                   atomic_load_explicit(&exception_probe_armed[cur],
                                        memory_order_acquire) != 0 &&
                   code == atomic_load_explicit(
                                   &exception_probe_expected_cause[cur],
                                   memory_order_relaxed) &&
                   frame->mepc == atomic_load_explicit(
                                          &exception_probe_expected_pc[cur],
                                          memory_order_relaxed) &&
                   (code == 2 || code == 5 || code == 7)) {
                /* Recover only from the exact, task-local exception probe that was
     * armed. */
                const uint64_t length = code == 2 ? 2 : 4;
                atomic_store_explicit(&exception_probe_cause[cur], code,
                                      memory_order_relaxed);
                atomic_store_explicit(&exception_probe_pc[cur], frame->mepc,
                                      memory_order_relaxed);
                atomic_store_explicit(&exception_probe_length[cur], length,
                                      memory_order_relaxed);
                atomic_store_explicit(&exception_probe_seen[cur], 1,
                                      memory_order_release);
                frame->mepc += length;
        } else {
                atomic_store_explicit(&fatal_trap_seen, true,
                                      memory_order_release);
                kputs("UNEXPECTED TRAP cause=");
                kputhex(cause);
                kputs(" mepc=");
                kputhex(frame->mepc);
                kputs(" mstatus=");
                kputhex(frame->mstatus);
                kputs(" task=");
                kputhex(cur);
                kputc('\n');
                for (;;)
                        __asm__ volatile("wfi");
        }
}

_Noreturn void kernel_main(const void* fdt_blob)
{
        kputs("tag=");
        kputs(build_tag);
        kputc('\n');
        memory_layout_passed = test_memory_boundaries();
        kputs("BOOT memory-boundaries=");
        kputs(memory_layout_passed ? "PASS\n" : "FAIL\n");

        kputs("MEMORY fdt-pointer=");
        kputhex((uintptr_t)fdt_blob);
        kputc('\n');
        if (!memory_init((uintptr_t)fdt_blob, (uintptr_t)__kernel_start,
                         (uintptr_t)__kernel_end)) {
                kputs("MEMORY fdt-or-ram-discovery=FAIL error=");
                kputhex((uint64_t)memory_last_init_error());
                kputc('\n');
                for (;;)
                        __asm__ volatile("wfi");
        }
        MemoryInfo memory;
        if (!memory_get_info(&memory)) {
                kputs("MEMORY allocator-init=FAIL\n");
                for (;;)
                        __asm__ volatile("wfi");
        }
        kputs("MEMORY fdt=PASS banks=");
        kputhex(memory.memory_banks);
        kputs(" reserved-regions=");
        kputhex(memory.reserved_regions);
        kputs(" fdt-bytes=");
        kputhex(memory.fdt_size);
        kputc('\n');
        kputs("MEMORY physical-range=");
        kputhex(memory.physical_base);
        kputs("..");
        kputhex(memory.physical_limit);
        kputc('\n');
        kputs("MEMORY managed-pages=");
        kputhex(memory.managed_pages);
        kputs(" free-pages=");
        kputhex(memory.free_pages);
        kputc('\n');
        const bool allocator_passed = memory_selftest();
        kputs("MEMORY page-allocator=");
        kputs(allocator_passed ? "PASS\n" : "FAIL\n");
        if (!allocator_passed) {
                for (;;)
                        __asm__ volatile("wfi");
        }

        const bool sv39_passed = sv39_selftest();
        kputs("MEMORY sv39-page-tables=");
        kputs(sv39_passed ? "PASS" : "FAIL");
        if (sv39_passed)
                kputs(" levels=3 leaves=4K/2M/1G satp=prepared-only (M-mode)\n");
        else
                kputc('\n');
        if (!sv39_passed) {
                for (;;)
                        __asm__ volatile("wfi");
        }

        const BootVmKernelLayout kernel_vm_layout = {
                .image_start = (uintptr_t)__kernel_image_start,
                .image_end = (uintptr_t)__kernel_image_end,
                .text_start = (uintptr_t)__text_start,
                .text_end = (uintptr_t)__text_end,
                .rodata_start = (uintptr_t)__rodata_start,
                .rodata_end = (uintptr_t)__rodata_end,
                .data_start = (uintptr_t)__data_start,
                .data_end = (uintptr_t)__data_end,
                .bss_start = (uintptr_t)__bss_start,
                .bss_end = (uintptr_t)__bss_end,
        };
        const bool boot_vm_passed =
                boot_vm_build(&boot_vm_space, &kernel_vm_layout,
                              platform_boot_vm_descriptor());
        BootVmInfo boot_vm_info;
        const bool boot_vm_info_valid =
                boot_vm_passed &&
                boot_vm_get_info(&boot_vm_space, &boot_vm_info);
        kputs("MEMORY boot-vm-mappings=");
        kputs(boot_vm_info_valid ? "PASS" : "FAIL");
        if (boot_vm_info_valid) {
                kputs(" identity-pages=");
                kputhex(boot_vm_info.identity_pages);
                kputs(" kernel-pages=");
                kputhex(boot_vm_info.kernel_pages);
                kputs(" direct-map-pages=");
                kputhex(boot_vm_info.direct_map_pages);
                kputs(" ram-regions=");
                kputhex(boot_vm_info.ram_regions);
                kputs(" mmio-pages=");
                kputhex(boot_vm_info.mmio_pages);
                kputs(" table-pages=");
                kputhex(boot_vm_info.page_table_pages);
                kputs(" leaves=");
                kputhex(boot_vm_info.leaf_entries);
                kputs(" satp=prepared-only (M-mode)");
        }
        kputc('\n');
        if (!boot_vm_info_valid) {
                for (;;)
                        __asm__ volatile("wfi");
        }

        const bool heap_initialized = heap_init();
        const bool heap_test_passed = heap_initialized && heap_selftest();
        HeapInfo heap_stats;
        const bool heap_stats_valid = heap_test_passed &&
                                      heap_get_info(&heap_stats);
        const bool heap_passed = heap_stats_valid &&
                                 heap_stats.allocated_blocks == 0 &&
                                 heap_stats.allocated_bytes == 0;
        SlabInfo slab_stats;
        const bool slab_stats_valid = heap_passed && slab_get_info(&slab_stats);
        const bool slab_passed = slab_stats_valid && slab_validate() &&
                                 slab_stats.allocated_objects == 0 &&
                                 slab_stats.pages == 0 && slab_stats.slabs == 0;
        kputs("MEMORY kernel-heap=");
        kputs(heap_passed ? "PASS" : "FAIL");
        if (heap_passed) {
                kputs(" extents=");
                kputhex(heap_stats.extent_count);
                kputs(" pages=");
                kputhex(heap_stats.extent_pages);
                kputs(" free-bytes=");
                kputhex(heap_stats.free_bytes);
        }
        kputc('\n');
        kputs("MEMORY slab=");
        kputs(slab_passed ? "PASS" : "FAIL");
        if (slab_passed) {
                kputs(" classes=");
                kputhex(SLAB_CLASS_COUNT);
                kputs(" pages=");
                kputhex(slab_stats.pages);
                kputs(" allocated=");
                kputhex(slab_stats.allocated_objects);
        }
        kputc('\n');
        if (!heap_passed || !slab_passed) {
                for (;;)
                        __asm__ volatile("wfi");
        }
        tasks_init();
        interrupt_init();
        switch_to(&boot_context, &contexts[0]);
        for (;;)
                __asm__ volatile("wfi");
}
