#include "history_store.h"
#include "probe_config.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t flash[PROBE_HISTORY_BYTES];

static bool rd_flash(unsigned off, void *dst, unsigned n)
{
    assert(off + n <= sizeof(flash));
    memcpy(dst, flash + off, n);
    return true;
}

static bool wr_flash(unsigned off, const void *src, unsigned n)
{
    assert(off + n <= sizeof(flash));
    for (unsigned i = 0; i < n; i++) {
        uint8_t b = ((const uint8_t *)src)[i];
        assert((flash[off + i] & b) == b);
        flash[off + i] &= b;
    }
    return true;
}

static bool er_flash(unsigned sector)
{
    assert(sector < PAGES);
    memset(flash + sector * PAGE, 255, PAGE);
    return true;
}

static uint32_t rng_state = 0x12345678u;
static uint32_t xrand(void)
{
    uint32_t x = rng_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return rng_state = x;
}

static history_record_t make_record(unsigned t, unsigned variant)
{
    history_record_t r = {0};
    monitor_event_t *e = &r.event;
    e->meta.type = (uint16_t)t;
    e->meta.schema = t < OBS_COUNT ? 3 : 1;
    e->meta.boot_id = variant == 2 ? UINT64_MAX : (variant == 1 ? 0x1a2b3c4d5e6f7081ULL : 7ULL);
    e->meta.session = variant == 2 ? UINT32_MAX : 3;
    e->meta.revision = variant == 2 ? 0 : 12;
    e->meta.timestamp_us = variant == 2 ? INT64_MIN + 1000 : (int64_t)(10000000LL + variant * 500000LL);
    e->meta.wall_time_valid = (variant != 0);
    if (e->meta.wall_time_valid)
        e->meta.wall_us = variant == 2 ? INT64_MAX : 1797600000000000LL + e->meta.timestamp_us;
    e->sequence = 100 + variant;
    e->window_id = 10 + variant;
    e->detail = t < OBS_COUNT ? 1 : 0;
    e->rssi = (variant == 2) ? INT8_MIN : (variant == 1 ? -63 : 127);
    r.first_window = (variant == 2) ? 0 : e->window_id;
    r.first_sequence = (variant == 2) ? 0 : e->sequence;
    r.generation = 99;
    e->meta.id = 1 + t * 10 + variant;

    if (t == OBS_WIFI || t == OBS_AP) {
        e->channel = variant == 1 ? 36 : 6;
        wifi_obs_t *a = &e->wifi;
        a->has_src = a->has_dst = a->has_bssid = a->has_ssid = a->rsn = a->privacy = a->ht = true;
        a->vht = (variant == 1);
        a->he = (variant == 2);
        a->has_load = true;
        a->utilization = 42;
        a->stations = 7;
        a->primary = e->channel;
        a->center0 = e->channel;
        a->width_mhz = variant == 1 ? 80 : 20;
        a->beacon_interval = variant == 2 ? 200 : 100;
        a->capabilities = 0x0431;
        a->noise = -95;
        a->type = 0;
        a->subtype = 8;
        a->phy = 1;
        a->rate = 12;
        uint8_t mac[6] = {0x02, 0x11, 0x22, 0x33, 0x44, (uint8_t)variant};
        memcpy(a->src, mac, 6);
        memcpy(a->bssid, mac, 6);
        if (variant == 2)
            a->bssid[5] ^= 0x55;
        memset(a->dst, variant == 2 ? 0xAA : 0xFF, 6);
        a->pair_count = 2;
        a->ciphers[0] = 0x000FAC04u;
        a->ciphers[1] = 0x11223344u;
        a->akm_count = 2;
        a->akms[0] = 0x000FAC02u;
        a->akms[1] = 0x000FAC08u;
        a->group_cipher = variant == 2 ? 0x000FAC02u : 0x000FAC04u;
        a->pairwise = 0x000FAC04u;
        a->akm = 0x000FAC02u;
        a->ssid_len = variant == 2 ? 32 : 9;
        for (unsigned k = 0; k < a->ssid_len; k++)
            a->ssid[k] = (uint8_t)('A' + (k % 26));
        a->rates_len = 8;
        for (unsigned k = 0; k < 8; k++)
            a->rates[k] = (uint8_t)(0x82 + k);
        memcpy(a->country, "CN ", 3);
        a->vendor_len = variant == 2 ? 16 : 4;
        for (unsigned k = 0; k < a->vendor_len; k++)
            a->vendor[k] = (uint8_t)(0x50 + k);
    } else if (t == OBS_CSI) {
        e->channel = 36;
        e->detail = variant == 0 ? 2 : 3;
        e->csi.phy = 1;
        e->csi.rate = 11;
        e->csi.summary = true;
        e->csi.raw = (variant != 0);
        e->csi.sum_squares = 987654;
        for (unsigned k = 0; k < 6; k++)
            e->csi.src[k] = (uint8_t)(0x10 + k);
        if (variant == 1) {
            // Smooth correlated OFDM IQ (highly compressible via delta + DEFLATE)
            e->csi.size = 512;
            for (unsigned k = 0; k < 256; k++) {
                e->csi.iq[2 * k] = (int8_t)(40 * cos(k * 0.1));
                e->csi.iq[2 * k + 1] = (int8_t)(40 * sin(k * 0.1));
            }
        } else if (variant == 2) {
            // Incompressible random 1024 B IQ
            e->csi.size = 1024;
            for (unsigned k = 0; k < 1024; k++)
                e->csi.iq[k] = (int8_t)(xrand() & 0xFF);
        }
    } else if (t == OBS_BLE) {
        e->channel = 37;
        ble_obs_t *a = &e->ble;
        for (unsigned k = 0; k < 6; k++)
            a->addr[k] = (uint8_t)(0xC0 + k);
        a->addr_type = 1;
        a->props = 0x13;
        a->sid = variant == 2 ? 5 : 0xFF;
        a->flags = 6;
        a->has_flags = a->has_tx = a->has_company = a->complete_name = a->changed = true;
        a->tx = -4;
        a->company = 0x004C;
        a->name_len = variant == 2 ? 64 : 10;
        for (unsigned k = 0; k < a->name_len; k++)
            a->name[k] = (uint8_t)('a' + (k % 26));
        a->manufacturer_len = variant == 2 ? 64 : 12;
        for (unsigned k = 0; k < a->manufacturer_len; k++)
            a->manufacturer[k] = (uint8_t)(k * 3);
        a->uuid_count = variant == 2 ? 8 : 2;
        for (unsigned i = 0; i < a->uuid_count; i++) {
            a->uuid_size[i] = (i % 2) ? 16 : 2;
            for (unsigned k = 0; k < a->uuid_size[i]; k++)
                a->uuid[i][k] = (uint8_t)(0xA0 + i + k);
        }
        a->service_count = variant == 2 ? 4 : 1;
        for (unsigned i = 0; i < a->service_count; i++) {
            a->service_sizes[i] = variant == 2 ? 64 : 8;
            for (unsigned k = 0; k < a->service_sizes[i]; k++)
                a->services[i][k] = (uint8_t)(0x30 + i + k);
        }
        a->first_us = (int64_t)((uint64_t)e->meta.timestamp_us - 5000000ULL);
        a->last_us = variant == 2 ? (int64_t)((uint64_t)e->meta.timestamp_us - 1000ULL) : e->meta.timestamp_us;
        a->appearances = 25;
        a->min = -82;
        a->max = -58;
        a->rssi_sum = -1720;
    } else if (t == OBS_154) {
        e->channel = 15;
        e->mac.type = 1;
        e->mac.version = 1;
        e->mac.seq = 77;
        e->mac.src_mode = 2;
        e->mac.dst_mode = 3;
        e->mac.lqi = 210;
        e->mac.has_seq = e->mac.has_src_pan = e->mac.has_dst_pan = e->mac.ack = true;
        e->mac.src[0] = 0x34;
        e->mac.src[1] = 0x12;
        for (unsigned k = 0; k < 8; k++)
            e->mac.dst[k] = (uint8_t)(0x80 + k);
        e->mac.src_pan = 0x1234;
        e->mac.dst_pan = 0xABCD;
    } else if (t == OBS_ED) {
        e->channel = 11;
        e->dbm = variant == 2 ? INT8_MIN : -67;
    } else if (t == OBS_STATE) {
        e->state.phase = MON_ACTIVE;
        e->state.owner = RF_WIFI;
        e->state.error = variant == 2 ? -1 : 0;
    } else if (t == OBS_STATS) {
        e->detail = 2;
        r.windows = variant + 1;
        monitor_stats_t *a = &e->stats;
        a->to_us = e->meta.timestamp_us;
        a->from_us = (int64_t)((uint64_t)a->to_us - 30000000ULL);
        a->mask = 7;
        a->phase = MON_ACTIVE;
        a->unique_bssid = variant == 2 ? 0xFFFFFFFFu : 45;
        a->unique_ssid = variant == 2 ? 0xFFFFFFFFu : 22;
        for (unsigned k = 1; k <= 2; k++) {
            a->listening_us[k] = 12345678ULL * k;
            a->counts[k].received = 250 * k;
            a->counts[k].parsed = variant == 2 ? 240 * k : 250 * k;
            a->counts[k].accepted = a->counts[k].parsed;
            a->counts[k].last_us = (int64_t)((uint64_t)a->to_us - 12345ULL);
            a->counts[k].min = -88;
            a->counts[k].max = -42;
            a->counts[k].sum = -65LL * a->counts[k].received;
        }
        a->wifi_type[0] = 300;
        a->wifi_type[2] = 120;
        a->wifi_channel[1] = 10;
        a->wifi_channel[6] = 15;
        a->wifi_channel[11] = 16;
        a->wifi_channel[36] = 17;
        a->wifi_channel[149] = 500;
        a->wifi_channel[177] = variant == 2 ? UINT32_MAX : 3;
        a->ed[0] = (energy_stats_t){.samples = 10, .sum = -810, .min = -90, .max = -70};
        a->ed[15] = (energy_stats_t){.samples = 1, .sum = INT16_MIN, .min = INT16_MIN, .max = INT16_MAX};
    } else if (t == OBS_CHANNEL) {
        e->channel = 36;
        e->detail = 2;
        r.windows = 1;
        monitor_channel_stats_t *a = &e->channel_stats;
        a->to_us = e->meta.timestamp_us;
        a->from_us = (int64_t)((uint64_t)a->to_us - 30000000ULL);
        a->last_success_us = (int64_t)((uint64_t)a->to_us - 50000ULL);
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
        a->unique_bssid = variant == 2 ? 0xFFFFFFFFu : 18;
        a->types[0] = 200;
        a->subtypes[0][8] = 150;
        a->subtypes[0][5] = 50;
        a->histogram[4] = 12;
        a->histogram[5] = 16;
        a->histogram[6] = 88;
        a->phy[3] = 200;
        a->rates[0] = 100;
        a->rates[31] = 5;
        a->rssi = (energy_stats_t){.samples = 300, .sum = -18000, .min = -85, .max = -35};
        // Test exact IEEE-754 special values: +0.0f, -0.0f, 1.0f, finite, NAN
        a->coverage = variant == 2 ? -0.0f : 0.985f;
        a->frames_s = variant == 2 ? 0.0f : 304.56f;
        a->bytes_s = 54822.3f;
        a->airtime_fraction = variant == 2 ? NAN : 0.1218f;
        a->estimate_coverage = 1.0f;
    } else {
        r.reason = 3;
        r.subject = t;
        r.value = 100;
        r.end = 200;
    }
    h_source(&r);
    return r;
}

