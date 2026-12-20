#include "history_fixture.h"
#include <time.h>

static h_store_t store;
static history_record_t corpus[654], source[H_ROWS], *batch[H_ROWS];
static int limit = -1;
static unsigned cost;
static bool cut(unsigned *n)
{
    cost += *n;
    if (limit < 0)
        return false;
    if ((unsigned)limit < *n) {
        *n = limit;
        limit = 0;
        return true;
    }
    limit -= *n;
    return false;
}
static bool write_cut(unsigned off, const void *p, unsigned n)
{
    bool fail = cut(&n);
    return wr_flash(off, p, n) && !fail;
}
static bool erase_cut(unsigned i)
{
    unsigned n = PAGE;
    bool fail = cut(&n);
    memset(flash + i * PAGE, 255, n);
    return !fail;
}
static h_io_t io = {rd_flash, write_cut, erase_cut};

static void reset(unsigned mode, unsigned target, unsigned quota)
{
    memset(flash, 255, sizeof(flash));
    assert(h_mount(&store, io, 777));
    probe_config_t cfg = probe_defaults();
    cfg.storage.enabled = true;
    cfg.storage.compression = mode;
    cfg.storage.block_bytes = target;
    cfg.storage.quota_bytes = quota;
    h_configure(&store, &cfg.storage);
    store.maintenance = 32;
}
static void fill(unsigned t, unsigned variant)
{
    for (unsigned j = 0; j < H_ROWS; j++) {
        batch[j] = &source[j];
        source[j] = make_record(t, variant);
        source[j].event.meta.timestamp_us += j * 100;
        source[j].event.sequence = j == 2 ? UINT64_MAX : 100 + j;
        source[j].event.window_id = j == 3 ? UINT64_MAX : 10 + j;
    }
}
static bool lookup(uint64_t id, history_record_t *r)
{
    history_filter_t f = {.from = id, .to = id};
    history_cursor_t cur = {0};
    history_range_t gap;
    history_result_t rc = h_next(&store, &f, &cur, r, &gap);
    assert(rc == H_RECORD || rc == H_GAP || rc == H_END);
    return rc == H_RECORD;
}

static void cross(void)
{
    FILE *raw = fopen("raw.bin", "wb"), *pages = fopen("data.bin", "wb");
    assert(raw && pages);
    reset(4, H_INPUT, PROBE_HISTORY_BYTES);
    for (unsigned t = 0; t < STORAGE_TYPES; t++) {
        for (unsigned v = 0; v < 3; v++) {
            fill(t, v);
            store.config.comp_algo = v + 1;
            uint64_t first = store.status.high_id + 1;
            unsigned count = h_append_batch(&store, batch, 8);
            assert(count >= 2);
            for (unsigned j = 0; j < count; j++) {
                history_record_t r;
                source[j].event.meta.id = first + j;
                source[j].generation = 777;
                assert(lookup(first + j, &r));
                assert(records_equal(&store.codec, &source[j], &r));
                unsigned n = h_encode(&store.codec, &source[j], false);
                assert(fwrite(store.codec.wire, 1, n, raw) == n);
            }
        }
    }
    for (unsigned i = 0; i < store.used_pages; i++) {
        unsigned k = store.occupied[i];
        assert(store.pages[k].hr4);
        assert(fwrite(flash + k * PAGE, 1, PAGE, pages) == PAGE);
    }
    fclose(raw);
    fclose(pages);
    assert(h_mount(&store, io, 1));
    h_space(&store);
    assert(store.status.block_count == 36 && store.status.block_rows == store.status.high_id);
    puts("PASS HR4 canonical cross-check, 12 types x 3 backends");
}

static void malformed(void)
{
    reset(4, 4096, PROBE_HISTORY_BYTES);
    fill(OBS_ED, 1);
    for (unsigned j = 0; j < 3; j++)
        assert(h_append_batch(&store, batch, 8) == 8);
    unsigned i = store.head;
    unsigned start = i * PAGE + store.pages[i].unit[1].start_word*4;
    unsigned n = H_HEADER + h_get(flash + start + 20, 2);
    uint8_t temp[PAGE];
    for (unsigned j = 0; j < 5000; j++) {
        memcpy(temp, flash + start, n);
        unsigned byte = xrand() % n;
        temp[byte] ^= 1u << (xrand() % 8);
        if (j & 1) {
            memset(temp + 28, 0, 4);
            h_put(temp + 28, h_crc(temp, n), 4);
        }
        bool ok = h_unpack(&store, temp, n, start);
        if (!(j & 1))
            assert(!ok);
        if (ok)
            assert(store.block.count && store.block.count <= H_ROWS);
    }
    unsigned fields[] = {0, 3, 20, 21, 22, 25, 26, 27, 28, 32};
    for (unsigned k = 0; k < sizeof(fields) / sizeof(*fields); k++) {
        flash[start + fields[k]] ^= 128;
        assert(!h_mount(&store, io, 1) && store.status.index_state == H_INDEX_PARTIAL);
        history_record_t r;
        assert(lookup(1, &r) && lookup(24, &r));
        assert(!h_append(&store, &source[0]));
        flash[start + fields[k]] ^= 128;
    }
    // A corrupt length can land exactly on the next block's valid commit.
    h_put(flash + start + 20, store.pages[i].used - (start % PAGE) - H_HEADER - 8, 2);
    assert(!h_mount(&store, io, 1) && store.status.index_state == H_INDEX_PARTIAL);
    assert(store.status.count[OBS_ED] == 16);
    for (unsigned id = 17; id <= 24; id++) {
        history_record_t r;
        assert(lookup(id, &r) && r.event.meta.id == id);
    }
    puts("PASS HR4 5000 fuzz mutations and read-only middle block salvage");
}

