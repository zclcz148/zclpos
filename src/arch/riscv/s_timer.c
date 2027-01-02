#include "types.h"
#include "arch/s_timer.h"

#include <stddef.h>

#include "s_timer_math.h"
#include "sbi.h"

#define SIE_STIE (u64_c(1) << 5)

static u64          timer_interval_ticks;
static u64          timer_next_deadline;
static volatile u64 timer_tick_count;
static volatile u64 timer_missed_period_count;
static bool         timer_initialized;
static bool         timer_event_driven;
static u64          timer_previous_interrupt_time;
static u64          timer_max_lateness_ticks;
static u64          timer_total_lateness_ticks;
static u64          timer_max_jitter_ticks;

static u64
saturating_add_u64(u64 left, u64 right)
{
    return right > UINT64_MAX - left ? UINT64_MAX : left + right;
}

bool
arch_s_timer_read_time(u64* value)
{
    if (value == NULL)
        return false;
#if defined(__riscv)
    u64 now;
    __asm__ volatile("rdtime %0" : "=r"(now));
    *value = now;
    return true;
#else
    (void)value;
    return false;
#endif
}

static bool
program_deadline(u64 deadline)
{
    const SbiRet result = sbi_set_timer(deadline);
    return result.error == SBI_SUCCESS;
}

static void
mask_timer_interrupt(void)
{
#if defined(__riscv)
    __asm__ volatile("csrc sie, %0" : : "r"(SIE_STIE) : "memory");
#endif
}

static bool
fail_timer(void)
{
    (void)program_deadline(UINT64_MAX);
    mask_timer_interrupt();
    timer_initialized    = false;
    timer_event_driven   = false;
    timer_interval_ticks = 0U;
    timer_next_deadline  = 0U;
    return false;
}

bool
arch_s_timer_init(u64 interval_ticks)
{
    if (timer_initialized || interval_ticks == 0U ||
        !sbi_is_extension_available(SBI_EXT_TIME))
        return false;

    u64 now;
    if (!arch_s_timer_read_time(&now) || interval_ticks >= UINT64_MAX - now)
        return false;

    const u64 first_deadline = now + interval_ticks;
    if (!program_deadline(first_deadline))
        return false;

#if defined(__riscv)
    __asm__ volatile("csrs sie, %0" : : "r"(SIE_STIE) : "memory");
#else
    (void)program_deadline(UINT64_MAX);
    return false;
#endif

    timer_event_driven            = false;
    timer_interval_ticks          = interval_ticks;
    timer_next_deadline           = first_deadline;
    timer_previous_interrupt_time = now;
    timer_tick_count              = 0U;
    timer_missed_period_count     = 0U;
    timer_max_lateness_ticks      = 0U;
    timer_total_lateness_ticks    = 0U;
    timer_max_jitter_ticks        = 0U;
    timer_initialized             = true;
    return true;
}

/* Event-driven mode does not rearm itself; the scheduler chooses each event. */
bool
arch_s_timer_init_deadline(u64 first_deadline)
{
    if (timer_initialized || !sbi_is_extension_available(SBI_EXT_TIME))
        return false;
    u64 now;
    if (!arch_s_timer_read_time(&now) || first_deadline <= now ||
        !program_deadline(first_deadline))
        return false;
#if defined(__riscv)
    __asm__ volatile("csrs sie, %0" : : "r"(SIE_STIE) : "memory");
#else
    (void)program_deadline(UINT64_MAX);
    return false;
#endif
    timer_event_driven            = true;
    timer_interval_ticks          = 0U;
    timer_next_deadline           = first_deadline;
    timer_previous_interrupt_time = now;
    timer_tick_count              = 0U;
    timer_missed_period_count     = 0U;
    timer_max_lateness_ticks      = 0U;
    timer_total_lateness_ticks    = 0U;
    timer_max_jitter_ticks        = 0U;
    timer_initialized             = true;
    return true;
}

/* Replace the outstanding event with the scheduler's next absolute deadline. */
bool
arch_s_timer_set_deadline(u64 deadline)
{
    if (!timer_initialized || !timer_event_driven || deadline == 0U ||
        !program_deadline(deadline))
        return false;
    timer_next_deadline = deadline;
    return true;
}

bool
arch_s_timer_handle_interrupt(void)
{
    if (!timer_initialized || timer_tick_count == UINT64_MAX)
        return false;

    u64 now;
    u64 next_deadline;
    u64 skipped_periods;
    if (!arch_s_timer_read_time(&now))
        return fail_timer();

    if (timer_event_driven) {
        /* One-shot mode records delivery; scheduling code must arm the next
     * event. */
        const u64 lateness =
            now > timer_next_deadline ? now - timer_next_deadline : 0U;
        if (lateness > timer_max_lateness_ticks)
            timer_max_lateness_ticks = lateness;
        timer_total_lateness_ticks =
            saturating_add_u64(timer_total_lateness_ticks, lateness);
        timer_previous_interrupt_time = now;
        timer_next_deadline           = 0U;
        ++timer_tick_count;
        return true;
    }

    u64 lateness;
    u64 jitter;
    if (!arch_s_timer_measure_delivery(timer_next_deadline,
                                       timer_previous_interrupt_time,
                                       now,
                                       timer_interval_ticks,
                                       &lateness,
                                       &jitter) ||
        !arch_s_timer_advance_deadline(timer_next_deadline,
                                       now,
                                       timer_interval_ticks,
                                       &next_deadline,
                                       &skipped_periods) ||
        skipped_periods > UINT64_MAX - timer_missed_period_count ||
        !program_deadline(next_deadline))
        return fail_timer();

    if (lateness > timer_max_lateness_ticks)
        timer_max_lateness_ticks = lateness;
    timer_total_lateness_ticks =
        saturating_add_u64(timer_total_lateness_ticks, lateness);
    if (jitter > timer_max_jitter_ticks)
        timer_max_jitter_ticks = jitter;
    timer_previous_interrupt_time  = now;
    timer_next_deadline            = next_deadline;
    timer_missed_period_count     += skipped_periods;
    ++timer_tick_count;
    return true;
}

bool
arch_s_timer_stop(void)
{
    if (!timer_initialized)
        return false;

    const bool disarmed = program_deadline(UINT64_MAX);
    mask_timer_interrupt();
    timer_initialized    = false;
    timer_event_driven   = false;
    timer_interval_ticks = 0U;
    timer_next_deadline  = 0U;
    return disarmed;
}

bool
arch_s_timer_is_armed(void)
{
    return timer_initialized;
}

u64
arch_s_timer_ticks(void)
{
    return timer_tick_count;
}

u64
arch_s_timer_missed_periods(void)
{
    return timer_missed_period_count;
}

u64
arch_s_timer_next_deadline(void)
{
    return timer_next_deadline;
}

u64
arch_s_timer_max_lateness(void)
{
    return timer_max_lateness_ticks;
}

u64
arch_s_timer_total_lateness(void)
{
    return timer_total_lateness_ticks;
}

u64
arch_s_timer_max_jitter(void)
{
    return timer_max_jitter_ticks;
}
