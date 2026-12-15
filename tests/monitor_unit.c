#include "probe.h"
#include "monitor_internal.h"
#include "parse.h"
#include "filters.h"
#include "radio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>
#define CHECK(x)                                                                                         \
    do {                                                                                                 \
        if (!(x)) {                                                                                      \
            ESP_LOGE("test", "TEST FAIL unit %d %s", __LINE__, #x);                                      \
            for (;;)                                                                                     \
                vTaskSuspend(NULL);                                                                      \
        }                                                                                                \
    } while (0)
static bool fail_start, fail_stop;
static int64_t clock_us;
static int64_t now(void) { return clock_us; }
static esp_err_t start(rf_id_t id, uint8_t ch, const probe_config_t *c)
{
    return fail_start ? ESP_FAIL : ESP_OK;
}
static esp_err_t stop(rf_id_t id) { return fail_stop ? ESP_ERR_TIMEOUT : ESP_OK; }
static void report(const monitor_status_t *s) { CHECK(s->phase != MON_ACTIVE || s->owner); }
static void arbiter(void)
{
    const radio_ops_t ops = {start, stop, now, report};
    radio_t r = {.ops = &ops, .status.phase = MON_READY};
    bool ready[] = {0, 1, 1, 1, 1};
    unsigned weights[] = {0, 1, 1, 1, 1};
    for (unsigned i = 0; i < 10000; i++) {
        rf_id_t id = radio_pick(&r, ready, weights);
        CHECK(id == i % 4 + 1);
        CHECK(!radio_request(&r, id, 1, NULL, 20000));
        CHECK(radio_request(&r, RF_WIFI, 6, NULL, 1) == ESP_ERR_INVALID_STATE);
        clock_us += 15000;
        CHECK(!radio_release(&r, 0) && !r.status.owner);
    }
    CHECK(r.status.radio[RF_BLE].actual_us == 37500000 && r.status.radio[RF_BLE].planned_us == 50000000);
    weights[1] = 2;
    CHECK(radio_pick(&r, ready, weights) == 1 && radio_pick(&r, ready, weights) == 1 &&
          radio_pick(&r, ready, weights) == 2);
    fail_start = fail_stop = true;
    CHECK(radio_request(&r, RF_BLE, 0, NULL, 10) && r.status.owner == RF_BLE &&
          r.status.phase == MON_FAULT);
    CHECK(radio_request(&r, RF_WIFI, 1, NULL, 10) == ESP_ERR_INVALID_STATE);
    fail_stop = false;
    CHECK(!radio_release(&r, 0) && !r.status.owner && r.status.radio[RF_BLE].timeouts == 1);
    CHECK(radio_request(&r, RF_154, 11, NULL, 10) && !r.status.owner);
    fail_start = false;
    CHECK(!radio_request(&r, RF_ED, 11, NULL, 10) && !radio_release(&r, 0));
}
static void parsers(void)
{
    uint8_t beacon[60] = {0x80, [32] = 100, [36] = 0, 0, 0, 1,   'x', 7, 3, 'J',
                          'P',  ' ',        1,        1, 2, 221, 3,   1, 2, 3};
    wifi_obs_t w = {0};
    CHECK(parse_wifi(&w, beacon, 54) && w.hidden && !w.ssid_len && w.beacon_interval == 100 &&
          w.vendor_len == 3);
    for (unsigned i = 0; i < 36; i++)
        CHECK(!parse_wifi(&w, beacon, i));
    CHECK(!parse_wifi(&w, beacon, 53));
    beacon[37] = 33;
    CHECK(!parse_wifi(&w, beacon, 54));
    uint8_t ad[] = {2, 1, 6, 3, 3, 0x0d, 0x18, 3, 9, 'a', 'b', 4, 255, 0x4c, 0, 1};
    ble_obs_t b = {0};
    CHECK(parse_ble(&b, ad, sizeof(ad)) && b.company == 76 && b.uuid_count == 1 && b.complete_name &&
          b.flags == 6);
    CHECK(!parse_ble(&b, ad, sizeof(ad) - 1));
    b.status = 1;
    CHECK(parse_ble(&b, ad, 2) && b.truncated);
    b.status = 2;
    CHECK(parse_ble(&b, ad, 0) && b.truncated);
    uint8_t mac[32] = {0x61, 0x98, 3, 0x34, 0x12, 0xaa, 0xbb, 5, 6};
    mac_obs_t m = {0};
    CHECK(parse_mac(&m, mac, 9) && m.src_pan == 0x1234 && m.dst_pan == 0x1234 && m.src[0] == 5 && m.ack);
    CHECK(!parse_mac(&m, mac, 8));
    mac[0] |= 8;
    mac[9] = 0x19;
    CHECK(!parse_mac(&m, mac, 10));
    mac[0] = 0x41;
    mac[1] = 0xed;
    m = (mac_obs_t){0};
    CHECK(parse_mac(&m, mac, 18) && !m.has_dst_pan && !m.has_seq && m.src_mode == 3);
    mac[1] = 0x54;
    CHECK(!parse_mac(&m, mac, 20));
}
void monitor_unit_tests(void)
{
    arbiter();
    parsers();
    static const char *bad[] = {
        "wifi_monitor.channels=1,1",  "wifi_monitor.channels=52",         "wifi_monitor.channels=12",
        "wifi_monitor.channels=6,",   "wifi_monitor.channels=300",        "wifi_monitor.rssi_floor=128",
        "ble_monitor.window_ms=110",  "ble_monitor.interval_ms=2",        "ble_monitor.uuids=ZZZZ",
        "ble_monitor.addresses=11",   "ieee802154.channels=10",           "ieee802154.ed_us=17",
        "ieee802154.pans=123",        "wifi_monitor.bssids=00112233445G", "wifi_monitor.ssids=a,,b",
        "wifi_monitor.channels=36,36"};
    char text[256];
    probe_config_t c;
    for (unsigned i = 0; i < sizeof(bad) / sizeof(*bad); i++) {
        snprintf(text, sizeof(text), "version=3\nwifi_monitor.band24=1\nwifi_monitor.band5=1\n%s",
                 bad[i]);
        CHECK(probe_decode(text, &c) != ESP_OK);
    }
    CHECK(probe_decode("version=3\nwifi_monitor.channels=36\nwifi_monitor.band24=1", &c));
    CHECK(!probe_decode("version=2\nsystem.name=PR1\nbeacon_test.rf_gate=0", &c) && c.version == 3 &&
          !c.beacon_test.rf_gate && !strcmp(c.system.name, "PR1"));
    CHECK(probe_decode("version=2\nble_monitor.active_scan=1", &c) == ESP_ERR_INVALID_VERSION);
    static char encoded[PROBE_TEXT_MAX];
    c = probe_defaults();
    strcpy(c.ble_monitor.uuids, "180D,01234567");
    strcpy(c.wifi_monitor.ssids, "lab-one,lab-two");
    strcpy(c.wifi_monitor.bssids, "0123456789AB");
    c.scheduler.policy = 1;
    c.privacy.address = 1;
    CHECK(!probe_encode(&c, encoded, sizeof(encoded)));
    CHECK(!probe_decode(encoded, &c) && c.privacy.address == 1 &&
          !strcmp(c.wifi_monitor.ssids, "lab-one,lab-two"));
    static monitor_event_t event;
    event.meta.type = OBS_BLE;
    event.ble.uuid_count = 1;
    event.ble.uuid_size[0] = 2;
    event.ble.uuid[0][0] = 13;
    event.ble.uuid[0][1] = 24;
    CHECK(passes(&c, &event));
    event.ble.uuid[0][0] = 14;
    CHECK(!passes(&c, &event));
    size_t bound = 1;
    for (size_t i = 0; i < probe_schema_count(); i++) {
        probe_field_t f;
        CHECK(!probe_schema_field(i, &f));
        unsigned width = f.max;
        if (f.type != FIELD_STRING) {
            width = 1;
            while (f.max >= 10) {
                width++;
                f.max /= 10;
            }
        }
        bound += strlen(f.name) + width + 2;
    }
    CHECK(bound <= PROBE_TEXT_MAX);
    ESP_LOGI("pr2", "schema maximum %zu bytes", bound);
    ESP_LOGI("pr2", "PASS parsing, configuration and 10000 arbiter transitions");
}

// Only in the MANUAL test boot. A reset separates these synthetic counters
// from every measurement made during the subsequent MONITOR_AUTO boot.
void pipeline_unit_tests(void)
{
    static packet_t adv = {
        .n = 3, .length = 3, .bytes = {2, 1, 6}, .addr_type = 1, .tx = 127, .sid = 255};
    static monitor_event_t copy;
    static monitor_status_t status;
    uint32_t id;
    CHECK(!monitor_subscribe(&id));
    int64_t stamp = esp_timer_get_time();
    vTaskSuspendAll();
    for (unsigned i = 0; i < 30; i++) {
        adv.us = stamp + i;
        adv.rssi = -30 - i;
        enqueue(RF_BLE, &adv);
    }
    xTaskResumeAll();
    vTaskDelay(pdMS_TO_TICKS(60));
    CHECK(!monitor_status(&status));
    monitor_counts_t counts = status.counts[RF_BLE];
    CHECK(counts.received == 30 && counts.dropped == 6 && counts.parsed == 24 && counts.duplicates == 23);
    CHECK(!monitor_read(id, &copy) && copy.meta.type == OBS_BLE && copy.meta.timestamp_us == stamp);
    CHECK(monitor_read(id, &copy) == ESP_ERR_TIMEOUT);
    ble_obs_t record;
    CHECK(!monitor_ble_record(0, &record));
    CHECK(record.appearances == 24 && record.last_us == stamp + 23 && record.min == -53 &&
          record.max == -30);
    adv.bytes[2] = 5;
    adv.us = esp_timer_get_time();
    enqueue(RF_BLE, &adv);
    vTaskDelay(pdMS_TO_TICKS(50));
    CHECK(!monitor_read(id, &copy) && copy.ble.changed && copy.ble.appearances == 25);
    CHECK(!monitor_unsubscribe(id));
    ESP_LOGI("pr2", "PASS synthetic queue overflow and duplicate aggregation (no RF)");
}
