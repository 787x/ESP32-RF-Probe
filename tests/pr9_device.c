// PR9 on-device deterministic benchmark + real RF capture + 30-minute MAX soak.
// Run only on a backed-up, authorized test board (COM6 ESP32-C5HR8).
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "history.h"
#include "history_codec.h"
#include "probe.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            printf("PR9 FAIL line %d\n", __LINE__);                                                \
            return;                                                                                \
        }                                                                                          \
    } while (0)

static unsigned span_of(unsigned n) { return ((n + 3u) & ~3u) + 8u; }

static uint32_t rng_s = 0x20261218u;
static uint32_t xrand(void)
{
    uint32_t x = rng_s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return rng_s = x;
}

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

static void make_bench_rec(history_record_t *r, unsigned t, unsigned idx)
{
    memset(r, 0, sizeof(*r));
    monitor_event_t *e = &r->event;
    e->meta.type = (uint16_t)t;
    e->meta.schema = t < OBS_COUNT ? 3 : 1;
    e->meta.boot_id = 0x1a2b3c4d5e6f7081ULL;
    e->meta.session = 3;
    e->meta.revision = 12;
    e->meta.timestamp_us = 10000000LL + (int64_t)idx * 1000000LL;
    e->meta.wall_time_valid = ((idx / STORAGE_TYPES) % 3 != 0);
    if (e->meta.wall_time_valid)
        e->meta.wall_us = 1797600000000000LL + e->meta.timestamp_us;
    e->sequence = 100 + idx;
    e->window_id = 10 + idx / 4;
    e->detail = t < OBS_COUNT ? 1 : 0;
    e->rssi = (t <= OBS_154) ? (int8_t)(-45 - (int)(idx % 45)) : 127;
    r->first_window = e->window_id;
    r->first_sequence = e->sequence;
    r->generation = 99;
    e->meta.id = idx + 1;

    if (t == OBS_WIFI || t == OBS_AP) {
        e->channel = (idx % 2) ? 36 : 6;
        wifi_obs_t *a = &e->wifi;
        a->has_src = a->has_dst = a->has_bssid = a->has_ssid = a->rsn = a->privacy = a->ht = true;
        a->vht = (e->channel > 14);
        a->he = ((idx / STORAGE_TYPES) % 3 == 0);
        a->has_load = true;
        a->utilization = (uint8_t)(10 + (idx * 7) % 150);
        a->stations = (uint16_t)(idx % 20);
        a->primary = a->center0 = e->channel;
        a->width_mhz = e->channel > 14 ? 80 : 20;
        a->beacon_interval = 100;
        a->capabilities = 0x0431;
        a->noise = -95;
        a->type = 0;
        a->subtype = 8;
        a->phy = 1;
        a->rate = 12;
        uint8_t mac[6] = {0x02, 0x11, 0x22, 0x33, (uint8_t)idx, (uint8_t)(idx * 3)};
        memcpy(a->src, mac, 6);
        memcpy(a->bssid, mac, 6);
        memset(a->dst, 0xFF, 6);
        a->pair_count = 1;
        a->ciphers[0] = 0x000FAC04u;
        a->akm_count = 2;
        a->akms[0] = 0x000FAC02u;
        a->akms[1] = 0x000FAC08u;
        a->group_cipher = a->pairwise = 0x000FAC04u;
        a->akm = 0x000FAC02u;
        a->ssid_len = 12;
        memcpy(a->ssid, "Lab-Probe-5G", 12);
        a->rates_len = 8;
        for (unsigned k = 0; k < 8; k++)
            a->rates[k] = (uint8_t)(0x82 + k);
        memcpy(a->country, "CN ", 3);
        a->vendor_len = 4;
        a->vendor[0] = 0x00;
        a->vendor[1] = 0x50;
        a->vendor[2] = 0xF2;
        a->vendor[3] = 0x02;
    } else if (t == OBS_CSI) {
        e->channel = 36;
        e->detail = ((idx / STORAGE_TYPES) % 3 == 0) ? 2 : 3;
        e->csi.phy = 1;
        e->csi.rate = 11;
        e->csi.summary = true;
        e->csi.raw = ((idx / STORAGE_TYPES) % 3 != 0);
        e->csi.sum_squares = 543210;
        for (unsigned k = 0; k < 6; k++)
            e->csi.src[k] = (uint8_t)(0x20 + k);
        if ((idx / STORAGE_TYPES) % 3 == 1) {
            e->csi.size = 512;
            for (unsigned k = 0; k < 256; k++) {
                e->csi.iq[2 * k] = (int8_t)(40 * cos(k * 0.12));
                e->csi.iq[2 * k + 1] = (int8_t)(40 * sin(k * 0.12));
            }
        } else if ((idx / STORAGE_TYPES) % 3 == 2) {
            e->csi.size = 512;
            for (unsigned k = 0; k < 512; k++)
                e->csi.iq[k] = (int8_t)(xrand() & 0xFF);
        }
    } else if (t == OBS_BLE) {
        e->channel = 37 + ((idx / STORAGE_TYPES) % 3);
        ble_obs_t *a = &e->ble;
        for (unsigned k = 0; k < 6; k++)
            a->addr[k] = (uint8_t)(0xC0 + k + idx);
        a->addr_type = 1;
        a->props = 0x13;
        a->sid = 0xFF;
        a->flags = 6;
        a->has_flags = a->has_company = a->complete_name = a->changed = true;
        a->company = 0x004C;
        a->name_len = 9;
        memcpy(a->name, "Sensor-01", 9);
        a->manufacturer_len = 12;
        for (unsigned k = 0; k < 12; k++)
            a->manufacturer[k] = (uint8_t)(k * 5 + idx);
        a->uuid_count = 1;
        a->uuid_size[0] = 2;
        a->uuid[0][0] = 0x18;
        a->uuid[0][1] = 0x0F;
        a->first_us = e->meta.timestamp_us - 5000000LL;
        a->last_us = e->meta.timestamp_us;
        a->appearances = 15;
        a->min = -82;
        a->max = -58;
        a->rssi_sum = -1050;
    } else if (t == OBS_154) {
        e->channel = 15;
        e->mac.type = 1;
        e->mac.version = 1;
        e->mac.seq = (uint8_t)idx;
        e->mac.src_mode = e->mac.dst_mode = 2;
        e->mac.lqi = 215;
        e->mac.has_seq = e->mac.has_src_pan = e->mac.has_dst_pan = e->mac.ack = true;
        e->mac.src[0] = 0x34;
        e->mac.src[1] = 0x12;
        e->mac.src_pan = e->mac.dst_pan = 0x1234;
    } else if (t == OBS_ED) {
        e->channel = 11 + (idx % 16);
        e->dbm = -72;
    } else if (t == OBS_STATE) {
        e->state.phase = MON_ACTIVE;
        e->state.owner = RF_WIFI;
    } else if (t == OBS_STATS) {
        e->detail = 2;
        r->windows = 1;
        monitor_stats_t *a = &e->stats;
        a->to_us = e->meta.timestamp_us;
        a->from_us = a->to_us - 30000000LL;
        a->mask = 7;
        a->phase = MON_ACTIVE;
        a->unique_bssid = 38;
        a->unique_ssid = 19;
        for (unsigned k = 1; k <= 2; k++) {
            a->listening_us[k] = 10000000ULL * k;
            a->counts[k].received = a->counts[k].parsed = a->counts[k].accepted = 200 * k;
            a->counts[k].last_us = a->to_us - 50000;
            a->counts[k].min = -88;
            a->counts[k].max = -40;
            a->counts[k].sum = -64LL * a->counts[k].received;
        }
        a->wifi_type[0] = 350;
        a->wifi_type[2] = 50;
        static const uint8_t chs[] = {1, 6, 11, 36, 40, 44, 48, 149, 153, 157, 161};
        for (unsigned k = 0; k < sizeof(chs); k++)
            a->wifi_channel[chs[k]] = 10 + (idx + k * 7) % 80;
        a->ed[0] = (energy_stats_t){.samples = 8, .sum = -640, .min = -88, .max = -72};
        a->ed[4] = (energy_stats_t){.samples = 8, .sum = -680, .min = -92, .max = -78};
    } else if (t == OBS_CHANNEL) {
        e->channel = 36;
        e->detail = 2;
        r->windows = 1;
        monitor_channel_stats_t *a = &e->channel_stats;
        a->to_us = e->meta.timestamp_us;
        a->from_us = a->to_us - 30000000LL;
        a->last_success_us = a->to_us - 40000;
        a->protocol = RF_WIFI;
        a->state = SAMPLE_ACTIVITY;
        a->band = 5;
        a->channel = 36;
        a->scope = 1;
        a->histogram_db = 8;
        a->planned_us = 1000000;
        a->listen_us = 985000;
        a->wait_us = 15000;
        a->bytes = a->estimated_bytes = 54000;
        a->airtime_us = 120000;
        a->visits = a->successes = 10;
        a->frames = a->estimated = 300;
        a->unique_bssid = 16;
        a->types[0] = 200;
        a->types[2] = 100;
        a->subtypes[0][8] = 150;
        a->subtypes[0][5] = 50;
        a->histogram[4] = 12;
        a->histogram[5] = 15;
        a->histogram[6] = 60;
        a->phy[3] = 300;
        a->rates[0] = 150;
        a->rates[4] = 150;
        a->rssi = (energy_stats_t){.samples = 300, .sum = -18000, .min = -85, .max = -35};
        a->coverage = 0.985f;
        a->frames_s = 304.56f;
        a->bytes_s = 54822.3f;
        a->airtime_fraction = 0.1218f;
        a->estimate_coverage = 1.0f;
    } else {
        r->reason = 1;
        r->subject = t;
        r->value = 10;
        r->end = 20;
    }
    h_source(r);
}

