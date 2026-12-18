#include "beacon_frame.h"
#include "esp_wifi.h"
#include "filters.h"
#include "management.h"
#include "plans.h"

#define LAB_MAGIC 0x3142414c
#define LAB_KEY "lab1"
typedef struct {
    uint8_t initialized;
    lab_profile_t slot[LAB_MAX];
} bank_t;
_Static_assert(sizeof(bank_t) == 2945, "version the lab object before changing its layout");
static bank_t *bank;
static plan_state_t state;
static uint32_t crc;
static atomic_bool leased, transmitting;
static esp_err_t admission_error;
bool beacon_running(void) { return transmitting; }
static bool auto_pending = true;
static struct {
    unsigned instance, rev, index, accepted;
    int64_t start, end, next;
    radio_grant_t previous;
    esp_err_t error;
    const char *reason;
    uint8_t mac[6];
    lab_profile_t profile;
} run;

bool beacon_busy(void) { return leased; }

static bool valid(const lab_profile_t *q) {
    return memchr(q->name, 0, sizeof q->name) && *q->name && memchr(q->ssid, 0, sizeof q->ssid) &&
           *q->ssid && memchr(q->note, 0, sizeof q->note) &&
           memchr(q->country, 0, sizeof q->country) && probe_country_ie(q->country) &&
           lab_channel(q->channel) && q->seconds >= 1 && q->seconds <= 120 &&
           q->enabled <= 1 && q->hidden <= 1 && q->rsn <= 1;
}

