#include "probe.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#ifdef PROBE_TEST
esp_err_t test_start(void);
#endif

#ifndef PROBE_HISTORY_TEST
// Do not keep a full configuration on the main stack through boot and test calls.
static __attribute__((noinline)) int64_t health_interval(void)
{
    probe_config_t cfg = probe_defaults();
    if (probe_get(&cfg) != ESP_OK) ESP_LOGW(PROBE_TAG,"using fallback health interval");
    return (int64_t)cfg.system.health_s * 1000000;
}
#endif

void app_main(void)
{
#ifdef PROBE_HISTORY_TEST
    extern void history_test(void);
    history_test();
#else
#ifdef PROBE_TEST
    esp_err_t err = test_start();
#else
    extern void validation_start(void);
    extern void validation_ready(bool);
    validation_start();
    esp_err_t err = probe_start();
    extern esp_err_t management_start(void);
    // Always start management (at least USB recovery) even if probe_start() degraded.
    esp_err_t mgmt_err = management_start();
    if (!err) err = mgmt_err;
    validation_ready(!err);
#endif
    if (err) ESP_LOGE(PROBE_TAG,"degraded: %s",esp_err_to_name(err));
    int64_t interval = health_interval();
    int64_t next = esp_timer_get_time() + interval;
    for (;;) {
        int64_t left = next - esp_timer_get_time();
        if (left <= 0) {
            if (probe_publish(HEALTH_TICK) != ESP_OK) probe_log_health(HEALTH_TICK);
            next = esp_timer_get_time() + interval;
        } else {
            probe_dispatch((left + 999)/1000 + portTICK_PERIOD_MS);
        }
    }
#endif
}
