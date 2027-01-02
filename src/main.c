#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include "types.h"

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
#define OS_TIMER_INTERVAL u64_c(1000000)
#endif
#define INTERVAL OS_TIMER_INTERVAL

#ifndef OS_STRESS_PREEMPTIONS
#define OS_STRESS_PREEMPTIONS u64_c(3)
#endif
#define MSTATUS_TASK  u64_c(0x0000000a00001880)
#define CAUSE_M_ECALL u64_c(0xb)
#define MSTATUS_MIE   (u64_c(1) << 3)

#ifndef OS_BUILD_TAG
#define OS_BUILD_TAG "manual"
#endif
static const char build_tag[] = OS_BUILD_TAG;

enum : u64 {
    SYS_YIELD          = 0,
    SYS_TICKS          = 1,
    SYS_RESERVE_WINDOW = 2,
    SYS_RESERVE_RT     = 3,
    SYS_RT_COMPLETE    = 4,
};

#define ARG_SENTINEL u64_c(0xDEAD)
#define EBUSY        ((u64)(i64) - 16)
#define EINVAL       ((u64)(i64) - 22)

enum { WINDOW_SLOTS = 3, TASK_COUNT = 2, IDLE_TASK = TASK_COUNT };

#define BW_CAPACITY       u64_c(1000)
#define PERIOD_MAX        (u64_c(1) << 32)
#define STACK_WORDS       1024
#define STACK_GUARD_WORDS 2
#define IDLE_STACK_WORDS  256
#define IDLE_CANARY_LOW   u64_c(0x5a434c504f534944)
#define IDLE_CANARY_HIGH  u64_c(0x5a434c504f534945)
#define RT_PERIOD_A       (INTERVAL * u64_c(10))
#define RT_BUDGET_A       (INTERVAL * u64_c(2))
#define RT_PERIOD_B       (INTERVAL * u64_c(8))
#define RT_BUDGET_B       (INTERVAL * u64_c(3))
_Static_assert(INTERVAL > 0, "timer interval must be non-zero");
_Static_assert(INTERVAL <= PERIOD_MAX / 10, "RT period exceeds PERIOD_MAX");
#define STACK_CANARY_A0 u64_c(0x5a434c504f534130)
#define STACK_CANARY_A1 u64_c(0x5a434c504f534131)
#define STACK_CANARY_A2 u64_c(0x5a434c504f534132)
#define STACK_CANARY_A3 u64_c(0x5a434c504f534133)
#define STACK_CANARY_B0 u64_c(0x5a434c504f534230)
#define STACK_CANARY_B1 u64_c(0x5a434c504f534231)
#define STACK_CANARY_B2 u64_c(0x5a434c504f534232)
#define STACK_CANARY_B3 u64_c(0x5a434c504f534233)

typedef struct {
    u64 period;
    u64 budget;
    u64 deadline;
} Window;

_Static_assert(sizeof(Window) == 24, "Window ABI must be 24 bytes");

static Window windows[WINDOW_SLOTS];

/* Privilege-specific adapter state around the shared EDF policy core. */
static RtScheduler runtime_scheduler;
static bool        runtime_initialized;
static u64         runtime_dispatches;
static u64         runtime_idle_entries;

#define CHARGE_BW_CONST(budget, period) \
    (((budget) * BW_CAPACITY + (period) - 1) / (period))
_Static_assert(CHARGE_BW_CONST(300, 1000) == 300, "bandwidth rounding 1");
_Static_assert(CHARGE_BW_CONST(1, 2000) == 1, "bandwidth rounds upward");
_Static_assert(CHARGE_BW_CONST(1999, 2000) == 1000, "bandwidth cap");

static inline u64
charge_bw(u64 budget, u64 period)
{
    return (budget * BW_CAPACITY + period - 1) / period;
}

/* Called only from trap context with MIE=0; windows is exclusive. */
static u64
admit(u64 period, u64 budget, u64 deadline)
{
    if (period == 0 || budget == 0 || deadline == 0)
        return EINVAL;
    if (budget > deadline || deadline > period)
        return EINVAL;
    if (period > PERIOD_MAX)
        return EINVAL;

    u64    used      = 0;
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

    const u64 need = charge_bw(budget, period);
    if (used + need > BW_CAPACITY)
        return EBUSY;

    windows[free_slot] =
        (Window){ .period = period, .budget = budget, .deadline = deadline };
    return 0;
}

/* Assembly-visible trap frame. Keep field order and offsets in sync with
 * trap.S. */
