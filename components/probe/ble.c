#include "monitor_internal.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include <string.h>

static atomic_bool synced, extended;
static bool initialized;
static uint8_t own;
static void sync_host(void)
{
    atomic_store(&synced, true);
}
static void reset_host(int reason)
{
    atomic_store(&synced, false);
#if !defined(PROBE_TEST) && !defined(PROBE_HISTORY_TEST)
    extern void gatt_on_host_reset(void);
    gatt_on_host_reset();
#endif
}
static void host_task(void *arg)
{
    nimble_port_run();
    nimble_port_freertos_deinit();
}
esp_err_t ble_prepare(void)
{
    if (!initialized) {
        TRY(nimble_port_init());
#if !defined(PROBE_TEST) && !defined(PROBE_HISTORY_TEST)
        extern esp_err_t gatt_register(void);
        TRY(gatt_register());
#endif
        ble_hs_cfg.sync_cb = sync_host;
        ble_hs_cfg.reset_cb = reset_host;
        nimble_port_freertos_init(host_task);
        initialized = true;
    }
    for (int i = 0; i < 200 && !atomic_load(&synced); i++)
        vTaskDelay(1);
    if (!atomic_load(&synced)) return ESP_ERR_TIMEOUT;
    return ble_hs_id_infer_auto(0, &own) ? ESP_FAIL : ESP_OK;
}
static int advertisement(struct ble_gap_event *event, void *arg)
{
    unsigned capture=atomic_load(&ingress.capture);
    if (!atomic_load(&ingress.ble_epoch) || atomic_load(&ingress.ble_epoch) != (uintptr_t)arg) {
        if (event->type == BLE_GAP_EVENT_EXT_DISC || event->type == BLE_GAP_EVENT_DISC)
            atomic_fetch_add(&ingress.stale, 1);
        return 0;
    }
    packet_t p = {.capture=capture,.us = esp_timer_get_time(), .epoch = (uintptr_t)arg, .sid = 255, .tx = 127};
    const uint8_t *data;
    if (event->type == BLE_GAP_EVENT_EXT_DISC) {
        const struct ble_gap_ext_disc_desc *d = &event->ext_disc;
        p.extended = !(d->props & 0x10);
        if (p.extended && !atomic_load(&extended)) return 0;
        p.response = !!(d->props & 8);
        p.props = d->props;
        p.status = d->data_status;
        p.primary_phy = d->prim_phy;
        p.secondary_phy = d->sec_phy;
        p.adv_type = p.extended ? d->props : d->legacy_event_type;
        p.sid = d->sid;
        p.tx = d->tx_power;
        p.rssi = d->rssi;
        p.addr_type = d->addr.type;
        memcpy(p.addr, d->addr.val, 6);
        p.n = d->length_data;
        data = d->data;
    } else if (event->type == BLE_GAP_EVENT_DISC) {
        const struct ble_gap_disc_desc *d = &event->disc;
        p.adv_type = d->event_type;
        p.response = d->event_type == 4;
        p.rssi = d->rssi;
        p.addr_type = d->addr.type;
        memcpy(p.addr, d->addr.val, 6);
        p.n = d->length_data;
        data = d->data;
    } else
        return 0;
    p.length = p.n;
    if (p.n) memcpy(p.bytes, data, p.n);
    enqueue(RF_BLE, &p);
    return 0;
}
esp_err_t ble_window(const probe_config_t *c)
{
    const typeof(c->ble_monitor) *b = &c->ble_monitor;
    struct ble_gap_ext_disc_params params = {.itvl = (b->interval_ms * 8 + 2) / 5,
                                             .window = (b->window_ms * 8 + 2) / 5,
                                             .passive = !b->active_scan};
    atomic_store(&extended, b->extended_scan);
    static uintptr_t epoch;
    if (!++epoch) epoch++;
    atomic_store(&ingress.ble_epoch, epoch);
    int rc =
        ble_gap_ext_disc(own, 0, 0, b->controller_dedup, 0, 0, &params,
                         b->extended_scan && b->coded ? &params : NULL, advertisement, (void *)epoch);
    if (rc) atomic_store(&ingress.ble_epoch, 0);
    if (rc) ESP_LOGE("ble", "discovery rc=%d", rc);
    return rc ? ESP_FAIL : ESP_OK;
}
esp_err_t ble_cancel(void)
{
    if (!atomic_load(&synced)) return ESP_ERR_INVALID_STATE;
    if (ble_gap_disc_active() && ble_gap_disc_cancel()) return ESP_FAIL;
    return ble_gap_disc_active() ? ESP_ERR_TIMEOUT : ESP_OK;
}
bool ble_active(void)
{
    return atomic_load(&synced) && ble_gap_disc_active();
}
