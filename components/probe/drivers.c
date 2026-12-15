#include "monitor_internal.h"
#include "filters.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_ieee802154.h"
#include <string.h>

static bool wifi_init, wifi_started, mac_init;
#ifdef CONFIG_ESP_WIFI_CSI_ENABLED
static bool csi_on;
static int64_t next_csi;
static uint32_t spacing;
#endif
static atomic_uint current_ed;
static atomic_bool finished;
static int64_t completion;

void IRAM_ATTR esp_ieee802154_receive_done(uint8_t *data, esp_ieee802154_frame_info_t *info)
{
    short_packet_t p = {.us = esp_timer_get_time(),
                        .length = data[0],
                        .channel = info->channel,
                        .rssi = info->rssi,
                        .lqi = info->lqi};
    if (p.length <= 127) memcpy(p.bytes, data + 1, p.length);
    BaseType_t wake = pdFALSE;
    atomic_fetch_add(&ingress.rx[RF_154], 1);
    if (!xQueueSendFromISR(ingress.short_frames, &p, &wake)) atomic_fetch_add(&ingress.drops[RF_154], 1);
    if (esp_ieee802154_receive_handle_done(data) != ESP_OK) atomic_fetch_add(&ingress.release_errors, 1);
    if (wake) portYIELD_FROM_ISR();
}
void IRAM_ATTR esp_ieee802154_energy_detect_done(int8_t power)
{
    short_packet_t p = {
        .ed = true, .us = esp_timer_get_time(), .channel = atomic_load(&current_ed), .rssi = power};
    BaseType_t wake = pdFALSE;
    atomic_fetch_add(&ingress.rx[RF_ED], 1);
    if (!xQueueSendFromISR(ingress.short_frames, &p, &wake)) atomic_fetch_add(&ingress.drops[RF_ED], 1);
    completion = p.us;
    atomic_store(&finished, true);
    if (wake) portYIELD_FROM_ISR();
}
int64_t ed_finished(void) { return atomic_load(&finished) ? completion : 0; }

