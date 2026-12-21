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

static void corrupt_copy(unsigned page, bool hr4)
{
    h_page_t *p = &store.pages[page];
    assert(p->hr4 == hr4);
    history_filter_t f = {.from = p->first, .to = p->first};
    history_cursor_t cur = {0};
    history_range_t gap;
    h_view_t *v = calloc(1, sizeof(*v) + sizeof(h_image_t));
    assert(v);
    store.view = v;
    v->high = f.to;
    v->after = f.from - 1;
    h_open_view(&store);
    v->capacity = v->count = 1;
    v->source[page] = PAGES;
    v->images[0].index = *p;
    memcpy(v->images[0].data, flash + page * PAGE, PAGE);
    v->images[0].data[4 * p->unit[0].start_word + 28] ^= 1; // CRC in private copy
    unsigned errors = store.status.recovery_errors;
    summary_table_t table = {0};
    assert(h_visit(&store, &f, &cur, &gap, visit, &table) == H_STALE);
    assert(v->stale && !store.block.key && !table.count);
    assert(store.status.state == H_READY && store.status.index_state == H_INDEX_COMPLETE);
    assert(store.status.recovery_errors == errors);
    cur = (history_cursor_t){0};
    assert(h_next(&store, &f, &cur, &store.next, &gap) == H_RECORD);
    assert(store.next.event.meta.id == f.from);
    store.view = NULL;
    free(v);
}

static void sweep(history_filter_t filter, unsigned expect)
{
    history_cursor_t c = {0};
    history_range_t gap;
    summary_table_t *t = calloc(1, sizeof(*t));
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
    summary_table_t *copy = calloc(1, sizeof(*copy));
    assert(copy);
    copy->options = t->options;
    c = (history_cursor_t){0};
    visited = 0;
    store.view = calloc(1, sizeof(h_view_t));
    assert(store.view);
    store.view->high = store.status.high_id;
    unsigned ordinary_reads = reads;
    reads = 0;
    for (;;) {
        history_result_t rc = h_visit(&store, &filter, &c, &gap, visit, copy);
        if (rc == H_END)
            break;
        assert(rc == H_MORE || rc == H_GAP);
    }
    assert(visited == n && copy->count == t->count && reads <= ordinary_reads + 1);
    for (unsigned i = 0; i < t->count; i++)
        assert(!memcmp(summary_group(copy, i), summary_group(t, i), sizeof(summary_group_t)));
    free(store.view);
    store.view = NULL;
    summary_reset(copy);
    free(copy);
    printf("scan %u %u %u\n", n, reads, t->count);
    for (unsigned i = 0; i < t->count; i++) {
        summary_group_t *g = summary_group(t, i);
        printf("group %u %llu %u %llu %.0f %llu %llu %llu %.0f %u\n", g->key.type,
               (unsigned long long)g->key.bucket, g->records, (unsigned long long)g->ed.n,
               g->ed.sum, (unsigned long long)g->listen, (unsigned long long)g->frames,
               (unsigned long long)g->signal.n, g->signal.sum, g->rejected);
    }
    summary_reset(t);
    free(t);
}