static void reclaim_order(void)
{
    reset(4, 4096, 4096);
    strcpy(store.config.order, "25");
    fill(OBS_ED, 1);
    for (unsigned i = 1; i <= 17; i++) {
        for (unsigned j = 0; j < H_ROWS; j++)
            source[j].event.meta.boot_id = i;
        assert(h_append_batch(&store, batch, H_ROWS) == H_ROWS);
        if (i == 1)
            assert(h_ack(&store, 0, 31));
    }
    history_victim_t v;
    assert(h_victim(&store, OBS_ED, &v) && v.reason == 2 && v.ids.first == 1 && v.ids.last == 31);
    source[0].event.meta.boot_id = 18;
    assert(h_append_batch(&store, batch, 1));
    assert(store.status.evicted[2] == 31 && !store.status.evicted[5]);
    assert(h_mount(&store, io, 1));
    history_record_t r;
    assert(!lookup(31, &r) && lookup(32, &r) && lookup(545, &r));
    puts("PASS partial ACK eviction before oldest");
}

static void sparse_limits(void)
{
    for (unsigned first = 30; first <= 32; first++) {
        reset(4, 4096, 4096);
        strcpy(store.config.order, "5");
        fill(OBS_ED, 1);
        for (unsigned i = 1; i <= 17; i++) {
            for (unsigned j = 0; j < H_ROWS; j++)
                source[j].event.meta.boot_id = i;
            assert(h_append_batch(&store, batch, H_ROWS) == H_ROWS);
        }
        assert(h_protect(&store, (history_range_t){first, 544}, true));
        store.config.limit_kib = first == 32 ? 5 : 0;
        uint64_t written = store.status.written;
        history_victim_t v;
        assert(h_victim(&store, OBS_ED, &v) && v.reason == 5 && v.ids.first == 1 &&
               v.ids.last == first - 1 && store.status.written == written);
        source[0].event.meta.boot_id = 18;
        bool success = first == 31;
        assert(h_append_batch(&store, batch, 1) == success);
        if (!success) {
            assert(store.status.written == written && !store.status.migration_program);
            assert(first == 32 ? store.status.write_limited : store.status.full);
        }
        assert(h_mount(&store, io, 1));
        history_record_t r;
        assert(store.status.count[OBS_ED] == (success ? 515 : 544));
        for (unsigned id = 1; id <= 544; id++) {
            assert(lookup(id, &r) == (!success || id >= first));
            if (id >= first)
                assert(r.protected_record);
        }
        assert(lookup(545, &r) == success);
    }
    puts("PASS sparse preview, quota and program budget after remount");
}

static void full_partition(void)
{
    reset(4, 4096, PROBE_HISTORY_BYTES);
    strcpy(store.config.order, "5");
    fill(OBS_ED, 1);
    for (unsigned i = 1; i < PAGES - CONTROL; i++) {
        for (unsigned j = 0; j < H_ROWS; j++)
            source[j].event.meta.boot_id = i;
        assert(h_append_batch(&store, batch, H_ROWS) == H_ROWS);
    }
    uint64_t last = store.status.high_id;
    assert(store.free_pages == 1 && h_protect(&store, (history_range_t){1, last - 31}, true));
    uint64_t written = store.status.written;
    source[0].event.meta.boot_id++;
    assert(!h_append_batch(&store, batch, 1) && store.status.full);
    assert(store.status.written == written && store.status.count[OBS_ED] == last);
    assert(h_mount(&store, io, 1));
    history_record_t r;
    assert(store.status.count[OBS_ED] == last && lookup(last, &r));
    puts("PASS full partition preserves survivors on incompatible append");
}

