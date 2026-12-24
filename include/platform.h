#ifndef ZCLPOS_PLATFORM_H
#define ZCLPOS_PLATFORM_H

#include <stdint.h>

struct BootVmPlatform;

/* Platform services used by generic kernel code. */
void platform_console_putc(uint8_t character);
uint64_t platform_clocksource_read(void);
int platform_clockevent_set_deadline(uint64_t absolute_ticks);
uint64_t platform_timebase_frequency(void);
const struct BootVmPlatform *platform_boot_vm_descriptor(void);

#endif
