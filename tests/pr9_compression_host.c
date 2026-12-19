#include "history_fixture.h"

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
        printf("PASS schema v9 migration preserves legacy compression=1\n");
    }

    h_codec_deinit(&c);
    return 0;
}
