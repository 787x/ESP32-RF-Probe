#include "history_fixture.h"
#include "history_summary.h"
#include "history_codec.h"

static h_store_t store;
static history_record_t src[H_ROWS], *batch[H_ROWS];
static unsigned reads;
static bool read_count(unsigned off, void *dst, unsigned n)
{
    reads++;
    return rd_flash(off, dst, n);
}
static h_io_t io = {read_count, wr_flash, er_flash};

static unsigned visited;
static void visit(void *context, const history_record_t *r)
{
    summary_add(context, r);
    visited++;
}

static void sweep(history_filter_t filter, unsigned expect)
{
    history_cursor_t c = {0};
    history_range_t gap;
    summary_table_t *t = calloc(1, sizeof(*t) + 128 * sizeof(summary_group_t));
    assert(t);
    t->options = (summary_options_t){
        .filter = filter, .type = true, .channel = true, .seconds = 60, .capacity = 128};
    unsigned n = 0;
    reads = 0;
    for (;;) {
        history_result_t rc = h_next(&store, &filter, &c, &store.next, &gap);
        if (rc == H_END)
            break;
        if (rc == H_MORE || rc == H_GAP)
            continue;
        assert(rc == H_RECORD);
        summary_add(t, &store.next);
        n++;
    }
    assert(n == expect && !t->overflow);
    summary_table_t *copy = calloc(1, sizeof(*copy) + 128 * sizeof(summary_group_t));
    assert(copy);
    copy->options = t->options;
    c = (history_cursor_t){0};
    visited = 0;
    unsigned ordinary_reads = reads;
    reads = 0;
    for (;;) {
        history_result_t rc = h_visit(&store, &filter, &c, &gap, visit, copy);
        if (rc == H_END)
            break;
        assert(rc == H_MORE || rc == H_GAP);
    }
    assert(visited == n && copy->count == t->count && reads <= ordinary_reads + 1);
    assert(!memcmp(copy->groups, t->groups, t->count * sizeof(summary_group_t)));
    free(copy);
    printf("scan %u %u %u\n", n, reads, t->count);
    for (unsigned i = 0; i < t->count; i++) {
        summary_group_t *g = &t->groups[i];
        printf("group %u %llu %u %llu %.0f %llu %llu %llu %.0f %u\n", g->key.type,
               (unsigned long long)g->key.bucket, g->records, (unsigned long long)g->ed.n,
               g->ed.sum, (unsigned long long)g->listen, (unsigned long long)g->frames,
               (unsigned long long)g->signal.n, g->signal.sum, g->rejected);
    }
    free(t);
}

static void normalized(void)
{
    FILE *in = fopen("normalized.bin", "rb");
    assert(in);
    summary_table_t *table = calloc(1, sizeof(*table) + 64 * sizeof(summary_group_t));
    assert(table);
    table->options.type = true;
    table->options.capacity = 64;
    for (unsigned i = 0; i < 654; i++) {
        uint8_t *wire = store.codec.wire;
        assert(fread(wire, 1, H_HEADER, in) == H_HEADER);
        unsigned n = h_get(wire + 20, 2);
        assert(n <= H_MAX - H_HEADER && fread(wire + H_HEADER, 1, n, in) == n);
        assert(h_decode(&store.codec, &store.next, n + H_HEADER));
        summary_add(table, &store.next);
    }
    assert(!table->overflow);
    for (unsigned i = 0; i < table->count; i++) {
        summary_group_t *g = table->groups + i;
        printf("normalized %u %llu %u %lld %lld %llu %.0f\n", g->key.type,
               (unsigned long long)g->key.boot, g->records, (long long)g->first, (long long)g->last,
               (unsigned long long)g->signal.n, g->signal.sum);
    }
    free(table);
    fclose(in);
}