static void faults(void)
{
    static uint8_t saved[(CONTROL + 4) * PAGE];
    reset(4, 4096, PROBE_HISTORY_BYTES);
    fill(OBS_ED, 1);
    assert(h_append_batch(&store, batch, 32) == 32);
    assert(h_append_batch(&store, batch, 32) == 32 && store.used_pages == 1);
    history_range_t lock = {2, 2};
    assert(h_protect(&store, lock, true) && !h_erase_record(&store, 2));
    assert(h_ack(&store, 0, 45) && h_ack(&store, 1, 20));
    assert(h_erase_record(&store, 3));
    FILE *partition = fopen("partition.bin", "wb");
    assert(partition && fwrite(flash, 1, sizeof(flash), partition) == sizeof(flash));
    fclose(partition);
    // The second migration checkpoint must rotate the control sector.
    for (unsigned j = 0; j < 11; j++)
        assert(h_ack(&store, 2, j + 1));
    for (unsigned j = 0; j < 240; j++)
        assert(h_protect(&store, (history_range_t){60, 60}, !(j % 2)));
    assert(store.serial == 255);
    storage_config_t cfg = store.config;
    cfg.ack_mask = 3;
    strcpy(cfg.order, "5");
    memcpy(saved, flash, sizeof(saved));
    for (unsigned phase = 0; phase < 3; phase++) {
        unsigned end = 0;
        for (unsigned x = 0; x <= end;
             x += ((x > 600 && x < 4000) || (x > 5000 && x + 256 < end)) ? 256 : 1) {
            memcpy(flash, saved, sizeof(saved));
            assert(h_mount(&store, io, 1));
            cfg.quota_bytes = phase == 2 ? store.status.live : PROBE_HISTORY_BYTES;
            h_configure(&store, &cfg);
            store.maintenance = 3;
            limit = x ? (int)x - 1 : -1;
            cost = 0;
            unsigned done =
                phase == 1 ? h_erase_record(&store, 4) : h_append_batch(&store, batch, 8);
            if (!x) {
                assert(done && (phase != 2 || store.status.migration_program));
                end = cost;
            }
            limit = -1;
            assert(h_mount(&store, io, 1));
            h_configure(&store, &cfg);
            assert(store.status.high_id == 64 || store.status.high_id == 72);
            history_record_t r;
            bool retired = !lookup(1, &r);
            assert(!retired || phase == 2);
            for (unsigned j = 1; j <= 72; j++) {
                bool live = lookup(j, &r);
                if (j == 4 && phase == 1)
                    continue;
                assert(live ==
                       (j <= store.status.high_id && j != 3 && (!retired || j == 2 || j > 64)));
                if (live) {
                    assert(r.event.meta.id == j && r.protected_record == (j == 2));
                    assert(r.archived == (j <= 20));
                    history_record_t expected = source[(j - 1) % H_ROWS];
                    expected.generation = 777;
                    expected.event.meta.id = j;
                    assert(records_equal(&store.codec, &expected, &r));
                }
            }
        }
        printf("PASS NOR phase %u span=%u\n", phase, end);
    }
}

static void rollup_cuts(void)
{
    static uint8_t saved[(CONTROL + 5) * PAGE];
    reset(4, 4096, PROBE_HISTORY_BYTES);
    storage_config_t cfg = store.config;
    cfg.age_s = 1;
    cfg.rollup_s = 3600;
    h_configure(&store, &cfg);
    fill(OBS_CHANNEL, 1);
    for (unsigned j = 0; j < H_ROWS; j++) {
        monitor_event_t *e = &source[j].event;
        e->channel = e->channel_stats.channel = j % 2 ? 44 : 36;
        e->meta.wall_time_valid = false;
        e->meta.timestamp_us = e->channel_stats.to_us = 30000000LL * (1 + j / 2);
        e->channel_stats.from_us = e->meta.timestamp_us - 30000000;
        e->channel_stats.last_success_us = e->meta.timestamp_us;
        e->window_id = source[j].first_window = 1 + j / 2;
    }
    for (unsigned j = 0; j < 32; j += 8)
        assert(h_append_batch(&store, batch + j, 8) == 8);
    assert(store.used_pages == 1);
    memcpy(saved, flash, sizeof(saved));
    unsigned end = 0;
    for (unsigned x = 0; x <= end; x++) {
        memcpy(flash, saved, sizeof(saved));
        assert(h_mount(&store, io, 1));
        h_configure(&store, &cfg);
        store.boot = source[0].event.meta.boot_id;
        store.now = 900000000;
        store.maintenance = 2;
        cost = 0;
        limit = x ? (int)x - 1 : -1;
        bool ok = h_maintain(&store);
        if (!x) {
            assert(ok && store.status.rollups == 1 && store.status.delete_program == 16);
            end = cost;
        }
        limit = -1;
        assert(h_mount(&store, io, 1));
        history_record_t r;
        bool rolled = lookup(33, &r);
        if (rolled)
            assert(r.rolled && r.windows == 16 && r.event.channel == 36 &&
                   r.event.channel_stats.frames == 16 * 300);
        for (unsigned j = 1; j <= 32; j++) {
            bool live = lookup(j, &r);
            assert(live == (!rolled || !(j % 2)));
            if (live)
                assert(r.event.channel == (j % 2 ? 36 : 44));
        }
    }
    puts("PASS mixed Channel rollup redo byte cuts");
}

