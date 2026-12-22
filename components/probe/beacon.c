#include "beacon_frame.h"
#include "esp_wifi.h"
#include "filters.h"
#include "management.h"
#include "plans.h"
#if defined(ESP_PLATFORM)
#include "soc/soc_caps.h"
#endif

#define LAB_MAGIC 0x3142414c
#define LAB_KEY "lab1"
#define LAB_AUTO_MAX_RETRIES 5
#define LAB_AUTO_RETRY_MS 2000
#ifndef SOC_WIFI_SUPPORT_5G
#define SOC_WIFI_SUPPORT_5G 1
#endif

typedef enum {
    LAB_STORE_UNLOADED = 0,
    LAB_STORE_OK,
    LAB_STORE_EMPTY,
    LAB_STORE_READ_ERR,
    LAB_STORE_CRC_ERR,
    LAB_STORE_VER_ERR,
    LAB_STORE_CONTENT_ERR,
    LAB_STORE_AMBIGUOUS
} lab_store_state_t;

typedef struct {
    uint8_t initialized;
    lab_profile_t slot[LAB_MAX];
} bank_t;
_Static_assert(sizeof(bank_t) == 2945, "version the lab object before changing its layout");
static bank_t *bank;
static lab_profile_t *run_slots;
static plan_state_t state;
static uint32_t crc;
static lab_store_state_t store_state;
static esp_err_t store_error;
static atomic_bool leased, transmitting;
static esp_err_t admission_error;
bool beacon_running(void) { return transmitting; }
static bool auto_init;
static auto_start_state_t auto_state;
static unsigned auto_attempts;
static int64_t auto_next_at;
static struct {
    unsigned instance, rev, index, count, cursor, seconds, accepted;
    int64_t start, end, next;
    radio_grant_t previous;
    esp_err_t error, initial_error, release_error;
    const char *reason;
    uint8_t mac[6];
    uint8_t slot_ids[LAB_MAX];
    lab_profile_t profile;
    unsigned last_driver_channel;
    esp_err_t last_driver_error;
    bool last_driver_accepted;
    bool keep_ap, paused_net;
    uint8_t orig_ap_channel;
} run;

bool beacon_busy(void) { return leased; }

static const char *store_state_name(lab_store_state_t s) {
    switch (s) {
    case LAB_STORE_OK: return "ok";
    case LAB_STORE_EMPTY: return "empty";
    case LAB_STORE_READ_ERR: return "read_error";
    case LAB_STORE_CRC_ERR: return "crc_error";
    case LAB_STORE_VER_ERR: return "version_error";
    case LAB_STORE_CONTENT_ERR: return "content_error";
    case LAB_STORE_AMBIGUOUS: return "ambiguous";
    default: return "unloaded";
    }
}

static bool slot_is_zero(const lab_profile_t *q) {
    const uint8_t *p = (const uint8_t *)q;
    for (size_t i = 0; i < sizeof(*q); i++)
        if (p[i])
            return false;
    return true;
}

static bool valid(const lab_profile_t *q) {
    return memchr(q->name, 0, sizeof q->name) && *q->name && memchr(q->ssid, 0, sizeof q->ssid) &&
           *q->ssid && memchr(q->note, 0, sizeof q->note) &&
           memchr(q->country, 0, sizeof q->country) && probe_country_ie(q->country) &&
           lab_channel(q->channel) &&
           q->enabled <= 1 && q->hidden <= 1 && q->rsn <= 1;
}

static lab_store_state_t classify_store_error(esp_err_t e) {
    if (state == PLAN_QUARANTINED)
        return LAB_STORE_AMBIGUOUS;
    if (e == ESP_ERR_INVALID_CRC)
        return LAB_STORE_CRC_ERR;
    if (e == ESP_ERR_INVALID_VERSION || e == ESP_ERR_INVALID_SIZE)
        return LAB_STORE_VER_ERR;
    if (e == ESP_ERR_INVALID_STATE)
        return LAB_STORE_CONTENT_ERR;
    return LAB_STORE_READ_ERR;
}

static bool management_conflict(void) {
    return false;
}

