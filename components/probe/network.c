#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_netif.h"
#include "esp_sntp.h"
#include "esp_wifi.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "management.h"
#include <sys/param.h>

esp_err_t shared_wifi_init(void);
esp_err_t shared_wifi_stop(void);
esp_err_t shared_wifi_resume(void);
extern bool web_is_running(void);
extern bool web_is_https(void);

atomic_bool online;
static atomic_uint reason;
static atomic_bool got_ip, sta_associated, ap_ready;
static esp_netif_t *sta, *ap;
static unsigned attempts;
static int64_t next_try, next_init, connect_deadline, region_reinit_at;
static bool registered, sntp, recovery_ap, recovery_offline;
static esp_err_t last;

static const char *active_country(void) {
    const char *cc = (effective && effective->region.country[0]) ? effective->region.country
                                                                 : startup->region.country;
    return strcmp(cc, "00") ? cc : "01";
}

bool network_region_mismatch(void) {
    if (!online || !shared_wifi_is_started())
        return false;
    wifi_country_t rc = {0};
    if (esp_wifi_get_country(&rc))
        return false;
    return memcmp(rc.cc, active_country(), 2) != 0;
}

void network_region_changed(void) {
    if (online)
        region_reinit_at = NOW + 1500;
}

bool network_needs_recovery(void) {
    return radio_current() == RF_HOME && (startup->net.mode & 1) && !recovery_ap &&
           !recovery_offline && !got_ip;
}

bool network_ready_for_home(void) {
    if (!online)
        return false;
    if (recovery_ap || startup->net.mode == 2)
        return ap_ready;
    return got_ip;
}
static atomic_bool synced;
static portMUX_TYPE time_lock = portMUX_INITIALIZER_UNLOCKED;
static int64_t anchor, offset;

void clock_mark(bool automatic) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    int64_t stamp = esp_timer_get_time();
    portENTER_CRITICAL(&time_lock);
    anchor = stamp;
    offset = tv.tv_sec * 1000000LL + tv.tv_usec - stamp;
    synced = automatic;
    portEXIT_CRITICAL(&time_lock);
}
bool clock_trusted(void) {
    portENTER_CRITICAL(&time_lock);
    bool ok = anchor > 0;
    portEXIT_CRITICAL(&time_lock);
    return ok;
}
void wall_stamp(probe_record_meta_t *m) {
    portENTER_CRITICAL(&time_lock);
    m->wall_time_valid = anchor > 0 && m->timestamp_us >= anchor;
    m->wall_us = m->wall_time_valid ? offset + m->timestamp_us : 0;
    portEXIT_CRITICAL(&time_lock);
}
static void sync_time(struct timeval *tv) { clock_mark(true); }

static void event(void *ctx, esp_event_base_t base, int32_t id, void *data) {
    if (base == IP_EVENT) {
        if (id == IP_EVENT_STA_GOT_IP) {
            got_ip = true;
            connect_deadline = 0;
        } else if (id == IP_EVENT_STA_LOST_IP) {
            got_ip = false;
        }
        return;
    }
    if (id == WIFI_EVENT_STA_CONNECTED) {
        sta_associated = true;
    } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
        reason = ((wifi_event_sta_disconnected_t *)data)->reason;
        sta_associated = false;
        got_ip = false;
        connect_deadline = 0;
    } else if (id == WIFI_EVENT_AP_START) {
        ap_ready = true;
    } else if (id == WIFI_EVENT_AP_STOP) {
        ap_ready = false;
    }
}

static esp_err_t init_network(void) {
    CHECK_RPC(shared_wifi_init());
    if (!sta)
        sta = esp_netif_create_default_wifi_sta();
    if (!ap)
        ap = esp_netif_create_default_wifi_ap();
    if (!sta || !ap)
        return ESP_ERR_NO_MEM;
    if (!registered) {
        CHECK_RPC(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_CONNECTED, event, NULL));
        CHECK_RPC(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, event, NULL));
        CHECK_RPC(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_START, event, NULL));
        CHECK_RPC(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_STOP, event, NULL));
        CHECK_RPC(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, event, NULL));
        CHECK_RPC(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP, event, NULL));
        registered = true;
    }
    return ESP_OK;
}

