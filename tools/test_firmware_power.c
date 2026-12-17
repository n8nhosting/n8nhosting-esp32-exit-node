/* Execute the battery/solar divider maths and the STATS power fields the firmware uses. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../firmware/components/rproxy/include/power_stats.h"

static void divider(void)
{
    /* 100k + 100k on a full 18650: 2.100 V at the pin is 4.200 V at the cell */
    assert(rproxy_power_scale(2100, 2000) == 4200);
    /* 200k over 100k on a 6 V panel, rounded to the nearest millivolt */
    assert(rproxy_power_scale(1833, 3000) == 5499);
    assert(rproxy_power_scale(1, 1500) == 2);            /* 1.5 mV rounds up */
    assert(rproxy_power_scale(0, 2000) == 0);
    /* a 12 V panel through 680k/100k at the ADC's top end does not overflow */
    assert(rproxy_power_scale(3100, 7800) == 24180);

    assert(!rproxy_power_ratio_ok(999) && rproxy_power_ratio_ok(1000) && rproxy_power_ratio_ok(20000) &&
           !rproxy_power_ratio_ok(20001));
}

static void calibration(void)
{
    /* a multimeter shows 3.97 V on the cell while the pin reads 1.990 V */
    uint32_t r = rproxy_power_ratio_for(3970, 1990);
    assert(r == 1995);
    assert(rproxy_power_scale(1990, r) == 3970);
    /* a pin that reads almost nothing cannot be calibrated against */
    assert(rproxy_power_ratio_for(3970, 99) == 0);
    /* nor can a result no real divider gives (typo: 39.7 V, or less than the pin) */
    assert(rproxy_power_ratio_for(39700, 1000) == 0);
    assert(rproxy_power_ratio_for(900, 1000) == 0);
}

static void trimmed_mean(void)
{
    /* two WiFi-disturbed outliers at each end do not move the middle half */
    uint32_t v[8] = { 2050, 0, 2048, 4095, 2052, 2046, 4095, 1 };
    assert(rproxy_power_trimmed_mean(v, 8) == 2049);
    assert(v[0] == 0 && v[7] == 4095);                  /* sorted in place */
    uint32_t one[1] = { 1234 };
    assert(rproxy_power_trimmed_mean(one, 1) == 1234);
    assert(rproxy_power_trimmed_mean(one, 0) == 0);
}

static void stats_fields(void)
{
    const int64_t s = 1000000;
    rproxy_power_t p = { .bat_at_us = 100 * s, .bat_mv = 3968, .sol_at_us = 100 * s, .sol_mv = 5512 };
    char buf[64] = "heap=1";
    int n = rproxy_power_append(buf, sizeof(buf), &p, 130 * s);
    assert(strcmp(buf, "heap=1 batmv=3968 solmv=5512") == 0 && n == (int)strlen(" batmv=3968 solmv=5512"));

    /* a dark panel (or none) leaves solar out; the battery still reports */
    buf[0] = 0;
    rproxy_power_t night = { .bat_at_us = 100 * s, .bat_mv = 3702 };
    rproxy_power_append(buf, sizeof(buf), &night, 100 * s);
    assert(strcmp(buf, " batmv=3702") == 0);

    /* a reading older than three periods is dropped instead of frozen */
    buf[0] = 0;
    p.bat_at_us = 100 * s - RPROXY_POWER_FRESH_US;
    rproxy_power_append(buf, sizeof(buf), &p, 100 * s + 1);
    assert(strcmp(buf, " solmv=5512") == 0);

    /* a board with nothing wired sends nothing */
    buf[0] = 0;
    rproxy_power_t none = { 0 };
    assert(rproxy_power_append(buf, sizeof(buf), &none, 130 * s) == 0 && buf[0] == 0);

    /* fields that do not fit are left out whole, never cut mid-number */
    char small[16] = "heap=123456";
    p.bat_at_us = 100 * s;
    assert(rproxy_power_append(small, sizeof(small), &p, 130 * s) == 0 && strcmp(small, "heap=123456") == 0);
}

int main(void)
{
    divider();
    calibration();
    trimmed_mean();
    stats_fields();
    puts("{\"ok\":true,\"groups\":4}");
    return 0;
}
