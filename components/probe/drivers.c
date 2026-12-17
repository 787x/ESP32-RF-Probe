#include "monitor_internal.h"
#include "filters.h"
#include "radio.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_netif.h"
#include "esp_ieee802154.h"
#include <string.h>

static bool wifi_init, wifi_started, mac_init;
static atomic_uint initialized_mask;
unsigned driver_initialized(void)
{
    return atomic_load(&initialized_mask);
}
static monitor_plan_entry_t *pending;
static atomic_bool ed_quarantined;
bool ed_pending_cancel(void)
{
    return atomic_load(&ed_quarantined);
}
static void IRAM_ATTR send_short(short_packet_t *p, rf_id_t id, BaseType_t *wake)
{
    atomic_fetch_add(&ingress.rx[id], 1);
    if (!xQueueSendFromISR(ingress.short_frames, p, wake)) {
        atomic_fetch_add(&ingress.drops[id], 1);
        loss_t loss = {p->us, p->capture, id, p->channel, 0};
        if (!xQueueSendFromISR(ingress.loss, &loss, wake)) atomic_fetch_add(&ingress.unassigned, 1);
    }
}
#ifdef CONFIG_ESP_WIFI_CSI_ENABLED
static bool csi_on;
static int64_t next_csi;
static uint32_t spacing;
static const probe_config_t *policy;
static int64_t per_channel[178];
#endif
static atomic_uint current_ed;
static atomic_bool finished;
static int64_t completion;

void IRAM_ATTR esp_ieee802154_receive_done(uint8_t *data, esp_ieee802154_frame_info_t *info)
{
    short_packet_t p = {.capture=atomic_load(&ingress.capture),.us = esp_timer_get_time(),
                        .length = data[0],
                        .channel = info->channel,
                        .rssi = info->rssi,
                        .lqi = info->lqi};
    if (p.length <= 127) memcpy(p.bytes, data + 1, p.length);
    BaseType_t wake = pdFALSE;
    if (p.channel && p.channel == atomic_load(&ingress.active_channel))
        send_short(&p, RF_154, &wake);
    else
        atomic_fetch_add(&ingress.stale, 1);
    if (esp_ieee802154_receive_handle_done(data) != ESP_OK) atomic_fetch_add(&ingress.release_errors, 1);
    if (wake) portYIELD_FROM_ISR();
}
void IRAM_ATTR esp_ieee802154_energy_detect_done(int8_t power)
{
    short_packet_t p = {.capture=atomic_load(&ingress.capture),.ed = true,
                        .us = esp_timer_get_time(),
                        .channel = atomic_exchange(&current_ed, 0),
                        .rssi = power};
    BaseType_t wake = pdFALSE;
    if (!p.channel) {
        atomic_store(&ed_quarantined, false);
        atomic_fetch_add(&ingress.stale, 1);
        return;
    }
    send_short(&p, RF_ED, &wake);
    completion = p.us;
    atomic_store(&finished, true);
    if (wake) portYIELD_FROM_ISR();
}
// v5.5.4 weak ISR hook in esp_ieee802154.c, distinct from RX failure.
void IRAM_ATTR esp_ieee802154_ed_failed(uint16_t error)
{
    (void)error;
    if (atomic_exchange(&current_ed, 0)) {
        completion = -2;
        atomic_store(&finished, true);
    } else {
        atomic_store(&ed_quarantined,false);
        atomic_fetch_add(&ingress.stale,1);
    }
}
int64_t ed_finished(void)
{
    return atomic_load(&finished) ? completion : 0;
}

