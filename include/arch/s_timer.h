#ifndef ZCLPOS_ARCH_S_TIMER_H
#define ZCLPOS_ARCH_S_TIMER_H

#include <stdbool.h>
#include <stdint.h>

/*
 * Initialize the single-hart S-mode timer using SBI TIME. interval_ticks is
 * expressed in the platform timebase (not milliseconds). The SEE must expose
 * the architected time counter to S-mode (mcounteren.TM or equivalent
 * emulation); SBI TIME availability alone does not guarantee that permission.
 * This function programs the first absolute deadline and enables sie.STIE, but
 * deliberately leaves sstatus.SIE disabled; the scheduler enables it on task
 * sret only after every task context is ready.
 */
bool arch_s_timer_init(uint64_t interval_ticks);

/* Event-driven mode: arm an absolute deadline selected by the scheduler. */
bool arch_s_timer_init_deadline(uint64_t first_deadline);
bool arch_s_timer_set_deadline(uint64_t deadline);

/* Called only for scause interrupt code 5, with SIE already cleared by trap. */
bool arch_s_timer_handle_interrupt(void);

/* Disarm the SBI timer and mask sie.STIE. */
bool arch_s_timer_stop(void);

/* Whether this backend has armed a deadline and enabled sie.STIE. */
bool arch_s_timer_is_armed(void);

/* Monotonic count of supervisor timer interrupts handled by this runtime. */
uint64_t arch_s_timer_ticks(void);

/* Number of elapsed periodic slots skipped after a late interrupt. */
uint64_t arch_s_timer_missed_periods(void);

/* Current absolute deadline; zero when the timer is stopped. */
uint64_t arch_s_timer_next_deadline(void);

/* Read the monotonic platform time counter (same units as SBI TIME). */
bool arch_s_timer_read_time(uint64_t* value);

/* Timer delivery diagnostics, measured in platform timebase ticks. */
uint64_t arch_s_timer_max_lateness(void);
uint64_t arch_s_timer_total_lateness(void);
uint64_t arch_s_timer_max_jitter(void);

#endif
