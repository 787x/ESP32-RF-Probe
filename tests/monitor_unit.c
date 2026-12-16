#include "probe.h"
#include "monitor_internal.h"
#include "parse.h"
#include "filters.h"
#include "radio.h"
#include "survey.h"
#include "esp_heap_caps.h"
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>
#define CHECK(x)                                                                                        \
    do {                                                                                                \
        if (!(x)) {                                                                                     \
            ESP_LOGE("test", "TEST FAIL unit %d %s", __LINE__, #x);                                     \
            for (;;)                                                                                    \
                vTaskSuspend(NULL);                                                                     \
        }                                                                                               \
    } while (0)
static bool fail_start, fail_stop;
static int64_t clock_us;
static int64_t now(void)
{
    return clock_us;
}
static esp_err_t start(rf_id_t id, uint8_t ch, const probe_config_t *c)
{
    return fail_start ? ESP_FAIL : ESP_OK;
}
static esp_err_t stop(rf_id_t id)
{
    return fail_stop ? ESP_ERR_TIMEOUT : ESP_OK;
}
static void report(const monitor_status_t *s)
{
    CHECK(s->phase != MON_ACTIVE || s->owner);
}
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
static void analytics(void)
{
    survey_t *v = heap_caps_calloc(1, sizeof(*v), MALLOC_CAP_SPIRAM);
    monitor_stats_t *w = heap_caps_calloc(1, sizeof(*w), MALLOC_CAP_SPIRAM);
    monitor_event_t *e = heap_caps_calloc(1, sizeof(*e), MALLOC_CAP_SPIRAM);
    CHECK(v && w && e);
    probe_config_t *c=heap_caps_malloc(sizeof(*c),MALLOC_CAP_SPIRAM);
    CHECK(c);
    *c=probe_defaults();
    CHECK(c->scheduler.stats_s == 30);
    for (unsigned i = 0; i <= LOW_DATA; i++)
        CHECK(!probe_preset(i, c) && c->system.mode == NETWORK_STANDBY);
    CHECK(!probe_decode("version=3\nscheduler.stats_s=17", c) && c->scheduler.stats_s == 17 &&
          c->version == PROBE_SCHEMA);
    CHECK(!probe_decode("version=4\nscheduler.stats_s=23",c) && c->scheduler.stats_s==23);
    CHECK(probe_decode("version=5\nregion.country=US\nwifi_monitor.band24=1\nwifi_monitor.channels=1,14",c));
    CHECK(!probe_decode("version=5\nregion.country=US\nwifi_monitor.band24=1\nwifi_monitor.channels=1,14\nwifi_monitor.exclude=14",c));
    CHECK(!probe_decode("version=2", c) && c->scheduler.stats_s == 10);
    CHECK(probe_decode("version=4\nregion.country=US\nwifi_monitor.band24=1\nwifi_monitor.channels=14",
                       c) == ESP_ERR_NOT_SUPPORTED);
    CHECK(channel_bit(52) == 5 && channel_bit(100) == 9 && channel_bit(144) == 20);
    CHECK(region_candidate("US", 144) && !region_candidate("00", 100) && region_candidate("00", 64));
    CHECK(!probe_preset(BALANCED, c));
    strcpy(c->wifi_monitor.dwell, "6:450,36:320");
    c->wifi_monitor.dwell24_ms = 150;
    CHECK(!probe_validate(c) && wifi_dwell(c, 6) == 450 && wifi_dwell(c, 1) == 150 &&
          wifi_dwell(c, 40) == 100);
    strcpy(c->wifi_monitor.dwell, "6:30,6:40");
    CHECK(probe_validate(c));
    v->owner = RF_WIFI;
    v->channel = 6;
    v->since = 750000;
    w->to_us = 1000000;
    monitor_channel_stats_t *a = &v->channels[RF_WIFI][6];
    a->planned_us = 900000;
    survey_close(a, RF_WIFI, 6, w, c, false);
    CHECK(a->state == SAMPLE_NONE && isnan(a->frames_s));
    survey_charge(v, w, 1000000);
    survey_close(a, RF_WIFI, 6, w, c, false);
    CHECK(a->listen_us == 250000 && a->coverage == 0.25f && a->state == SAMPLE_QUIET);
    e->meta.type = OBS_WIFI;
    e->channel = 6;
    e->rssi = -64;
    e->length = 100;
    e->wifi.has_load = true;
    e->wifi.utilization = 200;
    e->wifi.phy = 1;
    e->wifi.rate = 11;
    e->wifi.retry = true;
    CHECK(airtime_us(&e->wifi, 100, 36) == 160);
    survey_observe(v, a, e, true, c, 1);
    e->wifi.phy = 4;
    e->wifi.has_load = false;
    e->wifi.retry = false;
    survey_observe(v, a, e, true, c, 1);
    survey_close(a, RF_WIFI, 6, w, c, false);
    CHECK(a->frames_s == 8 && a->bytes_s == 800 && a->estimated == 1 && a->unknown == 1 &&
          a->airtime_us == 166 && a->estimated_bytes==100 && a->unknown_bytes==100);
    CHECK(a->bss_load.samples == 1 && a->bss_load.max == 200 && a->histogram[8] == 2 && a->retries == 1);
    CHECK(a->state == SAMPLE_ACTIVITY && a->estimate_coverage == 0.5f);
    a->dropped++;
    survey_close(a, RF_WIFI, 6, w, c, false);
    CHECK(a->state == SAMPLE_INCOMPLETE);
    memset(a, 0, sizeof(*a));
    w->from_us = 1000000;
    w->to_us = 2000000;
    survey_charge(v, w, 1250000);
    CHECK(a->listen_us == 250000);
    memset(a,0,sizeof(*a));
    v->since=29000000;
    v->confirmed=29980000;
    w->from_us=29000000;
    w->to_us=30000000;
    survey_settle(v,w,w->to_us);
    survey_close(a,RF_WIFI,6,w,c,false);
    CHECK(a->listen_us==980000 && a->uncertain_us==20000 && a->incomplete && isnan(a->bytes_s));
    memset(a,0,sizeof(*a));
    v->until=v->confirmed;
    v->uncertain_end=30020000;
    w->from_us=w->to_us;
    w->to_us=31000000;
    survey_settle(v,w,w->to_us);
    survey_settle(v,w,w->to_us);
    survey_close(a,RF_WIFI,6,w,c,false);
    CHECK(!a->listen_us && a->uncertain_us==20000 && a->incomplete && isnan(a->frames_s));
    wifi_obs_t prior={.hidden=true,.has_ssid=true,.primary=6,.rsn=true,.ht=true};
    wifi_obs_t next=prior;
    next.noise=-92; next.retry=true; next.rate=11; next.has_load=true; next.utilization=34;
    CHECK(!ap_merge(&next,&prior));
    next.hidden=false; next.ssid_len=1; next.ssid[0]='a';
    CHECK(ap_merge(&next,&prior));
    prior=next;
    next=(wifi_obs_t){.truncated=true};
    CHECK(!ap_merge(&next,&prior) && next.ht && next.rsn && next.ssid_len==1);
    next.pmf=true;
    CHECK(ap_merge(&next,&prior));
    next=prior; next.primary=11;
    CHECK(ap_merge(&next,&prior));
    next=prior; next.width_mhz=40;
    CHECK(ap_merge(&next,&prior));
    uint8_t raw[128] = {0x80, 8,   [36] = 11, 5,   2,  0,   200, 1,   0, 48, 24, 1, 0,  0,
                        15,   172, 4,         1,   0,  0,   15,  172, 4, 2,  0,  0, 15, 172,
                        8,    0,   15,        172, 18, 192, 0,   3,   1, 6,  0,  30};
    wifi_obs_t f = {.truncated = true};
    CHECK(parse_wifi(&f, raw, 74) && f.retry && f.sae && f.owe && f.pmf && f.pmf_required &&
          f.primary == 6 && f.utilization == 200 && f.akm_count == 2);
    uint32_t seed = 19;
    for (unsigned n = 0; n < 1024; n++) {
        for (unsigned j = 0; j < sizeof(raw); j++) {
            seed = seed * 1664525 + 1013904223;
            raw[j] = seed >> 24;
        }
        memset(e, 0, sizeof(*e));
        parse_wifi(&e->wifi, raw, n % 128);
        memset(e, 0, sizeof(*e));
        parse_ble(&e->ble, raw, n % 128);
        memset(e, 0, sizeof(*e));
        parse_mac(&e->mac, raw, n % 128);
    }
    free(c);
    free(v);
    free(w);
    free(e);
    ESP_LOGI("pr2", "PASS survey intervals, rates, IE suites, presets and 1024 parser inputs");
}
void monitor_unit_tests(void)
{
    analytics();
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
    probe_config_t *c=heap_caps_malloc(sizeof(*c),MALLOC_CAP_SPIRAM);
    CHECK(c);
    for (unsigned i = 0; i < sizeof(bad) / sizeof(*bad); i++) {
        snprintf(text, sizeof(text), "version=3\nwifi_monitor.band24=1\nwifi_monitor.band5=1\n%s",
                 bad[i]);
        CHECK(probe_decode(text, c) != ESP_OK);
    }
    CHECK(probe_decode("version=3\nwifi_monitor.channels=36\nwifi_monitor.band24=1", c));
    CHECK(!probe_decode("version=2\nsystem.name=PR1\nbeacon_test.rf_gate=0", c) &&
          c->version == PROBE_SCHEMA && !c->beacon_test.rf_gate && !strcmp(c->system.name, "PR1"));
    CHECK(probe_decode("version=2\nble_monitor.active_scan=1", c) == ESP_ERR_INVALID_VERSION);
    char *encoded=heap_caps_malloc(PROBE_TEXT_MAX,MALLOC_CAP_SPIRAM);
    CHECK(encoded);
    *c = probe_defaults();
    strcpy(c->ble_monitor.uuids, "180D,01234567");
    strcpy(c->wifi_monitor.ssids, "lab-one,lab-two");
    strcpy(c->wifi_monitor.bssids, "0123456789AB");
    c->scheduler.policy = 1;
    c->privacy.address = 1;
    CHECK(!probe_encode(c, encoded, PROBE_TEXT_MAX));
    CHECK(!probe_decode(encoded, c) && c->privacy.address == 1 &&
          !strcmp(c->wifi_monitor.ssids, "lab-one,lab-two"));
    static monitor_event_t event;
    event.meta.type = OBS_BLE;
    event.ble.uuid_count = 1;
    event.ble.uuid_size[0] = 2;
    event.ble.uuid[0][0] = 13;
    event.ble.uuid[0][1] = 24;
    CHECK(passes(c, &event));
    event.ble.uuid[0][0] = 14;
    CHECK(!passes(c, &event));
    free(c);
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
    free(encoded);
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
    monitor_subscription_t tiny,high;
    CHECK(!monitor_subscribe(&id));
    CHECK(!monitor_subscribe_ex(&(monitor_options_t){.capacity=1,.overflow=DROP_NEW},&tiny));
    CHECK(!monitor_subscribe_ex(&(monitor_options_t){.capacity=8,.bands=2,.types=1u<<OBS_CHANNEL},&high));
    for(unsigned w=1;w<=2;w++) {
        readers_batch(w,(uint8_t[]){11,4,1,16,16});
        for(unsigned i=0;i<49;i++) {
            copy.meta.type=i==48?OBS_STATS:OBS_CHANNEL;
            copy.generated=49;
            copy.window_id=w;
            copy.channel=i<11?i+1:i<15?36+4*(i-11):i==15?0:11+(i%16);
            copy.channel_stats.protocol=i<15?RF_WIFI:i==15?RF_BLE:i<32?RF_154:RF_ED;
            readers_send(&copy);
        }
        for(unsigned i=1;i<=49;i++)
            CHECK(!monitor_read(id,&copy) && copy.batch_count==49 && copy.batch_index==i &&
                  copy.delivery_window==w);
    }
    monitor_queue_t missed;
    CHECK(!monitor_queue(tiny,&missed) && missed.windows_expected==2 && missed.lost_window==2 &&
          missed.undersized==2 && missed.by_type[OBS_STATS]==2 && missed.dropped==97);
    // The band filter affects only Wi-Fi. Both batches exceed this subscriber's budget.
    CHECK(!monitor_queue(high,&missed) && missed.last_expected==37 && missed.undersized==2);
    CHECK(!monitor_unsubscribe(tiny) && !monitor_unsubscribe(high));
    CHECK(!monitor_unsubscribe(id) && !monitor_subscribe(&id));
    status.phase = MON_STARTING;
    pipeline_state(&status);
    adv.capture = atomic_load(&ingress.capture);
    CHECK(adv.capture && !monitor_read(id, &copy) && copy.meta.type == OBS_STATE);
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
    CHECK(counts.received == 30 && counts.dropped == 6 && counts.parsed == 24 &&
          counts.duplicates == 23);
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
    uint32_t newest, oldest;
    monitor_options_t opts = {.capacity = 1, .types = 1u << OBS_BLE, .overflow = DROP_NEW, .budget = 1};
    CHECK(monitor_subscribe_ex(&opts, &oldest) == ESP_ERR_NO_MEM);
    opts.budget = 2048;
    CHECK(!monitor_subscribe_ex(&opts, &oldest));
    opts.overflow = DROP_OLD;
    opts.metadata_only = true;
    CHECK(!monitor_subscribe_ex(&opts, &newest));
    adv.extended = true;
    adv.sid = 2;
    adv.status = 1;
    adv.n = adv.length = 2;
    adv.epoch = 8;
    adv.bytes[0] = 3;
    adv.bytes[1] = 9;
    adv.us = esp_timer_get_time();
    enqueue(RF_BLE, &adv);
    adv.status = 0;
    adv.bytes[0] = 'a';
    adv.bytes[1] = 'b';
    adv.us++;
    enqueue(RF_BLE, &adv);
    int64_t first = adv.us;
    adv.bytes[0] = 1;
    adv.bytes[1] = 9;
    adv.us++;
    enqueue(RF_BLE, &adv);
    vTaskDelay(pdMS_TO_TICKS(60));
    CHECK(!monitor_read(oldest, &copy) && copy.meta.timestamp_us == first && copy.ble.name_len == 2 &&
          !memcmp(copy.ble.name, "ab", 2));
    CHECK(!monitor_read(newest, &copy) && copy.meta.timestamp_us == first + 1 && !copy.ble.name_len && !copy.payload_bytes && !copy.detail);
    monitor_queue_t q;
    CHECK(!monitor_queue(oldest, &q) && q.by_type[OBS_BLE] == 1);
    CHECK(!monitor_unsubscribe(newest) && !monitor_unsubscribe(oldest));
    probe_config_t privacy = probe_defaults();
    privacy.privacy.address = 2;
    privacy.privacy.name = 0;
    pipeline_begin(&privacy, 0, false, false, true);
    CHECK(!monitor_queue(id, &q) && !q.queued && q.privacy_purged >= 2);
    CHECK(monitor_ble_record(0, &record) == ESP_ERR_NOT_FOUND);
    CHECK(!monitor_unsubscribe(id));
    // Feed a newer Wi-Fi frame before an older short-queue observation.
    // The parser must close at the timestamp boundary, independent of task latency.
    privacy.wifi_monitor.enabled = privacy.wifi_monitor.band24 = privacy.wifi_monitor.management = 1;
    privacy.wifi_monitor.rssi_floor = 60;
    privacy.scheduler.stats_s = 1;
    pipeline_begin(&privacy, MON_WIFI, false, true, true);
    opts = (monitor_options_t){.capacity = 10, .types = (1u << OBS_STATS) | (1u << OBS_CHANNEL)};
    CHECK(!monitor_subscribe_ex(&opts, &id));
    stamp = esp_timer_get_time();
    status.phase = MON_STARTING;
    pipeline_state(&status);
    status.phase = MON_ACTIVE;
    status.owner = RF_WIFI;
    status.channel = 6;
    status.active_since = stamp;
    pipeline_state(&status);
    memset(&adv, 0, sizeof(adv));
    adv.capture = atomic_load(&ingress.capture);
    pipeline_confirm(stamp + 1100000);
    adv.wifi = true;
    adv.channel = 6;
    adv.rssi = -80;
    adv.n = 36;
    adv.length = 40;
    adv.bytes[0] = 0x80;
    short_packet_t ed = {.capture=adv.capture,.ed = true, .channel = 11, .us = stamp + 600000, .rssi = -44};
    loss_t loss = {.capture=adv.capture,.id = RF_WIFI, .ch = 6, .us = stamp + 700000};
    vTaskSuspendAll();
    adv.us = stamp + 100000;
    enqueue(RF_WIFI, &adv);
    adv.us = stamp + 1100000;
    enqueue(RF_WIFI, &adv);
    CHECK(xQueueSend(ingress.short_frames, &ed, 0) && xQueueSend(ingress.loss, &loss, 0));
    xTaskResumeAll();
    vTaskDelay(pdMS_TO_TICKS(1250));
    status.phase = MON_STOPPING;
    status.active_until = stamp + 1200000;
    pipeline_state(&status);
    status.phase = MON_READY;
    status.owner = RF_NONE;
    pipeline_state(&status);
    pipeline_finish(MON_IDLE);
    unsigned windows = 0, wifi = 0;
    uint64_t measured = 0;
    while (!monitor_read(id, &copy)) {
        CHECK(copy.window_id && copy.batch_index && copy.batch_count==copy.generated && copy.payload_bytes);
        if (copy.meta.type == OBS_STATS) {
            CHECK(copy.batch_index==copy.batch_count);
            CHECK(copy.stats.counts[RF_WIFI].filtered == 1);
            CHECK(copy.stats.counts[RF_WIFI].received == (windows ? 1 : 2));
            CHECK(copy.stats.counts[RF_ED].received == (windows ? 0 : 1));
            CHECK(copy.stats.counts[RF_WIFI].dropped == (windows ? 0 : 1));
            windows++;
        } else if (copy.channel_stats.protocol == RF_WIFI) {
            CHECK(copy.channel_stats.frames == 1 && copy.channel_stats.filtered == 1);
            CHECK(copy.channel_stats.bytes == 40 && copy.channel_stats.rssi.sum == -80);
            CHECK(copy.channel_stats.state == (wifi ? SAMPLE_ACTIVITY : SAMPLE_INCOMPLETE));
            measured += copy.channel_stats.listen_us;
            wifi++;
        }
    }
    CHECK(windows == 2 && wifi == 2 && measured == 1200000);
    CHECK(!monitor_unsubscribe(id));
    // A local loss must not taint either neighbour. Global loss affects all.
    for (unsigned bad=1;bad<=3;bad++) {
        pipeline_begin(&privacy,MON_WIFI,false,true,true);
        CHECK(!monitor_subscribe_ex(&opts,&id));
        status.phase=MON_STARTING;
        pipeline_state(&status);
        status.phase=MON_ACTIVE;
        status.owner=RF_WIFI;
        status.channel=bad;
        status.active_since=esp_timer_get_time();
        pipeline_state(&status);
        loss.capture=atomic_load(&ingress.capture);
        loss.us=esp_timer_get_time();
        loss.ch=bad;
        if (bad==3) atomic_fetch_add(&ingress.unassigned,1);
        pipeline_plan(RF_WIFI,1,1000,0);
        pipeline_plan(RF_WIFI,2,1000,0);
        CHECK(xQueueSend(ingress.loss,&loss,0));
        status.phase=MON_STOPPING;
        status.active_until=esp_timer_get_time();
        pipeline_state(&status);
        status.phase=MON_READY;
        pipeline_state(&status);
        pipeline_finish(MON_IDLE);
        unsigned seen=0;
        while (!monitor_read(id,&copy)) {
            if (copy.meta.type==OBS_STATS) {
                CHECK(copy.stats.incomplete);
                seen|=4;
            } else if (copy.channel<=2 && copy.channel) {
                CHECK(copy.channel_stats.incomplete==(bad==3 || copy.channel==bad));
                seen|=1u<<(copy.channel-1);
            }
        }
        CHECK(seen==7 && !monitor_unsubscribe(id));
    }
    unsigned stale=atomic_load(&ingress.stale);
    CHECK(!atomic_load(&ingress.capture));
    adv.capture=0;
    adv.us=esp_timer_get_time();
    enqueue(RF_WIFI,&adv);
    vTaskDelay(pdMS_TO_TICKS(40));
    CHECK(atomic_load(&ingress.stale)==stale+1);
    status.phase=MON_STARTING;
    pipeline_state(&status);
    CHECK(loss.capture && loss.capture!=atomic_load(&ingress.capture));
    loss.us=adv.us=esp_timer_get_time();
    adv.capture=loss.capture;
    enqueue(RF_WIFI,&adv);
    CHECK(xQueueSend(ingress.loss,&loss,0));
    vTaskDelay(pdMS_TO_TICKS(40));
    CHECK(atomic_load(&ingress.stale)==stale+3);
    status.phase=MON_READY;
    pipeline_state(&status);
    ESP_LOGI("pr2", "PASS reordered FIFO, loss attribution, filtered activity and 1200000 us split");
    ESP_LOGI("pr2", "PASS synthetic queue overflow and duplicate aggregation (no RF)");
}