static void wifi_rx(void *buffer, wifi_promiscuous_pkt_type_t kind)
{
    unsigned capture=atomic_load(&ingress.capture);
    const wifi_promiscuous_pkt_t *b = buffer;
    if (kind == WIFI_PKT_MISC) return;
    if (!atomic_load(&ingress.wifi_channel) ||
        atomic_load(&ingress.wifi_channel) != b->rx_ctrl.channel) {
        atomic_fetch_add(&ingress.stale, 1);
        return;
    }
    packet_t p = {.wifi = true, .capture=capture, .dumped=b->rx_ctrl.dump_len,
                  .us = esp_timer_get_time(),
                  .length = b->rx_ctrl.sig_len,
                  .channel = b->rx_ctrl.channel,
                  .rssi = b->rx_ctrl.rssi,
                  .rate = b->rx_ctrl.rate,
                  .noise = b->rx_ctrl.noise_floor,
                  .signal1 = b->rx_ctrl.he_siga1,
                  .signal2 = b->rx_ctrl.he_siga2,
                  .secondary = b->rx_ctrl.second,
                  .phy = b->rx_ctrl.cur_bb_format};
    if (!b->rx_ctrl.rx_state && p.length >= 4) {
        p.n = p.length - 4;
        if (b->rx_ctrl.dump_len < p.n) {
            p.n = b->rx_ctrl.dump_len;
            p.truncated = true;
        }
        if (kind != WIFI_PKT_MGMT && p.n >= 2) {
            unsigned header = kind == WIFI_PKT_CTRL ? 16 : ((b->payload[1] & 3) == 3 ? 30 : 24);
            if (p.n > header) p.n = header;
        }
        if (p.n > sizeof(p.bytes)) {
            p.n = sizeof(p.bytes);
            p.truncated = true;
        }
        memcpy(p.bytes, b->payload, p.n);
    }
    enqueue(RF_WIFI, &p);
}
#ifdef CONFIG_ESP_WIFI_CSI_ENABLED
static void csi_rx(void *ctx, wifi_csi_info_t *b)
{
    unsigned capture=atomic_load(&ingress.capture);
    int64_t now = esp_timer_get_time();
    unsigned skip = b && b->first_word_invalid ? 4 : 0;
    if (!b || !b->buf || !b->rx_ctrl.rx_channel_estimate_info_vld || b->len <= skip ||
        b->len > CSI_MAX || (b->len & 1)) {
        atomic_fetch_add(&ingress.invalid, 1);
        return;
    }
    atomic_fetch_add(&ingress.valid, 1);
    unsigned ch = b->rx_ctrl.channel;
    if (!ch || atomic_load(&ingress.wifi_channel) != ch) {
        atomic_fetch_add(&ingress.filtered, 1);
        return;
    }
    if (!policy || !csi_pass(policy, ch, b->rx_ctrl.cur_bb_format, b->rx_ctrl.rssi, b->mac)) {
        atomic_fetch_add(&ingress.filtered, 1);
        return;
    }
    unsigned hz = policy->wifi_monitor.csi_channel_hz;
    if (now < next_csi || (hz && now < per_channel[ch])) {
        atomic_fetch_add(&ingress.limited, 1);
        return;
    }
    next_csi = now + spacing;
    if (hz) per_channel[ch] = now + (999999 + hz) / hz;
    csi_packet_t p = {.us = now, .capture=capture,
                      .channel = b->rx_ctrl.channel,
                      .rssi = b->rx_ctrl.rssi,
                      .phy = b->rx_ctrl.cur_bb_format,
                      .rate = b->rx_ctrl.rate,
                      .size = b->len - skip,
                      .invalid_word = !!skip};
    memcpy(p.src, b->mac, 6);
    memcpy(p.bytes, b->buf + skip, p.size);
    if (!xQueueSend(ingress.csi, &p, 0)) {
        atomic_fetch_add(&ingress.lost, 1);
        atomic_fetch_add(&ingress.unassigned,1);
    }
}
#endif
esp_err_t shared_wifi_init(void)
{
    if (!wifi_init) {
        TRY(esp_netif_init());
        esp_err_t loop = esp_event_loop_create_default();
        if (loop != ESP_ERR_INVALID_STATE) TRY(loop);
        wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
        init.nvs_enable = 0;
        TRY(esp_wifi_init(&init));
        wifi_init = true;
        atomic_fetch_or(&initialized_mask, MON_WIFI);
    }
    return ESP_OK;
}
esp_err_t shared_wifi_stop(void)
{
    esp_err_t e=esp_wifi_stop();
    if(!e||e==ESP_ERR_WIFI_NOT_STARTED){wifi_started=false;return ESP_OK;}
    return e;
}
esp_err_t shared_wifi_start(void)
{
    esp_err_t e=esp_wifi_start();
    if(!e) wifi_started=true;
    return e;
}
bool shared_wifi_is_started(void)
{
    return wifi_started;
}
esp_err_t shared_wifi_resume(void)
{
    if(!wifi_init||wifi_started)return ESP_OK;
    TRY(esp_wifi_set_mode(WIFI_MODE_NULL));
    TRY(shared_wifi_start());
    // AP windows force 2.4 GHz. Restore dual-band operation before hopping.
    return esp_wifi_set_band_mode(WIFI_BAND_MODE_AUTO);
}
static esp_err_t prepare_wifi(const probe_config_t *c, uint8_t *out, unsigned *count)
{
    TRY(shared_wifi_init());
    bool home=radio_current()==RF_HOME;
    if (!home&&!wifi_started) {
        TRY(esp_wifi_set_storage(WIFI_STORAGE_RAM));
        TRY(esp_wifi_set_mode(WIFI_MODE_NULL));
        TRY(esp_wifi_start());
        wifi_started = true;
    }
    const char *cc = strcmp(c->region.country, "00") ? c->region.country : "01";
    if(!home)TRY(esp_wifi_set_country_code(cc, false));
    wifi_country_t region;
    TRY(esp_wifi_get_country(&region));
    if (memcmp(region.cc, cc, 2)) return ESP_ERR_NOT_SUPPORTED;
    wifi_band_mode_t mode;
    TRY(esp_wifi_get_band_mode(&mode));
    if (!home && mode != WIFI_BAND_MODE_AUTO) TRY(esp_wifi_set_band_mode(WIFI_BAND_MODE_AUTO));
    const typeof(c->wifi_monitor) *w = &c->wifi_monitor;
    uint8_t candidates[MAX_CHANNELS];
    unsigned n = channels(w->channels, candidates, true, w->band24, w->band5);
    if (!pending) pending = heap_caps_calloc(178, sizeof(*pending), MALLOC_CAP_SPIRAM);
    if (!pending) return ESP_ERR_NO_MEM;
    memset(pending, 0, 178 * sizeof(*pending));
    for (unsigned ch = 1; ch <= 177; ch++) {
        if (ch > 14 && !channel_bit(ch)) continue;
        monitor_plan_entry_t *a = pending + ch;
        a->dfs = ch >= 52 && ch <= 144;
        a->requested =
            (*w->channels ? memchr(candidates, ch, n) != NULL : (ch <= 14 ? w->band24 : w->band5));
        a->dwell_ms = wifi_dwell(c, ch);
        bool possible = region_candidate(c->region.country, ch) &&
                        (ch <= 14 ? (ch >= region.schan && ch < region.schan + region.nchan)
                                  : !region.wifi_5g_channel_mask ||
                                        (region.wifi_5g_channel_mask & (1u << channel_bit(ch))));
        a->allowed = possible && (ch <= 14 || region.wifi_5g_channel_mask);
        a->state = !a->requested                    ? CH_DISABLED
                   : listed_channel(w->exclude, ch) ? CH_EXCLUDED
                   : !possible                      ? CH_REGULATORY
                   : a->dfs && !w->dfs              ? CH_DFS_OFF
                                                    : CH_PENDING;
        a->scheduled = a->state == CH_PENDING;
        if (!*w->channels && a->scheduled) candidates[n++] = ch;
    }
    *count = 0;
    for (unsigned i = 0; i < n; i++) {
        unsigned ch = candidates[i];
        if (pending[ch].scheduled)
            out[(*count)++] = ch;
        else if (pending[ch].state != CH_EXCLUDED)
            return ESP_ERR_NOT_SUPPORTED;
    }
    ESP_LOGI("plan", "cc=%.2s mask=%08lx candidates=%u", cc, (unsigned long)region.wifi_5g_channel_mask,
             *count);
    if (!*count) return ESP_ERR_NOT_SUPPORTED;
    if(home){
        uint8_t primary;wifi_second_chan_t secondary;
        TRY(esp_wifi_get_channel(&primary,&secondary));
        if(!memchr(out,primary,*count))return ESP_ERR_NOT_SUPPORTED;
        *count=1;out[0]=primary;
        for(unsigned ch=1;ch<=177;ch++)if(ch!=primary)pending[ch].scheduled=false;
    }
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
        memset(per_channel, 0, sizeof(per_channel));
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
    radio_grant_t grant=radio_current();
    if(grant!=RF_MONITOR&&!(grant==RF_HOME&&mask==MON_WIFI))return ESP_ERR_INVALID_STATE;
    if (mask & MON_WIFI) TRY(prepare_wifi(c, out, count));
    *failed = RF_BLE;
    if (mask & MON_BLE) {
        TRY(ble_prepare());
        atomic_fetch_or(&initialized_mask, MON_BLE);
    }
    *failed = RF_154;
    if (mask & MON_154) {
        if (!mac_init) {
            TRY(esp_ieee802154_enable());
            mac_init = true;
            atomic_fetch_or(&initialized_mask, MON_154);
        }
        TRY(esp_ieee802154_set_promiscuous(true));
        if (!esp_ieee802154_get_promiscuous()) return ESP_ERR_INVALID_STATE;
        TRY(esp_ieee802154_sleep());
    }
    *failed = RF_NONE;
    return ESP_OK;
}
esp_err_t driver_begin(rf_id_t id, uint8_t ch, const probe_config_t *c)
{
    if (id == RF_WIFI) {
        if(radio_current()!=RF_HOME){
            TRY(esp_wifi_set_band(ch > 14 ? WIFI_BAND_5G : WIFI_BAND_2G));
            TRY(esp_wifi_set_channel(ch, WIFI_SECOND_CHAN_NONE));
        }
        uint8_t actual;
        wifi_second_chan_t secondary;
        TRY(esp_wifi_get_channel(&actual, &secondary));
        if (actual != ch) return ESP_ERR_INVALID_STATE;
        TRY(esp_wifi_set_promiscuous(true));
#ifdef CONFIG_ESP_WIFI_CSI_ENABLED
        if (c->wifi_monitor.csi) {
            policy = c;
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
    if (atomic_load(&ed_quarantined)) return ESP_ERR_INVALID_STATE;
    atomic_store(&current_ed, ch);
    atomic_store(&finished, false);
    esp_err_t err = esp_ieee802154_energy_detect(c->ieee802154.ed_us / 16);
    if (err) atomic_store(&current_ed, 0);
    return err;
}
static void cancel_ed(void)
{
    if (!atomic_load(&current_ed)) return;
    atomic_store(&ed_quarantined, true);
    if (!atomic_exchange(&current_ed, 0)) atomic_store(&ed_quarantined, false);
}
#ifdef PROBE_TEST
void test_ed_transition(unsigned ch)
{
    if (!ch) cancel_ed();
    else {
        atomic_store(&finished,false);
        atomic_store(&current_ed,ch);
    }
}
#endif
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
    atomic_store(&ingress.active_channel, 0);
    // No cookie in the SDK callback. Never rearm an unresolved cancelled detection.
    if (id == RF_ED) cancel_ed();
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

void driver_commit_plan(unsigned mask)
{
    pipeline_channels(mask & MON_WIFI ? pending : NULL);
}