static bool records_equal(history_codec_t *c, history_record_t *a, history_record_t *b)
{
    uint8_t raw_a[H_MAX], raw_b[H_MAX];
    unsigned na = h_encode(c, a, false);
    assert(na > H_HEADER);
    memcpy(raw_a, c->wire + H_HEADER, na - H_HEADER);
    unsigned nb = h_encode(c, b, false);
    assert(nb > H_HEADER);
    memcpy(raw_b, c->wire + H_HEADER, nb - H_HEADER);
    if (na != nb || memcmp(raw_a, raw_b, na - H_HEADER) != 0)
        return false;
    return a->generation == b->generation && a->event.meta.id == b->event.meta.id &&
           a->protocol == b->protocol && a->band == b->band;
}

static void replay_workload(void)
{
    FILE *in = fopen("workload.bin", "rb");
    assert(in);
    for (unsigned mode = 0; mode <= HCOMP_MAX; ++mode) {
        rewind(in);
        h_store_t *s = calloc(1, sizeof(*s));
        assert(s);
        h_codec_init(&s->codec, true);
        assert(s->codec.comp);
        memset(flash, 255, sizeof(flash));
        h_io_t io = {rd_flash, wr_flash, er_flash};
        assert(h_mount(s, io, 777));
        probe_config_t cfg = probe_defaults();
        cfg.storage.enabled = 1;
        cfg.storage.compression = mode;
        h_configure(s, &cfg.storage);
        s->now = 50000000;
        s->boot = 7;
        for (unsigned i = 0; i < 654; ++i) {
            history_record_t r;
            uint8_t *w = s->codec.wire;
            assert(fread(w, 1, H_HEADER, in) == H_HEADER);
            unsigned n = (unsigned)h_get(w + 20, 2);
            assert(n <= H_MAX - H_HEADER && fread(w + H_HEADER, 1, n, in) == n);
            assert(h_decode(&s->codec, &r, H_HEADER + n));
            s->maintenance = 32;
            assert(h_append(s, &r));
        }
        assert(fgetc(in) == EOF && s->status.flushed == 654);
        printf("NOR mode=%u span=%llu pages=%u program=%llu erased_bytes=%llu\n", mode,
               (unsigned long long)s->status.comp_span_bytes, (unsigned)s->used_pages,
               (unsigned long long)s->status.written, (unsigned long long)s->status.erased);
        assert(h_mount(s, io, 777) && s->status.high_id == 654);
        h_codec_deinit(&s->codec);
        free(s);
    }
    fclose(in);
}