static void init_auto_state(void) {
    if (auto_init)
        return;
    auto_init = true;
    if (startup->system.mode == BEACON_AUTO && startup->beacon_test.enabled &&
        startup->beacon_test.auto_start) {
        auto_state = AUTO_WAITING;
    } else {
        auto_state = AUTO_NONE;
    }
    auto_attempts = 0;
    auto_next_at = 0;
}

static void format_region_channels(const char *cc, char *out, size_t cap) {
    static const uint8_t candidates[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 36, 40, 44, 48};
    size_t pos = 0;
    out[0] = 0;
    if (!cc || !strcmp(cc, "00"))
        return;
    unsigned i = 0;
    while (i < sizeof(candidates)) {
        if (!region_candidate(cc, candidates[i])) {
            i++;
            continue;
        }
        unsigned start = i;
        while (i + 1 < sizeof(candidates) && candidates[i + 1] <= 11 &&
               candidates[i + 1] == candidates[i] + 1 &&
               region_candidate(cc, candidates[i + 1]))
            i++;
        int n = (i > start)
                    ? snprintf(out + pos, cap - pos, "%s%u-%u", pos ? "," : "",
                               candidates[start], candidates[i])
                    : snprintf(out + pos, cap - pos, "%s%u", pos ? "," : "", candidates[start]);
        if (n < 0 || (size_t)n >= cap - pos)
            break;
        pos += (size_t)n;
        i++;
    }
}

static esp_err_t load(void) {
    if (!bank)
        bank = EXT(sizeof(*bank));
    if (!bank) {
        store_state = LAB_STORE_READ_ERR;
        store_error = ESP_ERR_NO_MEM;
        return ESP_ERR_NO_MEM;
    }
    esp_err_t e = reload_plan(LAB_KEY, LAB_MAGIC, bank, sizeof(*bank), &state, &crc, NULL);
    if (e) {
        store_error = e;
        store_state = classify_store_error(e);
        return e;
    }
    if (bank->initialized > 1) {
        state = PLAN_UNLOADED;
        store_error = ESP_ERR_INVALID_STATE;
        store_state = LAB_STORE_CONTENT_ERR;
        return ESP_ERR_INVALID_STATE;
    }
    if (!bank->initialized) {
        // Until the first explicit save, v9 remains authoritative. Never arm
        // imported profiles.
        memset(bank, 0, sizeof(*bank));
        for (unsigned i = 0; i < effective->beacon_test.count; i++) {
            lab_profile_t *q = &bank->slot[i];
            snprintf(q->name, sizeof q->name, "v9-%u", i + 1);
            strcpy(q->ssid, effective->beacon_test.profiles[i].ssid);
            strcpy(q->country, effective->beacon_test.profiles[i].country_ie);
            q->channel = 1;
            q->seconds = 10;
        }
        store_state = LAB_STORE_EMPTY;
        store_error = ESP_OK;
    } else {
        for (unsigned i = 0; i < LAB_MAX; i++) {
            if (*bank->slot[i].name ? !valid(&bank->slot[i]) : !slot_is_zero(&bank->slot[i])) {
                state = PLAN_UNLOADED;
                store_error = ESP_ERR_INVALID_STATE;
                store_state = LAB_STORE_CONTENT_ERR;
                return ESP_ERR_INVALID_STATE;
            }
        }
        store_state = LAB_STORE_OK;
        store_error = ESP_OK;
    }
    return ESP_OK;
}