typedef struct {
    u64 ra, t0, t1, t2;
    u64 a0, a1, a2, a3, a4, a5, a6, a7;
    u64 t3, t4, t5, t6;
    u64 mepc, mstatus;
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
    u64 ra, sp;
    u64 s0, s1, s2, s3, s4, s5;
    u64 s6, s7, s8, s9, s10, s11;
} TaskContext;

_Static_assert(sizeof(TaskContext) == 112, "TaskContext size mismatch");

static _Alignas(16) u64 task0_stack[STACK_WORDS];
static _Alignas(16) u64 task1_stack[STACK_WORDS];
static _Alignas(16) u64 idle_stack[IDLE_STACK_WORDS];
static u64            bss_zero_probe[8];
static bool           memory_layout_passed;
static BootVmSpace    boot_vm_space;
static TaskContext    contexts[TASK_COUNT + 1];
static TaskContext    boot_context;
static _Atomic u64    ticks;
static _Atomic size_t current_task;

/* Read directly by interrupt_test.S; aligned 64-bit loads are atomic on RV64.
 */
_Atomic u64          timer_preemptions[TASK_COUNT];
static _Atomic bool  task_finished[TASK_COUNT];
static _Atomic bool  task_passed[TASK_COUNT];
static _Atomic bool  summary_printed;
static _Atomic u64   exception_probe_armed[TASK_COUNT];
static _Atomic u64   exception_probe_seen[TASK_COUNT];
static _Atomic u64   exception_probe_cause[TASK_COUNT];
static _Atomic u64   exception_probe_pc[TASK_COUNT];
static _Atomic u64   exception_probe_length[TASK_COUNT];
static _Atomic u64   exception_probe_expected_cause[TASK_COUNT];
static _Atomic usize exception_probe_expected_pc[TASK_COUNT];
static _Atomic bool  fatal_trap_seen;

/* Internal kernel services are called directly by kernel threads. */
static u64  kernel_service_yield(void);
static u64  kernel_service_ticks(void);
static u64  kernel_service_reserve_window(u64 period, u64 budget, u64 deadline);
static u64  kernel_service_reserve_rt(u64 period, u64 budget, u64 deadline);
static u64  kernel_service_rt_complete(void);
static void schedule(bool voluntary_yield);

extern void       trap_entry(void);
extern void       trap_restore(void);
extern void       switch_to(TaskContext* from, const TaskContext* to);
extern u64        test_callee_saved(void);
extern u64        test_interrupt_saved(u64 task_id, u64 required_preemptions);
extern void       test_illegal_instruction16(void);
extern void       test_load_access_fault(void);
extern void       test_store_access_fault(void);
extern const char exception_probe_fault_pc16[];
extern const char exception_probe_resume_pc16[];
extern const char exception_probe_load_fault_pc[];
extern const char exception_probe_load_resume_pc[];
extern const char exception_probe_store_fault_pc[];
extern const char exception_probe_store_resume_pc[];
extern char       __bss_start[];
extern char       __bss_end[];
extern char       __kernel_start[];
extern char       __kernel_end[];
extern char       __kernel_image_start[];
extern char       __kernel_image_end[];
extern char       __text_start[];
extern char       __text_end[];
extern char       __rodata_start[];
extern char       __rodata_end[];
extern char       __data_start[];
extern char       __data_end[];
extern _Noreturn void task_a_start(void);
extern _Noreturn void task_b_start(void);

static inline void
kputc(u8 c)
{
    platform_console_putc(c);
}

static void
kputs(const char* s)
{
    while (*s != '\0')
        kputc((u8)*s++);
}

static void
kputhex(u64 value)
{
    static const char digits[] = "0123456789abcdef";
    kputs("0x");
    for (int shift = 60; shift >= 0; shift -= 4)
        kputc((u8)digits[(value >> (unsigned)shift) & 0x0f]);
}

static bool
runtime_all_reserved(void)
{
    return rt_scheduler_all_reserved(&runtime_scheduler);
}

/* Runtime state is owned by the shared policy core; this adapter supplies the
 * platform clock and retains the existing M-mode diagnostic contract.
 */
