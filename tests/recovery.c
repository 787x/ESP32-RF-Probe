// Link wrappers are active only during the MANUAL test boot, before a software reset.
#include "monitor_internal.h"
#include "probe.h"
#include <string.h>
static atomic_bool fake, held;
static atomic_int prepare_failures, stop_failures, early, begin_failures;
static atomic_bool delay_prepare;

esp_err_t __real_driver_prepare(const probe_config_t *, unsigned, uint8_t *, unsigned *, rf_id_t *);
esp_err_t __real_driver_begin(rf_id_t, uint8_t, const probe_config_t *);
esp_err_t __real_driver_end(rf_id_t);
bool __real_driver_active(rf_id_t);
esp_err_t __wrap_driver_prepare(const probe_config_t *c, unsigned mask, uint8_t *list, unsigned *count,
                                rf_id_t *id)
{
    if (!fake) return __real_driver_prepare(c, mask, list, count, id);
    assert(!held);
    if (atomic_exchange(&delay_prepare, false)) vTaskDelay(pdMS_TO_TICKS(4400));
    *id = RF_BLE;
    if (prepare_failures > 0) {
        prepare_failures--;
        return ESP_FAIL;
    }
    return ESP_OK;
}
esp_err_t __wrap_driver_begin(rf_id_t id, uint8_t ch, const probe_config_t *c)
{
    if (!fake) return __real_driver_begin(id, ch, c);
    assert(!held);
    held = true;
    if (begin_failures > 0) {
        begin_failures--;
        return ESP_FAIL;
    }
    return ESP_OK;
}
esp_err_t __wrap_driver_end(rf_id_t id)
{
    if (!fake) return __real_driver_end(id);
    assert(held);
    if (stop_failures > 0) {
        stop_failures--;
        return ESP_ERR_TIMEOUT;
    }
    held = false;
    return ESP_OK;
}
bool __wrap_driver_active(rf_id_t id)
{
    if (!fake) return __real_driver_active(id);
    if (early > 0) {
        early--;
        return false;
    }
    return held;
}
#define REQUIRE(expr)                                                                                   \
    do {                                                                                                \
        if (!(expr)) {                                                                                  \
            ESP_LOGE("test", "TEST FAIL recovery %d", __LINE__);                                        \
            abort();                                                                                    \
        }                                                                                               \
    } while (0)
void recovery_tests(void)
{
    probe_config_t old;
    REQUIRE(!probe_get(&old));
    probe_config_t c = old;
    c.ble_monitor.enabled = 1;
    c.ble_monitor.scan_duration_ms = 500;
    c.scheduler.slice_ms = 100;
    c.scheduler.recovery_ms = 60;
    c.scheduler.retries = 3;
    fake = true;
    begin_failures = 1;
    stop_failures = 2;
    early = 1;
    REQUIRE(!monitor_start_locked(&c, MON_BLE));
    vTaskDelay(pdMS_TO_TICKS(40));
    monitor_status_t s;
    REQUIRE(!monitor_status(&s) && s.phase == MON_FAULT && s.owner == RF_BLE && held);
    vTaskDelay(pdMS_TO_TICKS(800));
    REQUIRE(!monitor_status(&s));
    const radio_metrics_t *m = &s.radio[RF_BLE];
    REQUIRE(m->actual_us >= 500000 && m->start_errors == 1 && m->stop_errors == 2 &&
            m->interrupted == 1 && m->retries == 2);
    REQUIRE(!monitor_pause() && !held);
    unsigned rev = s.revision;
    prepare_failures = 1;
    REQUIRE(monitor_apply(&c) == ESP_FAIL && probe_persistence_status().synchronized);
    REQUIRE(!monitor_status(&s) && s.phase == MON_PAUSED && !s.restore_error && s.revision == rev);
    delay_prepare = true;
    REQUIRE(monitor_apply(&c) == ESP_ERR_TIMEOUT);
    monitor_command_t cmd;
    REQUIRE(!monitor_command(0, &cmd) && cmd.state == CMD_CANCEL_REQUESTED);
    REQUIRE(monitor_resume() == ESP_ERR_INVALID_STATE);
    vTaskDelay(pdMS_TO_TICKS(650));
    REQUIRE(!monitor_command(cmd.id, &cmd) && cmd.state == CMD_CANCELLED);
    REQUIRE(!monitor_status(&s) && s.phase == MON_PAUSED && s.revision == rev);
    prepare_failures = 2;
    REQUIRE(monitor_apply(&c) == ESP_FAIL);
    REQUIRE(!monitor_status(&s) && s.phase == MON_FAULT && s.restore_error == ESP_FAIL && !held);
    REQUIRE(!monitor_stop() && !monitor_commit_locked(&old));
    c.scheduler.command_ms=500;
    REQUIRE(!monitor_start_locked(&c, MON_BLE));
    vTaskDelay(pdMS_TO_TICKS(30));
    stop_failures=10;
    REQUIRE(monitor_stop()==ESP_ERR_NOT_FINISHED);
    REQUIRE(!monitor_command(0,&cmd) && cmd.state==CMD_EXECUTING);
    vTaskDelay(pdMS_TO_TICKS(250));
    REQUIRE(!monitor_command(cmd.id,&cmd) && cmd.state==CMD_FINISHED && !cmd.result && !held);
    extern atomic_uint test_commit_delay;
    test_commit_delay=750;
    REQUIRE(probe_save(&c)==ESP_ERR_NOT_FINISHED && probe_save_phase()==SAVE_COMMITTED);
    REQUIRE(!monitor_command(0,&cmd) && cmd.state==CMD_EXECUTING);
    REQUIRE(!probe_get(&c) && c.scheduler.command_ms==old.scheduler.command_ms);
    vTaskDelay(pdMS_TO_TICKS(800));
    REQUIRE(!monitor_command(cmd.id,&cmd) && !cmd.result && probe_save_phase()==SAVE_EFFECTIVE);
    REQUIRE(!probe_get(&c) && c.scheduler.command_ms==500 && probe_persistence_status().synchronized);
    REQUIRE(!probe_save(&old));
    fake = false;
    ESP_LOGI("pr2",
             "PASS scheduler faults, timeout, cancellation, late completion and rollback (no RF)");
}
