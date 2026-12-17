/* Battery (18650) and solar input voltages for the STATS line.
 *
 * Each input reaches an ADC pin through a resistor divider (a cell's 4.2 V or
 * a panel's 7 V would destroy a 3.3 V pin). A low-priority task reads both
 * every 30 s and health_send() appends what is fresh as batmv= / solmv=.
 *
 * The S3's default GPIO 15/16 are ADC2, which WiFi also uses: adc_oneshot_read()
 * arbitrates and returns ESP_ERR_TIMEOUT while WiFi holds the converter, so a
 * reading retries a tick later and averages the middle half of 16 samples.
 * The C3 uses ADC1 (GPIO 3/4), which WiFi leaves alone.
 *
 * A pin with nothing wired floats and would report noise as a voltage. Before
 * a reading is reported the pin is pulled down briefly through the pad's
 * ~45 kOhm resistor: a divider still holds it up, a floating pin collapses to
 * 0 V and the input is left out. A dark panel reads 0 V and is left out too.
 * Nothing here touches the relay path. */
#include "sdkconfig.h"
#if CONFIG_RPROXY_POWER_MON
#include "power_monitor.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "argtable3/argtable3.h"
#include "driver/gpio.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_console.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

static const char *TAG = "power";

#define POWER_PERIOD_MS  30000
#define POWER_SAMPLES    16
#define POWER_SETTLE_MS  20          /* pin RC (divider + optional 100 nF) after switching the pull-down */
#define POWER_NVS_NS     "power"
#define POWER_ATTEN      ADC_ATTEN_DB_12   /* pin range about 0..3.1 V */

typedef struct {
    const char *key;                 /* console name: "bat" / "sol" */
    const char *label;
    int gpio;                        /* -1 = input not built */
    uint32_t def_ratio;
    adc_unit_t unit;
    adc_channel_t ch;
    adc_cali_handle_t cali;          /* NULL: eFuse has no calibration, use the nominal slope */
    uint32_t ratio;                  /* divider ratio x1000 */
    bool ready;
} power_in_t;

static power_in_t s_in[2] = {
    { .key = "bat", .label = "battery", .gpio = CONFIG_RPROXY_POWER_BAT_GPIO, .def_ratio = CONFIG_RPROXY_POWER_BAT_RATIO },
    { .key = "sol", .label = "solar",   .gpio = CONFIG_RPROXY_POWER_SOL_GPIO, .def_ratio = CONFIG_RPROXY_POWER_SOL_RATIO },
};
static adc_oneshot_unit_handle_t s_unit[2];
static SemaphoreHandle_t s_lock;     /* the converter, the pull-downs and the ratios */
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static rproxy_power_t s_pw;
static bool s_running;

static const char *nvs_key(const power_in_t *in) { return in == &s_in[0] ? "bat_div" : "sol_div"; }

static uint32_t ratio_load(const power_in_t *in)
{
    nvs_handle_t h;
    uint32_t r = 0;
    if (nvs_open(POWER_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_u32(h, nvs_key(in), &r) != ESP_OK) r = 0;
        nvs_close(h);
    }
    return rproxy_power_ratio_ok(r) ? r : in->def_ratio;
}

static esp_err_t ratio_store(const power_in_t *in, uint32_t r, bool erase)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(POWER_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = erase ? nvs_erase_key(h, nvs_key(in)) : nvs_set_u32(h, nvs_key(in), r);
    if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

static bool input_init(power_in_t *in)
{
    if (in->gpio < 0) return false;
    if (adc_oneshot_io_to_channel(in->gpio, &in->unit, &in->ch) != ESP_OK) {
        ESP_LOGE(TAG, "GPIO %d has no ADC channel; %s input left out", in->gpio, in->label);
        return false;
    }
    if (!s_unit[in->unit]) {
        adc_oneshot_unit_init_cfg_t ucfg = { .unit_id = in->unit, .ulp_mode = ADC_ULP_MODE_DISABLE };
        if (adc_oneshot_new_unit(&ucfg, &s_unit[in->unit]) != ESP_OK) {
            s_unit[in->unit] = NULL;
            ESP_LOGE(TAG, "ADC%d unavailable; %s input left out", in->unit + 1, in->label);
            return false;
        }
    }
    adc_oneshot_chan_cfg_t ccfg = { .atten = POWER_ATTEN, .bitwidth = ADC_BITWIDTH_DEFAULT };
    if (adc_oneshot_config_channel(s_unit[in->unit], in->ch, &ccfg) != ESP_OK) return false;
#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    adc_cali_curve_fitting_config_t cal = { .unit_id = in->unit, .chan = in->ch, .atten = POWER_ATTEN,
                                            .bitwidth = ADC_BITWIDTH_DEFAULT };
    if (adc_cali_create_scheme_curve_fitting(&cal, &in->cali) != ESP_OK) in->cali = NULL;
#elif ADC_CALI_SCHEME_LINE_FITTING_SUPPORTED
    adc_cali_line_fitting_config_t cal = { .unit_id = in->unit, .atten = POWER_ATTEN, .bitwidth = ADC_BITWIDTH_DEFAULT };
    if (adc_cali_create_scheme_line_fitting(&cal, &in->cali) != ESP_OK) in->cali = NULL;
#endif
    in->ratio = ratio_load(in);
    in->ready = true;
    ESP_LOGI(TAG, "%s on GPIO %d (ADC%d ch%d), divider x%lu.%03lu%s", in->label, in->gpio, in->unit + 1, in->ch,
             (unsigned long)(in->ratio / 1000), (unsigned long)(in->ratio % 1000), in->cali ? "" : ", uncalibrated ADC");
    return true;
}