static uint32_t fnv1a_step(uint32_t h, const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    for (size_t i = 0; i < n; i++) {
        h ^= b[i];
        h *= 16777619u;
    }
    return h;
}

static void run_deterministic_bench(void)
{
    const unsigned N = 120; // 10 per type across all 12 types
    history_codec_t *codec = heap_caps_calloc(1, sizeof(*codec), MALLOC_CAP_SPIRAM);
    history_record_t *rec = heap_caps_malloc(sizeof(*rec), MALLOC_CAP_SPIRAM);
    history_record_t *dec = heap_caps_malloc(sizeof(*dec), MALLOC_CAP_SPIRAM);
    uint32_t *enc_lat = heap_caps_malloc(N * sizeof(uint32_t), MALLOC_CAP_SPIRAM);
    uint32_t *dec_lat = heap_caps_malloc(N * sizeof(uint32_t), MALLOC_CAP_SPIRAM);
    uint8_t *reference = heap_caps_malloc(H_MAX, MALLOC_CAP_SPIRAM);
    CHECK(reference && codec && rec && dec && enc_lat && dec_lat);
    h_codec_init(codec, true);
    CHECK(codec->comp != NULL);

    static const char *mnames[5] = {"OFF", "LEGACY", "FAST", "BALANCED", "MAX"};
    uint64_t leg_span = 0;

    for (unsigned mode = 0; mode <= 4; mode++) {
        rng_s = 0x20261218u;
        uint32_t input_hash = 2166136261u;
        uint64_t raw_tot = 0, enc_tot = 0, span_tot = 0, enc_us_tot = 0, dec_us_tot = 0;
        uint32_t ccounts[HCODEC_COUNT] = {0};
        for (unsigned i = 0; i < N; i++) {
            unsigned t = i % STORAGE_TYPES;
            make_bench_rec(rec, t, i);
            unsigned ref_len = h_encode(codec, rec, false);
            CHECK(ref_len > H_HEADER);
            memcpy(reference, codec->wire, ref_len);
            input_hash = fnv1a_step(input_hash, reference, ref_len);
            h_comp_policy_t pol = {.mode = (uint8_t)mode, .algo = HALGO_AUTO, .level = 6};
            int64_t t0 = esp_timer_get_time();
            unsigned n = h_encode_ex(codec, rec, &pol, NULL);
            int64_t t1 = esp_timer_get_time();
            CHECK(n > H_HEADER && n <= H_MAX);
            // Emit 3 MAX-mode real ESP32-C5 samples (STATS, CHANNEL, smooth CSI) for Python cross-check
            if (mode == HCOMP_MAX && (i == OBS_STATS || i == OBS_CHANNEL || i == OBS_CSI + 12)) {
                printf("PR9 SAMPLE ");
                for (unsigned k = 0; k < n; k++)
                    printf("%02x", codec->wire[k]);
                printf("\n");
            }
            int64_t t2 = esp_timer_get_time();
            bool ok = h_decode(codec, dec, n);
            int64_t t3 = esp_timer_get_time();
            CHECK(ok && dec->event.meta.id == rec->event.meta.id &&
                  dec->event.meta.type == rec->event.meta.type &&
                  dec->raw_bytes == rec->raw_bytes);
            CHECK(h_encode(codec, dec, false) == ref_len &&
                  memcmp(reference, codec->wire, ref_len) == 0);
            uint32_t eu = (uint32_t)(t1 - t0);
            uint32_t du = (uint32_t)(t3 - t2);
            enc_lat[i] = eu;
            dec_lat[i] = du;
            enc_us_tot += eu;
            dec_us_tot += du;
            raw_tot += rec->raw_bytes;
            enc_tot += rec->encoded_bytes;
            span_tot += span_of(n);
            ccounts[rec->codec]++;
        }
        if (mode == HCOMP_LEGACY)
            leg_span = span_tot;
        qsort(enc_lat, N, sizeof(uint32_t), cmp_u32);
        qsort(dec_lat, N, sizeof(uint32_t), cmp_u32);
        double enc_kibs = enc_us_tot ? ((double)raw_tot * 1000000.0 / 1024.0 / (double)enc_us_tot) : 0;
        double dec_kibs = dec_us_tot ? ((double)raw_tot * 1000000.0 / 1024.0 / (double)dec_us_tot) : 0;
        double save_pct = leg_span ? (1.0 - (double)span_tot / (double)leg_span) * 100.0 : 0.0;
        printf("PR9 BENCH mode=%s hash=%08lx raw=%llu enc=%llu span=%llu save=%.2f%% "
               "enc_us=avg:%lu/p50:%lu/p95:%lu/p99:%lu/max:%lu (%.1f KiB/s) "
               "dec_us=avg:%lu/p50:%lu/p95:%lu/p99:%lu/max:%lu (%.1f KiB/s) "
               "codecs=%lu,%lu,%lu,%lu,%lu,%lu\n",
               mnames[mode], (unsigned long)input_hash, raw_tot, enc_tot, span_tot, save_pct,
               (unsigned long)(enc_us_tot / N), (unsigned long)enc_lat[N / 2],
               (unsigned long)enc_lat[N * 95 / 100], (unsigned long)enc_lat[N * 99 / 100],
               (unsigned long)enc_lat[N - 1], enc_kibs,
               (unsigned long)(dec_us_tot / N), (unsigned long)dec_lat[N / 2],
               (unsigned long)dec_lat[N * 95 / 100], (unsigned long)dec_lat[N * 99 / 100],
               (unsigned long)dec_lat[N - 1], dec_kibs,
               (unsigned long)ccounts[0], (unsigned long)ccounts[1], (unsigned long)ccounts[2],
               (unsigned long)ccounts[3], (unsigned long)ccounts[4], (unsigned long)ccounts[5]);
    }
    free(reference);
    h_codec_deinit(codec);
    free(codec);
    free(rec);
    free(dec);
    free(enc_lat);
    free(dec_lat);
}