static esp_err_t station(bool second) {
    const typeof(startup->net) *n = &startup->net;
    wifi_config_t cfg = {0};
    const char *ssid = second ? n->backup : n->ssid, *key = second ? n->key2 : n->key;
    memcpy(cfg.sta.ssid, ssid, strlen(ssid));
    strcpy((char *)cfg.sta.password, key);
    cfg.sta.threshold.authmode = *key ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    cfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    return esp_wifi_set_config(WIFI_IF_STA, &cfg);
}

static esp_err_t start_wifi_mode(uint32_t mode) {
    const typeof(startup->net) *n = &startup->net;
    CHECK_RPC(init_network());
    CHECK_RPC(shared_wifi_stop());
    ap_ready = false;
    sta_associated = false;
    got_ip = false;
    CHECK_RPC(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    CHECK_RPC(esp_wifi_set_mode(WIFI_MODE_NULL));
    CHECK_RPC(shared_wifi_start());
    esp_err_t e = esp_wifi_set_country_code(active_country(), false);
    if (!e)
        e = esp_wifi_set_band_mode((mode & 2) ? (n->channel > 14 ? WIFI_BAND_MODE_5G_ONLY : WIFI_BAND_MODE_2G_ONLY) : WIFI_BAND_MODE_AUTO);
    if (e) {
        shared_wifi_stop();
        return e;
    }
    CHECK_RPC(shared_wifi_stop());
    CHECK_RPC(esp_wifi_set_mode((wifi_mode_t)mode));
    if (mode & 2) {
        wifi_config_t cfg = {
            .ap = {.channel = n->channel, .authmode = WIFI_AUTH_WPA2_PSK, .max_connection = 3}};
        memcpy(cfg.ap.ssid, n->ap, strlen(n->ap));
        cfg.ap.ssid_len = strlen(n->ap);
        strcpy((char *)cfg.ap.password, *n->apkey ? n->apkey : access_key);
        CHECK_RPC(esp_wifi_set_config(WIFI_IF_AP, &cfg));
    }
    if (mode & 1) {
        CHECK_RPC(esp_netif_set_hostname(sta, n->host));
        if (*n->ip) {
            esp_netif_ip_info_t addr = {0};
            esp_netif_dns_info_t dns = {0};
            if (!inet_aton(n->ip, &addr.ip) || !inet_aton(n->gateway, &addr.gw) ||
                !inet_aton(n->mask, &addr.netmask) || !inet_aton(n->dns, &dns.ip.u_addr.ip4))
                return ESP_ERR_INVALID_ARG;
            esp_err_t de = esp_netif_dhcpc_stop(sta);
            if (de && de != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED)
                return de;
            CHECK_RPC(esp_netif_set_ip_info(sta, &addr));
            CHECK_RPC(esp_netif_set_dns_info(sta, ESP_NETIF_DNS_MAIN, &dns));
        }
        CHECK_RPC(station(false));
    }
    CHECK_RPC(shared_wifi_start());
    attempts = 0;
    next_try = 0;
    connect_deadline = 0;
    e = web_enable(true);
    if (e) {
        shared_wifi_stop();
        return e;
    }
    return ESP_OK;
}

esp_err_t network_ap_switch_channel(uint8_t ch) {
    if (!online || !shared_wifi_is_started() || !(startup->net.mode & 2))
        return ESP_ERR_INVALID_STATE;
    uint8_t cur_ch = 0;
    wifi_second_chan_t sec = WIFI_SECOND_CHAN_NONE;
    if (esp_wifi_get_channel(&cur_ch, &sec) == ESP_OK && cur_ch == ch)
        return ESP_OK;
    const typeof(startup->net) *n = &startup->net;
    uint32_t mode = recovery_ap ? 2 : startup->net.mode;
    CHECK_RPC(shared_wifi_stop());
    ap_ready = false;
    CHECK_RPC(esp_wifi_set_mode(WIFI_MODE_NULL));
    CHECK_RPC(shared_wifi_start());
    esp_err_t e = esp_wifi_set_country_code(active_country(), false);
    if (!e)
        e = esp_wifi_set_band_mode(ch > 14 ? WIFI_BAND_MODE_5G_ONLY : WIFI_BAND_MODE_2G_ONLY);
    if (e) {
        shared_wifi_stop();
        return e;
    }
    CHECK_RPC(shared_wifi_stop());
    CHECK_RPC(esp_wifi_set_mode((wifi_mode_t)mode));
    wifi_config_t cfg = {
        .ap = {.channel = ch, .authmode = WIFI_AUTH_WPA2_PSK, .max_connection = 3}};
    memcpy(cfg.ap.ssid, n->ap, strlen(n->ap));
    cfg.ap.ssid_len = strlen(n->ap);
    strcpy((char *)cfg.ap.password, *n->apkey ? n->apkey : access_key);
    CHECK_RPC(esp_wifi_set_config(WIFI_IF_AP, &cfg));
    CHECK_RPC(shared_wifi_start());
    return ESP_OK;
}

esp_err_t network_hot_reload(void) {
    if (!effective || !startup)
        return ESP_ERR_INVALID_STATE;
    startup->net = effective->net;
    startup->transport = effective->transport;
    startup->region = effective->region;
    recovery_ap = false;
    recovery_offline = false;
    if (online || advertising || connected)
        net_enable(false);
    next_init = 0;
    return net_enable(true);
}

esp_err_t network_grant(unsigned mask) {
    // Both NETWORK_FIRST (0) and FIXED_CHANNEL (3) keep the management link alive via RF_HOME
    // when online and monitoring Wi-Fi only.
    if ((startup->net.policy == 0 || startup->net.policy == 3) && online) {
        if (network_region_mismatch())
            return ESP_ERR_INVALID_STATE;
        if (!(mask & MON_WIFI) || ((mask & MON_BLE) && effective->ble_monitor.enabled) ||
            ((mask & MON_154) && effective->ieee802154.enabled))
            return ESP_ERR_NOT_SUPPORTED;
        if ((startup->net.mode & 1) && !recovery_ap && !got_ip && !(startup->net.mode & 2))
            return ESP_ERR_NOT_SUPPORTED;
        return radio_grant(RF_HOME);
    }
    return net_enable(false);
}

esp_err_t net_enable(bool on) {
    if (!on) {
        CHECK_RPC(gatt_enable(false));
        CHECK_RPC(web_enable(false));
        if (shared_wifi_is_started())
            CHECK_RPC(shared_wifi_stop());
        online = false;
        got_ip = false;
        sta_associated = false;
        ap_ready = false;
        connect_deadline = 0;
        return radio_grant(RF_MONITOR);
    }
    CHECK_RPC(radio_grant(RF_MANAGEMENT));
    if (startup->transport.ble && !connected && !advertising)
        CHECK_RPC(gatt_enable(true));
    if (startup->transport.wifi && startup->net.policy != 4 && !recovery_offline && !online) {
        if (!memory_available(startup->net.https ? 28000 : 8192))
            return ESP_ERR_NO_MEM;
        uint32_t mode = recovery_ap ? 2 : startup->net.mode;
        if (!mode)
            return ESP_OK;
        esp_err_t e = start_wifi_mode(mode);
        if (e) {
            net_enable(false);
            return e;
        }
        online = true;
    }
    return ESP_OK;
}

void network_tick(void) {
    monitor_status_t m = {0};
    monitor_status(&m);
    if (m.phase != MON_IDLE && m.phase != MON_PAUSED)
        return;
    if (NOW >= next_init && !updating) {
        next_init = NOW + 5000;
        last = net_enable(true);
    }
    if (online && network_region_mismatch() && !updating && m.phase == MON_IDLE &&
        (!region_reinit_at || NOW >= region_reinit_at)) {
        region_reinit_at = 0;
        uint32_t mode = recovery_ap ? 2 : startup->net.mode;
        last = mode ? start_wifi_mode(mode) : ESP_OK;
        if (last)
            net_enable(false);
        return;
    }
    if (!online || recovery_ap || recovery_offline || !(startup->net.mode & 1))
        return;
    if (got_ip) {
        attempts = 0;
        connect_deadline = 0;
        if (!sntp && *startup->clock.server) {
            esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
            esp_sntp_setservername(0, startup->clock.server);
            sntp_set_sync_interval(startup->clock.sync_s * 1000);
            esp_sntp_set_time_sync_notification_cb(sync_time);
            esp_sntp_init();
            sntp = true;
        }
    } else {
        if (connect_deadline && NOW >= connect_deadline) {
            esp_wifi_disconnect();
            sta_associated = false;
            connect_deadline = 0;
        }
        if (NOW >= next_try && !updating) {
            if (attempts >= startup->net.attempts) {
                if (startup->net.recovery == 1) {
                    // Fallback to SoftAP recovery mode
                    recovery_ap = true;
                    last = start_wifi_mode(2);
                    if (last) {
                        online = false;
                        recovery_ap = false;
                    }
                    return;
                } else if (startup->net.recovery == 2) {
                    // Enter offline recovery mode
                    recovery_offline = true;
                    net_enable(false);
                    radio_grant(RF_MANAGEMENT);
                    return;
                }
                attempts = 0;
            }
            if (attempts) {
                esp_wifi_disconnect();
                last = station(*startup->net.backup && (attempts & 1));
                if (last)
                    return;
            }
            last = esp_wifi_connect();
            connect_deadline = NOW + (int64_t)(startup->net.connect_s ?: 15) * 1000;
            next_try = NOW + (int64_t)startup->net.retry_s * 1000 * (1 << MIN(attempts, 4));
            attempts++;
        }
    }
}

void network_info(cJSON *o) {
    NUM(o, "grant", radio_current());
    NUM(o, "trusted", clock_trusted());
    if (io_survey()) return;
    NUM(o, "wifiStarted", shared_wifi_is_started());
    NUM(o, "apReady", ap_ready);
    NUM(o, "staConnecting", connect_deadline != 0);
    NUM(o, "staAssociated", sta_associated);
    NUM(o, "web", web_is_running());
    NUM(o, "httpsRunning", web_is_https());
    NUM(o, "gotIP", got_ip);
    NUM(o, "recoveryAp", recovery_ap);
    NUM(o, "recoveryOffline", recovery_offline);
    NUM(o, "attemptsExhausted", attempts >= startup->net.attempts);
    NUM(o, "reason", reason);
    NUM(o, "attempts", attempts);
    NUM(o, "netError", last);
    NUM(o, "bleAdv", advertising);
    NUM(o, "bleConnected", connected);
    NUM(o, "policy", startup->net.policy);
    NUM(o, "sntp", synced);
    STR(o, "effectiveCountry", effective ? effective->region.country : "");
    STR(o, "startupCountry", startup ? startup->region.country : "");
    NUM(o, "regionPending", network_region_mismatch());
    if (shared_wifi_is_started()) {
        wifi_country_t rc = {0};
        if (!esp_wifi_get_country(&rc)) {
            char cc[3] = {rc.cc[0], rc.cc[1], 0};
            STR(o, "driverCountry", cc);
            NUM(o, "driverCh24Start", rc.schan);
            NUM(o, "driverCh24Count", rc.nchan);
            NUM(o, "driverMask5g", rc.wifi_5g_channel_mask);
        }
    }
    esp_netif_ip_info_t addr;
    char ip[18];
    if (online && ((startup->net.mode & 2) || recovery_ap) && !esp_netif_get_ip_info(ap, &addr)) {
        snprintf(ip, sizeof ip, IPSTR, IP2STR(&addr.ip));
        STR(o, "apIP", ip);
    }
    if (got_ip && !esp_netif_get_ip_info(sta, &addr)) {
        snprintf(ip, sizeof ip, IPSTR, IP2STR(&addr.ip));
        STR(o, "ip", ip);
        wifi_ap_record_t a;
        if (!esp_wifi_sta_get_ap_info(&a)) {
            NUM(o, "signal", a.rssi);
            NUM(o, "networkChannel", a.primary);
        }
    }
}

esp_err_t net_test(cJSON *p, cJSON *out) {
    if (!online)
        return ESP_ERR_INVALID_STATE;
    const char *url = NULL;
    uint32_t timeout_ms = 3000;
    if (!opt_str(p, "url", effective->target.url, &url) || !*url ||
        !opt_u32(p, "timeout", effective->target.timeout_ms, 500, 15000, &timeout_ms))
        return ESP_ERR_INVALID_ARG;
    if (strncmp(url, "http://", 7) && strncmp(url, "https://", 8))
        return ESP_ERR_NOT_SUPPORTED;
    if (!memory_available(9500))
        return ESP_ERR_NO_MEM;
    int64_t t0 = NOW;
    esp_http_client_config_t cfg = {.url = url,
                                    .method = HTTP_METHOD_HEAD,
                                    .timeout_ms = (int)timeout_ms,
                                    .disable_auto_redirect = true,
                                    .crt_bundle_attach = esp_crt_bundle_attach};
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client)
        return ESP_ERR_NO_MEM;
    esp_err_t e = esp_http_client_perform(client);
    int code = e ? 0 : esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    NUM(out, "reachable", e == ESP_OK);
    NUM(out, "httpCode", code);
    NUM(out, "latencyMs", (double)(NOW - t0));
    NUM(out, "testError", e);
    return ESP_OK;
}

