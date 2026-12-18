// Driver and clock doubles for the firmware lab lifecycle. No RF hardware is used.
#include "beacon_frame.h"
#include "cJSON.h"
#include "radio.h"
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
#define NOW (now / 1000)
#define EXT(n) calloc(1, n)
typedef bool atomic_bool;
typedef int nvs_handle_t, nvs_type_t, wifi_second_chan_t;
typedef struct {
    char cc[3];
    int schan, nchan;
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
    WIFI_IF_STA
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
static int esp_wifi_get_country(wifi_country_t *rc) {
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
static int esp_wifi_80211_tx(int ifx, const void *data, int len, bool seq) {
    assert(started && current == RF_BEACON && seq && len >= 36 && len <= LAB_FRAME);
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
#include "lab.inc"

int main(void) {
    probe_defaults_into(&config);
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
    assert(start(0));
    bool *conflicts[] = {&low, &active, &online, &connected, &advertising, &gate, &ota, &io};
    for (int i = 0; i < 8; i++) {
        *conflicts[i] = true;
        assert(start(1) && !leased && !started);
        *conflicts[i] = false;
    }
    strcpy(config.region.country, "00");
    assert(start(1));
    strcpy(config.region.country, "US");
    config.system.mode = BEACON_AUTO;
    config.beacon_test.auto_start = 1;
    gate = true;
    beacon_tick();
    assert(!calls && auto_pending);
    probe_gate_confirm();
    beacon_tick();
    assert(calls == 1 && leased && phase == MON_LAB_START && run.rev == 2 && channel == 6);
    assert(start(1) && run.instance == 1);
    now += 1000;
    beacon_tick();
    assert(calls == 1);
    now += 1999000;
    beacon_tick();
    assert(!leased && !started && phase == MON_LAB_DONE && current == RF_MONITOR);
    assert(!start(1));
    fail_tx = ESP_FAIL;
    beacon_tick();
    assert(!leased && run.error == ESP_FAIL && phase == MON_LAB_ERROR);
    fail_tx = 0;
    assert(!start(1));
    fail_stop = 1;
    assert(finish("cancelled", 0) && leased);
    fail_stop = 0;
    assert(!finish("cancelled", 0) && !leased && phase == MON_LAB_STOP);
    assert(!finish("cancelled", 0));
    puts("PASS ambiguous commit, corruption, gate, auto, conflicts, timeout, TX failure, release "
         "retry");
    uint8_t frame[LAB_FRAME], mac[6] = {2, 0, 0, 0, 0, 1};
    for (unsigned i = 0; i < 4; i++) {
        lab_profile_t q = next.slot[1];
        q.hidden = i & 1;
        q.rsn = i >> 1;
        size_t n = lab_frame(&q, mac, 123456, frame);
        for (size_t j = 0; j < n; j++)
            printf("%02x", frame[j]);
        puts("");
    }
    free(bank);
}