static bool field(cJSON *o, const char *key, char *dest, size_t cap) {
    const char *v;
    if (!opt_str(o, key, "", &v) || strlen(v) >= cap)
        return false;
    for (const unsigned char *s = (const unsigned char *)v; *s; s++)
        if (*s < 32 || *s == 127)
            return false;
    strcpy(dest, v);
    return true;
}
static esp_err_t parse(cJSON *o, lab_profile_t *q) {
    if (!cJSON_IsObject(o))
        return ESP_ERR_INVALID_ARG;
    cJSON *v;
    cJSON_ArrayForEach(v, o) {
        const char *key = v->string;
        if (ITEM(o, key) != v ||
            (strcmp(key, "name") && strcmp(key, "ssid") && strcmp(key, "country") &&
             strcmp(key, "id") && strcmp(key, "note") && strcmp(key, "enabled") &&
             strcmp(key, "hidden") && strcmp(key, "rsn") && strcmp(key, "channel") &&
             strcmp(key, "seconds")))
            return ESP_ERR_INVALID_ARG;
    }
    uint32_t ch, t;
    bool enabled, hidden, rsn;
    if (!cJSON_IsObject(o) || !field(o, "name", q->name, sizeof q->name) ||
        !field(o, "ssid", q->ssid, sizeof q->ssid) ||
        !field(o, "country", q->country, sizeof q->country) ||
        !field(o, "note", q->note, sizeof q->note) || !opt_u32(o, "channel", 0, 1, 48, &ch) ||
        !opt_u32(o, "seconds", 0, 0, UINT8_MAX, &t) || !opt_bool(o, "enabled", false, &enabled) ||
        !opt_bool(o, "hidden", false, &hidden) || !opt_bool(o, "rsn", false, &rsn))
        return ESP_ERR_INVALID_ARG;
    q->channel = ch;
    q->seconds = t;
    q->enabled = enabled;
    q->hidden = hidden;
    q->rsn = rsn;
    return valid(q) ? ESP_OK : ESP_ERR_INVALID_ARG;
}
static esp_err_t replace(cJSON *a, bank_t *next) {
    if (!cJSON_IsArray(a) || cJSON_GetArraySize(a) > LAB_MAX)
        return ESP_ERR_INVALID_SIZE;
    next->initialized = 1;
    cJSON *o;
    cJSON_ArrayForEach(o, a) {
        uint32_t id;
        if (!opt_u32(o, "id", LAB_MAX, 0, LAB_MAX - 1, &id) || id >= LAB_MAX ||
            *next->slot[id].name)
            return ESP_ERR_INVALID_ARG;
        CHECK_RPC(parse(o, &next->slot[id]));
    }
    esp_err_t e =
        save_plan(LAB_KEY, LAB_MAGIC, bank, sizeof(*bank), 0, next, sizeof(*next), &state, &crc);
    if (!e) {
        store_state = LAB_STORE_OK;
        store_error = ESP_OK;
    } else {
        store_error = e;
        store_state = classify_store_error(e);
    }
    return e;
}
static esp_err_t list(cJSON *o) {
    cJSON *a = cJSON_AddArrayToObject(o, "profiles");
    if (!a)
        return ESP_ERR_NO_MEM;
    for (int i = 0; i < LAB_MAX; i++) {
        const lab_profile_t *q = &bank->slot[i];
        if (!*q->name)
            continue;
        cJSON *v = cJSON_CreateObject();
        if (!v || !cJSON_AddItemToArray(a, v)) {
            cJSON_Delete(v);
            return ESP_ERR_NO_MEM;
        }
        if (!NUM(v, "id", i) || !STR(v, "name", q->name) || !STR(v, "ssid", q->ssid) ||
            !STR(v, "country", q->country) || !STR(v, "note", q->note) ||
            !NUM(v, "channel", q->channel) || !NUM(v, "seconds", q->seconds) ||
            !cJSON_AddBoolToObject(v, "enabled", q->enabled) ||
            !cJSON_AddBoolToObject(v, "hidden", q->hidden) ||
            !cJSON_AddBoolToObject(v, "rsn", q->rsn))
            return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static esp_err_t finish(const char *why, esp_err_t error) {
    if (!leased)
        return ESP_OK;
    bool retry = run.end != 0;
    if (!retry && error)
        run.initial_error = error;
    esp_err_t e = ESP_OK;
    if (run.keep_ap) {
        if (run.orig_ap_channel && run.orig_ap_channel != run.profile.channel)
            network_ap_switch_channel(run.orig_ap_channel);
        e = radio_grant(run.previous);
    } else {
        e = shared_wifi_is_started() ? shared_wifi_stop() : ESP_OK;
        if (!e)
            e = radio_grant(run.previous);
        if (!e && run.paused_net)
            net_enable(true);
    }
    run.keep_ap = false;
    run.paused_net = false;
    run.orig_ap_channel = 0;
    transmitting = false;
    if (!run.end)
        run.end = NOW;
    if (e) {
        run.release_error = e;
        run.error = run.initial_error ? run.initial_error : e;
        run.reason = "release_failed";
        monitor_lab_event(MON_LAB_ERROR, run.instance, run.rev, run.profile.channel, e);
        return e;
    }
    leased = false;
    if (retry) {
        run.error = run.initial_error;
        run.reason = run.initial_error ? "driver_failed" : why;
    } else {
        run.error = error;
        run.reason = why;
    }
    monitor_lab_event(run.error                 ? MON_LAB_ERROR
                      : !strcmp(why, "timeout") ? MON_LAB_DONE
                                                : MON_LAB_STOP,
                      run.instance, run.rev, run.profile.channel, run.error);
    return run.error;
}
static esp_err_t prepare(void) {
    run.keep_ap = false;
    run.paused_net = false;
    run.orig_ap_channel = 0;
    const char *cc = effective->region.country;
    unsigned ch = run.profile.channel;
    if (!lab_channel(ch)) return ESP_ERR_NOT_SUPPORTED;
    if (online && (startup->net.mode & 2)) {
        uint8_t cur_ch = 0;
        wifi_second_chan_t sec = WIFI_SECOND_CHAN_NONE;
        if (esp_wifi_get_channel(&cur_ch, &sec) == ESP_OK)
            run.orig_ap_channel = cur_ch;
        if (network_ap_switch_channel((uint8_t)ch) == ESP_OK) {
            wifi_country_t region;
            uint8_t actual = 0;
            wifi_band_t band = WIFI_BAND_2G;
            if (esp_wifi_get_country(&region) == ESP_OK && !memcmp(cc, region.cc, 2) &&
                esp_wifi_get_channel(&actual, &sec) == ESP_OK && actual == ch &&
                esp_wifi_get_band(&band) == ESP_OK && band == (ch > 14 ? WIFI_BAND_5G : WIFI_BAND_2G) &&
                esp_wifi_get_mac(WIFI_IF_AP, run.mac) == ESP_OK) {
                run.keep_ap = true;
                return ESP_OK;
            }
        }
        // Fallback to temporary offline STA mode if AP channel switch failed.
        net_enable(false);
        run.paused_net = true;
    } else if (online) {
        net_enable(false);
        run.paused_net = true;
    }
    // An idle monitor may have left the driver started in NULL mode.
    if (shared_wifi_is_started())
        CHECK_RPC(shared_wifi_stop());
    CHECK_RPC(shared_wifi_init());
    CHECK_RPC(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    CHECK_RPC(esp_wifi_set_mode(WIFI_MODE_STA));
    CHECK_RPC(shared_wifi_start());
    wifi_band_mode_t mode;
    CHECK_RPC(esp_wifi_get_band_mode(&mode));
    if (mode != WIFI_BAND_MODE_AUTO) CHECK_RPC(esp_wifi_set_band_mode(WIFI_BAND_MODE_AUTO));
    CHECK_RPC(esp_wifi_set_country_code(cc, false));
    wifi_country_t region;
    CHECK_RPC(esp_wifi_get_country(&region));
    if (memcmp(cc, region.cc, 2)) return ESP_ERR_NOT_SUPPORTED;
    if (ch > 14) {
        unsigned bit = channel_bit(ch);
        if (!bit || !(region.wifi_5g_channel_mask & (1u << bit))) return ESP_ERR_NOT_SUPPORTED;
    } else if (ch < region.schan || ch >= region.schan + region.nchan)
        return ESP_ERR_NOT_SUPPORTED;
    CHECK_RPC(esp_wifi_set_channel(ch, WIFI_SECOND_CHAN_NONE));
    uint8_t actual;
    wifi_second_chan_t secondary;
    CHECK_RPC(esp_wifi_get_channel(&actual, &secondary));
    wifi_band_t band;
    CHECK_RPC(esp_wifi_get_band(&band));
    if (actual != ch || band != (ch > 14 ? WIFI_BAND_5G : WIFI_BAND_2G))
        return ESP_ERR_INVALID_STATE;
    return esp_wifi_get_mac(WIFI_IF_STA, run.mac);
}
static bool region_allows_5g(const char *cc) {
    static const uint8_t ch5[] = {36, 40, 44, 48};
    if (!SOC_WIFI_SUPPORT_5G || !cc || !strcmp(cc, "00"))
        return false;
    for (unsigned i = 0; i < sizeof(ch5); i++)
        if (region_candidate(cc, ch5[i]))
            return true;
    return false;
}

static void derive_mac(const uint8_t base[6], uint8_t slot_id, bool multi, uint8_t out[6]) {
    memcpy(out, base, 6);
    if (multi) {
        out[0] = (uint8_t)((base[0] | 0x02u) & 0xFEu);
        out[5] = (uint8_t)(base[5] + slot_id);
    }
}

static esp_err_t start_set(const uint8_t *ids, unsigned count, uint32_t override_seconds) {
    if (leased)
        return ESP_ERR_INVALID_STATE;
    if (!ids || !count || count > LAB_MAX)
        return ESP_ERR_INVALID_ARG;
    if (override_seconds > 65535)
        return ESP_ERR_INVALID_ARG;
    CHECK_RPC(load());
    if (!effective->beacon_test.enabled || probe_gate_required() || !config_operational() ||
        ota_mutating_blocked() || pending_verification() || management_conflict())
        return ESP_ERR_INVALID_STATE;
    uint8_t ch = 0;
    unsigned max_s = 0;
    bool unlimited = false;
    bool seen[LAB_MAX] = {0};
    for (unsigned k = 0; k < count; k++) {
        unsigned id = ids[k];
        if (id >= LAB_MAX || seen[id] || !bank->slot[id].enabled)
            return ESP_ERR_INVALID_STATE;
        seen[id] = true;
        if (!k)
            ch = bank->slot[id].channel;
        else if (bank->slot[id].channel != ch)
            return ESP_ERR_INVALID_ARG;
        if (bank->slot[id].seconds == 0)
            unlimited = true;
        else if (bank->slot[id].seconds > max_s)
            max_s = bank->slot[id].seconds;
    }
    const char *cc = effective->region.country;
    if (probe_capability(FEATURE_BEACON) != CAP_ON || !strcmp(cc, "00") ||
        !region_candidate(cc, ch))
        return ESP_ERR_NOT_SUPPORTED;
    if (io_busy() || pending_command())
        return ESP_ERR_INVALID_STATE;
    if (!memory_available(8192))
        return ESP_ERR_NO_MEM;
    if (!run_slots)
        run_slots = EXT(sizeof(*run_slots) * LAB_MAX);
    if (!run_slots)
        return ESP_ERR_NO_MEM;
    radio_grant_t prev = radio_current();
    if (prev != RF_MONITOR && prev != RF_MANAGEMENT)
        return ESP_ERR_INVALID_STATE;
    CHECK_RPC(radio_grant(RF_BEACON));
    leased = true;
    run.previous = prev;
    run.instance++;
    run.index = ids[0];
    run.count = count;
    run.cursor = 0;
    run.seconds = override_seconds ? override_seconds : (unlimited ? 0 : max_s);
    run.rev = revision;
    run.profile = bank->slot[ids[0]];
    for (unsigned k = 0; k < count; k++) {
        run.slot_ids[k] = ids[k];
        run_slots[k] = bank->slot[ids[k]];
    }
    run.accepted = 0;
    run.error = 0;
    run.initial_error = 0;
    run.release_error = 0;
    run.start = run.end = 0;
    run.reason = "starting";
    esp_err_t e = prepare();
    run.last_driver_channel = run.profile.channel;
    run.last_driver_error = e;
    run.last_driver_accepted = (e == ESP_OK);
    if (e)
        return finish("driver_failed", e);
    run.reason = "running";
    run.start = NOW;
    run.next = esp_timer_get_time();
    monitor_lab_event(MON_LAB_START, run.instance, run.rev, run.profile.channel, 0);
    return ESP_OK;
}

static esp_err_t start(unsigned id) {
    if (id >= LAB_MAX)
        return ESP_ERR_INVALID_STATE;
    uint8_t one = (uint8_t)id;
    return start_set(&one, 1, 0);
}

static bool is_auto_transient(void) {
    return io_busy() || pending_command() || !memory_available(8192) ||
           (radio_current() != RF_MONITOR && radio_current() != RF_MANAGEMENT);
}

void beacon_tick(void) {
    init_auto_state();
    if ((auto_state == AUTO_WAITING || auto_state == AUTO_RETRY_WAIT) && !restart_at &&
        !ota_mutating_blocked() && management_ready) {
        if (startup->system.mode != BEACON_AUTO || !startup->beacon_test.auto_start ||
            !startup->beacon_test.enabled || !effective->beacon_test.auto_start ||
            !effective->beacon_test.enabled || effective->system.mode != BEACON_AUTO) {
            auto_state = AUTO_NONE;
        } else if (!probe_gate_required() && NOW >= auto_next_at) {
            if (management_conflict() || !config_operational()) {
                auto_state = AUTO_PERMANENT_FAIL;
                admission_error = ESP_ERR_INVALID_STATE;
                if (!leased && !run.instance) {
                    run.error = admission_error;
                    run.reason = "auto_failed";
                }
            } else {
                esp_err_t e = load();
                uint8_t ids[LAB_MAX];
                unsigned n = 0;
                uint8_t auto_ch = 0;
                if (!e) {
                    for (unsigned i = 0; i < LAB_MAX; i++) {
                        if (!bank->slot[i].enabled)
                            continue;
                        if (!n)
                            auto_ch = bank->slot[i].channel;
                        if (bank->slot[i].channel == auto_ch)
                            ids[n++] = (uint8_t)i;
                    }
                    if (!n) {
                        e = ESP_ERR_NOT_FOUND;
                    } else {
                        e = start_set(ids, n, 0);
                    }
                }
                admission_error = e;
                if (!e) {
                    auto_state = AUTO_STARTED;
                } else if ((e == ESP_ERR_NO_MEM ||
                            (e == ESP_ERR_INVALID_STATE && is_auto_transient())) &&
                           ++auto_attempts <= LAB_AUTO_MAX_RETRIES) {
                    auto_state = AUTO_RETRY_WAIT;
                    auto_next_at = NOW + LAB_AUTO_RETRY_MS;
                } else {
                    auto_state = AUTO_PERMANENT_FAIL;
                    if (!leased && !run.instance) {
                        run.error = e;
                        run.reason = "auto_failed";
                    }
                }
            }
        }
    }
    if (!leased || run.end)
        return;
    if (run.seconds > 0 && NOW - run.start >= (int64_t)run.seconds * 1000) {
        finish("timeout", ESP_OK);
        return;
    }
    int64_t now = esp_timer_get_time();
    if (now < run.next)
        return;
    unsigned idx = run.count ? (run.cursor % run.count) : 0;
    const lab_profile_t *cur = (run_slots && run.count) ? &run_slots[idx] : &run.profile;
    uint8_t tx_mac[6];
    derive_mac(run.mac, run.count ? run.slot_ids[idx] : (uint8_t)run.index, run.count > 1, tx_mac);
    uint8_t frame[LAB_FRAME];
    size_t len = lab_frame(cur, tx_mac, now, frame);
    esp_err_t e = len ? esp_wifi_80211_tx(run.keep_ap ? WIFI_IF_AP : WIFI_IF_STA, frame, len, true) : ESP_ERR_INVALID_ARG;
    if (e) {
        finish("driver_failed", e);
        return;
    }
    transmitting = true;
    run.accepted++;
    if (run.count > 1)
        run.cursor = (idx + 1) % run.count;
    int64_t step = run.count > 1 ? (102400 / (int64_t)run.count) : 102400;
    if (step < 1000)
        step = 1000;
    run.next += step;
    if (run.next <= now)
        run.next = now + step;
}

static const char *status_reason(void) {
    if (leased && !run.end)
        return run.reason ? run.reason : "running";
    if (leased && run.end)
        return "release_failed";
    if (auto_state == AUTO_WAITING) {
        if (ota_mutating_blocked())
            return "waiting_ota";
        if (probe_gate_required())
            return "waiting_gate";
        return "waiting_ready";
    }
    if (auto_state == AUTO_RETRY_WAIT)
        return "retry_wait";
    return run.reason ? run.reason : "idle";
}

esp_err_t beacon_rpc(const char *cmd, cJSON *p, cJSON *o) {
    init_auto_state();
    if (IS("beacon.status")) {
        if (store_state == LAB_STORE_UNLOADED)
            (void)load();
        char allowed[48];
        format_region_channels(effective->region.country, allowed, sizeof allowed);
        bool tx5_candidate = SOC_WIFI_SUPPORT_5G != 0;
        bool tx5_allowed = region_allows_5g(effective->region.country);
        bool conflict = management_conflict();
        bool can_start = !leased && effective->beacon_test.enabled && !probe_gate_required() &&
                         config_operational() && !io_busy() && !pending_command() &&
                         !ota_mutating_blocked() && !pending_verification() && !conflict &&
                         probe_capability(FEATURE_BEACON) == CAP_ON &&
                         strcmp(effective->region.country, "00") != 0 && allowed[0] != 0 &&
                         memory_available(8192);
        NUM(o, "enabled", effective->beacon_test.enabled);
        NUM(o, "autoStart", effective->beacon_test.auto_start);
        NUM(o, "gate", effective->beacon_test.rf_gate);
        NUM(o, "required", probe_gate_required());
        STR(o, "region", effective->region.country);
        NUM(o, "grant", radio_current());
        nvs_stats_t stats;
        if (nvs_get_stats(NULL, &stats) == ESP_OK) {
            NUM(o, "nvsFreeEntries", stats.free_entries);
            NUM(o, "nvsTotalEntries", stats.total_entries);
        }
        NUM(o, "compiled", 1);
        NUM(o, "maxConcurrent", 1);
        NUM(o, "maxSameChannel", LAB_MAX);
        NUM(o, "offlinePreviewSupported", 1);
        NUM(o, "offlineVerified", 0);
        NUM(o, "tx24Verified", 0);
        NUM(o, "tx5Supported", tx5_allowed ? 1 : 0);
        NUM(o, "tx5Candidate", tx5_candidate ? 1 : 0);
        NUM(o, "tx5Verified", 0);
        STR(o, "candidateChannels", tx5_candidate ? "1-11,36,40,44,48" : "1-11");
        STR(o, "regionAllowedChannels", allowed);
        NUM(o, "canStartNow", can_start);
        NUM(o, "lastDriverChannel", run.last_driver_channel);
        NUM(o, "lastDriverError", run.last_driver_error);
        NUM(o, "lastDriverAccepted", run.last_driver_accepted);
        STR(o, "storeState", store_state_name(store_state));
        NUM(o, "storeError", store_error);
        NUM(o, "autoState", auto_state);
        NUM(o, "autoAttempts", auto_attempts);
        NUM(o, "managementConflict", conflict);
        NUM(o, "ioBusy", io_busy());
        NUM(o, "otaBusy", ota_mutating_blocked());
        NUM(o, "instance", run.instance);
        NUM(o, "admissionError", admission_error);
        NUM(o, "releaseError", run.release_error);
        NUM(o, "driverActive", transmitting);
        NUM(o, "runRev", run.rev);
        NUM(o, "runChannel", run.profile.channel);
        NUM(o, "runBand", run.instance ? (run.profile.channel > 14 ? 5 : 24) : 0);
        STR(o, "runCountry", run.profile.country);
        NUM(o, "index", run.index);
        NUM(o, "runCount", run.count);
        NUM(o, "runMulti", run.count > 1 ? 1 : 0);
        NUM(o, "runSeconds", run.seconds);
        NUM(o, "accepted", run.accepted);
        NUM(o, "result", run.error);
        STR(o, "reason", status_reason());
        BIG(o, "startMs", run.start);
        BIG(o, "endMs", run.end);
        int64_t elapsed = run.start ? (run.end ? run.end : NOW) - run.start : 0;
        BIG(o, "elapsedMs", elapsed);
        unsigned dur = run.seconds ? run.seconds : run.profile.seconds;
        int64_t left = (int64_t)dur * 1000 - elapsed;
        NUM(o, "remainingMs", leased && !run.end && left > 0 ? left : 0);
        return ESP_OK;
    }
    if (IS("beacon.stop")) {
        if (ITEM(p, "instance")) {
            uint32_t inst = 0;
            if (!opt_u32(p, "instance", 0, 0, UINT32_MAX, &inst) || inst != run.instance)
                return ESP_ERR_INVALID_VERSION;
        }
        if (auto_state == AUTO_WAITING || auto_state == AUTO_RETRY_WAIT)
            auto_state = AUTO_USER_CANCELLED;
        return finish("cancelled", ESP_OK);
    }
    if (IS("beacon.confirm")) {
        probe_gate_confirm();
        return ESP_OK;
    }
    if (IS("beacon.preview")) {
        lab_profile_t q = {0};
        CHECK_RPC(parse(ITEM(p, "profile"), &q));
        uint8_t b[LAB_FRAME];
        char hex[LAB_FRAME * 2 + 1] = {0};
        size_t n = lab_frame(&q, (uint8_t[]){2, 0, 0, 0, 0, 1}, 0, b);
        if (!n)
            return ESP_ERR_INVALID_ARG;
        for (unsigned i = 0; i < n; i++)
            snprintf(hex + 2 * i, 3, "%02x", b[i]);
        return STR(o, "frame", hex) ? ESP_OK : ESP_ERR_NO_MEM;
    }
    if (IS("beacon.replace")) {
        if (!bank)
            bank = EXT(sizeof(*bank));
        if (!bank)
            return ESP_ERR_NO_MEM;
        // If quarantined, reload first so any Flash change bumps revision before rev check.
        // If lab1 is corrupted (CRC/version/size/content/read error), allow trusted replace to recover it.
        if (state == PLAN_QUARANTINED) {
            esp_err_t le = load();
            if (le == ESP_ERR_NO_MEM)
                return le;
        }
        uint32_t rev;
        if (!opt_u32(p, "rev", 0, 1, UINT32_MAX, &rev) || rev != revision)
            return ESP_ERR_INVALID_VERSION;
        bank_t *next = EXT(sizeof(*next));
        if (!next)
            return ESP_ERR_NO_MEM;
        esp_err_t e = replace(ITEM(p, "profiles"), next);
        free(next);
        return e;
    }
    CHECK_RPC(load());
    if (IS("beacon.list"))
        return list(o);
    uint32_t rev;
    if (!opt_u32(p, "rev", 0, 1, UINT32_MAX, &rev) || rev != revision)
        return ESP_ERR_INVALID_VERSION;
    if (IS("beacon.start")) {
        bool all = false;
        uint32_t req_ch = 0, req_sec = 0;
        if (!opt_bool(p, "all", false, &all) ||
            !opt_u32(p, "channel", 0, 1, 48, &req_ch) ||
            !opt_u32(p, "seconds", 0, 0, 65535, &req_sec))
            return ESP_ERR_INVALID_ARG;
        esp_err_t e;
        if (all) {
            if (req_ch && !lab_channel(req_ch))
                return ESP_ERR_INVALID_ARG;
            uint8_t ids[LAB_MAX];
            unsigned n = 0;
            uint8_t ch = (uint8_t)req_ch;
            bool mixed = false;
            for (unsigned i = 0; i < LAB_MAX; i++) {
                if (!bank->slot[i].enabled)
                    continue;
                if (req_ch) {
                    if (bank->slot[i].channel == req_ch)
                        ids[n++] = (uint8_t)i;
                } else {
                    if (!n)
                        ch = bank->slot[i].channel;
                    else if (bank->slot[i].channel != ch)
                        mixed = true;
                    ids[n++] = (uint8_t)i;
                }
            }
            if (!n)
                e = ESP_ERR_NOT_FOUND;
            else if (mixed)
                e = ESP_ERR_INVALID_ARG;
            else
                e = start_set(ids, n, req_sec);
        } else {
            uint32_t idx = number(p, "index", LAB_MAX);
            if (idx >= LAB_MAX)
                e = ESP_ERR_INVALID_STATE;
            else if (!req_sec)
                e = start(idx);
            else {
                uint8_t one = (uint8_t)idx;
                e = start_set(&one, 1, req_sec);
            }
        }
        admission_error = e;
        if (!e) {
            if (auto_state == AUTO_WAITING || auto_state == AUTO_RETRY_WAIT)
                auto_state = AUTO_USER_CANCELLED;
        } else if (!leased && !run.instance) {
            run.error = e;
            run.reason = "start_failed";
        }
        NUM(o, "instance", run.instance);
        NUM(o, "count", run.count);
        NUM(o, "channel", run.profile.channel);
        return e;
    }
    return ESP_ERR_NOT_SUPPORTED;
}