/* Millivolts at the pin; false when WiFi kept the converter for most tries. Caller holds s_lock. */
static bool pin_mv(power_in_t *in, uint32_t *mv)
{
    uint32_t v[POWER_SAMPLES];
    size_t n = 0;
    for (int tries = 0; n < POWER_SAMPLES && tries < POWER_SAMPLES * 8; tries++) {
        int raw = 0;
        if (adc_oneshot_read(s_unit[in->unit], in->ch, &raw) == ESP_OK) v[n++] = raw < 0 ? 0 : (uint32_t)raw;
        else vTaskDelay(1);
    }
    if (n < POWER_SAMPLES / 2) return false;
    int raw = (int)rproxy_power_trimmed_mean(v, n), out = 0;
    if (!in->cali || adc_cali_raw_to_voltage(in->cali, raw, &out) != ESP_OK)
        out = raw * 3100 / 4095;                 /* nominal 12 dB slope */
    *mv = out < 0 ? 0 : (uint32_t)out;
    return true;
}

/* One reading: pin millivolts and whether anything drives the pin. Caller holds s_lock. */
static bool input_read(power_in_t *in, uint32_t *mv, bool *driven)
{
    if (!pin_mv(in, mv)) return false;
    if (*mv < RPROXY_POWER_FLOAT_MV) {
        *driven = false;
        return true;
    }
    uint32_t pulled = 0;
    gpio_pulldown_en(in->gpio);
    vTaskDelay(pdMS_TO_TICKS(POWER_SETTLE_MS));
    bool ok = pin_mv(in, &pulled);
    gpio_pulldown_dis(in->gpio);
    vTaskDelay(pdMS_TO_TICKS(POWER_SETTLE_MS));
    if (!ok) return false;
    *driven = pulled >= RPROXY_POWER_FLOAT_MV;
    return true;
}

static void power_task(void *arg)
{
    (void)arg;
    for (;;) {
        for (int i = 0; i < 2; i++) {
            power_in_t *in = &s_in[i];
            if (!in->ready) continue;
            uint32_t mv = 0;
            bool driven = false;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            bool ok = input_read(in, &mv, &driven);
            uint32_t volts_mv = rproxy_power_scale(mv, in->ratio);
            xSemaphoreGive(s_lock);
            if (!ok) continue;                   /* keep the last value; it ages out after 90 s */
            int64_t now = esp_timer_get_time();
            taskENTER_CRITICAL(&s_mux);
            int64_t *at = i == 0 ? &s_pw.bat_at_us : &s_pw.sol_at_us;
            uint32_t *val = i == 0 ? &s_pw.bat_mv : &s_pw.sol_mv;
            *at = driven ? now : 0;              /* unplugged or dark: gone from the next STATS */
            *val = driven ? volts_mv : 0;
            taskEXIT_CRITICAL(&s_mux);
        }
        vTaskDelay(pdMS_TO_TICKS(POWER_PERIOD_MS));
    }
}

void power_monitor_start(void)
{
    static bool started;
    if (started) return;
    started = true;
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return;
    bool any = false;
    for (int i = 0; i < 2; i++) any |= input_init(&s_in[i]);
    if (!any) return;
    /* no logging on this task's path: 2.5 KB is plenty and the C3 is short of RAM */
    if (xTaskCreate(power_task, "power_mon", 2560, NULL, tskIDLE_PRIORITY + 1, NULL) != pdPASS) {
        ESP_LOGE(TAG, "no memory for the power task");
        return;
    }
    s_running = true;
}

void power_monitor_snapshot(rproxy_power_t *out)
{
    taskENTER_CRITICAL(&s_mux);
    *out = s_pw;
    taskEXIT_CRITICAL(&s_mux);
}

/* ---- console: power [div|cal <bat|sol> <value> | reset] ------------------- */

static struct {
    struct arg_str *action;
    struct arg_str *which;
    struct arg_str *value;
    struct arg_end *end;
} pw_args;

static power_in_t *input_named(const char *name)
{
    for (int i = 0; i < 2; i++)
        if (strcmp(name, s_in[i].key) == 0) return s_in[i].ready ? &s_in[i] : NULL;
    return NULL;
}

