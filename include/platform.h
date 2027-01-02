#ifndef ZCLPOS_PLATFORM_H
#define ZCLPOS_PLATFORM_H

#include "types.h"

struct BootVmPlatform;

/* Platform services used by generic kernel code. */
void platform_console_putc(u8 character);

u64 platform_clocksource_read(void);

int platform_clockevent_set_deadline(u64 absolute_ticks);

u64 platform_timebase_frequency(void);

const struct BootVmPlatform* platform_boot_vm_descriptor(void);

#endif
