/* Battery (18650) and solar input voltages for the STATS line. */
#ifndef RPROXY_POWER_MONITOR_H
#define RPROXY_POWER_MONITOR_H

#include "power_stats.h"

/* Start the reading task (CONFIG_RPROXY_POWER_MON); safe to call once at init. */
void power_monitor_start(void);

/* Copy the latest readings; times are 0 until an input has been seen. */
void power_monitor_snapshot(rproxy_power_t *out);

/* Register the "power" console command (status, divider ratio, calibration). */
void power_monitor_register_console(void);

#endif