static void print_input(power_in_t *in)
{
    if (!in->ready) {
        printf("  %-7s  not built%s\n", in->label, in->gpio < 0 ? "" : " (no ADC channel on this GPIO)");
        return;
    }
    uint32_t mv = 0, ratio;
    bool driven = false, ok;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    ok = input_read(in, &mv, &driven);
    ratio = in->ratio;
    xSemaphoreGive(s_lock);
    printf("  %-7s  GPIO %d (ADC%d ch%d)  divider x%lu.%03lu  ", in->label, in->gpio, in->unit + 1, in->ch,
           (unsigned long)(ratio / 1000), (unsigned long)(ratio % 1000));
    if (!ok) printf("ADC busy (WiFi), try again\n");
    else if (!driven && mv < RPROXY_POWER_FLOAT_MV) printf("pin %lu mV: no voltage (not wired, or a dark panel)\n", (unsigned long)mv);
    else if (!driven) printf("pin %lu mV but floating: nothing wired\n", (unsigned long)mv);
    else {
        uint32_t v = rproxy_power_scale(mv, ratio);
        printf("pin %lu mV -> %lu.%03lu V\n", (unsigned long)mv, (unsigned long)(v / 1000), (unsigned long)(v % 1000));
    }
}

static int cmd_power(int argc, char **argv)
{
    if (arg_parse(argc, argv, (void **)&pw_args) != 0) {
        arg_print_errors(stdout, pw_args.end, argv[0]);
        return 1;
    }
    if (!s_running) {
        printf("power monitor is not running (see the boot log)\n");
        return 1;
    }
    const char *act = pw_args.action->count ? pw_args.action->sval[0] : "status";
    if (strcmp(act, "status") == 0) {
        printf("power:\n");
        for (int i = 0; i < 2; i++) print_input(&s_in[i]);
        return 0;
    }
    if (strcmp(act, "reset") == 0) {
        for (int i = 0; i < 2; i++) {
            if (!s_in[i].ready) continue;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_in[i].ratio = s_in[i].def_ratio;
            xSemaphoreGive(s_lock);
            ratio_store(&s_in[i], 0, true);
        }
        printf("Divider ratios back to the build defaults.\n");
        return 0;
    }
    bool div = strcmp(act, "div") == 0, cal = strcmp(act, "cal") == 0;
    if (!div && !cal) {
        printf("Usage: power [status | div <bat|sol> <ratio> | cal <bat|sol> <volts> | reset]\n");
        return 1;
    }
    power_in_t *in = pw_args.which->count ? input_named(pw_args.which->sval[0]) : NULL;
    char *end = NULL;
    float x = pw_args.value->count ? strtof(pw_args.value->sval[0], &end) : NAN;
    if (!in || !end || *end || !isfinite(x) || x <= 0) {
        printf("Usage: power %s <bat|sol> <%s>   e.g. power %s\n", act, div ? "ratio" : "volts",
               div ? "div sol 3.2" : "cal bat 3.97");
        return 1;
    }
    uint32_t ratio;
    if (div) {
        ratio = (uint32_t)lroundf(x * 1000.0f);
        if (!rproxy_power_ratio_ok(ratio)) {
            printf("A divider ratio is between 1 and 20 (R_top + R_bottom) / R_bottom.\n");
            return 1;
        }
    } else {
        uint32_t mv = 0;
        bool driven = false;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool ok = input_read(in, &mv, &driven);
        xSemaphoreGive(s_lock);
        ratio = ok && driven ? rproxy_power_ratio_for((uint32_t)lroundf(x * 1000.0f), mv) : 0;
        if (!ratio) {
            printf("Cannot calibrate: the %s pin reads %lu mV%s. Check the wiring, or set the ratio with 'power div'.\n",
                   in->label, (unsigned long)mv, ok && !driven ? " (nothing drives it)" : "");
            return 1;
        }
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    in->ratio = ratio;
    xSemaphoreGive(s_lock);
    esp_err_t err = ratio_store(in, ratio, false);
    printf("%s divider x%lu.%03lu%s\n", in->label, (unsigned long)(ratio / 1000), (unsigned long)(ratio % 1000),
           err == ESP_OK ? " saved." : " set until restart (NVS write failed).");
    return 0;
}

void power_monitor_register_console(void)
{
    pw_args.action = arg_str0(NULL, NULL, "<action>", "status|div|cal|reset");
    pw_args.which  = arg_str0(NULL, NULL, "<input>", "bat | sol");
    pw_args.value  = arg_str0(NULL, NULL, "<value>", "divider ratio, or the volts a multimeter shows");
    pw_args.end    = arg_end(3);
    const esp_console_cmd_t cmd = {
        .command = "power",
        .help = "Battery/solar voltages: power [status | div <bat|sol> <ratio> | cal <bat|sol> <volts> | reset]",
        .hint = NULL,
        .func = &cmd_power,
        .argtable = &pw_args,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&cmd));
}
#endif