static bool count_sink(void *ctx, const void *p, size_t n)
{
    (void)p;
    *(unsigned *)ctx += (unsigned)n;
    return true;
}

static void run_soak_30m(probe_config_t *c, history_record_t *r, const char *label, unsigned mode,
                         const char *next_name)
{
    (void)r;
    history_status_t h;
    CHECK(!probe_preset(STORAGE_BALANCED, c));
    c->storage.compression = (uint8_t)mode;
#ifdef PROBE_PR10_TEST
    c->storage.block_bytes = label[2] == '4' ? (mode == HCOMP_MAX ? 8192 : 4096) : 0;
#endif
    c->storage.quota_bytes = 256 * 1024;
    c->scheduler.stats_s = 2;
    c->storage.batch_s = 1;
    c->storage.age_s = 10;
    c->storage.rollup_s = 20;
    strcpy(c->storage.order, "12345");
    c->privacy.address = 2;
    c->privacy.name = c->privacy.ssid = c->privacy.manufacturer = c->privacy.service = 0;
    CHECK(!probe_save(c) && !monitor_start(MON_ALL));

    printf("PR9 SOAK_START label=%s mode=%u quota=%lu\n", label, mode,
           (unsigned long)c->storage.quota_bytes);
    int64_t soak_start = esp_timer_get_time();
    unsigned exported_bytes = 0;
    for (unsigned sec = 10; sec <= 1800; sec += 10) {
        vTaskDelay(pdMS_TO_TICKS(10000));
        history_filter_t fq = {.reverse = true};
        history_cursor_t cq = {0};
        history_format_t fmt = (history_format_t)((sec / 10) % 4);
        for (unsigned k = 0; k < 4; k++) {
            history_result_t rc = history_export(&fq, &cq, fmt, 256, count_sink, &exported_bytes);
            if (rc != H_RECORD)
                break;
        }
        if (sec % 60 == 0) {
            CHECK(!history_status(&h));
            printf("PR9 SOAK_%s t=%us high=%llu commits=%lu rollups=%lu live=%lu written=%llu "
                   "erased=%llu raw=%llu enc=%llu span=%llu codecs=%lu,%lu,%lu,%lu,%lu,%lu "
                   "pf=%lu err=%lu heap=%lu ext=%lu stack=%lu exp=%u\n",
                   label, sec, h.high_id, (unsigned long)h.flushed, (unsigned long)h.rollups,
                   (unsigned long)h.live, h.written, h.erased, h.comp_raw_bytes, h.comp_enc_bytes,
                   h.comp_span_bytes, (unsigned long)h.comp_codec_count[0],
                   (unsigned long)h.comp_codec_count[1], (unsigned long)h.comp_codec_count[2],
                   (unsigned long)h.comp_codec_count[3], (unsigned long)h.comp_codec_count[4],
                   (unsigned long)h.comp_codec_count[5], (unsigned long)h.comp_pressure_fallbacks,
                   (unsigned long)h.comp_errors, (unsigned long)h.internal_min,
                   (unsigned long)h.external_min, (unsigned long)h.stack, exported_bytes);
        }
    }
    int64_t soak_us = esp_timer_get_time() - soak_start;
    CHECK(!monitor_stop());
    vTaskDelay(pdMS_TO_TICKS(500));
    CHECK(!history_flush() && !history_status(&h));
    printf("PR9 SOAK_DONE_%s sec=%.1f high=%llu commits=%lu rollups=%lu written=%llu erased=%llu "
           "raw=%llu enc=%llu span=%llu enc_us=%llu dec_us=%llu "
           "codecs=%lu,%lu,%lu,%lu,%lu,%lu pf=%lu err=%lu heap=%lu ext=%lu stack=%lu exp=%u\n",
           label, (double)soak_us / 1e6, h.high_id, (unsigned long)h.flushed,
           (unsigned long)h.rollups, h.written, h.erased, h.comp_raw_bytes, h.comp_enc_bytes,
           h.comp_span_bytes, h.comp_encode_us, h.comp_decode_us,
           (unsigned long)h.comp_codec_count[0], (unsigned long)h.comp_codec_count[1],
           (unsigned long)h.comp_codec_count[2], (unsigned long)h.comp_codec_count[3],
           (unsigned long)h.comp_codec_count[4], (unsigned long)h.comp_codec_count[5],
           (unsigned long)h.comp_pressure_fallbacks, (unsigned long)h.comp_errors,
           (unsigned long)h.internal_min, (unsigned long)h.external_min, (unsigned long)h.stack,
           exported_bytes);

#ifdef PROBE_PR10_TEST
    printf("HR4 metrics blocks=%lu rows=%lu bytes=%lu index=%lu cache=%lu hits=%lu "
           "data=%llu ctrl=%llu data_erases=%lu ctrl_erases=%lu test_stack=%lu\n",
           (unsigned long)h.block_count, (unsigned long)h.block_rows, (unsigned long)h.block_span,
           (unsigned long)h.index_bytes, (unsigned long)h.block_cache_bytes,
           (unsigned long)h.block_cache_hits, h.data_program, h.control_program,
           (unsigned long)h.data_erases, (unsigned long)h.control_erases,
           (unsigned long)uxTaskGetStackHighWaterMark(NULL));
#endif
    strcpy(c->system.name, next_name);
    c->storage.enabled = 0;
    CHECK(!probe_save(c));
    printf("PR9 REBOOTING next=%s...\n", next_name);
    fflush(stdout);
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_restart();
}