int main(void)
{
    memset(flash, 255, sizeof flash);
    h_codec_init(&store.codec, true);
    normalized();
    assert(h_mount(&store, io, 777));
    probe_config_t cfg = probe_defaults();
    cfg.storage.enabled = 1;
    cfg.storage.compression = HCOMP_BALANCED;
    cfg.storage.block_bytes = 0;
    h_configure(&store, &cfg.storage);
    for (int i = 0; i < 4; i++) {
        history_record_t r = make_record(OBS_CHANNEL, 1);
        monitor_channel_stats_t *ch = &r.event.channel_stats;
        ch->listen_us = 100000 * (i + 1);
        ch->frames = ch->estimated = 10 + i;
        ch->rssi =
            (energy_stats_t){.samples = i + 1, .sum = -(i + 1) * (40 + i), .min = -60, .max = -30};
        ch->dropped = i == 3;
        assert(h_append(&store, &r));
    }
    cfg.storage.block_bytes = 4096;
    h_configure(&store, &cfg.storage);
    for (unsigned i = 0; i < 81920; i += H_ROWS) {
        for (unsigned j = 0; j < H_ROWS; j++) {
            batch[j] = &src[j];
            src[j] = make_record(OBS_ED, 1);
            src[j].event.meta.timestamp_us = (i + j) * 10000LL;
            src[j].event.dbm = -90 + (int)((i + j) % 50);
            src[j].event.sequence = i + j + 1;
        }
        assert(h_append_batch(&store, batch, H_ROWS) == H_ROWS);
    }
    assert(h_mount(&store, io, 777));
    h_configure(&store, &cfg.storage);
    assert(h_protect(&store, (history_range_t){1, 2}, true));
    assert(h_erase_record(&store, 6) && store.removals);
    sweep((history_filter_t){0}, 81923);
    sweep((history_filter_t){.types = 1 << OBS_ED, .since_us = 60000000, .until_us = 120000000},
          6000);
    sweep((history_filter_t){.types = 1 << OBS_AP}, 0);
    assert(!reads);
    summary_table_t *t = calloc(1, sizeof(*t) + 2 * sizeof(summary_group_t));
    assert(t);
    t->options = (summary_options_t){.capacity = 2, .device = true, .type = true};
    history_record_t r = make_record(OBS_AP, 1);
    summary_add(t, &r);
    r.event.wifi.width_mhz = 40;
    summary_add(t, &r);
    r.event.sequence = 0;
    summary_add(t, &r);
    assert(t->groups[0].snapshots == 1 && t->groups[0].signal.n == 2 && t->groups[0].changes == 1);
    r.event.meta.revision++;
    summary_add(t, &r);
    r.event.meta.boot_id++;
    summary_add(t, &r);
    assert(t->count == 2 && t->overflow == 1);
    memset(t, 0, sizeof(*t) + 2 * sizeof(summary_group_t));
    t->options.capacity = 2;
    r = make_record(OBS_CHANNEL, 1);
    r.rolled = true;
    r.windows = 9;
    summary_add(t, &r);
    assert(t->groups[0].valid == 9 && t->groups[0].frames == 300 && t->groups[0].rolled == 1);
    assert(t->groups[0].rate_us[9] == 985000);
    r.storage_missing = 12;
    r.event.channel_stats.listen_us = 0;
    summary_add(t, &r);
    summary_add(t, &r);
    assert(t->groups[0].storage_peak == 12 && t->groups[0].rejected == 2 &&
           t->groups[0].valid == 9 && t->groups[0].frames == 300);
    memset(t, 0, sizeof(*t) + 2 * sizeof(summary_group_t));
    t->options = (summary_options_t){.capacity = 2,
                                     .type = true,
                                     .split = true,
                                     .filter = {.utc = true,
                                                .protocol = RF_ED,
                                                .channel = 11,
                                                .session = 3,
                                                .revision = 12,
                                                .since_us = 1000000,
                                                .until_us = 3000000},
                                     .seconds = 1};
    r = make_record(OBS_ED, 1);
    h_source(&r);
    for (int i = 3; i >= 0; i--) {
        r.event.meta.wall_us = i * 1000000;
        if (h_match(&r, &t->options.filter))
            summary_add(t, &r);
    }
    assert(t->count == 2 && t->groups[0].key.bucket == 2000000 &&
           t->groups[1].key.bucket == 1000000 && t->groups[1].key.revision == 12);
    r.event.meta.wall_us = 2000000;
    r.event.meta.wall_time_valid = false;
    assert(!h_match(&r, &t->options.filter));
    memset(t, 0, sizeof(*t) + 2 * sizeof(summary_group_t));
    t->options = (summary_options_t){.capacity = 2, .type = true, .device = true};
    r = make_record(OBS_BLE, 1);
    summary_add(t, &r);
    r.event.ble.addr_type++;
    summary_add(t, &r);
    assert(t->count == 2 && t->groups[0].signal.n == 1);
    memset(t, 0, sizeof(*t) + 2 * sizeof(summary_group_t));
    t->options.capacity = 2;
    r = make_record(OBS_STATS, 1);
    summary_add(t, &r);
    assert(t->groups[0].received[1] == 250 && !t->groups[0].listen);
    free(t);
    h_codec_deinit(&store.codec);
}