static u64
runtime_reserve(size_t task_id, u64 period, u64 budget, u64 deadline)
{
    if (!runtime_initialized) {
        rt_scheduler_init(&runtime_scheduler,
                          TASK_COUNT,
                          BW_CAPACITY,
                          PERIOD_MAX);
        runtime_initialized = true;
    }

    const RtSchedulerResult result = rt_scheduler_reserve(&runtime_scheduler,
                                                          task_id,
                                                          period,
                                                          budget,
                                                          deadline);
    if (result != RT_SCHEDULER_OK)
        return (u64)(i64)result;

    if (runtime_all_reserved() && !runtime_scheduler.active) {
        const u64 now = platform_clocksource_read();
        if (rt_scheduler_start(&runtime_scheduler, now) != RT_SCHEDULER_OK)
            return EINVAL;
        runtime_dispatches   = 0;
        runtime_idle_entries = 0;

        const u64 util_a =
            rt_scheduler_charge_permille(runtime_scheduler.tasks[0].budget,
                                         runtime_scheduler.tasks[0].period);
        const u64 util_b =
            rt_scheduler_charge_permille(runtime_scheduler.tasks[1].budget,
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

static void
runtime_account_current(size_t current, u64 now)
{
    if (!runtime_scheduler.active)
        return;
    const u64 previous_budget =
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
static u64
runtime_complete_current(size_t task_id, u64 now)
{
    const RtSchedulerResult result =
        rt_scheduler_complete(&runtime_scheduler, task_id, now);
    if (result != RT_SCHEDULER_OK)
        return (u64)(i64)result;
    if (runtime_scheduler.tasks[task_id].completed_jobs == 1) {
        kputs("RT job-complete task=");
        kputc(task_id == 0 ? 'A' : 'B');
        kputc('\n');
    }
    return 0;
}

/* Deadline misses remain fail-stop, matching the established M-mode policy. */
static void
runtime_refresh_releases(u64 now)
{
    u64 released_before[TASK_COUNT];
    for (size_t i = 0; i < TASK_COUNT; ++i)
        released_before[i] = runtime_scheduler.tasks[i].released_jobs;

    const u64 missed = rt_scheduler_refresh(&runtime_scheduler, now);
    for (size_t i = 0; i < TASK_COUNT; ++i) {
        if ((missed & (u64_c(1) << i)) != 0) {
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

static size_t
runtime_pick_next(size_t current, bool voluntary_yield)
{
    return rt_scheduler_pick(&runtime_scheduler, current, voluntary_yield);
}

/* Multiplex budget-end and period-release events onto the single mtimecmp. */
static void
runtime_rearm_timer(u64 now, size_t next_task)
{
    const u64 next_event =
        rt_scheduler_next_event(&runtime_scheduler, now, next_task, INTERVAL);
    platform_clockevent_set_deadline(next_event);
}

/* Keep a complete report line together if a timer interrupt arrives. */
static usize
irq_save(void)
{
    return arch_irq_save();
}

static void
irq_restore(usize old_status)
{
    arch_irq_restore(old_status);
}

static u64
read_mstatus(void)
{
    u64 value;
    __asm__ volatile("csrr %0, mstatus" : "=r"(value));
    return value;
}

static usize
stack_top(const u64* base)
{
    const usize end         = (usize)base + STACK_WORDS * sizeof(u64);
    const usize guard_bytes = STACK_GUARD_WORDS * sizeof(u64);
    return (end - guard_bytes) & ~(usize)0x0f;
}

static usize
idle_stack_top(void)
{
    const usize end = (usize)idle_stack + IDLE_STACK_WORDS * sizeof(u64);
    return (end - 2U * sizeof(u64)) & ~(usize)0x0f;
}

static bool
stack_guards_ok(size_t task_id)
{
    if (task_id == IDLE_TASK)
        return idle_stack[0] == IDLE_CANARY_LOW &&
               idle_stack[IDLE_STACK_WORDS - 1] == IDLE_CANARY_HIGH;
    if (task_id >= TASK_COUNT)
        return false;
    const u64* stack = task_id == 0 ? task0_stack : task1_stack;
    if (task_id == 0) {
        return stack[0] == STACK_CANARY_A0 && stack[1] == STACK_CANARY_A1 &&
               stack[STACK_WORDS - 2] == STACK_CANARY_A2 &&
               stack[STACK_WORDS - 1] == STACK_CANARY_A3;
    }
    return stack[0] == STACK_CANARY_B0 && stack[1] == STACK_CANARY_B1 &&
           stack[STACK_WORDS - 2] == STACK_CANARY_B2 &&
           stack[STACK_WORDS - 1] == STACK_CANARY_B3;
}

static bool
task_stack_pointer_ok(size_t task_id, usize sp)
{
    if (task_id == IDLE_TASK) {
        const usize low  = (usize)idle_stack + sizeof(u64);
        const usize high = idle_stack_top();
        return (sp & (usize)0x0f) == 0 && sp >= low && sp <= high;
    }
    if (task_id >= TASK_COUNT)
        return false;
    const u64*  stack = task_id == 0 ? task0_stack : task1_stack;
    const usize low   = (usize)stack + STACK_GUARD_WORDS * sizeof(u64);
    const usize high  = stack_top(stack);
    return (sp & (usize)0x0f) == 0 && sp >= low && sp <= high;
}

static bool
trap_frame_ok(size_t task_id, const TrapFrame* frame)
{
    usize low;
    usize high;
    if (task_id == IDLE_TASK) {
        low  = (usize)idle_stack + sizeof(u64);
        high = idle_stack_top();
    } else {
        if (task_id >= TASK_COUNT)
            return false;
        const u64* stack = task_id == 0 ? task0_stack : task1_stack;
        low              = (usize)stack + STACK_GUARD_WORDS * sizeof(u64);
        high             = stack_top(stack);
    }
    const usize address = (usize)frame;
    return (address & (usize)0x0f) == 0 && address >= low && address <= high &&
           sizeof(*frame) <= high - address;
}

/* Verify BSS clearing, stack separation, and writable usable-edge words. */
static bool
test_memory_boundaries(void)
{
    const usize bss_begin = (usize)__bss_start;
    const usize bss_end   = (usize)__bss_end;
    if (bss_begin > bss_end || (bss_begin & 7U) != 0 || (bss_end & 7U) != 0)
        return false;

    volatile u64* zero_probe = bss_zero_probe;
    for (size_t i = 0; i < 8; ++i)
        if (zero_probe[i] != 0)
            return false;

    const usize a_begin    = (usize)task0_stack;
    const usize b_begin    = (usize)task1_stack;
    const usize idle_begin = (usize)idle_stack;
    const usize bytes      = sizeof(task0_stack);
    const usize idle_bytes = sizeof(idle_stack);
    if ((a_begin & 15U) != 0 || (b_begin & 15U) != 0 ||
        (idle_begin & 15U) != 0 ||
        (a_begin < b_begin + bytes && b_begin < a_begin + bytes) ||
        (a_begin < idle_begin + idle_bytes && idle_begin < a_begin + bytes) ||
        (b_begin < idle_begin + idle_bytes && idle_begin < b_begin + bytes))
        return false;

    /* Probe the first and last usable words without touching guard words. */
    volatile u64* a_low     = &task0_stack[STACK_GUARD_WORDS];
    volatile u64* a_high    = &task0_stack[STACK_WORDS - STACK_GUARD_WORDS - 1];
    volatile u64* b_low     = &task1_stack[STACK_GUARD_WORDS];
    volatile u64* b_high    = &task1_stack[STACK_WORDS - STACK_GUARD_WORDS - 1];
    const u64     old_a_low = *a_low, old_a_high = *a_high;
    const u64     old_b_low = *b_low, old_b_high = *b_high;
    *a_low        = u64_c(0xa11ce001);
    *a_high       = u64_c(0xa11ce002);
    *b_low        = u64_c(0xb11ce001);
    *b_high       = u64_c(0xb11ce002);
    const bool ok = *a_low == u64_c(0xa11ce001) &&
                    *a_high == u64_c(0xa11ce002) &&
                    *b_low == u64_c(0xb11ce001) && *b_high == u64_c(0xb11ce002);
    volatile u64* idle_low     = &idle_stack[1];
    volatile u64* idle_high    = &idle_stack[IDLE_STACK_WORDS - 2];
    const u64     old_idle_low = *idle_low, old_idle_high = *idle_high;
    *idle_low          = u64_c(0x1d1e0001);
    *idle_high         = u64_c(0x1d1e0002);
    const bool idle_ok = *idle_low == u64_c(0x1d1e0001) &&
                         *idle_high == u64_c(0x1d1e0002);
    *idle_low  = old_idle_low;
    *idle_high = old_idle_high;
    *a_low     = old_a_low;
    *a_high    = old_a_high;
    *b_low     = old_b_low;
    *b_high    = old_b_high;
    return ok && idle_ok;
}

static void
stack_guards_init(void)
{
    idle_stack[0]                    = IDLE_CANARY_LOW;
    idle_stack[IDLE_STACK_WORDS - 1] = IDLE_CANARY_HIGH;
    task0_stack[0]                   = STACK_CANARY_A0;
    task0_stack[1]                   = STACK_CANARY_A1;
    task0_stack[STACK_WORDS - 2]     = STACK_CANARY_A2;
    task0_stack[STACK_WORDS - 1]     = STACK_CANARY_A3;
    task1_stack[0]                   = STACK_CANARY_B0;
    task1_stack[1]                   = STACK_CANARY_B1;
    task1_stack[STACK_WORDS - 2]     = STACK_CANARY_B2;
    task1_stack[STACK_WORDS - 1]     = STACK_CANARY_B3;
}

static usize
cur_sp(void)
{
    usize value;
    __asm__ volatile("mv %0, sp" : "=r"(value));
    return value;
}

static void
spin_cpu(u64 count)
{
    for (volatile u64 i = 0; i < count; ++i)
        __asm__ volatile("" ::: "memory");
}

/* memory clobber is essential: trap handling reads/writes memory and MMIO. */
static u64
syscall1(u64 number, u64 arg)
{
    register u64 a0 __asm__("a0") = arg;
    register u64 a7 __asm__("a7") = number;
    __asm__ volatile("ecall" : "+r"(a0) : "r"(a7) : "memory");
    return a0;
}

static u64
syscall3(u64 number, u64 arg0, u64 arg1, u64 arg2)
{
    register u64 a0 __asm__("a0") = arg0;
    register u64 a1 __asm__("a1") = arg1;
    register u64 a2 __asm__("a2") = arg2;
    register u64 a7 __asm__("a7") = number;
    __asm__ volatile("ecall" : "+r"(a0) : "r"(a1), "r"(a2), "r"(a7) : "memory");
    return a0;
}

static bool
test_admission_abi(void)
{
    static const u64 requests[6][3] = {
        { 0, 0, 0 },         { 1000, 300, 1000 }, { 1000, 800, 1000 },
        { 1000, 500, 2000 }, { 1000, 700, 1000 }, { 1000, 1, 1000 },
    };
    static const u64 expected[6] = { EINVAL, 0, EBUSY, EINVAL, 0, EBUSY };
    for (size_t i = 0; i < 6; ++i) {
        const u64 actual = i == 1 ?
                               kernel_service_reserve_window(requests[i][0],
                                                             requests[i][1],
                                                             requests[i][2]) :
                               syscall3(SYS_RESERVE_WINDOW,
                                        requests[i][0],
                                        requests[i][1],
                                        requests[i][2]);
        if (actual != expected[i])
            return false;
    }
    return true;
}

static bool
test_syscall_abi(void)
{
    const u64 before            = syscall1(SYS_TICKS, ARG_SENTINEL);
    const u64 yield_result      = syscall1(SYS_YIELD, 0);
    const u64 after             = syscall1(SYS_TICKS, ARG_SENTINEL);
    const u64 direct_before     = kernel_service_ticks();
    const u64 direct_yield      = kernel_service_yield();
    const u64 direct_after      = kernel_service_ticks();
    const u64 invalid_rt        = syscall3(SYS_RESERVE_RT, 0, 0, 0);
    const u64 inactive_complete = syscall1(SYS_RT_COMPLETE, 0);
    const u64 unknown           = syscall1(u64_c(999), 0);
    return yield_result == 0 && after >= before && direct_yield == 0 &&
           direct_after >= direct_before && invalid_rt == EINVAL &&
           inactive_complete == EINVAL && unknown == EINVAL;
}

static bool
test_one_exception_probe(size_t task_id,
                         void (*probe)(void),
                         usize fault_pc,
                         usize resume_pc,
                         u64   expected_cause,
                         u64   instruction_length)
{
    atomic_store_explicit(&exception_probe_seen[task_id],
                          0,
                          memory_order_relaxed);
    atomic_store_explicit(&exception_probe_cause[task_id],
                          0,
                          memory_order_relaxed);
    atomic_store_explicit(&exception_probe_pc[task_id],
                          0,
                          memory_order_relaxed);
    atomic_store_explicit(&exception_probe_length[task_id],
                          0,
                          memory_order_relaxed);
    atomic_store_explicit(&exception_probe_expected_cause[task_id],
                          expected_cause,
                          memory_order_relaxed);
    atomic_store_explicit(&exception_probe_expected_pc[task_id],
                          fault_pc,
                          memory_order_relaxed);
    atomic_store_explicit(&exception_probe_armed[task_id],
                          1,
                          memory_order_release);
    probe();
    atomic_store_explicit(&exception_probe_armed[task_id],
                          0,
                          memory_order_release);

    const u64 seen   = atomic_load_explicit(&exception_probe_seen[task_id],
                                          memory_order_acquire);
    const u64 cause  = atomic_load_explicit(&exception_probe_cause[task_id],
                                           memory_order_relaxed);
    const u64 pc     = atomic_load_explicit(&exception_probe_pc[task_id],
                                        memory_order_relaxed);
    const u64 length = atomic_load_explicit(&exception_probe_length[task_id],
                                            memory_order_relaxed);
    return seen == 1 && cause == expected_cause && pc == fault_pc &&
           length == instruction_length && pc + length == resume_pc;
}

static bool
test_exception_recovery(size_t task_id)
{
    /* Exercise three architecturally distinct synchronous exception classes. */
    const bool illegal_ok =
        test_one_exception_probe(task_id,
                                 test_illegal_instruction16,
                                 (usize)exception_probe_fault_pc16,
                                 (usize)exception_probe_resume_pc16,
                                 2,
                                 2);
    const bool load_ok =
        test_one_exception_probe(task_id,
                                 test_load_access_fault,
                                 (usize)exception_probe_load_fault_pc,
                                 (usize)exception_probe_load_resume_pc,
                                 5,
                                 4);
    const bool store_ok =
        test_one_exception_probe(task_id,
                                 test_store_access_fault,
                                 (usize)exception_probe_store_fault_pc,
                                 (usize)exception_probe_store_resume_pc,
                                 7,
                                 4);
    return illegal_ok && load_ok && store_ok;
}

static void
print_task_report(char task,
                  bool memory_ok,
                  bool stack_ok,
                  bool guards_ok,
                  bool privilege_ok,
                  bool callee_ok,
                  bool async_ok,
                  u64  async_result,
                  bool exception_ok,
                  bool syscall_ok,
                  bool admission_ok,
                  bool has_admission_test)
{
    const usize flags = irq_save();
    kputc((u8)task);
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

static void
maybe_print_summary(void)
{
    if (!atomic_load_explicit(&task_finished[0], memory_order_acquire) ||
        !atomic_load_explicit(&task_finished[1], memory_order_acquire))
        return;

    bool expected = false;
    if (!atomic_compare_exchange_strong_explicit(&summary_printed,
                                                 &expected,
                                                 true,
                                                 memory_order_acq_rel,
                                                 memory_order_relaxed))
        return;

    const bool passed =
        atomic_load_explicit(&task_passed[0], memory_order_acquire) &&
        atomic_load_explicit(&task_passed[1], memory_order_acquire);
    const usize flags = irq_save();
    kputs("\nSELFTEST RESULT: ");
    kputs(passed ? "PASS" : "FAIL");
    kputs(" ticks=");
    kputhex(atomic_load_explicit(&ticks, memory_order_relaxed));
    kputs(" timer-preemptions-A=");
    kputhex(atomic_load_explicit(&timer_preemptions[0], memory_order_relaxed));
    kputs(" timer-preemptions-B=");
    kputhex(atomic_load_explicit(&timer_preemptions[1], memory_order_relaxed));
    kputs("\n\n");
    irq_restore(flags);
}

static void
run_task_tests(size_t task_id)
{
    const usize initial_sp           = cur_sp();
    const bool  initial_privilege_ok = (read_mstatus() & MSTATUS_MIE) != 0;
    const bool  callee_ok            = test_callee_saved() == 1;
    const u64   async_result =
        test_interrupt_saved((u64)task_id, OS_STRESS_PREEMPTIONS);
    const bool async_ok = async_result == 1 &&
                          atomic_load_explicit(&timer_preemptions[task_id],
                                               memory_order_relaxed) >=
                              OS_STRESS_PREEMPTIONS;
    const bool exception_ok       = test_exception_recovery(task_id);
    const bool syscall_ok         = test_syscall_abi();
    const bool has_admission_test = task_id == 0;
    const bool admission_ok = has_admission_test ? test_admission_abi() : true;
    const u64* own_stack    = task_id == 0 ? task0_stack : task1_stack;
    const bool stack_ok =
        task_stack_pointer_ok(task_id, initial_sp) &&
        task_stack_pointer_ok(task_id, cur_sp()) && cur_sp() == initial_sp &&
        task_stack_pointer_ok(task_id,
                              (usize)own_stack + STACK_WORDS * sizeof(u64) -
                                  16U - sizeof(TrapFrame));
    const bool guards_ok    = stack_guards_ok(task_id);
    const bool privilege_ok = initial_privilege_ok &&
                              (read_mstatus() & MSTATUS_MIE) != 0;
    const bool passed = memory_layout_passed && stack_ok && guards_ok &&
                        privilege_ok && callee_ok && async_ok && exception_ok &&
                        syscall_ok && admission_ok;

    print_task_report(task_id == 0 ? 'A' : 'B',
                      memory_layout_passed,
                      stack_ok,
                      guards_ok,
                      privilege_ok,
                      callee_ok,
                      async_ok,
                      async_result,
                      exception_ok,
                      syscall_ok,
                      admission_ok,
                      has_admission_test);
    atomic_store_explicit(&task_passed[task_id], passed, memory_order_release);
    atomic_store_explicit(&task_finished[task_id], true, memory_order_release);
    maybe_print_summary();
}

static _Noreturn void
runtime_task_loop(size_t task_id)
{
    const u64  period = task_id == 0 ? RT_PERIOD_A : RT_PERIOD_B;
    const u64  budget = task_id == 0 ? RT_BUDGET_A : RT_BUDGET_B;
    const bool bad_deadline =
        kernel_service_reserve_rt(period, budget, period - 1) == EINVAL;
    const bool bad_budget =
        syscall3(SYS_RESERVE_RT, period, period + 1, period) == EINVAL;
    /* Task A covers the direct API; task B keeps the legacy ECALL success
   * path covered in the M-mode regression profile. */
    const u64 result = task_id == 0 ?
                           kernel_service_reserve_rt(period, budget, period) :
                           syscall3(SYS_RESERVE_RT, period, budget, period);
    const u64 duplicate =
        result == 0 ?
            (task_id == 0 ? syscall3(SYS_RESERVE_RT, period, budget, period) :
                            kernel_service_reserve_rt(period, budget, period)) :
            EINVAL;
    const bool validation_ok = bad_deadline && bad_budget && duplicate == EBUSY;

    const usize flags = irq_save();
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

_Noreturn void
task_a_start(void)
{
    run_task_tests(0);
    runtime_task_loop(0);
}

_Noreturn void
task_b_start(void)
{
    run_task_tests(1);
    runtime_task_loop(1);
}

static _Noreturn void
idle_task_start(void)
{
    for (;;)
        __asm__ volatile("wfi" ::: "memory");
}

static void
task_birth(TaskContext* ctx, usize stack_high, void (*entry)(void))
{
    const usize frame_addr = stack_high - sizeof(TrapFrame);
    TrapFrame*  frame      = (TrapFrame*)frame_addr;
    *frame                 = (TrapFrame){ 0 };
    frame->mepc            = (usize)entry;
    frame->mstatus         = MSTATUS_TASK;
    ctx->ra                = (usize)trap_restore;
    ctx->sp                = frame_addr;
}

static void
tasks_init(void)
{
    stack_guards_init();
    task_birth(&contexts[0], stack_top(task0_stack), task_a_start);
    task_birth(&contexts[1], stack_top(task1_stack), task_b_start);
    task_birth(&contexts[IDLE_TASK], idle_stack_top(), idle_task_start);
}

static void
interrupt_init(void)
{
    const usize vector = (usize)trap_entry;
    __asm__ volatile("csrw mtvec, %0" ::"r"(vector) : "memory");
    platform_clockevent_set_deadline(platform_clocksource_read() + INTERVAL);
    const u64 timer_enable = u64_c(1) << 7;
    __asm__ volatile("csrs mie, %0" ::"r"(timer_enable) : "memory");
    /* Keep global MIE clear on the boot stack. MRET enables it for task 0. */
}

static void
schedule(bool voluntary_yield)
{
    const size_t cur =
        atomic_load_explicit(&current_task, memory_order_relaxed);
    const u64 now = platform_clocksource_read();
    size_t    next;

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
static u64
kernel_service_yield(void)
{
    const usize irq_state = irq_save();
    schedule(true);
    irq_restore(irq_state);
    return 0;
}

static u64
kernel_service_ticks(void)
{
    return atomic_load_explicit(&ticks, memory_order_relaxed);
}

static u64
kernel_service_reserve_window(u64 period, u64 budget, u64 deadline)
{
    const usize irq_state = irq_save();
    const u64   result    = admit(period, budget, deadline);
    irq_restore(irq_state);
    return result;
}

static u64
kernel_service_reserve_rt(u64 period, u64 budget, u64 deadline)
{
    const usize  irq_state = irq_save();
    const size_t current =
        atomic_load_explicit(&current_task, memory_order_relaxed);
    u64 result = EINVAL;
    if (current < TASK_COUNT) {
        result = runtime_reserve(current, period, budget, deadline);
        if (result == 0 && runtime_scheduler.active)
            schedule(false);
    }
    irq_restore(irq_state);
    return result;
}

static u64
kernel_service_rt_complete(void)
{
    const usize  irq_state = irq_save();
    const size_t current =
        atomic_load_explicit(&current_task, memory_order_relaxed);
    const u64 result =
        runtime_scheduler.active ?
            runtime_complete_current(current, platform_clocksource_read()) :
            EINVAL;
    if (result == 0)
        schedule(false);
    irq_restore(irq_state);
    return result;
}

void
trap_handler(TrapFrame* frame)
{
    u64 cause;
    __asm__ volatile("csrr %0, mcause" : "=r"(cause));
    const bool   is_irq = (cause >> 63) != 0;
    const u64    code   = cause & u64_c(0xff);
    const size_t cur =
        atomic_load_explicit(&current_task, memory_order_relaxed);

    if (!trap_frame_ok(cur, frame) || !stack_guards_ok(cur)) {
        atomic_store_explicit(&fatal_trap_seen, true, memory_order_release);
        kputs("FATAL stack/trap-frame corruption task=");
        kputhex(cur);
        kputs(" frame=");
        kputhex((usize)frame);
        kputc('\n');
        for (;;)
            __asm__ volatile("wfi");
    }

    if (is_irq && code == 7) {
        (void)atomic_fetch_add_explicit(&ticks, 1, memory_order_relaxed);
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
            frame->a0 =
                kernel_service_reserve_window(frame->a0, frame->a1, frame->a2);
            break;
        case SYS_RESERVE_RT:
            frame->a0 =
                kernel_service_reserve_rt(frame->a0, frame->a1, frame->a2);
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
               code ==
                   atomic_load_explicit(&exception_probe_expected_cause[cur],
                                        memory_order_relaxed) &&
               frame->mepc ==
                   atomic_load_explicit(&exception_probe_expected_pc[cur],
                                        memory_order_relaxed) &&
               (code == 2 || code == 5 || code == 7)) {
        /* Recover only from the exact, task-local exception probe that was
     * armed. */
        const u64 length = code == 2 ? 2 : 4;
        atomic_store_explicit(&exception_probe_cause[cur],
                              code,
                              memory_order_relaxed);
        atomic_store_explicit(&exception_probe_pc[cur],
                              frame->mepc,
                              memory_order_relaxed);
        atomic_store_explicit(&exception_probe_length[cur],
                              length,
                              memory_order_relaxed);
        atomic_store_explicit(&exception_probe_seen[cur],
                              1,
                              memory_order_release);
        frame->mepc += length;
    } else {
        atomic_store_explicit(&fatal_trap_seen, true, memory_order_release);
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

_Noreturn void
kernel_main(const void* fdt_blob)
{
    kputs("tag=");
    kputs(build_tag);
    kputc('\n');
    memory_layout_passed = test_memory_boundaries();
    kputs("BOOT memory-boundaries=");
    kputs(memory_layout_passed ? "PASS\n" : "FAIL\n");

    kputs("MEMORY fdt-pointer=");
    kputhex((usize)fdt_blob);
    kputc('\n');
    if (!memory_init((usize)fdt_blob,
                     (usize)__kernel_start,
                     (usize)__kernel_end)) {
        kputs("MEMORY fdt-or-ram-discovery=FAIL error=");
        kputhex((u64)memory_last_init_error());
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
        .image_start  = (usize)__kernel_image_start,
        .image_end    = (usize)__kernel_image_end,
        .text_start   = (usize)__text_start,
        .text_end     = (usize)__text_end,
        .rodata_start = (usize)__rodata_start,
        .rodata_end   = (usize)__rodata_end,
        .data_start   = (usize)__data_start,
        .data_end     = (usize)__data_end,
        .bss_start    = (usize)__bss_start,
        .bss_end      = (usize)__bss_end,
    };
    const bool boot_vm_passed = boot_vm_build(&boot_vm_space,
                                              &kernel_vm_layout,
                                              platform_boot_vm_descriptor());
    BootVmInfo boot_vm_info;
    const bool boot_vm_info_valid =
        boot_vm_passed && boot_vm_get_info(&boot_vm_space, &boot_vm_info);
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
    HeapInfo   heap_stats;
    const bool heap_stats_valid = heap_test_passed &&
                                  heap_get_info(&heap_stats);
    const bool heap_passed = heap_stats_valid &&
                             heap_stats.allocated_blocks == 0 &&
                             heap_stats.allocated_bytes == 0;
    SlabInfo   slab_stats;
    const bool slab_stats_valid = heap_passed && slab_get_info(&slab_stats);
    const bool slab_passed      = slab_stats_valid && slab_validate() &&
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