esp_err_t survey_scan(cJSON *p, cJSON *out) {
    monitor_status_t m = {0};
    monitor_status(&m);
    if (updating || connect_deadline || m.phase != MON_IDLE || startup->net.policy == 4)
        return ESP_ERR_INVALID_STATE;
    bool active = false, hidden = false;
    uint32_t channel = 0, band = 0, dwell = effective->net.scan_ms;
    uint32_t max_aps = effective->limits.survey ? effective->limits.survey : 64;
    const char *ssid_f = "", *bssid_f = "";
    if (!opt_bool(p, "active", false, &active) || !opt_bool(p, "hidden", false, &hidden) ||
        !opt_u32(p, "channel", 0, 0, 177, &channel) || !opt_u32(p, "band", 0, 0, 24, &band) ||
        (band && band != 5 && band != 24) || !opt_u32(p, "dwell", dwell, 20, 500, &dwell) ||
        !opt_u32(p, "max", max_aps, 1, 128, &max_aps) || !opt_str(p, "ssid", "", &ssid_f) ||
        !opt_str(p, "bssid", "", &bssid_f))
        return ESP_ERR_INVALID_ARG;
    if (active && !effective->net.active)
        return ESP_ERR_NOT_SUPPORTED;
    if (online && (startup->net.mode == 2 || recovery_ap))
        return ESP_ERR_NOT_SUPPORTED;
    if (online && network_region_mismatch())
        return ESP_ERR_INVALID_STATE;
    if (connected || !memory_available(4096))
        return ESP_ERR_INVALID_STATE;

    bool temp = !online;
    esp_err_t e = ESP_OK;
    if (temp) {
        CHECK_RPC(gatt_enable(false));
        e = init_network();
        if (!e)
            e = shared_wifi_stop();
        if (!e)
            e = esp_wifi_set_storage(WIFI_STORAGE_RAM);
        if (!e)
            e = esp_wifi_set_mode(WIFI_MODE_STA);
        if (!e)
            e = shared_wifi_start();
        if (!e) {
            wifi_band_mode_t bm = band == 24  ? WIFI_BAND_MODE_2G_ONLY
                                  : band == 5 ? WIFI_BAND_MODE_5G_ONLY
                                              : WIFI_BAND_MODE_AUTO;
            e = esp_wifi_set_band_mode(bm);
        }
        if (!e)
            e = esp_wifi_set_country_code(active_country(), false);
        if (e) {
            net_enable(false);
            return e;
        }
    }
    wifi_scan_config_t cfg = {.channel = (uint8_t)channel,
                              .show_hidden = hidden,
                              .scan_type = active ? WIFI_SCAN_TYPE_ACTIVE : WIFI_SCAN_TYPE_PASSIVE};
    if (active)
        cfg.scan_time.active.max = dwell;
    else
        cfg.scan_time.passive = dwell;
    e = radio_grant(RF_SURVEY);
    if (e) {
        if (temp)
            net_enable(false);
        return e;
    }
    e = esp_wifi_scan_start(&cfg, true);
    uint16_t total = 0;
    if (!e)
        esp_wifi_scan_get_ap_num(&total);
    uint16_t count = (uint16_t)MIN((unsigned)total, max_aps);
    wifi_ap_record_t *a = count ? EXT(count * sizeof(*a)) : NULL;
    if (count && !a)
        e = ESP_ERR_NO_MEM;
    if (!e && count)
        e = esp_wifi_scan_get_ap_records(&count, a);
    esp_wifi_clear_ap_list();
    if (!e) {
        cJSON *rows = cJSON_AddArrayToObject(out, "aps");
        if (!rows) {
            e = ESP_ERR_NO_MEM;
        } else {
            STR(out, "source", active ? "active" : "passive");
            NUM(out, "total", total);
            NUM(out, "returned", count);
            NUM(out, "truncated", total > count);
            for (int i = 0; i < count; i++) {
                if (band == 24 && a[i].primary > 14)
                    continue;
                if (band == 5 && a[i].primary <= 14)
                    continue;
                if (*ssid_f && strcmp(ssid_f, (char *)a[i].ssid))
                    continue;
                char mac[13];
                for (int j = 0; j < 6; j++)
                    sprintf(mac + 2 * j, "%02x", a[i].bssid[j]);
                if (*bssid_f && strcasecmp(bssid_f, mac))
                    continue;
                cJSON *r = cJSON_CreateObject();
                if (!r || !cJSON_AddItemToArray(rows, r)) {
                    cJSON_Delete(r);
                    e = ESP_ERR_NO_MEM;
                    break;
                }
                if (!effective->privacy.address)
                    STR(r, "bssid", mac);
                if (effective->privacy.ssid)
                    STR(r, "ssid", (char *)a[i].ssid);
                NUM(r, "channel", a[i].primary);
                NUM(r, "rssi", a[i].rssi);
                NUM(r, "auth", a[i].authmode);
                NUM(r, "ax", a[i].phy_11ax);
                NUM(r, "bandwidth", a[i].bandwidth);
            }
        }
    }
    free(a);
    if (temp) {
        esp_err_t re = net_enable(false);
        if (!e)
            e = re;
    } else {
        esp_err_t re = radio_grant(RF_MANAGEMENT);
        if (!e)
            e = re;
    }
    return e;
}

probe_cap_t management_capability(probe_feature_t f) {
    if (!management_ready)
        return CAP_UNAVAILABLE;
    if (f == FEATURE_BEACON) return effective->beacon_test.enabled ? CAP_ON : CAP_OFF;
    return f == FEATURE_TRANSPORT                                                         ? CAP_ON
           : startup->net.policy == 4 || (f == FEATURE_ACTIVE_AP && !startup->net.active) ? CAP_OFF
                                                                                          : CAP_ON;
}

void management_info(probe_info_t *i) {
    i->running.beacon_tx = beacon_running();
    i->running.commands = management_ready;
    i->running.network_management = online;
}