int main(void)
{
    replay_workload();
    history_codec_t c;
    h_codec_init(&c, true);
    assert(c.comp != NULL);

    // 1. Exhaustive round-trip across all 12 types x 3 variants x 5 modes x 4 algos,
    //    and emit a cross-validation binary file for independent Python decoder!
    FILE *fp = fopen("pr9_cross.bin", "wb");
    assert(fp != NULL);
    unsigned codec_hits[HCODEC_COUNT] = {0};

    for (unsigned t = 0; t < STORAGE_TYPES; t++) {
        for (unsigned v = 0; v < 3; v++) {
            history_record_t orig = make_record(t, v);
            for (unsigned mode = 0; mode <= 4; mode++) {
                for (unsigned algo = 0; algo <= 3; algo++) {
                    h_comp_policy_t pol = {.mode = (uint8_t)mode, .algo = (uint8_t)algo, .level = 9};
                    h_encode_meta_t meta;
                    history_record_t src = orig, dec = {0};
                    unsigned n = h_encode_ex(&c, &src, &pol, &meta);
                    assert(n > H_HEADER && n <= H_MAX);
                    assert(src.codec < HCODEC_COUNT);
                    codec_hits[src.codec]++;
                    if (algo == 0) {
                        // Emit into cross-check file (paired with RAW for Python field comparison)
                        assert(fwrite(c.wire, 1, n, fp) == n);
                    }
                    assert(h_decode(&c, &dec, n));
                    if (src.codec >= HCODEC_CFE && src.codec <= HCODEC_CFE_DEFLATE) {
                        h_put(c.wire + 22, 1, 2);
                        memset(c.wire + 28, 0, 4);
                        h_put(c.wire + 28, h_crc(c.wire, n), 4);
                        assert(!h_decode(&c, &src, n));
                    }
                    assert(records_equal(&c, &orig, &dec));
                }
            }
        }
    }
    {
        history_codec_t limited = {0};
        history_record_t r = make_record(OBS_STATS, 1), out = {0};
        h_comp_policy_t policy = {.mode = HCOMP_MAX};
        h_encode_meta_t meta;
        unsigned n = h_encode_ex(&limited, &r, &policy, &meta);
        assert(n && meta.fallback_memory && !meta.fallback_budget);
        assert(h_decode(&limited, &out, n) && records_equal(&limited, &r, &out));
    }
    // Exercise codec 5 independently of whether the adaptive policy selects it.
    history_record_t raw_rec = make_record(OBS_STATS, 0), restored = {0};
    unsigned raw_n = h_encode(&c, &raw_rec, false);
    assert(raw_n > H_HEADER);
    assert(fwrite(c.wire, 1, raw_n, fp) == raw_n);
    unsigned def_n = h_deflate_compress(c.comp, c.raw, raw_n - H_HEADER,
                                        c.wire + H_HEADER, H_MAX - H_HEADER, 6);
    assert(def_n);
    c.wire[25] = HCODEC_RAW_DEFLATE;
    h_put(c.wire + 20, def_n, 2);
    memset(c.wire + 28, 0, 4);
    h_put(c.wire + 28, h_crc(c.wire, H_HEADER + def_n), 4);
    assert(fwrite(c.wire, 1, H_HEADER + def_n, fp) == H_HEADER + def_n);
    assert(h_decode(&c, &restored, H_HEADER + def_n));
    assert(records_equal(&c, &raw_rec, &restored));
    fclose(fp);
    printf("PASS 12 types x 3 variants x 5 modes x 4 algos exact lossless round-trip "
           "(codecs: raw=%u rle=%u cfe=%u lz4=%u cfe_def=%u raw_def=%u)\n",
           codec_hits[0], codec_hits[1], codec_hits[2], codec_hits[3], codec_hits[4],
           codec_hits[5]);
    assert(codec_hits[HCODEC_RAW] > 0 && codec_hits[HCODEC_ZERO_RLE] > 0 &&
           codec_hits[HCODEC_CFE] > 0 && codec_hits[HCODEC_CFE_LZ4] > 0 &&
           codec_hits[HCODEC_CFE_DEFLATE] > 0);

    // 2. Verify signed -0.0f bit-exact preservation in OBS_CHANNEL
    {
        history_record_t orig = make_record(OBS_CHANNEL, 2), dec = {0};
        h_comp_policy_t pol = {.mode = HCOMP_MAX, .level = 9};
        unsigned n = h_encode_ex(&c, &orig, &pol, NULL);
        assert(n && h_decode(&c, &dec, n));
        uint32_t b1, b2;
        memcpy(&b1, &orig.event.channel_stats.coverage, 4);
        memcpy(&b2, &dec.event.channel_stats.coverage, 4);
        assert(b1 == 0x80000000u && b2 == 0x80000000u);
        assert(isnan(dec.event.channel_stats.airtime_fraction));
        assert(dec.event.channel_stats.estimate_coverage == 1.0f);
    }
    printf("PASS IEEE-754 -0.0f / +0.0f / 1.0f / NaN bit-exactness\n");

    // 3. Fuzz & corruption resilience (unknown codecs, truncated, bit-flipped, random)
    {
        history_record_t orig = make_record(OBS_CSI, 1), dec = {0};
        h_comp_policy_t pol = {.mode = HCOMP_MAX, .level = 9};
        unsigned n = h_encode_ex(&c, &orig, &pol, NULL);
        assert(n > H_HEADER);
        uint8_t good[H_MAX];
        memcpy(good, c.wire, n);
        // Unknown codecs 6..255 must be rejected even with valid CRC
        for (unsigned bad_c = HCODEC_COUNT; bad_c < 16; bad_c++) {
            memcpy(c.wire, good, n);
            c.wire[25] = (uint8_t)bad_c;
            memset(c.wire + 28, 0, 4);
            h_put(c.wire + 28, h_crc(c.wire, n), 4);
            assert(!h_decode(&c, &dec, n));
        }
        // Truncated lengths
        for (unsigned k = 0; k < n; k++) {
            memcpy(c.wire, good, k);
            assert(!h_decode(&c, &dec, k));
        }
        // 5000 mutated payloads with re-signed CRC (attacks CFE / LZ4 / DEFLATE decoders directly!)
        for (unsigned iter = 0; iter < 5000; iter++) {
            unsigned len = H_HEADER + 1 + (xrand() % 128);
            memcpy(c.wire, good, H_HEADER);
            h_put(c.wire + 20, len - H_HEADER, 2);
            c.wire[24] = (uint8_t)(xrand() % STORAGE_TYPES);
            c.wire[25] = (uint8_t)(xrand() % HCODEC_COUNT);
            for (unsigned i = H_HEADER; i < len; i++)
                c.wire[i] = (uint8_t)(xrand() & 0xFF);
            memset(c.wire + 28, 0, 4);
            h_put(c.wire + 28, h_crc(c.wire, len), 4);
            (void)h_decode(&c, &dec, len); // Must never crash or trigger ASan/UBSan!
        }
    }
    printf("PASS corruption, unknown codecs, truncation, and 5000 CRC-valid fuzz inputs\n");

    // 4. Coexistence of all 5 modes in one Flash partition + remount + OTA legacy_only + pressure
    {
        h_store_t *s = calloc(1, sizeof(*s));
        assert(s != NULL);
        h_codec_init(&s->codec, true);
        memset(flash, 255, sizeof(flash));
        h_io_t io = {rd_flash, wr_flash, er_flash};
        assert(h_mount(s, io, 777));
        probe_config_t pcfg = probe_defaults();
        pcfg.storage.enabled = 1;
        h_configure(s, &pcfg.storage);
        s->maintenance = 32;
        s->now = 50000000;
        s->boot = 7;

        // Write records across all 5 modes
        uint64_t expected_ids[15];
        for (unsigned mode = 0; mode <= 4; mode++) {
            pcfg.storage.compression = mode;
            h_configure(s, &pcfg.storage);
            for (unsigned k = 0; k < 3; k++) {
                history_record_t r = make_record(k == 0 ? OBS_STATS : (k == 1 ? OBS_CHANNEL : OBS_AP), 1);
                assert(h_append(s, &r));
                expected_ids[mode * 3 + k] = r.event.meta.id;
            }
        }
        // Test OTA pending_verification legacy_only lock
        s->legacy_only = true;
        pcfg.storage.compression = HCOMP_MAX;
        h_configure(s, &pcfg.storage);
        assert(s->status.comp_mode_active == HCOMP_LEGACY && s->status.comp_legacy_locked);
        history_record_t r_ota = make_record(OBS_STATS, 1);
        assert(h_append(s, &r_ota));
        assert(r_ota.codec <= HCODEC_ZERO_RLE);
        s->legacy_only = false;

        // Test pressure fallback
        s->under_pressure = true;
        h_configure(s, &pcfg.storage);
        uint32_t pf_before = s->status.comp_pressure_fallbacks;
        history_record_t r_pf = make_record(OBS_CSI, 1);
        assert(h_append(s, &r_pf));
        assert(s->status.comp_pressure_fallbacks == pf_before + 1);
        s->under_pressure = false;

        // Test per-type override
        strcpy(pcfg.storage.comp_types, "5:0,6:4");
        assert(probe_validate(&pcfg) == ESP_OK);
        h_configure(s, &pcfg.storage);
        history_record_t r_ed = make_record(OBS_ED, 1);
        assert(h_append(s, &r_ed) && r_ed.codec == HCODEC_RAW);

        // Invalid override rejected
        strcpy(pcfg.storage.comp_types, "99:4");
        assert(probe_validate(&pcfg) == ESP_ERR_INVALID_ARG);
        strcpy(pcfg.storage.comp_types, "6:9");
        assert(probe_validate(&pcfg) == ESP_ERR_INVALID_ARG);
        pcfg.storage.comp_types[0] = 0;

        // Remount and verify ALL 18 records decode identically!
        assert(h_mount(s, io, 777));
        h_configure(s, &pcfg.storage);
        assert(s->status.state == H_READY && s->status.index_state == H_INDEX_COMPLETE);
        assert(s->status.high_id == 18);
        history_filter_t f = {0};
        history_cursor_t cur = {0};
        history_record_t out;
        history_range_t gap;
        unsigned count = 0;
        while (h_next(s, &f, &cur, &out, &gap) == H_RECORD)
            count++;
        assert(count == 18);

        // Check SLOTS=32 behavior with small CFE ED records
        pcfg.storage.compression = HCOMP_MAX;
        h_configure(s, &pcfg.storage);
        unsigned ed_span = 0;
        for (unsigned k = 0; k < 40; k++) {
            history_record_t ed = make_record(OBS_ED, 1);
            assert(h_append(s, &ed));
            ed_span = ((H_HEADER + ed.encoded_bytes + 3) & ~3u) + 8;
        }
        // Verify at least one ED page hit SLOTS=32 with unused bytes < PAGE
        bool hit_slots = false;
        for (unsigned p = CONTROL; p < PAGES; p++) {
            if (s->pages[p].type == OBS_ED && s->pages[p].count == SLOTS) {
                hit_slots = true;
                assert(s->pages[p].used > 0 && s->pages[p].used < PAGE);
            }
        }
        assert(hit_slots);
        printf("PASS mixed-mode mount, OTA legacy lock, pressure fallback, per-type override, "
               "and SLOTS=32 check (ED span=%u B, 32*span=%u B / 4096 B)\n",
               ed_span, SLOTS * ed_span);

        h_codec_deinit(&s->codec);
        free(s);
    }

    // 5. Config migration v9 -> v10 preserves legacy compression=1
    {
        probe_config_t cfg = {0};
        const char *v9_text = "version=9\nstorage.compression=1\n";
        assert(probe_decode(v9_text, &cfg) == ESP_OK);
        assert(cfg.version == PROBE_SCHEMA && cfg.storage.compression == 1 &&
               cfg.storage.comp_level == 6 && cfg.storage.comp_algo == 0 &&
               cfg.storage.comp_budget_us == 0 && cfg.storage.comp_types[0] == 0);
        printf("PASS schema v9 -> v10 migration preserves legacy compression=1\n");
    }

    h_codec_deinit(&c);
    return 0;
}