static void wifi_rx(void *buffer, wifi_promiscuous_pkt_type_t kind)
{
    const wifi_promiscuous_pkt_t *b = buffer;
    if (kind == WIFI_PKT_MISC) return;
    packet_t p = {.wifi = true,
                  .us = esp_timer_get_time(),
                  .length = b->rx_ctrl.sig_len,
                  .channel = b->rx_ctrl.channel,
                  .rssi = b->rx_ctrl.rssi,
                  .rate = b->rx_ctrl.rate,
                  .phy = b->rx_ctrl.cur_bb_format};
    if (!b->rx_ctrl.rx_state && p.length >= 4) {
        p.n = p.length - 4;
        if (kind != WIFI_PKT_MGMT && p.n >= 2) {
            unsigned header = kind == WIFI_PKT_CTRL ? 16 : ((b->payload[1] & 3) == 3 ? 30 : 24);
            if (p.n > header) p.n = header;
        }
        if (p.n > sizeof(p.bytes)) p.n = 0;
        memcpy(p.bytes, b->payload, p.n);
    }
    enqueue(RF_WIFI, &p);
}
#ifdef CONFIG_ESP_WIFI_CSI_ENABLED
static void csi_rx(void *ctx, wifi_csi_info_t *b)
{
    int64_t now = esp_timer_get_time();
    unsigned skip = b && b->first_word_invalid ? 4 : 0;
    if (!b || !b->buf || !b->rx_ctrl.rx_channel_estimate_info_vld || b->len <= skip || b->len > CSI_MAX ||
        (b->len & 1)) {
        atomic_fetch_add(&ingress.invalid, 1);
        return;
    }
    if (now < next_csi) {
        atomic_fetch_add(&ingress.limited, 1);
        return;
    }
    next_csi = now + spacing;
    csi_packet_t p = {.us = now,
                      .channel = b->rx_ctrl.channel,
                      .rssi = b->rx_ctrl.rssi,
                      .phy = b->rx_ctrl.cur_bb_format,
                      .rate = b->rx_ctrl.rate,
                      .size = b->len - skip,
                      .invalid_word = !!skip};
    memcpy(p.src, b->mac, 6);
    memcpy(p.bytes, b->buf + skip, p.size);
    atomic_fetch_add(&ingress.valid, 1);
    if (!xQueueSend(ingress.csi, &p, 0)) atomic_fetch_add(&ingress.lost, 1);
}
#endif
static esp_err_t prepare_wifi(const probe_config_t *c, uint8_t *out, unsigned *count)
{
    if (!wifi_init) {
        TRY(esp_netif_init());
        esp_err_t loop = esp_event_loop_create_default();
        if (loop != ESP_ERR_INVALID_STATE) TRY(loop);
        wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
        init.nvs_enable = 0;
        TRY(esp_wifi_init(&init));
        wifi_init = true;
    }
    if (!wifi_started) {
        TRY(esp_wifi_set_storage(WIFI_STORAGE_RAM));
        TRY(esp_wifi_set_mode(WIFI_MODE_NULL));
        TRY(esp_wifi_start());
        wifi_started = true;
    }
    const char *cc = strcmp(c->region.country, "00") ? c->region.country : "01";
    TRY(esp_wifi_set_country_code(cc, false));
    wifi_country_t region;
    TRY(esp_wifi_get_country(&region));
    if (memcmp(region.cc, cc, 2)) return ESP_ERR_NOT_SUPPORTED;
    wifi_band_mode_t mode;
    TRY(esp_wifi_get_band_mode(&mode));
    if (mode != WIFI_BAND_MODE_AUTO) TRY(esp_wifi_set_band_mode(WIFI_BAND_MODE_AUTO));
    const typeof(c->wifi_monitor) *w = &c->wifi_monitor;
    uint8_t candidates[32];
    unsigned n = 0;
    if (*w->channels)
        n = channels(w->channels, candidates, true, w->band24, w->band5);
    else
        for (int i = 1; i <= 177; i++)
            if (i <= 14 ? w->band24 : w->band5 && channel_bit(i)) candidates[n++] = i;
    *count = 0;
    for (int i = 0; i < n; i++) {
        unsigned ch = candidates[i];
        bool ok = ch <= 14 ? (ch >= region.schan && ch < region.schan + region.nchan)
                           : (region.wifi_5g_channel_mask
                                  ? !!(region.wifi_5g_channel_mask & (1UL << channel_bit(ch)))
                                  : true);
        if (!strcmp(cc, "01") && ch > 11 && !(ch >= 36 && ch <= 48)) ok = false;
        if (ok)
            out[(*count)++] = ch;
        else if (*w->channels)
            return ESP_ERR_NOT_SUPPORTED;
    }
    if (!*count) return ESP_ERR_NOT_SUPPORTED;
    wifi_promiscuous_filter_t filter = {.filter_mask =
                                            (w->management ? WIFI_PROMIS_FILTER_MASK_MGMT : 0) |
                                            (w->data ? WIFI_PROMIS_FILTER_MASK_DATA : 0) |
                                            (w->control ? WIFI_PROMIS_FILTER_MASK_CTRL : 0)};
    TRY(esp_wifi_set_promiscuous_filter(&filter));
    if (w->control) {
        wifi_promiscuous_filter_t ctrl = {.filter_mask = WIFI_PROMIS_CTRL_FILTER_MASK_ALL};
        TRY(esp_wifi_set_promiscuous_ctrl_filter(&ctrl));
    }
    TRY(esp_wifi_set_promiscuous_rx_cb(wifi_rx));
#ifdef CONFIG_ESP_WIFI_CSI_ENABLED
    if (w->csi) {
        spacing = (1000000 + w->csi_hz - 1) / w->csi_hz;
        next_csi = 0;
        wifi_csi_config_t cfg = {.enable = 1,
                                 .acquire_csi_legacy = 1,
                                 .acquire_csi_ht20 = 1,
                                 .acquire_csi_ht40 = 1,
                                 .acquire_csi_vht = 1,
                                 .acquire_csi_su = 1,
                                 .acquire_csi_mu = 1};
        TRY(esp_wifi_set_csi_rx_cb(csi_rx, NULL));
        TRY(esp_wifi_set_csi_config(&cfg));
    }
#endif
    return ESP_OK;
}
esp_err_t driver_prepare(const probe_config_t *c, unsigned mask, uint8_t *out, unsigned *count,
                         rf_id_t *failed)
{
    *failed = RF_WIFI;
    if (mask & MON_WIFI) TRY(prepare_wifi(c, out, count));
    *failed = RF_BLE;
    if (mask & MON_BLE) TRY(ble_prepare());
    *failed = RF_154;
    if (mask & MON_154) {
        if (!mac_init) {
            TRY(esp_ieee802154_enable());
            mac_init = true;
        }
        TRY(esp_ieee802154_set_promiscuous(true));
        TRY(esp_ieee802154_sleep());
    }
    *failed = RF_NONE;
    return ESP_OK;
}
esp_err_t driver_begin(rf_id_t id, uint8_t ch, const probe_config_t *c)
{
    if (id == RF_WIFI) {
        TRY(esp_wifi_set_band(ch > 14 ? WIFI_BAND_5G : WIFI_BAND_2G));
        TRY(esp_wifi_set_channel(ch, WIFI_SECOND_CHAN_NONE));
        uint8_t actual;
        wifi_second_chan_t secondary;
        TRY(esp_wifi_get_channel(&actual, &secondary));
        if (actual != ch) return ESP_ERR_INVALID_STATE;
        TRY(esp_wifi_set_promiscuous(true));
#ifdef CONFIG_ESP_WIFI_CSI_ENABLED
        if (c->wifi_monitor.csi) {
            csi_on = true;
            TRY(esp_wifi_set_csi(true));
        }
#endif
        return ESP_OK;
    }
    if (id == RF_BLE) return ble_window(c);
    TRY(esp_ieee802154_set_channel(ch));
    TRY(esp_ieee802154_set_rx_when_idle(id == RF_154));
    if (id == RF_154) {
        TRY(esp_ieee802154_receive());
        return driver_active(id) ? ESP_OK : ESP_ERR_INVALID_STATE;
    }
    atomic_store(&current_ed, ch);
    atomic_store(&finished, false);
    return esp_ieee802154_energy_detect(c->ieee802154.ed_us / 16);
}
esp_err_t driver_end(rf_id_t id)
{
    if (id == RF_WIFI) {
#ifdef CONFIG_ESP_WIFI_CSI_ENABLED
        if (csi_on) {
            TRY(esp_wifi_set_csi(false));
            csi_on = false;
        }
#endif
        TRY(esp_wifi_set_promiscuous(false));
        bool on;
        TRY(esp_wifi_get_promiscuous(&on));
        return on ? ESP_ERR_TIMEOUT : ESP_OK;
    }
    if (id == RF_BLE) return ble_cancel();
    TRY(esp_ieee802154_set_rx_when_idle(false));
    TRY(esp_ieee802154_sleep());
    return esp_ieee802154_get_state() == ESP_IEEE802154_RADIO_SLEEP ? ESP_OK : ESP_ERR_TIMEOUT;
}

bool driver_active(rf_id_t id)
{
    if (id == RF_BLE) return ble_active();
    if (id == RF_154) return esp_ieee802154_get_state() == ESP_IEEE802154_RADIO_RECEIVE;
    if (id == RF_WIFI) {
        bool enabled = false;
        return esp_wifi_get_promiscuous(&enabled) == ESP_OK && enabled;
    }
    // ED is asynchronous. The ISR records completion; the scheduler owns timeout detection.
    return id == RF_ED;
}
