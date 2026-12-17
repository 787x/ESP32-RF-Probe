#include "history.h"
// Link wrappers are active only during the MANUAL test boot, before a software reset.
#include "monitor_internal.h"
#include "probe.h"
#include "nvs.h"
#include "esp_heap_caps.h"
#include <string.h>
static atomic_bool fake, held;
static atomic_uint ed_starts;
extern void test_ed_transition(unsigned ch);
extern void esp_ieee802154_ed_failed(uint16_t error);
extern void esp_ieee802154_energy_detect_done(int8_t power);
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
    if (id==RF_ED) {
        ed_starts++;
        test_ed_transition(ch);
    }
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
    if (id==RF_ED) test_ed_transition(0);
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
void recovery_tests(probe_config_t *old, probe_config_t *c, unsigned *saves)
{
    REQUIRE(!probe_get(old));
    *c = *old;
    c->ble_monitor.enabled = 1;
    c->ble_monitor.scan_duration_ms = 500;
    c->scheduler.slice_ms = 100;
    c->scheduler.recovery_ms = 60;
    c->scheduler.retries = 3;
    fake = true;
    begin_failures = 1;
    stop_failures = 2;
    early = 1;
    REQUIRE(!monitor_start_locked(c, MON_BLE));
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
    // The failed candidate and the delayed APPLY below must never touch history.
    c->storage.enabled=1;
    c->storage.mode=1;
    c->storage.records=32;
    c->storage.cache_kib=64;
    prepare_failures = 1;
    REQUIRE(monitor_apply(c) == ESP_FAIL && probe_persistence_status().synchronized);
    REQUIRE(!monitor_status(&s) && s.phase == MON_PAUSED && !s.restore_error && s.revision == rev);
    REQUIRE(probe_capability(FEATURE_STORAGE)==CAP_OFF);
    delay_prepare = true;
    REQUIRE(monitor_apply(c) == ESP_ERR_TIMEOUT);
    monitor_command_t cmd;
    REQUIRE(!monitor_command(0, &cmd) && cmd.state == CMD_CANCEL_REQUESTED);
    REQUIRE(monitor_resume() == ESP_ERR_INVALID_STATE);
    vTaskDelay(pdMS_TO_TICKS(650));
    REQUIRE(!monitor_command(cmd.id, &cmd) && cmd.state == CMD_CANCELLED);
    REQUIRE(!monitor_status(&s) && s.phase == MON_PAUSED && s.revision == rev);
    prepare_failures = 2;
    REQUIRE(monitor_apply(c) == ESP_FAIL);
    REQUIRE(!monitor_status(&s) && s.phase == MON_FAULT && s.restore_error == ESP_FAIL && !held);
    REQUIRE(!monitor_stop() && !probe_load());
    c->scheduler.command_ms=500;
    REQUIRE(!monitor_start_locked(c, MON_BLE));
    vTaskDelay(pdMS_TO_TICKS(30));
    stop_failures=10;
    REQUIRE(monitor_stop()==ESP_ERR_NOT_FINISHED);
    REQUIRE(!monitor_command(0,&cmd) && cmd.state==CMD_EXECUTING);
    vTaskDelay(pdMS_TO_TICKS(250));
    REQUIRE(!monitor_command(cmd.id,&cmd) && cmd.state==CMD_FINISHED && !cmd.result && !held);
    extern atomic_uint test_commit_delay;
    while (probe_dispatch(0)) {}
    unsigned before=*saves;
    test_commit_delay=750;
    REQUIRE(probe_save(c)==ESP_ERR_NOT_FINISHED && probe_save_phase()==SAVE_COMMITTED);
    REQUIRE(!monitor_command(0,&cmd) && cmd.state==CMD_EXECUTING);
    REQUIRE(probe_capability(FEATURE_STORAGE)==CAP_OFF);
    REQUIRE(probe_apply_ticket()==cmd.id && !probe_finish_pending(cmd.id+1,ESP_OK));
    REQUIRE(probe_load()==ESP_ERR_INVALID_STATE && probe_restore()==ESP_ERR_INVALID_STATE);
    REQUIRE(!probe_get(c) && c->scheduler.command_ms==old->scheduler.command_ms);
    vTaskDelay(pdMS_TO_TICKS(800));
    REQUIRE(!monitor_command(cmd.id,&cmd) && !cmd.result && probe_save_phase()==SAVE_EFFECTIVE);
    REQUIRE(!probe_get(c) && c->scheduler.command_ms==500 && probe_persistence_status().synchronized);
    REQUIRE(probe_capability(FEATURE_STORAGE)==CAP_ON);
    monitor_subscription_t other[2];
    REQUIRE(!monitor_subscribe(other)&&!monitor_subscribe(other+1));
    REQUIRE(!probe_finish_pending(cmd.id,ESP_FAIL));
    nvs_handle_t ns;
    REQUIRE(!nvs_open("probe_test",NVS_READONLY,&ns));
    char key[6], after[6];
    size_t n=sizeof(key);
    REQUIRE(!nvs_get_str(ns,"snapshot",key,&n));
    char *blob=heap_caps_malloc(PROBE_TEXT_MAX+4,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    n=PROBE_TEXT_MAX+4;
    REQUIRE(blob && !nvs_get_blob(ns,key,blob,&n) && !probe_decode(blob,c));
    REQUIRE(c->scheduler.command_ms==500 && !monitor_status(&s));
    rev=s.revision;
    while (probe_dispatch(0)) {}
    REQUIRE(*saves==before+1);
    test_commit_delay=850;
    REQUIRE(probe_load()==ESP_ERR_NOT_FINISHED && !probe_persistence_status().synchronized);
    REQUIRE(!monitor_command(probe_apply_ticket(),&cmd) && cmd.state==CMD_EXECUTING);
    REQUIRE(!probe_finish_pending(cmd.id-1,ESP_OK));
    REQUIRE(probe_save(old)==ESP_ERR_INVALID_STATE && probe_load()==ESP_ERR_INVALID_STATE);
    REQUIRE(probe_import(blob)==ESP_ERR_INVALID_STATE && !probe_get(c));
    REQUIRE(c->scheduler.command_ms==500 && probe_save_phase()==SAVE_COMMITTED);
    vTaskDelay(pdMS_TO_TICKS(550));
    REQUIRE(!monitor_command(cmd.id,&cmd) && cmd.state==CMD_FINISHED && !cmd.result);
    REQUIRE(!probe_finish_pending(cmd.id,ESP_OK) && !probe_dispatch(0) && *saves==before+1);
    REQUIRE(!monitor_status(&s) && s.revision==rev+1 && s.phase==MON_IDLE);
    REQUIRE(probe_save_phase()==SAVE_EFFECTIVE && probe_persistence_status().synchronized);
    n=sizeof(after);
    REQUIRE(!nvs_get_str(ns,"snapshot",after,&n) && !strcmp(key,after));
    REQUIRE(!probe_load() && !probe_get(c) && c->scheduler.command_ms==500);
    REQUIRE(!monitor_unsubscribe(other[0])&&!monitor_unsubscribe(other[1]));
    history_status_t *hs=heap_caps_malloc(sizeof(*hs),MALLOC_CAP_SPIRAM);
    REQUIRE(hs&&!history_status(hs)&&hs->enabled&&hs->records&&!hs->pending);
    history_filter_t filter={.cache=true};
    history_cursor_t cursor={0};
    history_record_t *row=heap_caps_malloc(sizeof(*row),MALLOC_CAP_SPIRAM);
    history_range_t gap;
    REQUIRE(row&&history_next(&filter,&cursor,row,&gap)==H_RECORD&&!row->persistent);
    c->privacy.address=2;
    REQUIRE(!probe_save(c)&&history_next(&filter,&cursor,row,&gap)==H_STALE);
    REQUIRE(!history_status(hs)&&hs->purged&&!hs->pending);
    free(row);free(hs);
    ESP_LOGI("pr3","PASS staged RAM, rollback, both external readers, delayed APPLY, privacy purge");
    free(blob);
    nvs_close(ns);
    REQUIRE(!probe_save(old));
    ESP_LOGI("pr2","PASS detached load/save exclusion, selector, revision and duplicate completion");
    c->ieee802154.enabled=c->ieee802154.energy=1;
    c->ieee802154.receive_enabled=0;
    c->scheduler.ed_grace_ms=20;
    c->ble_monitor.scan_duration_ms=200;
    REQUIRE(!monitor_start_locked(c,MON_BLE|MON_154));
    vTaskDelay(pdMS_TO_TICKS(450));
    REQUIRE(!monitor_status(&s) && s.ed_quarantined && ed_starts==1 &&
            s.radio[RF_ED].timeouts && !s.counts[RF_ED].received);
    unsigned switches=s.radio[RF_BLE].switches;
    REQUIRE(!monitor_stop() && !monitor_start_locked(c,MON_BLE|MON_154));
    vTaskDelay(pdMS_TO_TICKS(250));
    REQUIRE(!monitor_status(&s) && s.radio[RF_BLE].switches>switches && ed_starts==1);
    REQUIRE(!monitor_stop());
    esp_ieee802154_energy_detect_done(-45);
    REQUIRE(!ed_pending_cancel() && !ed_finished());
    test_ed_transition(11);
    test_ed_transition(0);
    esp_ieee802154_ed_failed(1);
    REQUIRE(!ed_pending_cancel() && !ed_finished());
    test_ed_transition(11);
    esp_ieee802154_ed_failed(1);
    REQUIRE(ed_finished()==-2 && !monitor_status(&s) && !s.counts[RF_ED].received);
    ESP_LOGI("pr2","PASS ED quarantine, BLE progress, late success/failure (no RF)");
    fake = false;
    ESP_LOGI("pr2",
             "PASS scheduler faults, timeout, cancellation, late completion and rollback (no RF)");
}
