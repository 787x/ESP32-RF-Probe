// Driver and clock doubles for the firmware lab lifecycle. No RF hardware is used.
#include "beacon_frame.h"
#include "cJSON.h"
#include "radio.h"
#include "filters.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static probe_config_t config;
static probe_config_t *startup = &config, *effective = &config;
static unsigned revision = 1;
static bool online, advertising, connected, management_ready = true;
static bool io, ota, gate, started, active, low;
static int64_t now = 1000000, restart_at;
static int calls, fail_tx, fail_stop;
static unsigned channel;
static radio_grant_t current;
static monitor_phase_t phase;
static uint8_t store[4096];
static size_t stored;
static int commit_error;
static bool oom_alloc;
#define NOW (now / 1000)
#define EXT(n) (oom_alloc ? NULL : calloc(1, n))
typedef enum {
    AUTO_NONE,
    AUTO_WAITING,
    AUTO_RETRY_WAIT,
    AUTO_STARTED,
    AUTO_PERMANENT_FAIL,
    AUTO_USER_CANCELLED
} auto_start_state_t;
typedef bool atomic_bool;
typedef int nvs_handle_t, nvs_type_t, wifi_second_chan_t;
typedef struct {
    char cc[3];
    int schan, nchan;
    unsigned wifi_5g_channel_mask;
} wifi_country_t;
enum {
    NVS_READONLY,
    NVS_READWRITE,
    ESP_ERR_NVS_NOT_FOUND = 31,
    ESP_ERR_NVS_TYPE_MISMATCH,
    ESP_ERR_INVALID_RESPONSE,
    WIFI_STORAGE_RAM,
    WIFI_MODE_STA,
    WIFI_SECOND_CHAN_NONE,
    WIFI_IF_AP, WIFI_IF_STA
};
static void bump_revision(void) { revision++; }
static int nvs_open(const char *ns, int mode, int *out) {
    *out = 1;
    return 0;
}
static int nvs_find_key(int h, const char *k, int *t) { return ESP_ERR_NVS_NOT_FOUND; }
static int nvs_commit(int h) { return commit_error; }
static void nvs_close(int h) {}
static int nvs_get_blob(int h, const char *k, void *dst, size_t *len) {
    if (!stored)
        return ESP_ERR_NVS_NOT_FOUND;
    assert(stored <= *len);
    memcpy(dst, store, stored);
    *len = stored;
    return 0;
}
static int nvs_set_blob(int h, const char *k, const void *src, size_t len) {
    assert(len <= sizeof store);
    memcpy(store, src, len);
    stored = len;
    return 0;
}
static unsigned esp_rom_crc32_le(unsigned v, const uint8_t *p, size_t n) {
    while (n--)
        v = v * 31 + *p++;
    return v;
}
static bool config_operational(void) { return true; }
static bool io_busy(void) { return io; }
static bool pending_command(void) { return false; }
static bool ota_mutating_blocked(void) { return ota; }
static bool pending_verification(void) { return ota; }
bool probe_gate_required(void) { return gate; }
void probe_gate_confirm(void) { gate = false; }
static bool memory_available(unsigned extra) { return !low; }
static bool shared_wifi_is_started(void) { return started; }
static int shared_wifi_stop(void) {
    if (fail_stop)
        return ESP_FAIL;
    started = false;
    return 0;
}
static int shared_wifi_init(void) { return 0; }
static int shared_wifi_start(void) {
    started = true;
    return 0;
}
static int esp_wifi_set_storage(int n) { return 0; }
static int esp_wifi_set_mode(int n) {
    assert(n == WIFI_MODE_STA);
    return 0;
}
static int esp_wifi_set_country_code(const char *cc, bool follow) {
    assert(!strcmp(cc, "US") && !follow);
    return 0;
}
typedef int wifi_band_t, wifi_band_mode_t;
enum { WIFI_BAND_MODE_AUTO, WIFI_BAND_2G, WIFI_BAND_5G };
static unsigned driver_mask;
static bool wrong_band;
static int esp_wifi_get_band_mode(int *m){*m=WIFI_BAND_MODE_AUTO;return 0;}
static int esp_wifi_set_band_mode(int m){return m!=WIFI_BAND_MODE_AUTO;}
static int esp_wifi_get_band(int *b){
    *b = (channel > 14) != wrong_band ? WIFI_BAND_5G : WIFI_BAND_2G;
    return 0;
}
unsigned channel_bit(unsigned);
static int esp_wifi_get_country(wifi_country_t *rc) {
    rc->wifi_5g_channel_mask=driver_mask;
    strcpy(rc->cc, "US");
    rc->schan = 1;
    rc->nchan = 11;
    return 0;
}
static int esp_wifi_set_channel(unsigned ch, int secondary) {
    channel = ch;
    return 0;
}
static int esp_wifi_get_channel(uint8_t *ch, int *secondary) {
    *ch = channel;
    *secondary = 0;
    return 0;
}
static int esp_wifi_get_mac(int ifx, uint8_t *mac) {
    memset(mac, 2, 6);
    return 0;
}
static int64_t esp_timer_get_time(void) { return now; }
static uint8_t tx_log[8][LAB_FRAME];
static size_t tx_lens[8];
static unsigned tx_logged;
static int esp_wifi_80211_tx(int ifx, const void *data, int len, bool seq) {
    assert(started && current == RF_BEACON && seq && len >= 36 && len <= LAB_FRAME);
    if (tx_logged < 8) {
        memcpy(tx_log[tx_logged], data, (size_t)len);
        tx_lens[tx_logged] = (size_t)len;
        tx_logged++;
    }
    calls++;
    return fail_tx;
}
radio_grant_t radio_current(void) { return current; }
esp_err_t radio_grant(radio_grant_t next) {
    if (active)
        return ESP_ERR_INVALID_STATE;
    current = next;
    return ESP_OK;
}
void monitor_lab_event(monitor_phase_t p, unsigned instance, unsigned rev, uint8_t ch,
                       esp_err_t error) {
    phase = p;
    assert(instance && rev);
}
typedef struct {
    unsigned free_entries, total_entries;
} nvs_stats_t;
static int nvs_get_stats(const char *ns, nvs_stats_t *out) { return ESP_FAIL; }
enum { FEATURE_BEACON, CAP_ON };
static int probe_capability(int feature) { return CAP_ON; }
esp_err_t net_enable(bool on) { online = on; return ESP_OK; }
esp_err_t network_ap_switch_channel(uint8_t ch) { channel = ch; return ESP_OK; }
#include "lab.inc"