static void normalized(void)
{
    FILE *in = fopen("normalized.bin", "rb");
    assert(in);
    summary_table_t *table = calloc(1, sizeof(*table));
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
        summary_group_t *g = summary_group(table, i);
        printf("normalized %u %llu %u %lld %lld %llu %.0f\n", g->key.type,
               (unsigned long long)g->key.boot, g->records, (long long)g->first, (long long)g->last,
               (unsigned long long)g->signal.n, g->signal.sum);
    }
    summary_reset(table);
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
    corrupt_copy(store.by_first[0], false);
    corrupt_copy(store.by_first[1], true);

    // Retire a page during a snapshot, including a pre-existing tombstone.
    h_view_t *v = calloc(1, sizeof(*v) + sizeof(h_image_t));
    assert(v);
    store.view = v;
    v->capacity = 1;
    v->high = store.status.high_id;
    unsigned page = store.by_first[1];
    h_page_t *a = &store.pages[page];
    assert(a->hr4 && a->first == 5);
    store.config.cleanup = 1;
    store.config.mode = 2;
    store.rules[OBS_ED].days = 1;
    store.rules[OBS_ED].min = 0;
    store.maintenance = 4;
    store.boot = a->boot;
    store.now = a->last_us + 2 * 86400LL * 1000000;
    history_filter_t f = {.from=5, .to=36};
    history_cursor_t cursor = {0};
    history_range_t gap;
    summary_table_t *shadow = calloc(1, sizeof(*shadow));
    assert(shadow);
    shadow->options.capacity = 1;
    // A writer may retire an unread page before the worker receives its first time slice.
    v->after = 4;
    h_open_view(&store);
    history_cursor_t live = {0};
    assert(h_maintain(&store));
    assert(v->count == 1 && !a->live && v->images[0].index.first == 5);
    assert(h_next(&store, &f, &live, &store.next, &gap) == H_GAP && gap.last == 36);
    unsigned before_shadow = reads;
    visited = 0;
    for (;;) {
        history_result_t rc = h_visit(&store, &f, &cursor, &gap, visit, shadow);
        if (rc == H_END) break;
        assert(rc == H_MORE || (rc == H_GAP && gap.first == 6 && gap.last == 6));
    }
    assert(visited == 31 && v->after == 36 && reads == before_shadow);
    assert(h_maintain(&store) && v->stale);
    assert(h_visit(&store, &f, &cursor, &gap, visit, shadow) == H_STALE);
    store.view = NULL;
    store.block.key = 0;
    summary_reset(shadow);
    free(shadow);
    free(v);
    summary_table_t *t = calloc(1, sizeof(*t));
    assert(t);
    t->options = (summary_options_t){.capacity = 2, .device = true, .type = true};
    history_record_t r = make_record(OBS_AP, 1);
    t->options.channel = true;
    summary_add(t, &r);
    r.event.wifi.primary++;
    summary_add(t, &r);
    assert(t->count == 2 && summary_group(t, 0)->primary != summary_group(t, 1)->primary);
    r.event.wifi.primary--;
    summary_reset(t);
    t->options = (summary_options_t){.capacity = 2, .device = true, .type = true};
    summary_add(t, &r);
    r.event.wifi.width_mhz = 40;
    summary_add(t, &r);
    r.event.sequence = 0;
    summary_add(t, &r);
    assert(summary_group(t, 0)->snapshots == 1 && summary_group(t, 0)->signal.n == 2 && summary_group(t, 0)->changes == 1);
    r.event.meta.revision++;
    summary_add(t, &r);
    r.event.meta.boot_id++;
    summary_add(t, &r);
    assert(t->count == 2 && t->overflow == 1);
    summary_reset(t);
    // Country IE retention: a later frame without Country IE must not clear g->country.
    t->options = (summary_options_t){.capacity = 4, .device = true, .type = true};
    history_record_t ca = make_record(OBS_AP, 1);
    ca.event.wifi.country[0] = 'C';
    ca.event.wifi.country[1] = 'N';
    ca.event.wifi.country[2] = 'I';
    summary_add(t, &ca);
    ca.event.wifi.country[0] = ca.event.wifi.country[1] = ca.event.wifi.country[2] = 0;
    summary_add(t, &ca);
    assert(t->count == 1 && strcmp(summary_group(t, 0)->country, "CNI") == 0);
    assert(summary_group(t, 0)->country_missing && summary_group(t, 0)->country_count == 1);
    memcpy(ca.event.wifi.country, "usx", 3);
    summary_add(t, &ca);
    summary_add(t, &ca);
    const summary_group_t *cg = summary_group(t, 0);
    assert(cg->country_count == 2 && !strcmp(cg->country, "USX"));
    assert(!strcmp(cg->codes[0], "CNI") && !strcmp(cg->codes[1], "USX"));
    for (int i = 0; i < 3; i++) {
        ca.event.wifi.country[0] = 'A' + i;
        summary_add(t, &ca);
    }
    assert(cg->codes_truncated && cg->country_count == SUMMARY_CODES && !strcmp(cg->country, "CSX"));
    // Country filtering: 2-char base match ("CN" matches "CN " and "CNI", skips "US " and "").
    summary_reset(t);
    t->options = (summary_options_t){.capacity = 4, .device = true, .type = true, .country = "CN"};
    ca = make_record(OBS_AP, 1);
    ca.event.wifi.country[0] = 'C'; ca.event.wifi.country[1] = 'N'; ca.event.wifi.country[2] = ' ';
    summary_add(t, &ca);
    ca.event.wifi.country[0] = 'C'; ca.event.wifi.country[1] = 'N'; ca.event.wifi.country[2] = 'I';
    summary_add(t, &ca);
    ca.event.wifi.country[0] = 'U'; ca.event.wifi.country[1] = 'S'; ca.event.wifi.country[2] = ' ';
    summary_add(t, &ca);
    ca.event.wifi.country[0] = ca.event.wifi.country[1] = ca.event.wifi.country[2] = 0;
    summary_add(t, &ca);
    history_record_t non_ap = make_record(OBS_CHANNEL, 1);
    summary_add(t, &non_ap);
    assert(t->count == 1 && summary_group(t, 0)->records == 2 && t->skipped == 3);
    // Country filtering: 3-char exact match ("CNI" matches "CNI", skips "CN " and "CNO").
    summary_reset(t);
    t->options = (summary_options_t){.capacity = 4, .device = true, .type = true, .country = "CNI"};
    ca.event.wifi.country[0] = 'C'; ca.event.wifi.country[1] = 'N'; ca.event.wifi.country[2] = 'I';
    summary_add(t, &ca);
    ca.event.wifi.country[0] = 'C'; ca.event.wifi.country[1] = 'N'; ca.event.wifi.country[2] = ' ';
    summary_add(t, &ca);
    ca.event.wifi.country[0] = 'C'; ca.event.wifi.country[1] = 'N'; ca.event.wifi.country[2] = 'O';
    summary_add(t, &ca);
    assert(t->count == 1 && summary_group(t, 0)->records == 1 && t->skipped == 2);
    // Country filtering: "NONE" matches empty country, skips "CN ".
    summary_reset(t);
    t->options = (summary_options_t){.capacity = 4, .device = true, .type = true, .country = "NONE"};
    ca.event.wifi.country[0] = ca.event.wifi.country[1] = ca.event.wifi.country[2] = 0;
    summary_add(t, &ca);
    ca.event.wifi.country[0] = 'C'; ca.event.wifi.country[1] = 'N'; ca.event.wifi.country[2] = ' ';
    summary_add(t, &ca);
    assert(t->count == 1 && summary_group(t, 0)->records == 1 && t->skipped == 1);
    summary_reset(t);
    t->options.capacity = 2;
    r = make_record(OBS_CHANNEL, 1);
    history_record_t merged = {.windows = 1, .protocol = RF_WIFI, .first_window = 1,
        .event = {.meta.type = OBS_CHANNEL, .window_id = 1,
                  .channel_stats = {.state = SAMPLE_QUIET, .scope = 1, .planned_us = 1000000,
                                    .listen_us = 1000000, .to_us = 1000000}}};
    for (unsigned i = 2; i <= 3; ++i) {
        history_record_t none = {.windows = 1, .protocol = RF_WIFI, .first_window = i,
            .event = {.meta.type = OBS_CHANNEL, .window_id = i,
                      .channel_stats = {.scope = 1, .state = SAMPLE_NONE,
                                        .from_us = (i-1)*1000000, .to_us = i*1000000}}};
        assert(h_merge(&merged, &none));
    }
    summary_add(t, &merged);
    assert(summary_group(t, 0)->valid == 1 && summary_group(t, 0)->unknown_windows == 2);
    merged.event.channel_stats.scope = 7;
    summary_add(t, &merged);
    assert(summary_group(t, 0)->scopes == 130);
    summary_reset(t);
    t->options.capacity = 2;
    r.rolled = true;
    r.windows = 9;
    summary_add(t, &r);
    assert(summary_group(t, 0)->valid == 1 && summary_group(t, 0)->unknown_windows == 8 && summary_group(t, 0)->frames == 300 && summary_group(t, 0)->rolled == 1);
    assert(summary_group(t, 0)->rate_us[9] == 985000);
    r.storage_missing = 12;
    r.event.channel_stats.listen_us = 0;
    summary_add(t, &r);
    summary_add(t, &r);
    assert(summary_group(t, 0)->storage_peak == 12 && summary_group(t, 0)->rejected == 2 &&
           summary_group(t, 0)->valid == 1 && summary_group(t, 0)->unknown_windows == 8 && summary_group(t, 0)->frames == 300);
    summary_reset(t);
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
    assert(t->count == 2 && summary_group(t, 0)->key.bucket == 2000000 &&
           summary_group(t, 1)->key.bucket == 1000000 && summary_group(t, 1)->key.revision == 12);
    r.event.meta.wall_us = 2000000;
    r.event.meta.wall_time_valid = false;
    assert(!h_match(&r, &t->options.filter));
    summary_reset(t);
    t->options = (summary_options_t){.capacity = 2, .type = true, .device = true};
    r = make_record(OBS_BLE, 1);
    summary_add(t, &r);
    r.event.ble.addr_type++;
    summary_add(t, &r);
    assert(t->count == 2 && summary_group(t, 0)->signal.n == 1);
    summary_reset(t);
    t->options.capacity = 2;
    r = make_record(OBS_STATS, 1);
    summary_add(t, &r);
    assert(summary_group(t, 0)->received[1] == 250 && !summary_group(t, 0)->listen);
    summary_reset(t);
    t->options = (summary_options_t){.capacity=2, .channel=true, .type=true, .device=true};
    r = make_record(OBS_AP, 1);
    r.event.detail = r.event.wifi.has_bssid = true;
    r.event.wifi.bssid[0] = 2;
    r.event.sequence = 1;
    for (int i = 0; i < 3; i++) {
        r.event.wifi.primary = i == 1 ? 40 : 36;
        summary_add(t, &r);
    }
    assert(t->count == 2 && summary_group(t, 0)->changes == 1 && summary_group(t, 1)->changes == 1);
    summary_reset(t);
    free(t);
    h_codec_deinit(&store.codec);
}