static void pr9_worker_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(1800));
    if (probe_start()) {
        printf("PR9 FAIL line %d\n", __LINE__);
        vTaskDelete(NULL);
        return;
    }
    probe_config_t *c = heap_caps_malloc(sizeof(*c), MALLOC_CAP_SPIRAM);
    history_record_t *r = heap_caps_malloc(sizeof(*r), MALLOC_CAP_SPIRAM);
    if (!c || !r) {
        printf("PR9 FAIL line %d\n", __LINE__);
        vTaskDelete(NULL);
        return;
    }
    history_status_t h;
    if (probe_get(c) || history_status(&h)) {
        printf("PR9 FAIL line %d\n", __LINE__);
        vTaskDelete(NULL);
        return;
    }
    printf("PR9 start name=%s state=%d schema=%lu high=%llu gen=%llu heap=%lu ext=%lu comp_ctx=%u\n",
           c->system.name, h.state, (unsigned long)c->version, h.high_id, h.generation,
           (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned long)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
           (unsigned)h_comp_ctx_bytes());

#ifdef PROBE_PR10_TEST
    const char *labels[] = {"HR3_MAX", "HR3_BAL", "HR4_MAX", "HR4_BAL"};
    const char *steps[] = {"PR10-A", "PR10-B", "PR10-C", "PR10-D"};
    for (unsigned i = 0; i < 4; i++) {
        if (strcmp(c->system.name, steps[i]))
            continue;
        CHECK(h.state == H_READY && h.index_state == H_INDEX_COMPLETE && h.high_id &&
              !h.recovery_errors);
        history_filter_t query = {.reverse = true};
        history_cursor_t cur = {0};
        history_range_t gap;
        unsigned read = 0;
        for (unsigned j = 0; j < 200; j++) {
            history_result_t rc = history_next(&query, &cur, r, &gap);
            CHECK(rc == H_RECORD || rc == H_END || rc == H_GAP || rc == H_MORE);
            read += rc == H_RECORD;
        }
        CHECK(read);
        printf("PR10 REBOOT %s PASS read=%u high=%llu\n", labels[i], read, h.high_id);
        CHECK(!probe_restore());
        if (i == 3) {
            printf("PR10 ALL PASS\n");
            vTaskDelete(NULL);
            return;
        }
        CHECK(!history_format());
        run_soak_30m(c, r, labels[i+1], i % 2 ? HCOMP_MAX : HCOMP_BALANCED, steps[i+1]);
        vTaskDelete(NULL);
        return;
    }