static esp_err_t load(void) {
    if (!bank)
        bank = EXT(sizeof(*bank));
    if (!bank)
        return ESP_ERR_NO_MEM;
    CHECK_RPC(reload_plan(LAB_KEY, LAB_MAGIC, bank, sizeof(*bank), &state, &crc, NULL));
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
    }
    for (unsigned i = 0; i < LAB_MAX; i++)
        if (*bank->slot[i].name && !valid(&bank->slot[i]))
            return ESP_ERR_INVALID_CRC;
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
        !opt_u32(o, "seconds", 0, 1, 120, &t) || !opt_bool(o, "enabled", false, &enabled) ||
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
    return save_plan(LAB_KEY, LAB_MAGIC, bank, sizeof(*bank), 0, next, sizeof(*next), &state, &crc);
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
    esp_err_t e = shared_wifi_is_started() ? shared_wifi_stop() : ESP_OK;
    if (!e)
        e = radio_grant(run.previous);
    transmitting = false;
    run.end = NOW;
    run.error = e ?: error;
    run.reason = e ? "release_failed" : why;
    if (!e)
        leased = false;
    monitor_lab_event(run.error                 ? MON_LAB_ERROR
                      : !strcmp(why, "timeout") ? MON_LAB_DONE
                                                : MON_LAB_STOP,
                      run.instance, run.rev, run.profile.channel, run.error);
    return run.error;
}
static esp_err_t prepare(void) {
    // An idle monitor may have left the driver started in NULL mode.
    if (shared_wifi_is_started())
        CHECK_RPC(shared_wifi_stop());
    CHECK_RPC(shared_wifi_init());
    CHECK_RPC(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    CHECK_RPC(esp_wifi_set_mode(WIFI_MODE_STA));
    CHECK_RPC(shared_wifi_start());
    const char *cc = effective->region.country;
    wifi_band_mode_t mode;
    CHECK_RPC(esp_wifi_get_band_mode(&mode));
    if (mode != WIFI_BAND_MODE_AUTO) CHECK_RPC(esp_wifi_set_band_mode(WIFI_BAND_MODE_AUTO));
    CHECK_RPC(esp_wifi_set_country_code(cc, false));
    wifi_country_t region;
    CHECK_RPC(esp_wifi_get_country(&region));
    unsigned ch = run.profile.channel;
    if (!lab_channel(ch) || memcmp(cc, region.cc, 2)) return ESP_ERR_NOT_SUPPORTED;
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
static esp_err_t start(unsigned id) {
    if (leased)
        return ESP_ERR_INVALID_STATE;
    CHECK_RPC(load());
    if (id >= LAB_MAX || !bank->slot[id].enabled || !effective->beacon_test.enabled ||
        probe_gate_required() || !config_operational() || io_busy() || pending_command() ||
        ota_mutating_blocked() || pending_verification() || online || advertising || connected ||
        startup->transport.ble ||
        (startup->transport.wifi && startup->net.policy != 4 && startup->net.mode))
        return ESP_ERR_INVALID_STATE;
    const char *cc = effective->region.country;
    if (probe_capability(FEATURE_BEACON) != CAP_ON || !strcmp(cc, "00") ||
        !region_candidate(cc, bank->slot[id].channel))
        return ESP_ERR_NOT_SUPPORTED;
    if (!memory_available(8192))
        return ESP_ERR_NO_MEM;
    radio_grant_t prev = radio_current();
    if (prev != RF_MONITOR && prev != RF_MANAGEMENT)
        return ESP_ERR_INVALID_STATE;
    CHECK_RPC(radio_grant(RF_BEACON));
    leased = true;
    run.previous = prev;
    run.instance++;
    run.index = id;
    run.rev = revision;
    run.profile = bank->slot[id];
    run.accepted = 0;
    run.error = 0;
    run.start = run.end = 0;
    esp_err_t e = prepare();
    if (e)
        return finish("driver_failed", e);
    run.reason = "running";
    run.start = NOW;
    run.next = esp_timer_get_time();
    monitor_lab_event(MON_LAB_START, run.instance, run.rev, run.profile.channel, 0);
    return ESP_OK;
}
void beacon_tick(void) {
    if (auto_pending && !restart_at && !ota_mutating_blocked() && management_ready) {
        if (startup->system.mode != BEACON_AUTO || !startup->beacon_test.auto_start ||
            !startup->beacon_test.enabled || !effective->beacon_test.auto_start ||
            effective->system.mode != BEACON_AUTO)
            auto_pending = false;
        else if (!probe_gate_required()) {
            auto_pending = false;
            esp_err_t e = load();
            unsigned i = 0;
            if (!e) {
                while (i < LAB_MAX && !bank->slot[i].enabled)
                    i++;
                e = start(i);
            }
            admission_error = e;
            if (e && !leased && !run.instance) {
                run.error = e;
                run.reason = "auto_failed";
            }
        }
    }
    if (!leased || run.end)
        return;
    if (NOW - run.start >= run.profile.seconds * 1000) {
        finish("timeout", ESP_OK);
        return;
    }
    int64_t now = esp_timer_get_time();
    if (now < run.next)
        return;
    uint8_t frame[LAB_FRAME];
    size_t len = lab_frame(&run.profile, run.mac, now, frame);
    esp_err_t e = len ? esp_wifi_80211_tx(WIFI_IF_STA, frame, len, true) : ESP_ERR_INVALID_ARG;
    if (e) {
        finish("driver_failed", e);
        return;
    }
    transmitting = true;
    run.accepted++;
    run.next += 102400;
    if (run.next <= now)
        run.next = now + 102400;
}

esp_err_t beacon_rpc(const char *cmd, cJSON *p, cJSON *o) {
    if (IS("beacon.status")) {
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
        NUM(o, "tx24Verified", 0);
        NUM(o, "tx5Supported", 1);
        NUM(o, "tx5Verified", 0);
        STR(o, "candidateChannels", "1-11,36,40,44,48");
        NUM(o, "managementConflict",
            online || advertising || connected || startup->transport.ble ||
                (startup->transport.wifi && startup->net.policy != 4 && startup->net.mode));
        NUM(o, "ioBusy", io_busy());
        NUM(o, "otaBusy", ota_mutating_blocked());
        NUM(o, "instance", run.instance);
        NUM(o, "admissionError", admission_error);
        NUM(o, "driverActive", transmitting);
        NUM(o, "runRev", run.rev);
        NUM(o, "runChannel", run.profile.channel);
        NUM(o, "runBand", run.instance ? (run.profile.channel > 14 ? 5 : 24) : 0);
        STR(o, "runCountry", run.profile.country);
        NUM(o, "index", run.index);
        NUM(o, "accepted", run.accepted);
        NUM(o, "result", run.error);
        STR(o, "reason", auto_pending ? (ota_mutating_blocked() ? "waiting_ota" : "waiting_gate") :
            run.reason ?: "idle");
        BIG(o, "startMs", run.start);
        BIG(o, "endMs", run.end);
        int64_t elapsed = run.start ? (run.end ?: NOW) - run.start : 0;
        BIG(o, "elapsedMs", elapsed);
        int64_t left = run.profile.seconds * 1000 - elapsed;
        NUM(o, "remainingMs", leased && !run.end && left > 0 ? left : 0);
        return ESP_OK;
    }
    if (IS("beacon.stop")) {
        if (ITEM(p, "instance") && number(p, "instance", 0) != run.instance)
            return ESP_ERR_INVALID_VERSION;
        auto_pending = false;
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
    CHECK_RPC(load());
    if (IS("beacon.list"))
        return list(o);
    uint32_t rev;
    if (!opt_u32(p, "rev", 0, 1, UINT32_MAX, &rev) || rev != revision)
        return ESP_ERR_INVALID_VERSION;
    if (IS("beacon.start")) {
        auto_pending = false;
        esp_err_t e = start(number(p, "index", LAB_MAX));
        admission_error = e;
        if (e && !leased && !run.instance) {
            run.error = e;
            run.reason = "start_failed";
        }
        NUM(o, "instance", run.instance);
        return e;
    }
    if (IS("beacon.replace")) {
        bank_t *next = EXT(sizeof(*next));
        if (!next)
            return ESP_ERR_NO_MEM;
        esp_err_t e = replace(ITEM(p, "profiles"), next);
        free(next);
        return e;
    }
    return ESP_ERR_NOT_SUPPORTED;
}