int main(void) {
    probe_defaults_into(&config);
    {
        cJSON *profile = cJSON_Parse("{\"name\":\"test\",\"ssid\":\"lab\",\"country\":\"DEI\","
                                     "\"note\":\"\",\"channel\":6,\"seconds\":0}");
        lab_profile_t parsed = {0};
        assert(profile && parse(profile, &parsed) == ESP_OK && parsed.seconds == 0);
        cJSON *seconds = ITEM(profile, "seconds");
        cJSON_SetNumberValue(seconds, 255);
        assert(parse(profile, &parsed) == ESP_OK && parsed.seconds == 255);
        const double invalid[] = {-1, 1.5, 256, 65535};
        for (size_t i = 0; i < sizeof invalid / sizeof invalid[0]; ++i) {
            cJSON_SetNumberValue(seconds, invalid[i]);
            assert(parse(profile, &parsed) == ESP_ERR_INVALID_ARG);
        }
        cJSON_Delete(profile);
    }
    config.beacon_test.count = 1;
    strcpy(config.beacon_test.profiles[0].ssid, "lab");
    strcpy(config.beacon_test.profiles[0].country_ie, "DEI");
    assert(!load() && !bank->slot[0].enabled && !strcmp(bank->slot[0].country, "DEI"));
    strcpy(config.region.country, "US");
    config.beacon_test.enabled = 1;
    bank_t next = {.initialized = 1};
    next.slot[1] = (lab_profile_t){"a", "lab", "DEI", "", 1, 0, 1, 6, 2};
    commit_error = ESP_FAIL;
    assert(save_plan(LAB_KEY, LAB_MAGIC, bank, sizeof *bank, 0, &next, sizeof next, &state, &crc));
    assert(state == PLAN_QUARANTINED && revision == 1);
    assert(!load() && revision == 2 && bank->slot[1].enabled);
    state = PLAN_UNLOADED;
    store[50] ^= 1;
    assert(load() == ESP_ERR_INVALID_CRC);
    store[50] ^= 1;
    assert(!load());
    assert(store_state == LAB_STORE_OK && store_error == ESP_OK);
    // Test corrupted magic (version error), truncated size, invalid content, and recovery via beacon.replace!
    state = PLAN_UNLOADED;
    store[0] ^= 1;
    assert(load() == ESP_ERR_INVALID_VERSION && store_state == LAB_STORE_VER_ERR);
    store[0] ^= 1;
    size_t saved_stored = stored;
    stored = 4;
    assert(load() == ESP_ERR_INVALID_SIZE && store_state == LAB_STORE_VER_ERR);
    stored = saved_stored;
    // Corrupt CRC and verify beacon.list fails, while beacon.replace succeeds and recovers!
    store[50] ^= 1;
    assert(load() == ESP_ERR_INVALID_CRC && store_state == LAB_STORE_CRC_ERR);
    {
        cJSON *req = cJSON_CreateObject(), *res = cJSON_CreateObject();
        assert(beacon_rpc("beacon.list", req, res) == ESP_ERR_INVALID_CRC);
        cJSON_Delete(req);
        cJSON_Delete(res);
    }
    // Recover corrupted lab1 by replacing with empty list, verify initialized=1 and old v9 profiles do not resurrect on reload!
    commit_error = 0;
    {
        cJSON *req = cJSON_CreateObject(), *res = cJSON_CreateObject();
        cJSON_AddNumberToObject(req, "rev", revision);
        cJSON_AddArrayToObject(req, "profiles");
        assert(beacon_rpc("beacon.replace", req, res) == ESP_OK);
        assert(store_state == LAB_STORE_OK && bank->initialized == 1 && !*bank->slot[0].name);
        // Simulate reboot (PLAN_UNLOADED) and confirm empty list persists without resurrecting v9!
        state = PLAN_UNLOADED;
        memset(bank, 0, sizeof(*bank));
        assert(load() == ESP_OK && store_state == LAB_STORE_OK && !*bank->slot[0].name);
        cJSON_Delete(req);
        cJSON_Delete(res);
    }
    // Allocation failure during beacon.replace must fail cleanly without corrupting stored profiles
    {
        cJSON *req = cJSON_CreateObject(), *res = cJSON_CreateObject();
        cJSON_AddNumberToObject(req, "rev", revision);
        cJSON_AddArrayToObject(req, "profiles");
        oom_alloc = true;
        assert(beacon_rpc("beacon.replace", req, res) == ESP_ERR_NO_MEM);
        oom_alloc = false;
        cJSON_Delete(req);
        cJSON_Delete(res);
    }
    // Restore next.slot[1] via save_plan for remaining lifecycle tests
    commit_error = 0;
    assert(!save_plan(LAB_KEY, LAB_MAGIC, bank, sizeof *bank, 0, &next, sizeof next, &state, &crc));
    assert(start(0));
    bool *conflicts[] = {&low, &active, &gate, &ota, &io};
    for (unsigned i = 0; i < sizeof conflicts / sizeof *conflicts; i++) {
        *conflicts[i] = true;
        assert(start(1) && !leased && !started);
        *conflicts[i] = false;
    }
    strcpy(config.region.country, "00");
    assert(start(1));
    strcpy(config.region.country, "US");
    config.system.mode = BEACON_AUTO;
    config.beacon_test.auto_start = 1;
    auto_init = false;
    gate = true;
    beacon_tick();
    assert(!calls && auto_state == AUTO_WAITING);
    // Rejected manual beacon.start must NOT clear waiting auto_state!
    {
        cJSON *req = cJSON_CreateObject(), *res = cJSON_CreateObject();
        cJSON_AddNumberToObject(req, "rev", revision);
        cJSON_AddNumberToObject(req, "index", 1);
        assert(beacon_rpc("beacon.start", req, res) == ESP_ERR_INVALID_STATE);
        assert(auto_state == AUTO_WAITING);
        cJSON_Delete(req);
        cJSON_Delete(res);
    }
    probe_gate_confirm();
    beacon_tick();
    assert(calls == 1 && leased && phase == MON_LAB_START && run.rev == revision && channel == 6 &&
           auto_state == AUTO_STARTED);
    assert(start(1) && run.instance == 1);
    now += 1000;
    beacon_tick();
    assert(calls == 1);
    now += 1999000;
    beacon_tick();
    assert(!leased && !started && phase == MON_LAB_DONE && current == RF_MONITOR);
    online = connected = advertising = true;
    assert(!start(1));
    fail_tx = ESP_FAIL;
    beacon_tick();
    assert(online);
    online = connected = advertising = false;
    assert(!leased && run.error == ESP_FAIL && phase == MON_LAB_ERROR);
    fail_tx = 0;
    assert(!start(1));
    fail_stop = 1;
    assert(finish("cancelled", 0) && leased && run.release_error == ESP_FAIL);
    fail_stop = 0;
    assert(!finish("cancelled", 0) && !leased && phase == MON_LAB_STOP && run.release_error == ESP_FAIL);
    assert(!finish("cancelled", 0));
    // Verify release retry preserves original TX failure error!
    assert(!start(1));
    fail_tx = ESP_FAIL;
    fail_stop = 1;
    beacon_tick();
    assert(leased && run.initial_error == ESP_FAIL && run.release_error == ESP_FAIL && !strcmp(run.reason, "release_failed"));
    fail_tx = 0;
    fail_stop = 0;
    assert(finish("cancelled", 0) == ESP_FAIL && !leased && run.error == ESP_FAIL && run.release_error == ESP_FAIL);
    // Verify bounded auto-start retry on transient failure (io busy)
    auto_init = false;
    auto_state = AUTO_NONE;
    io = true;
    for (int k = 0; k < LAB_AUTO_MAX_RETRIES; k++) {
        beacon_tick();
        assert(auto_state == AUTO_RETRY_WAIT);
        now += (LAB_AUTO_RETRY_MS + 10) * 1000LL;
    }
    beacon_tick();
    assert(auto_state == AUTO_PERMANENT_FAIL);
    io = false;
    bank->slot[1].channel=36;
    assert(start(1)==ESP_ERR_NOT_SUPPORTED && !leased && !started);
    driver_mask=1u<<channel_bit(40);
    assert(start(1)==ESP_ERR_NOT_SUPPORTED && !leased && !started);
    driver_mask=1u<<channel_bit(36);
    wrong_band=true;
    assert(start(1)==ESP_ERR_INVALID_STATE && !leased && !started);
    wrong_band=false;
    assert(!start(1) && channel==36);
    beacon_tick();
    assert(run.accepted==1 && !finish("cancelled",0));
    // Verify beacon.status probes unloaded corrupted store immediately & tx5Supported reflects region
    state = PLAN_UNLOADED;
    store_state = LAB_STORE_UNLOADED;
    store_error = ESP_OK;
    store[50] ^= 1;
    {
        cJSON *req = cJSON_CreateObject(), *res = cJSON_CreateObject();
        strcpy(config.region.country, "00");
        assert(beacon_rpc("beacon.status", req, res) == ESP_OK);
        assert(!strcmp(cJSON_GetStringValue(ITEM(res, "storeState")), "crc_error"));
        assert((int)cJSON_GetNumberValue(ITEM(res, "storeError")) == ESP_ERR_INVALID_CRC);
        assert((int)cJSON_GetNumberValue(ITEM(res, "tx5Supported")) == 0);
        assert((int)cJSON_GetNumberValue(ITEM(res, "offlinePreviewSupported")) == 1);
        assert((int)cJSON_GetNumberValue(ITEM(res, "offlineVerified")) == 0);
        cJSON_Delete(res);
        res = cJSON_CreateObject();
        strcpy(config.region.country, "US");
        assert(beacon_rpc("beacon.status", req, res) == ESP_OK);
        assert((int)cJSON_GetNumberValue(ITEM(res, "tx5Supported")) == 1);
        cJSON_Delete(req);
        cJSON_Delete(res);
    }
    store[50] ^= 1;
    state = PLAN_UNLOADED;
    assert(load() == ESP_OK && store_state == LAB_STORE_OK);
    // Verify permanent config error (region "00") is NOT retried even when io_busy() is true
    {
        strcpy(config.region.country, "00");
        auto_init = false;
        auto_state = AUTO_NONE;
        io = true;
        beacon_tick();
        assert(auto_state == AUTO_PERMANENT_FAIL && auto_attempts == 0);
        io = false;
        strcpy(config.region.country, "US");
    }
    // Verify same-channel multi-profile rotation via beacon.start(all=true) & cross-channel rejection
    {
        bank_t multi = {.initialized = 1};
        multi.slot[0] = (lab_profile_t){"p0", "LAB-US", "USI", "", 1, 0, 0, 6, 2};
        multi.slot[1] = (lab_profile_t){"p1", "LAB-GB", "GBI", "", 1, 0, 1, 6, 3};
        multi.slot[2] = (lab_profile_t){"p2", "LAB-DE", "DEI", "", 1, 1, 0, 6, 1};
        multi.slot[3] = (lab_profile_t){"p3", "LAB-5G", "JP ", "", 1, 0, 0, 36, 2};
        assert(!save_plan(LAB_KEY, LAB_MAGIC, bank, sizeof *bank, 0, &multi, sizeof multi, &state, &crc));
        // Mixed channels without explicit channel filter must be rejected
        cJSON *req = cJSON_CreateObject(), *res = cJSON_CreateObject();
        cJSON_AddNumberToObject(req, "rev", revision);
        cJSON_AddBoolToObject(req, "all", true);
        assert(beacon_rpc("beacon.start", req, res) == ESP_ERR_INVALID_ARG && !leased);
        cJSON_Delete(res);
        // Explicit channel=6 starts 3-profile same-channel rotation
        cJSON_AddNumberToObject(req, "channel", 6);
        res = cJSON_CreateObject();
        tx_logged = 0;
        calls = 0;
        assert(beacon_rpc("beacon.start", req, res) == ESP_OK && leased);
        assert((int)cJSON_GetNumberValue(ITEM(res, "count")) == 3 && run.count == 3 && run.seconds == 3);
        cJSON_Delete(req);
        cJSON_Delete(res);
        // Tick 3 times spaced by step = 102400 / 3 = 34133 us
        for (int k = 0; k < 3; k++) {
            beacon_tick();
            now += 35000;
        }
        assert(calls == 3 && tx_logged == 3);
        // Verify 3 distinct locally-administered unicast BSSIDs
        for (int k = 0; k < 3; k++) {
            assert((tx_log[k][10] & 0x03) == 0x02);
            assert(memcmp(tx_log[k] + 10, tx_log[k] + 16, 6) == 0);
        }
        assert(memcmp(tx_log[0] + 10, tx_log[1] + 10, 6) != 0);
        assert(memcmp(tx_log[1] + 10, tx_log[2] + 10, 6) != 0);
        assert(memcmp(tx_log[0] + 10, tx_log[2] + 10, 6) != 0);
        // Verify timeout after max(seconds)=3s
        now += 3100000;
        beacon_tick();
        assert(!leased && phase == MON_LAB_DONE);
        // Verify BEACON_AUTO picks all enabled profiles on the first enabled slot's channel (3 on ch6)
        auto_init = false;
        auto_state = AUTO_NONE;
        beacon_tick();
        assert(auto_state == AUTO_STARTED && leased && run.count == 3 && channel == 6);
        assert(!finish("cancelled", 0));
    }
    for(unsigned ch=0;ch<=255;ch++){
        bool ok=(ch>=1 && ch<=11) || ch==36 || ch==40 || ch==44 || ch==48;
        assert(lab_channel(ch)==ok);
    }
    puts("PASS missing mask, wrong band, 5 GHz channel check, multi-profile rotation, status probe, permanent auto fail, ambiguous commit, corruption, gate, auto, conflicts, timeout, TX failure, release retry");
    uint8_t frame[LAB_FRAME], mac[6] = {2, 0, 0, 0, 0, 1};
    for (unsigned i = 0; i < 8; i++) {
        lab_profile_t q = next.slot[1];
        q.hidden = i & 1;
        q.rsn = (i >> 1) & 1;
        if(i>=4) q.channel=36+4*(i-4);
        size_t n = lab_frame(&q, mac, 123456, frame);
        for (size_t j = 0; j < n; j++)
            printf("%02x", frame[j]);
        puts("");
    }
    free(run_slots);
    free(bank);
}