#endif
    if (!strcmp(c->system.name, "PR9-reboot-legacy") ||
        !strcmp(c->system.name, "PR9-reboot-max")) {
        bool is_legacy = !strcmp(c->system.name, "PR9-reboot-legacy");
        if (!(h.state == H_READY && h.index_state == H_INDEX_COMPLETE && h.high_id > 0)) {
            printf("PR9 FAIL line %d\n", __LINE__);
            vTaskDelete(NULL);
            return;
        }
        history_filter_t f = {.reverse = true};
        history_cursor_t cur = {0};
        history_range_t gap;
        unsigned read_ok = 0;
        uint32_t seen_codecs[HCODEC_COUNT] = {0};
        for (unsigned k = 0; k < 200; k++) {
            history_result_t rc = history_next(&f, &cur, r, &gap);
            if (rc == H_END)
                break;
            if (rc == H_RECORD) {
                read_ok++;
                if (r->codec < HCODEC_COUNT)
                    seen_codecs[r->codec]++;
            }
        }
        if (read_ok == 0) {
            printf("PR9 FAIL line %d\n", __LINE__);
            vTaskDelete(NULL);
            return;
        }
        printf("PR9 REBOOT_%s PASS high=%llu gen=%llu read=%u codecs=%lu,%lu,%lu,%lu,%lu,%lu "
               "recovery_err=%lu\n",
               is_legacy ? "LEGACY" : "MAX", h.high_id, h.generation, read_ok,
               (unsigned long)seen_codecs[0], (unsigned long)seen_codecs[1],
               (unsigned long)seen_codecs[2], (unsigned long)seen_codecs[3],
               (unsigned long)seen_codecs[4], (unsigned long)seen_codecs[5],
               (unsigned long)h.recovery_errors);
        if (is_legacy) {
            if (probe_restore() || probe_get(c)) {
                printf("PR9 FAIL line %d\n", __LINE__);
                vTaskDelete(NULL);
                return;
            }
            c->storage.enabled = 0;
            if (probe_save(c) || history_format() || history_status(&h) ||
                h.state != H_READY || h.high_id != 0) {
                printf("PR9 FAIL line %d\n", __LINE__);
                vTaskDelete(NULL);
                return;
            }
            run_soak_30m(c, r, "MAX", HCOMP_MAX, "PR9-reboot-max");
            vTaskDelete(NULL);
            return;
        }
        if (probe_restore()) {
            printf("PR9 FAIL line %d\n", __LINE__);
            vTaskDelete(NULL);
            return;
        }
        printf("PR9 ALL PASS\n");
        vTaskDelete(NULL);
        return;
    }

    // Phase A: Deterministic ESP32-C5 ROM/CPU benchmark (all 5 modes, identical input hash)
    run_deterministic_bench();

    // Phase B: Format isolated history partition and test live mode switch
    if (probe_restore() || probe_get(c)) {
        printf("PR9 FAIL line %d\n", __LINE__);
        vTaskDelete(NULL);
        return;
    }
    c->storage.enabled = 0;
    if (probe_save(c) || history_format() || history_status(&h) ||
        h.state != H_READY || h.high_id != 0) {
        printf("PR9 FAIL line %d\n", __LINE__);
        vTaskDelete(NULL);
        return;
    }

    if (probe_preset(LONG_TERM, c)) {
        printf("PR9 FAIL line %d\n", __LINE__);
        vTaskDelete(NULL);
        return;
    }
    c->storage.compression = HCOMP_OFF;
    if (probe_save(c) || monitor_init()) {
        printf("PR9 FAIL line %d\n", __LINE__);
        vTaskDelete(NULL);
        return;
    }
    history_cursor_t ram = {0};
    history_filter_t fcache = {.cache = true};
    history_range_t gap;
    if (history_next(&fcache, &ram, r, &gap) != H_RECORD) {
        printf("PR9 FAIL line %d\n", __LINE__);
        vTaskDelete(NULL);
        return;
    }
    uint64_t ep0 = ram.epoch;
    for (unsigned m = 1; m <= 4; m++) {
        c->storage.compression = m;
#ifdef PROBE_PR10_TEST
        c->storage.block_bytes = m * 1024;
#endif
        if (probe_save(c)) {
            printf("PR9 FAIL line %d\n", __LINE__);
            vTaskDelete(NULL);
            return;
        }
        history_result_t rc = history_next(&fcache, &ram, r, &gap);
        if ((rc != H_END && rc != H_RECORD) || ram.epoch != ep0) {
            printf("PR9 FAIL line %d\n", __LINE__);
            vTaskDelete(NULL);
            return;
        }
    }
    printf("PR9 LIVE_SWITCH PASS epoch=%llu preserved across modes 0..4\n", ep0);

    // Phase C1: 30-Minute LEGACY Soak under 256 KiB small quota (followed by reboot -> MAX soak)
#ifdef PROBE_PR10_TEST
    run_soak_30m(c, r, labels[0], HCOMP_MAX, steps[0]);
#else
    run_soak_30m(c, r, "LEGACY", HCOMP_LEGACY, "PR9-reboot-legacy");
#endif
    vTaskDelete(NULL);
}

void history_test(void)
{
    xTaskCreate(pr9_worker_task, "pr9_test", 16384, NULL, 5, NULL);
}
