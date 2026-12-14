#include "probe.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#ifdef PROBE_TEST
void test_nvs_init_errors(void);
void run_tests(void);
#endif

void app_main(void)
{
#ifdef PROBE_TEST
    test_nvs_init_errors();
#endif
    esp_err_t err = probe_start();
    if (err) ESP_LOGE(PROBE_TAG,"degraded: %s",esp_err_to_name(err));
#ifdef PROBE_TEST
    run_tests();
#endif
    probe_config_t cfg = probe_defaults();
    if (probe_get(&cfg) != ESP_OK) ESP_LOGW(PROBE_TAG,"using fallback health interval");
    int64_t interval = (int64_t)cfg.system.health_s * 1000000;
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
}
