/* Battery and solar voltage fields of the STATS line, independent of IDF for host testing.
 *
 * Each input reaches its ADC pin through a resistor divider; the board
 * reports the voltage before the divider (pin mV x ratio) in millivolts. */
#ifndef RPROXY_POWER_STATS_H
#define RPROXY_POWER_STATS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    int64_t bat_at_us;                           /* 0 = no battery reading yet */
    uint32_t bat_mv;
    int64_t sol_at_us;                           /* 0 = no solar reading (dark or not wired) */
    uint32_t sol_mv;
} rproxy_power_t;

/* Readings come every 30 s; one older than three periods is not reported. */
#define RPROXY_POWER_FRESH_US (90LL * 1000000)

/* Divider ratio in thousandths: 2000 = two equal resistors (4.2 V -> 2.1 V).
 * 1.0 (no divider) .. 20.0 (a 12 V panel needs about 8). */
#define RPROXY_POWER_RATIO_MIN 1000u
#define RPROXY_POWER_RATIO_MAX 20000u

/* A pin under the internal pull-down (~45 kOhm) that reads below this is not
 * driven by anything: an unwired, floating input. A 100k/100k divider on a
 * 3.0 V cell still holds the pin near 0.7 V against the pull-down. */
#define RPROXY_POWER_FLOAT_MV 40u

static inline bool rproxy_power_ratio_ok(uint32_t ratio_x1000)
{
    return ratio_x1000 >= RPROXY_POWER_RATIO_MIN && ratio_x1000 <= RPROXY_POWER_RATIO_MAX;
}

/* Voltage before the divider, rounded to the nearest millivolt. */
static inline uint32_t rproxy_power_scale(uint32_t pin_mv, uint32_t ratio_x1000)
{
    return (uint32_t)(((uint64_t)pin_mv * ratio_x1000 + 500) / 1000);
}

/* The ratio that makes the current pin reading equal a voltage measured with
 * a multimeter, or 0 when the pin reading is too small to calibrate against
 * or the result is not a plausible divider. */
static inline uint32_t rproxy_power_ratio_for(uint32_t actual_mv, uint32_t pin_mv)
{
    if (pin_mv < 100) return 0;
    uint32_t r = (uint32_t)(((uint64_t)actual_mv * 1000 + pin_mv / 2) / pin_mv);
    return rproxy_power_ratio_ok(r) ? r : 0;
}

/* Mean of the middle half of n samples (sorted in place): ADC noise and the
 * odd sample taken while WiFi held the converter do not move the result. */
static inline uint32_t rproxy_power_trimmed_mean(uint32_t *v, size_t n)
{
    if (n == 0) return 0;
    for (size_t i = 1; i < n; i++) {
        uint32_t x = v[i];
        size_t j = i;
        for (; j > 0 && v[j - 1] > x; j--) v[j] = v[j - 1];
        v[j] = x;
    }
    size_t lo = n / 4, hi = n - n / 4;
    uint64_t sum = 0;
    for (size_t i = lo; i < hi; i++) sum += v[i];
    return (uint32_t)((sum + (hi - lo) / 2) / (hi - lo));
}

/* Append " batmv=<mV> solmv=<mV>" for the fresh readings to the NUL-terminated
 * buf. Returns the characters appended; 0 when nothing is fresh or the
 * fields do not fit. */
static inline int rproxy_power_append(char *buf, size_t cap, const rproxy_power_t *p, int64_t now_us)
{
    char f[40];
    int n = 0;
    if (p->bat_at_us > 0 && now_us - p->bat_at_us < RPROXY_POWER_FRESH_US)
        n += snprintf(f + n, sizeof(f) - n, " batmv=%lu", (unsigned long)p->bat_mv);
    if (p->sol_at_us > 0 && now_us - p->sol_at_us < RPROXY_POWER_FRESH_US)
        n += snprintf(f + n, sizeof(f) - n, " solmv=%lu", (unsigned long)p->sol_mv);
    size_t used = strlen(buf);
    if (n <= 0 || used + (size_t)n >= cap) return 0;
    memcpy(buf + used, f, (size_t)n + 1);
    return n;
}

#endif