static void bench(unsigned mode, unsigned target, unsigned rounds, unsigned profile)
{
    reset(mode, target, rounds == 1 ? PROBE_HISTORY_BYTES : 65536);
    probe_config_t preset;
    if (profile) {
        assert(!probe_preset(profile == 1   ? LONG_TERM
                             : profile == 2 ? STATS_ONLY
                                            : STORAGE_BALANCED,
                             &preset));
        preset.storage.compression = mode;
        preset.storage.block_bytes = target;
        preset.storage.quota_bytes = store.config.quota_bytes;
        h_configure(&store, &preset.storage);
    }
    unsigned start = clock();
    for (unsigned loop = 0; loop < rounds; loop++) {
        unsigned pos = 0;
        while (pos < 654) {
            unsigned type = corpus[pos].event.meta.type;
            if (profile && store.rules[type].dest != 2) {
                pos++;
                continue;
            }
            unsigned k = 0;
            while (k < H_ROWS && pos + k < 654 && corpus[pos + k].event.meta.type == type) {
                batch[k] = &corpus[pos + k];
                k++;
            }
            store.maintenance = 32;
            unsigned n = h_append_batch(&store, batch, k);
            assert(n);
            pos += n;
        }
    }
    h_space(&store);
    history_status_t st = store.status;
    unsigned elapsed = clock() - start;
    start = clock();
    assert(h_mount(&store, io, 42));
    unsigned mount = clock() - start;
    h_space(&store);
    assert(st.high_id == store.status.high_id && st.live == store.status.live);
    unsigned live = 0;
    for (unsigned t = 0; t < STORAGE_TYPES; t++)
        live += st.count[t];
    history_filter_t f = {0};
    history_cursor_t c = {0};
    history_range_t gap;
    history_record_t r;
    unsigned read = 0;
    start = clock();
    for (;;) {
        history_result_t rc = h_next(&store, &f, &c, &r, &gap);
        assert(rc != H_ERROR && rc != H_STALE);
        if (rc == H_END)
            break;
        read += rc == H_RECORD;
    }
    assert(read == live);
    printf("BENCH %u,%u,%u,%u,%u,%u,%llu,%llu,%llu,%u,%u,%u,%u,%llu,%llu,%u,%u,%u,%u,%u,%u,%u\n",
           profile, mode, target, rounds, st.flushed, live, (unsigned long long)st.comp_raw_bytes,
           (unsigned long long)st.comp_enc_bytes, (unsigned long long)st.comp_span_bytes,
           store.used_pages, st.occupied, st.block_count, st.block_rows,
           (unsigned long long)st.data_program, (unsigned long long)st.control_program,
           st.data_erases, st.control_erases, st.index_bytes, st.block_cache_bytes, elapsed, mount,
           (unsigned)(clock() - start));
}

int main(void)
{
    setbuf(stdout, NULL);
    h_codec_init(&store.codec, true);
    cross();
    malformed();
    reclaim_order();
    sparse_limits();
    full_partition();
    rollup_cuts();
    faults();
    FILE *in = fopen("workload.bin", "rb");
    assert(in);
    for (unsigned i = 0; i < 654; i++) {
        uint8_t *p = store.codec.wire;
        assert(fread(p, 1, H_HEADER, in) == H_HEADER);
        unsigned n = h_get(p + 20, 2);
        assert(n <= H_MAX - H_HEADER && fread(p + H_HEADER, 1, n, in) == n);
        assert(h_decode(&store.codec, &corpus[i], n + H_HEADER));
    }
    fclose(in);
    for (unsigned profile = 0; profile < 4; profile++) {
        for (unsigned m = 1; m <= 4; m++) {
            bench(m, 0, 1, profile);
            if (m >= 3) {
                for (unsigned target = 512; target <= H_INPUT; target *= 2)
                    bench(m, target, 1, profile);
                bench(m, 0, 12, profile);
                bench(m, m == 3 ? 4096 : 8192, 12, profile);
            }
        }
    }
    h_codec_deinit(&store.codec);
    return 0;
}
