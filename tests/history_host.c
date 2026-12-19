#include "history_stop.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static unsigned char flash[PROBE_HISTORY_BYTES], backup[PROBE_HISTORY_BYTES];
static int fail_write = -1, fail_read = -1, fail_erase = -1, partial;
static unsigned erases, writes, wear[PAGES];
static uint64_t programmed[2];
static bool read_flash(unsigned off, void *dst, unsigned n)
{
    assert(off + n <= sizeof(flash));
    if (fail_read-- == 0)
        return false;
    memcpy(dst, flash + off, n);
    return true;
}
static bool program(unsigned off, const void *src, unsigned n)
{
    assert(off + n <= sizeof(flash));
    writes++;
    programmed[off >= PAGE * CONTROL] += n;
    bool fail = fail_write-- == 0;
    if (fail && partial < (int)n)
        n = partial;
    for (unsigned i = 0; i < n; i++) {
        unsigned char byte = ((const unsigned char *)src)[i];
        assert((flash[off + i] & byte) == byte);
        flash[off + i] &= byte;
    }
    return !fail;
}
static bool erase(unsigned sector)
{
    assert(sector < PAGES);
    erases++;
    wear[sector]++;
    if (fail_erase-- == 0) {
        memset(flash + sector * PAGE, 255, partial);
        return false;
    }
    memset(flash + sector * PAGE, 255, PAGE);
    return true;
}
static h_io_t io = {read_flash, program, erase};
static h_store_t s;
static storage_config_t cfg;
static history_record_t item(unsigned t, unsigned i)
{
    history_record_t r = {0};
    monitor_event_t *e = &r.event;
    e->meta = (probe_record_meta_t){.type = t,
                                    .schema = t < OBS_COUNT ? 3 : 1,
                                    .boot_id = 7,
                                    .session = 2,
                                    .revision = 3,
                                    .timestamp_us = i * 1000000LL};
    e->detail = t < OBS_COUNT ? 1 : 0;
    e->sequence = 100 + i;
    e->window_id = i;
    e->rssi = -77;
    r.first_sequence = e->sequence;
    r.first_window = i;
    if (t == OBS_CHANNEL) {
        e->channel = 36;
        r.windows = 1;
        e->detail = 2;
        e->channel_stats = (monitor_channel_stats_t){
            .channel = 36,
            .band = 5,
            .protocol = RF_WIFI,
            .from_us = (i - 1) * 1000000LL,
            .to_us = i * 1000000LL,
            .frames = i,
            .listen_us = i * 10000,
            .airtime_fraction = NAN,
            .rssi = {.samples = i, .sum = -33LL * i, .min = -40, .max = -20},
            .histogram = {0, i}};
    }
    if (t == OBS_STATS) {
        e->detail = 2;
        r.windows = 1;
        e->stats.from_us = (i - 1) * 1000000LL;
        e->stats.to_us = i * 1000000LL;
        e->stats.counts[1].received = i;
    }
    if (t == OBS_ED)
        e->dbm = -55;
    if (t == OBS_CSI) {
        e->detail = 3;
        e->csi.size = 1024;
        e->csi.raw = true;
        for (int k = 0; k < 1024; k++)
            e->csi.iq[k] = (int8_t)(k % 127);
    }
    if (t == OBS_BLE) {
        e->ble.name_len = 6;
        memcpy(e->ble.name, "abc123", 6);
        e->ble.uuid_count = 1;
        e->ble.uuid_size[0] = 16;
    }
    h_source(&r);
    return r;
}
static void mount_flash(void)
{
    fail_write = fail_read = fail_erase = -1;
    assert(h_mount(&s, io, 42));
    h_configure(&s, &cfg);
    s.maintenance = 32;
    s.now = 300000000;
    s.boot = 7;
}
static void reset(void)
{
    memset(flash, 255, sizeof(flash));
    memset(&cfg, 0, sizeof(cfg));
    cfg.enabled = cfg.cleanup = cfg.compression = 1;
    cfg.quota_bytes = PROBE_HISTORY_BYTES;
    cfg.ack_mask = 3;
    cfg.high = 80;
    cfg.low = 30;
    cfg.batch_kib = 10;
    cfg.batch_s = 5;
    strcpy(cfg.order, "1235");
    for (unsigned i = 0; i < STORAGE_TYPES; i++)
        strcpy(cfg.rule[i], "2,1,5,0,0,0,0");
    mount_flash();
    assert(s.status.state == H_BLANK);
}
static bool append(unsigned type, unsigned i)
{
    history_record_t r = item(type, i);
    return h_append(&s, &r);
}
history_result_t history_next(const history_filter_t *f, history_cursor_t *c, history_record_t *r,
                              history_range_t *gap)
{
    return h_next(&s, f, c, r, gap);
}
unsigned history_export_limit(void) { return 17; }
void history_exported(void) { s.status.exports++; }
static history_record_t get(uint64_t id)
{
    history_record_t r;
    history_range_t gap;
    history_cursor_t cur = {0};
    history_filter_t f = {.from = id, .to = id};
    assert(history_next(&f, &cur, &r, &gap) == H_RECORD && r.event.meta.id == id);
    return r;
}
static void codec_tests(void)
{
    history_codec_t c;
    for (unsigned i = 0; i < STORAGE_TYPES; i++) {
        history_record_t r = item(i, 1), out;
        for (int mode = 0; mode <= 1; mode++) {
            unsigned n = h_encode(&c, &r, mode);
            assert(n && h_decode(&c, &out, n));
            assert(out.event.meta.type == i && out.event.rssi == -77 && out.event.sequence == 101);
            if (i == OBS_CSI)
                assert(!memcmp(r.event.csi.iq, out.event.csi.iq, 1024));
            if (i == OBS_CHANNEL)
                assert(isnan(out.event.channel_stats.airtime_fraction) &&
                       out.event.channel_stats.histogram[1] == 1);
            if (i == OBS_BLE)
                assert(!memcmp(r.event.ble.name, out.event.ble.name, 6));
            if (i == OBS_STATS)
                assert(out.codec == mode);
            for (unsigned k = 0; k < n; k++)
                assert(!h_decode(&c, &out, k));
            c.wire[28] ^= 1;
            assert(!h_decode(&c, &out, n));
            c.wire[28] ^= 1;
            c.wire[3] = 2;
            assert(!h_decode(&c, &out, n));
            c.wire[3] = 1;
            c.wire[24] = 255;
            h_put(c.wire + 28, 0, 4);
            h_put(c.wire + 28, h_crc(c.wire, n), 4);
            assert(!h_decode(&c, &out, n));
        }
    }
    history_record_t bad = item(OBS_BLE, 2);
    bad.event.ble.name_len = 65;
    assert(!h_encode(&c, &bad, true));
    printf("PASS codecs %u types compressed/raw, bounds, CRC, version, IQ and NaN\n",
           STORAGE_TYPES);
}
static void faults(void)
{
    reset();
    unsigned before = erases;
    flash[sizeof(flash) - 1] = 1;
    assert(!h_mount(&s, io, 1) && s.status.state == H_INCOMPATIBLE && erases == before &&
           flash[sizeof(flash) - 1] == 1);
    reset();
    fail_read = 32;
    assert(!h_mount(&s, io, 1) && s.status.state == H_IO && erases == before);
    reset();
    assert(append(OBS_ED, 1));
    memcpy(backup, flash, sizeof(flash));
    for (int step = 0; step < 2; step++)
        for (int cut = 0; cut <= 100; cut += 5) {
            memcpy(flash, backup, sizeof(flash));
            mount_flash();
            fail_write = step;
            partial = cut;
            assert(!append(OBS_ED, 2));
            fail_write = -1;
            bool good = h_mount(&s, io, 42);
            assert(good && s.status.state == H_READY);
            assert(get(1).event.dbm == -55 && get(1).event.sequence == 101);
            assert(s.status.high_id == (step && cut >= 4 ? 2 : 1));
            if (s.status.high_id == 2)
                assert(get(2).event.sequence == 102);
        }
    memcpy(flash, backup, sizeof(flash));
    mount_flash();
    fail_read = 0;
    assert(!append(OBS_ED, 2));
    mount_flash();
    assert(get(2).event.sequence == 102);
    flash[s.head * PAGE + s.pages[s.head].unit[1].start_word*4 + 28] ^= 1;
    assert(!h_mount(&s, io, 42) && s.status.state == H_CORRUPT && get(1).event.sequence == 101);
    assert(!append(OBS_ED, 3));
    reset();
    for (int i = 1; i <= 32; i++)
        assert(append(OBS_ED, i));
    fail_write = 1;
    partial = 0;
    assert(!append(OBS_ED, 33));
    mount_flash();
    for (int i = 1; i <= 32; i++)
        assert(get(i).event.sequence == 100 + i);
    assert(append(OBS_ED, 33));
    mount_flash();
    assert(get(33).event.sequence == 133);
    puts("PASS blank, unknown, IO, torn record, CRC quarantine, rollover, committed before index");
}
static void sync_tests(void)
{
    reset();
    assert(append(OBS_ED, 1) && append(OBS_STATS, 2) && append(OBS_ED, 3));
    assert(h_protect(&s, (history_range_t){2, 2}, true));
    assert(!h_erase_record(&s, 2));
    assert(h_ack(&s, 0, 3) && h_ack(&s, 0, 1) && h_ack(&s, 0, 3) && !h_ack(&s, 1, 4));
    mount_flash();
    assert(get(2).protected_record && !get(2).archived);
    assert(h_ack(&s, 1, 2));
    assert(get(2).archived && !get(3).archived);
    history_filter_t all = {0},
                     filtered = {.types = 1u << OBS_STATS, .boot = 7, .session = 2, .revision = 3};
    history_cursor_t fast = {0}, slow = {0};
    history_range_t gap;
    history_record_t r;
    assert(history_next(&filtered, &fast, &r, &gap) == H_RECORD && r.event.meta.id == 2);
    assert(history_next(&all, &slow, &r, &gap) == H_RECORD && r.event.meta.id == 1);
    assert(h_erase_record(&s, 3));
    mount_flash();
    assert(s.status.high_id == 3 && append(OBS_ED, 4));
    assert(history_next(&filtered, &fast, &r, &gap) == H_GAP && gap.first == 3 && gap.last == 3);
    assert(history_next(&filtered, &fast, &r, &gap) == H_END);
    assert(history_next(&all, &slow, &r, &gap) == H_RECORD && r.event.meta.id == 2);
    assert(history_next(&all, &slow, &r, &gap) == H_GAP && gap.first == 3);
    assert(history_next(&all, &slow, &r, &gap) == H_END);
    assert(get(4).event.sequence == 104);
    assert(h_protect(&s, (history_range_t){2, 2}, false) && h_erase_record(&s, 2));
    for (int i = 0; i < 140; i++) {
        assert(h_protect(&s, (history_range_t){1, 1}, true));
        assert(h_protect(&s, (history_range_t){1, 1}, false));
    }
    mount_flash();
    assert(s.status.ack[1] == 2 && !get(1).protected_record);
    assert(h_format(&s, 77) && history_next(&all, &slow, &r, &gap) == H_STALE);
    puts("PASS multi-reader snapshot, gap vs filters, latest ID tombstone, protection, ACK and "
         "journal wrap");
}
static void policies(void)
{
    for (unsigned mode = 0; mode < 4; mode++) {
        reset();
        s.config.overflow = mode;
        s.status.quota = 4096;
        for (unsigned i = 1; i <= 32; i++)
            assert(append(OBS_ED, i));
        s.status.quota = s.status.live + 100;
        bool ok = append(OBS_CSI, 33);
        assert(ok == (mode == 0));
        assert(s.status.stopped == (mode >= 2));
        mount_flash();
        assert(s.status.high_id == (ok ? 33 : 32));
        if (ok) {
            assert(get(33).event.sequence == 133 && !s.status.count[OBS_ED]);
        } else
            for (int i = 1; i <= 32; i++)
                assert(get(i).event.sequence == 100 + i);
    }
    reset();
    s.rules[OBS_ED].quota = 1;
    s.config.overflow = 1;
    unsigned n = 0;
    while (append(OBS_ED, ++n))
        assert(n < 16);
    assert(n > 1 && s.status.bytes[OBS_ED] <= 1024);
    reset();
    s.status.quota = 4096;
    s.rules[OBS_CHANNEL].min = 3;
    assert(!append(OBS_CSI, 1) && append(OBS_CHANNEL, 2));
    reset();
    assert(append(OBS_ED, 1) && append(OBS_STATS, 2));
    s.rules[OBS_ED].priority = 1;
    strcpy(s.config.order, "3");
    history_victim_t v;
    assert(h_victim(&s, OBS_STATS, &v) && v.type == OBS_ED);
    assert(h_protect(&s, (history_range_t){1, 1}, true) && !h_victim(&s, OBS_STATS, &v));
    assert(h_protect(&s, (history_range_t){1, 1}, false));
    strcpy(s.config.order, "2");
    assert(h_ack(&s, 0, 2) && !h_victim(&s, OBS_STATS, &v) && h_ack(&s, 1, 1) &&
           h_victim(&s, OBS_STATS, &v) && v.ids.last == 1);
    s.config.retention_days = 1;
    s.now = 0;
    assert(!h_maintain(&s));
    s.now = 90000000000LL;
    s.boot = 8;
    assert(!h_maintain(&s));
    s.boot = 7;
    assert(h_maintain(&s));
    assert(!s.status.count[OBS_ED] && s.status.count[OBS_STATS]);
    reset();
    history_record_t r = item(OBS_ED, 1);
    r.event.meta.wall_time_valid = true;
    r.event.meta.wall_us = 400;
    assert(h_append(&s, &r));
    r = item(OBS_ED, 2);
    r.event.meta.wall_time_valid = true;
    r.event.meta.wall_us = 200;
    assert(h_append(&s, &r));
    history_filter_t f = {.utc = true, .until_us = 300};
    history_cursor_t c = {0};
    history_range_t gap;
    assert(history_next(&f, &c, &r, &gap) == H_RECORD && r.event.meta.id == 2);
    puts(
        "PASS ordered/drop/stop, priorities, ACK masks, minima, hard cap, expiry and UTC rollback");
}
static void rollups(void)
{
    reset();
    cfg.age_s = 10;
    cfg.rollup_s = 60;
    for (unsigned i = 1; i <= 5; i++)
        assert(append(OBS_CHANNEL, i));
    memcpy(backup, flash, sizeof(flash));
    for (int step = 0; step <= 3; step++) {
        memcpy(flash, backup, sizeof(flash));
        mount_flash();
        partial = 0;
        if (step < 2)
            fail_write = step;
        else if (step == 2)
            fail_erase = 0;
        assert(h_maintain(&s) == (step == 3));
        mount_flash();
        if (step < 2) {
            assert(s.status.count[OBS_CHANNEL] == 5);
            for (int i = 1; i <= 5; i++)
                assert(get(i).event.channel_stats.frames == i);
        } else {
            assert(s.status.count[OBS_CHANNEL] == 1 && s.status.high_id == 6);
            history_record_t r = get(6);
            monitor_channel_stats_t *a = &r.event.channel_stats;
            assert(r.rolled && r.windows == 5 && r.value == 1 && r.end == 5 && a->frames == 15 &&
                   a->listen_us == 150000 && a->frames_s == 100 && a->histogram[1] == 15 &&
                   a->rssi.samples == 15 && a->rssi.sum == -495 && a->unique_bssid == UINT32_MAX &&
                   isnan(a->airtime_fraction));
        }
    }
    history_record_t a = item(OBS_CHANNEL, 1), b = item(OBS_CHANNEL, 2);
    b.event.meta.session++;
    assert(!h_merge(&a, &b));
    b.event.meta.session--;
    b.event.channel_stats.uncertain_us = 400;
    assert(h_merge(&a, &b) && isnan(a.event.channel_stats.frames_s));
    puts(
        "PASS rollup weighted stats, replacement cutpoints, uncertain time and session boundaries");
}
static void cache_tests(void)
{
    reset();
    h_cache_t *c = calloc(1, sizeof(*c) + 8 * sizeof(history_record_t));
    assert(c);
    c->capacity = 8;
    c->sub[0] = 14;
    for (int i = 1; i <= 3; i += 2) {
        c->incoming = item(OBS_STATS, i);
        monitor_event_t *e = &c->incoming.event;
        e->delivery_window = i;
        e->batch_count = e->generated = 2;
        e->batch_index = 2;
        h_consume(&s, c, false);
    }
    monitor_queue_t q = {.windows_expected = 5,
                         .last_expected = 2,
                         .lost_window = 5,
                         .privacy_purged = 2,
                         .by_type = {[OBS_STATS] = 3}};
    h_queue(&s, c, 0, &q);
    assert(s.status.missing_batches == 3 && s.status.partial_batches == 2 &&
           s.status.delivery[OBS_STATS] == 3 && s.status.purged == 2);
    assert(h_drain(&s, c, 8, true) && !s.status.pending && s.status.count[OBS_STATS] == 2);
    memset(c, 0, sizeof(*c));
    c->capacity = 8;
    c->sub[0] = 19;
    s.config.stats_s = 2;
    for (int i = 1; i <= 2; i++) {
        c->incoming = item(OBS_STATS, i);
        monitor_event_t *e = &c->incoming.event;
        e->delivery_window = i;
        e->batch_count = e->batch_index = e->generated = 1;
        h_consume(&s, c, false);
    }
    assert(s.status.records == 1 && c->records[0].windows == 2 &&
           c->records[0].event.stats.counts[1].received == 3 && s.status.missing_batches == 3);
    fail_write = 0;
    partial = 0;
    assert(!h_drain(&s, c, 8, true) && s.status.pending);
    free(c);
    for (unsigned mode = 0; mode < 5; mode++) {
        reset();
        s.config.ram_full = mode;
        s.config.mode = 1;
        c = calloc(1, sizeof(*c) + sizeof(history_record_t));
        c->capacity = 1;
        c->incoming = item(OBS_STATS, 1);
        h_consume(&s, c, false);
        c->incoming = item(OBS_ED, 2);
        s.rules[OBS_ED].priority = 1;
        h_consume(&s, c, false);
        assert(s.status.records == 1 && !s.status.pending &&
               s.status.cache_loss[mode == 1 ? OBS_STATS : OBS_ED] == 1 &&
               s.status.stopped == (mode >= 3));
        free(c);
    }
    puts("PASS partial, middle and tail loss, purge, new reader, cache overflow and flush failure");
}
static void checkpoints(void)
{
    reset();
    assert(append(OBS_ED,1));
    assert(h_protect(&s,(history_range_t){1,1},true));
    memcpy(backup,flash,sizeof(flash));
    for(int cut=0;cut<3;cut++){
        memcpy(flash,backup,sizeof(flash));
        mount_flash();
        fail_write=cut?1:0;
        partial=cut==0?84:cut==1?0:4;
        assert(!h_ack(&s,1,1));
        mount_flash();
        assert(s.status.ack[1]==(cut==2)&&get(1).protected_record);
    }
    // The first or middle bad CRC cannot make the remaining records vanish.
    reset();for(int i=1;i<=6;i++)assert(append(OBS_ED,i));
    flash[s.head*PAGE+s.pages[s.head].unit[2].start_word*4+28]^=1;
    unsigned before=erases;
    assert(!h_mount(&s,io,42)&&s.status.state==H_CORRUPT);
    for(unsigned i=1;i<=6;i++)if(i!=3)assert(get(i).event.sequence==100+i);
    assert(!append(OBS_ED,7)&&erases==before);
    reset();s.config.limit_kib=1;
    while(append(OBS_ED,1))assert(s.status.written<=1024);
    assert(s.status.write_limited&&s.status.written<=1024);
    reset();s.config.soft_mask=1u<<OBS_ED;s.rules[OBS_ED].quota=1;
    assert(append(OBS_STATE,1));
    for(unsigned i=2;i<=21;i++)assert(append(OBS_ED,i));
    history_victim_t v;strcpy(s.config.order,"5");
    assert(s.status.bytes[OBS_ED]>1024&&h_victim(&s,OBS_CHANNEL,&v)&&v.type==OBS_ED);
    history_filter_t f={.reverse=true,.types=1u<<OBS_STATE};
    history_cursor_t c={0};history_record_t r;history_range_t gap;
    s.config.query_budget=2;
    assert(history_next(&f,&c,&r,&gap)==H_MORE);
    f.boot=9;
    assert(history_next(&f,&c,&r,&gap)==H_STALE);
    puts("PASS torn metadata, middle corruption, write limit, soft borrowing and cursor binding");
}
static void model(void)
{
    // Independent ledger. Simulate oldest-sector retirement for fixed-length, uncompressed ED.
    reset();cfg.compression=0;cfg.quota_bytes=12288;strcpy(cfg.order,"5");h_configure(&s,&cfg);
    unsigned first=1,capacity=0,per_page=0;
    for(unsigned n=1;n<=10020;n++){
        s.maintenance=4;
        assert(append(OBS_ED,n));
        if(n==1){
            unsigned bytes=s.status.live;
            capacity=cfg.quota_bytes/bytes;per_page=PAGE/bytes;
            if(per_page>SLOTS)per_page=SLOTS;
        }
        if(n-first+1>capacity)first+=per_page;
        if(n%701==0||n==10020){
            mount_flash();assert(s.status.high_id==n);
            history_cursor_t cur={0};history_filter_t f={0};
            history_range_t gap;history_record_t r;
            if(first>1)assert(history_next(&f,&cur,&r,&gap)==H_GAP&&gap.first==1&&gap.last==first-1);
            for(unsigned id=first;id<=n;id++){
                assert(history_next(&f,&cur,&r,&gap)==H_RECORD);
                assert(r.event.meta.id==id&&r.event.sequence==100+id&&r.event.dbm==-55);
            }
            assert(history_next(&f,&cur,&r,&gap)==H_END);
        }
    }
    puts("PASS reference ledger over 10020 appends and 15 remounts");
}
static FILE *output;
static bool collect(void *ctx, const void *p, size_t n)
{
    assert(n <= 17);
    return !ctx && fwrite(p, 1, n, output) == n;
}
static bool cancel_late(void *ctx, const void *p, size_t n)
{
    assert(p && n && n <= 17);
    return ++*(unsigned *)ctx < 3;
}
static void exports(void)
{
    reset();
    for (unsigned i = 0; i < STORAGE_TYPES; i++) {
        history_record_t r = item(i, i + 1);
        if (i == OBS_AP || i == OBS_BLE) {
            r.event.sequence = r.first_sequence = r.event.window_id = 0;
            r.snapshot_us = i == OBS_BLE ? 4500000 : 0;
            if (i == OBS_AP) r.event.rssi = 0; // legacy, untrusted
        }
        assert(h_append(&s, &r));
    }
    for (unsigned i = 0; i < STORAGE_TYPES; i++) {
        history_record_t row = get(i + 1);
        bool expected = i == OBS_WIFI || i == OBS_CSI || i == OBS_BLE || i == OBS_154;
        assert(history_rssi_valid(&row) == expected);
        if (expected) assert(row.event.rssi == -77);
    }
    for (unsigned j = 0; j < 5; j++) {
        history_record_t row = item(j == 4 ? OBS_AP : OBS_CSI, 50 + j);
        row.event.detail = j == 0 ? 0 : j == 4 ? 1 : 2;
        row.event.rssi = j == 2 ? 0 : j == 3 ? 127 : -49;
        if (j == 4) {
            row.event.sequence = row.event.window_id = row.first_sequence = 0;
            row.snapshot_us = 55000000;
        } else {
            row.event.csi.summary = true;
            row.event.csi.size = 0;
            row.event.csi.raw = false;
        }
        assert(h_append(&s, &row));
        history_record_t copy = get(STORAGE_TYPES + j + 1);
        assert(history_rssi_valid(&copy) == (j != 3) && copy.event.rssi == row.event.rssi);
    }
    for (unsigned fmt = 0; fmt < 4; fmt++) {
        char path[32];
        sprintf(path, "export%u", fmt);
        output = fopen(path, "wb");
        assert(output);
        history_cursor_t c = {0};
        history_filter_t f = {0};
        assert(history_export(&f, &c, fmt, 17, collect, &s) == H_ERROR && !c.started);
        for (unsigned i = 0; i < STORAGE_TYPES + 5; i++) {
            history_cursor_t before = c;
            unsigned chunks = 0;
            assert(history_export(&f, &c, fmt, 17, cancel_late, &chunks) == H_ERROR && chunks == 3);
            assert(!memcmp(&c, &before, sizeof(c)));
            assert(history_export(&f, &c, fmt, 17, collect, NULL) == H_RECORD);
        }
        assert(history_export(&f, &c, fmt, 17, collect, NULL) == H_END);
        fclose(output);
    }
    puts("PASS streaming exports, cancellation and retry");
}
// The oracle below knows the operation order and the independent source
// values, never reads the recovered directory to decide what should survive.
static void retirement_cuts(void)
{
    for (int roll = 0; roll <= 1; roll++) {
        reset();
        if (roll) {
            cfg.age_s = 10;
            cfg.rollup_s = 60;
        }
        for (unsigned i = 1; i <= 5; i++)
            assert(append(roll ? OBS_CHANNEL : OBS_ED, i));
        assert(append(OBS_STATE, 6));
        assert(h_protect(&s, (history_range_t){6, 6}, true));
        assert(h_ack(&s, 1, 6));
        memcpy(backup, flash, sizeof(flash));
        const int cuts[] = {0, 1, 2, 3, 4, 17, 188, 249, 252, 1024, 2048, 3072, 4096};
        // Normal path: HM3 body, commit, erase, completion word.
        // Rollup adds HR3 body and commit before HM3.
        for (int op = -1; op < 3 + 2 * roll; op++) {
            for (unsigned j = 0; j < sizeof(cuts) / sizeof(*cuts); j++) {
                memcpy(flash, backup, sizeof(flash));
                mount_flash();
                partial = cuts[j];
                if (op < 0)
                    fail_erase = 0;
                else
                    fail_write = op;
                if (roll)
                    assert(!h_maintain(&s));
                else {
                    s.status.quota = s.status.live;
                    strcpy(s.config.order, "5");
                    assert(!append(OBS_ED, 7));
                }
                bool retired = op < 0 || op >= 2 || (op == 1 && partial >= 4);
                if (op < 0 && !partial) {
                    fail_erase = 0;
                    partial = 71;
                    assert(!h_mount(&s, io, 777) && s.status.state == H_IO);
                    fail_write = 0;
                    partial = 0;
                    assert(!h_mount(&s, io, 777) && s.status.state == H_IO);
                }
                mount_flash();
                mount_flash();
                assert(s.status.state == H_READY && s.status.generation == 42);
                assert(s.status.ack[1] == 6 && get(6).protected_record &&
                       get(6).event.sequence == 106);
                assert(s.status.high_id == 6 + (roll && retired));
                assert(s.status.count[roll ? OBS_CHANNEL : OBS_ED] == (retired ? roll : 5));
                if (!retired) {
                    for (unsigned i = 1; i <= 5; i++) {
                        history_record_t r = get(i);
                        assert(r.event.sequence == 100 + i);
                        assert(roll ? r.event.channel_stats.frames == i : r.event.dbm == -55);
                    }
                } else if (roll) {
                    history_record_t r = get(7);
                    assert(r.rolled && r.windows == 5 && r.event.channel_stats.frames == 15);
                    assert(h_erase_record(&s, 7));
                    mount_flash();
                    assert(!s.status.count[OBS_CHANNEL] && s.status.high_id == 7);
                }
                assert(append(OBS_ED, 88));
                mount_flash();
                assert(get(7 + (roll && retired)).event.sequence == 188);
                assert(get(6).protected_record);
            }
        }
    }
    puts("PASS ordinary and rollup retirement: torn intent, 0/25/50/75/100% erase, replay cuts, "
         "reuse");
}
static void rotation_cuts(void)
{
    reset();
    assert(append(OBS_ED, 1) && append(OBS_ED, 2));
    // Import an old HM3 v1 image. The HR3 record bytes stay unchanged.
    flash[3] = 1;
    h_put(flash + 248, h_crc(flash, 248), 4);
    mount_flash();
    assert(get(1).event.sequence == 101);
    assert(h_ack(&s, 0, 1));
    history_range_t first = {1, 1};
    for (unsigned i = 0; i < 254; i++)
        assert(h_protect(&s, first, !(i % 2)));
    assert(s.serial == 256 && s.slot == 255);
    memcpy(backup, flash, sizeof(flash));
    const int cuts[] = {0, 1, 19, 249, 1024, 2048, 3072, 4095, 4096};
    for (unsigned j = 0; j < sizeof(cuts) / sizeof(*cuts); j++) {
        memcpy(flash, backup, sizeof(flash));
        mount_flash();
        fail_erase = 0;
        partial = cuts[j];
        assert(!h_ack(&s, 0, 2));
        mount_flash();
        assert(s.status.ack[0] == 1 && !get(1).protected_record);
        assert(h_ack(&s, 0, 2));
        mount_flash();
        assert(s.status.ack[0] == 2 && append(OBS_ED, 3));
    }
    for (int cut = 0; cut <= 4; cut++) {
        memcpy(flash, backup, sizeof(flash));
        mount_flash();
        fail_write = 0;
        partial = cut;
        assert(!h_erase_record(&s, 1));
        mount_flash();
        assert(s.status.count[OBS_ED] == (cut < 4 ? 2 : 1) && get(2).event.sequence == 102);
        if (cut < 4)
            assert(get(1).event.sequence == 101 && h_erase_record(&s, 1));
        assert(append(OBS_ED, 3));
    }
    for (int op = 0; op < 2; op++)
        for (int cut = 0; cut <= 4; cut++) {
            reset();
            fail_write = op;
            partial = cut;
            assert(!append(OBS_ED, 1));
            mount_flash();
            assert(append(OBS_ED, 2));
            mount_flash();
            assert(get(1).event.sequence == 102);
        }
    puts("PASS HM3 v1 import, rotation cuts, partial deletion and interrupted bootstrap");
}

static h_cache_t *pool(unsigned n)
{
    h_cache_t *c = calloc(1, sizeof(*c) + n * sizeof(history_record_t));
    assert(c);
    c->capacity = n;
    return c;
}
static int64_t test_clock(void) { return s.now; }
static unsigned visits[2], absent, identity;
static esp_err_t lookup(unsigned type, unsigned slot, monitor_event_t *out)
{
    visits[type == OBS_BLE]++;
    if (absent || slot) return ESP_ERR_NOT_FOUND;
    *out = item(type, 1).event;
    out->sequence = out->window_id = 0;
    if (type == OBS_AP) {
        out->wifi.has_bssid = true;
        out->wifi.bssid[0] = identity;
    } else
        out->ble.addr[0] = identity;
    return ESP_OK;
}
static void step_walk(h_cache_t *c, int64_t advance)
{
    s.now += advance;
    unsigned before = visits[0] + visits[1];
    h_snapshots(&s, c, lookup, test_clock);
    assert(visits[0] + visits[1] <= before + 4);
}
static void walk_tests(void)
{
    identity = 23;
    reset();
    h_cache_t *c = pool(32);
    c->ap_slots = c->ble_slots = 1;
    s.config.snapshot_s = 1;
    s.rules[OBS_AP].hz = s.rules[OBS_BLE].hz = 1;
    step_walk(c, 0);
    for (int j = 0; j < 4; j++) {
        c->last[OBS_AP] = s.now + 999999;
        step_walk(c, 1000000);
    }
    assert(!visits[0] && visits[1] == 4 && s.status.snapshot_accepted[1] == 4);
    c->last[OBS_BLE] = s.now + 999999;
    step_walk(c, 1000000);
    assert(visits[0] == 1 && visits[1] == 4);
    c->last[OBS_AP] = c->last[OBS_BLE] = s.now + 999999;
    step_walk(c, 1000000);
    assert(visits[0] == 1 && visits[1] == 4);
    assert(h_drain(&s, c, 32, true) && s.status.snapshot_committed[0] == 1 &&
           s.status.snapshot_committed[1] == 4);
    c->ap_slots = 3;
    s.rules[OBS_BLE].dest = 0;
    absent = 1;
    for (unsigned j = 0; j < 3; j++) step_walk(c, 1100000);
    assert(visits[1] == 4 && s.status.snapshot_overruns[0] == 1 && !s.status.records);
    free(c);
    absent = 0;
    for (int mode = 0; mode < 5; mode++) {
        reset();
        c = pool(1);
        c->ap_slots = 1;
        s.config.changes = 1;
        s.config.compensate = mode != 3;
        s.config.retry_s = 2;
        s.config.retry_ttl_s = 5;
        s.config.ram_full = 1;
        s.rules[OBS_AP].detail = 0;
        s.config.mode = mode == 2 ? 1 : 0;
        assert(!lookup(OBS_AP, 0, &c->incoming.event));
        c->incoming.event.sequence = 123;
        h_consume(&s, c, false);
        assert(!c->records[0].event.wifi.has_bssid);
        if (mode == 1) {
            s.status.quota = 1;
            s.config.overflow = 1;
            assert(!h_drain(&s, c, 1, false) && s.status.write_loss[OBS_AP] == 1);
            s.status.quota = 65536;
        } else if (mode == 4) {
            assert(h_drain(&s, c, 1, true) && h_erase_record(&s, 1));
            assert(h_maintain(&s));
        } else {
            c->incoming = item(OBS_ED, 2);
            h_consume(&s, c, false);
        }
        if (mode >= 2) {
            assert(!c->retry_count);
            unsigned before = visits[0];
            step_walk(c, 3000000);
            assert(visits[0] == before);
        } else {
            assert(c->retry_count == 1);
            absent = 1;
            step_walk(c, 0);
            absent = 0;
            step_walk(c, 1999999);
            assert(s.status.retry_missed == 1 && !s.status.retry_accepted);
            step_walk(c, 1);
            assert(!c->retry_count && s.status.retry_accepted == 1 && !s.status.retry_committed);
            assert(c->records[0].storage_missing == 1 && !c->records[0].event.detail);
            if (mode == 1) {
                assert(h_drain(&s, c, 1, true) && s.status.retry_committed == 1);
                assert(get(1).storage_missing == 1);
            } else {
                c->incoming = item(OBS_ED, 3);
                h_consume(&s, c, false);
                assert(c->retry_count);
                s.config.ram_full = 0;
                step_walk(c, 2000000);
                assert(c->retry_count && s.status.retry_deferred);
                for (int j = 0; j < 32; j++) step_walk(c, j ? 0 : 1000000);
                assert(!c->retry_count && s.status.retry_expired == 1);
            }
        }
        free(c);
    }
    reset();
    c = pool(1);
    c->ap_slots = c->ble_slots = 1;
    s.config.changes = s.config.compensate = s.config.snapshot_s = 1;
    s.config.retry_ttl_s = 15;
    s.config.retry_s = 1;
    c->incoming = item(OBS_ED, 3);
    h_consume(&s, c, false);
    for (identity = 1; identity <= 150; identity++) {
        c->incoming = (history_record_t){0};
        assert(!lookup(OBS_AP, 0, &c->incoming.event));
        h_consume(&s, c, false);
    }
    assert(c->retry_count <= 128 && s.status.retry_replaced >= 22);
    step_walk(c, 0);
    step_walk(c, 1000000);
    assert(s.status.snapshot_rounds[0] && s.status.snapshot_rounds[1]);
    free(c);
    puts("PASS actual AP/BLE walks, independent Hz, overrun, retry TTL, collisions, metadata loss and deletion");
}
static void cache_retries(void)
{
    for (unsigned type = OBS_AP; type <= OBS_BLE; type += OBS_BLE - OBS_AP) {
        reset();
        h_cache_t *c = pool(1);
        s.config.changes = s.config.compensate = true;
        s.config.retry_ttl_s = 60;
        s.config.retry_s = 5;
        s.rules[type].hz = 1;
        history_record_t a = item(type, 1);
        if (type == OBS_AP) {
            a.event.wifi.has_bssid = true;
            a.event.wifi.bssid[0] = 42;
        } else {
            a.event.ble.addr[0] = 42;
            a.event.ble.appearances = 5;
        }
        c->incoming = a;
        h_consume(&s, c, false);
        assert(s.status.records == 1);
        if (type == OBS_AP)
            a.event.wifi.primary = 6;
        else
            a.event.ble.name[0] = 'z';
        a.event.meta.timestamp_us += 1;
        c->incoming = a;
        h_consume(&s, c, false);
        assert(s.status.filtered[type] == 1 && c->retry_count == 1);
        a.event.meta.timestamp_us += 1000000;
        c->incoming = a;
        h_consume(&s, c, false);
        assert(s.status.cache_loss[type] == 1);
        assert(h_drain(&s, c, 1, true));
        c->incoming = a;
        h_consume(&s, c, false);
        assert(s.status.records == 1 && c->records[0].storage_missing == 1);
        assert(h_drain(&s, c, 1, true));
        a.event.meta.timestamp_us += 1000000;
        c->incoming = a;
        h_consume(&s, c, false);
        assert(!s.status.records && s.status.filtered[type] == 2 && !c->retry_count);
        // No further PR2 delivery. A denied change must be recoverable from
        // the device table, never from the last unrelated subscription event.
        if (type == OBS_AP) a.event.wifi.primary = 11;
        else a.event.ble.name[0] = 'q';
        a.event.meta.timestamp_us -= 999999;
        c->incoming = a;
        h_consume(&s, c, false);
        assert(c->retry_count == 1 && !s.status.records);
        c->source.revision = 98;
        c->compensating = true;
        a.event.sequence = a.event.window_id = 0;
        a.event.meta.revision = 10;
        a.event.meta.session = 7;
        c->incoming = a;
        h_consume(&s, c, true);
        assert(c->retry_count == 1 && !s.status.records); // new table cannot service old key
        a.event.meta.revision = 3;
        a.event.meta.session = 2;
        c->incoming = a;
        h_consume(&s, c, true);
        assert(!c->retry_count && s.status.records == 1);
        assert(c->records[0].event.meta.revision == 3 && c->records[0].event.meta.session == 2 &&
               c->records[0].snapshot_us == s.now && history_snapshot(&c->records[0]));
        assert(h_drain(&s, c, 1, true));
        c->incoming = a;
        h_consume(&s, c, true);
        assert(!s.status.records);
        c->compensating = false;
        s.now += 2000000;
        c->incoming = a;
        h_consume(&s, c, true);
        assert(s.status.records == 1); // explicit periodic snapshot

        free(c);
    }
    reset();
    h_cache_t *c = pool(1);
    s.config.ram_full = 4;
    s.plan = 17;
    for (unsigned i = 1; i <= 3; i++) {
        c->incoming = item(OBS_ED, i);
        h_consume(&s, c, false);
    }
    assert(s.status.stopped && c->stop_requested && c->stop_epoch == 17 &&
           s.status.cache_loss[OBS_ED] == 2);
    assert(h_drain(&s, c, 1, true) && !s.status.pending && get(1).event.sequence == 101);
    free(c);
    reset();
    c = pool(8);
    s.config.stats_s = 2;
    s.status.cache_loss[OBS_STATS] = 3;
    s.status.write_loss[OBS_STATS] = 2;
    for (unsigned i = 1; i <= 2; i++) {
        c->incoming = item(OBS_STATS, i);
        h_consume(&s, c, false);
    }
    assert(c->records[0].windows == 2 && c->records[0].storage_missing == 5);
    assert(h_drain(&s, c, 1, true) && get(1).storage_missing == 5);
    for (unsigned i = 2; i <= 3; i++) {
        c->incoming = item(OBS_CHANNEL, i);
        c->incoming.event.delivery_window = 1;
        c->incoming.event.batch_count = c->incoming.event.generated = 4;
        c->incoming.event.batch_index = i;
        h_consume(&s, c, false);
        assert(c->incoming.delivery_missing == (i == 2));
    }
    monitor_queue_t q = {.windows_expected = 2};
    h_queue(&s, c, 0, &q);
    h_queue(&s, c, 0, &q);
    assert(s.status.partial_batches == 1 && s.status.missing_batches == 1);
    free(c);
    puts("PASS accepted AP/BLE changes, RAM stop and drain, loss snapshots and batch deltas");
}
static void ram_cursors(void)
{
    reset();
    h_cache_t *c = pool(3);
    history_range_t gap;
    history_record_t r;
    history_filter_t f = {.cache = true, .reverse = true, .from = 2, .to = 2};
    history_cursor_t cur = {.after = 3};
    for (unsigned i = 1; i <= 3; i++) {
        c->incoming = item(OBS_ED, i);
        h_consume(&s, c, false);
    }
    assert(h_cached(&s, c, &f, &cur, &r, &gap) == H_RECORD && r.token == 2 && !r.event.meta.id &&
           r.pending);
    assert(h_cached(&s, c, &f, &cur, &r, &gap) == H_END && cur.done);
    assert(h_cached(&s, c, &f, &cur, &r, &gap) == H_END);
    f.from = 3;
    assert(h_cached(&s, c, &f, &cur, &r, &gap) == H_STALE);
    cur = (history_cursor_t){0};
    assert(h_cached(&s, c, &f, &cur, &r, &gap) == H_END);
    f = (history_filter_t){.cache = true};
    cur = (history_cursor_t){.after = 4};
    assert(h_cached(&s, c, &f, &cur, &r, &gap) == H_STALE);
    cur = (history_cursor_t){.after = 1};
    assert(h_cached(&s, c, &f, &cur, &r, &gap) == H_RECORD && r.token == 2);
    assert(h_drain(&s, c, 3, true));
    assert(h_cached(&s, c, &f, &cur, &r, &gap) == H_GAP && gap.first == 3 && gap.last == 3);
    assert(get(3).event.sequence == 103 && !get(3).token);
    c->serial = 1000000;
    c->incoming = item(OBS_ED, 4);
    h_consume(&s, c, false);
    cur = (history_cursor_t){0};
    assert(h_cached(&s, c, &f, &cur, &r, &gap) == H_GAP && gap.first == 1 &&
           gap.last == 1000000);
    assert(h_cached(&s, c, &f, &cur, &r, &gap) == H_RECORD && r.token == 1000001);
    cur = (history_cursor_t){0};
    f.reverse = true;
    f.from = 7;
    assert(h_cached(&s, c, &f, &cur, &r, &gap) == H_RECORD);
    assert(h_cached(&s, c, &f, &cur, &r, &gap) == H_GAP && gap.first == 7 &&
           gap.last == 1000000);
    assert(h_cached(&s, c, &f, &cur, &r, &gap) == H_END);
    free(c);
    puts("PASS provisional tokens, reverse bounds, stale filter, end, gap after persistence");
}
static void pressure(void)
{
    reset();
    cfg.cleanup = 0;
    cfg.overflow = 1;
    cfg.rollup_s = 1;
    h_configure(&s, &cfg);
    // One channel window per page by duration. Consume the real directory
    // down to the last spare sector, with a protected page and a dead one.
    for (unsigned i = 1; i < PAGES - CONTROL; i++)
        assert(append(OBS_CHANNEL, i));
    assert(s.free_pages == 1 && !append(OBS_ED, 1));
    assert(h_protect(&s, (history_range_t){1, 1}, true));
    assert(h_erase_record(&s, 2) && !h_maintain(&s));
    assert(append(OBS_ED, 3));
    mount_flash();
    assert(get(1).protected_record && s.status.count[OBS_CHANNEL] == PAGES - CONTROL - 2);
    assert(get(PAGES - CONTROL).event.sequence == 103);
    reset();
    assert(append(OBS_ED, 1));
    fail_write = 0;
    partial = 12;
    assert(!append(OBS_ED, 2));
    mount_flash();
    assert(h_protect(&s, (history_range_t){1, 1}, true));
    s.status.quota = s.status.live;
    assert(!append(OBS_ED, 2));
    assert(h_protect(&s, (history_range_t){1, 1}, false));
    s.status.quota += 24;
    assert(append(OBS_ED, 2));
    mount_flash();
    assert(s.status.count[OBS_ED] == 1 && get(2).event.sequence == 102);
    reset();
    s.config.age_s = 1;
    s.config.rollup_s = 2;
    strcpy(s.config.order, "45");
    for (unsigned i = 1; i <= 4; i++) {
        history_record_t r = item(OBS_CHANNEL, i);
        if (i == 1)
            r.event.meta.revision++;
        assert(h_append(&s, &r));
    }
    s.status.quota = s.status.live;
    s.maintenance = 1;
    assert(!append(OBS_ED, 5) && s.status.error == ESP_ERR_NOT_FINISHED && !s.status.evicted[5]);
    s.maintenance = 2;
    assert(append(OBS_ED, 5));
    assert(!s.status.evicted[5] && s.status.rollups == 1);
    mount_flash();
    assert(get(1).event.meta.revision == 4 && get(2).event.sequence == 102 && get(5).rolled &&
           get(6).event.sequence == 105);
    puts("PASS full physical directory, cleanup off, sealed protection, ordered rollup across "
         "budgets");
}

static void boundary_cuts(void)
{
    reset();
    assert(append(OBS_STATE, 1));
    memcpy(backup, flash, sizeof(flash));
    // Different type forces allocation of a fresh page, including a fully
    // programmed first record whose commit never began.
    for (int stage = 0; stage <= 1; stage++) {
        for (int cut = 0; cut <= (stage ? 4 : 152); cut++) {
            memcpy(flash, backup, sizeof(flash));
            mount_flash();
            fail_write = stage;
            partial = cut;
            assert(!append(OBS_ED, 2));
            mount_flash();
            bool committed = stage && cut == 4;
            assert(s.status.high_id == 1 + committed && get(1).event.sequence == 101);
            if (!committed && (stage || cut))
                assert(h_maintain(&s) && s.free_pages == PAGES - CONTROL - 1);
            if (committed)
                assert(get(2).event.sequence == 102);
            assert(append(OBS_ED, 3));
            mount_flash();
            assert(get(2 + committed).event.sequence == 103);
        }
    }
    reset();
    assert(append(OBS_ED, 1));
    for (unsigned i = 1; i < 256; i++)
        assert(h_protect(&s, (history_range_t){1, 1}, i % 2));
    assert(s.slot == 255);
    memcpy(backup, flash, sizeof(flash));
    // Start witness, completion witness, snapshot body, publication word.
    for (unsigned stage = 0; stage < 4; stage++) {
        for (unsigned cut = 0; cut <= 4; cut++) {
            memcpy(flash, backup, sizeof(flash));
            mount_flash();
            partial = cut;
            fail_write = stage;
            assert(!h_ack(&s, 0, 1));
            mount_flash();
            assert(get(1).protected_record && s.status.ack[0] == (stage == 3 && cut == 4));
            assert(h_ack(&s, 0, 1));
            mount_flash();
            assert(get(1).protected_record && s.status.ack[0] == 1);
        }
    }
    // Lose power twice while erasing a control sector.
    memcpy(flash, backup, sizeof(flash));
    mount_flash();
    fail_erase = 0;
    partial = 101;
    assert(!h_ack(&s, 0, 1));
    fail_erase = 0;
    partial = 2041;
    assert(!h_mount(&s, io, 42) && s.status.state == H_IO);
    mount_flash();
    assert(get(1).protected_record && h_ack(&s, 0, 1));
    unsigned before = erases;
    flash[88] ^= 1;
    assert(!h_mount(&s, io, 42) && s.status.state == H_CORRUPT && erases == before);
    puts(
        "PASS first-record byte cuts, control witnesses, repeated interruption, unapproved damage");
}

static void reuse_recovery(void)
{
    reset();
    assert(append(OBS_ED, 1));
    unsigned target = s.head;
    assert(h_erase_record(&s, 1));
    assert(h_maintain(&s));
    unsigned intent = s.slot * 256;
    // Force reallocation of the very same page before the next snapshot.
    s.head = target - 1;
    assert(append(OBS_ED, 2) && s.head == target);
    mount_flash();
    assert(get(2).event.sequence == 102 && s.status.high_id == 2);
    unsigned before = erases;
    flash[intent + 252] |= 1; // model damaged completion bit replaying an old intent
    assert(!h_mount(&s, io, 42) && s.status.state == H_CORRUPT && erases == before);
    flash[intent + 252] &= 0xfe;
    mount_flash();
    assert(get(2).event.sequence == 102);

    reset();
    s.config.age_s = 1;
    s.config.rollup_s = 2;
    for (unsigned i = 1; i <= 2; i++) {
        history_record_t r = item(OBS_STATS, i);
        r.storage_missing = 9;
        r.delivery_missing = i;
        assert(h_append(&s, &r));
    }
    s.config.limit_kib = 1;
    s.status.written = 1000;
    assert(!h_maintain(&s) && s.status.write_limited);
    assert(!s.pages[s.head].incompatible && s.status.count[OBS_STATS] == 2);
    cfg.age_s = 1;
    cfg.rollup_s = 2;
    h_configure(&s, &cfg);
    assert(h_maintain(&s));
    mount_flash();
    assert(get(3).storage_missing == 9 && get(3).delivery_missing == 3);
    uint32_t loss = UINT32_MAX - 1;
    h_loss(&loss, 9);
    assert(loss == UINT32_MAX);
    puts("PASS same-page reuse, stale intent rejection, write allowance retry, rollup loss "
         "snapshots");
}

static void unknown_index(void)
{
    reset();
    assert(append(OBS_ED, 1) && append(OBS_ED, 2));
    assert(h_ack(&s, 0, 1) && h_protect(&s, (history_range_t){2, 2}, true));
    unsigned page = s.head;
    memcpy(backup, flash, sizeof flash);
    for (unsigned mode = 0; mode < 6; mode++) {
        memcpy(flash, backup, sizeof flash);
        unsigned before = erases;
        if (mode < 3) flash[mode * 256 + 248] ^= 1;
        else if (mode == 3) fail_read = 2;
        else if (mode == 4) fail_read = page + 1;
        else flash[page * PAGE + 28] ^= 1;
        assert(!h_mount(&s, io, 42));
        assert(s.status.index_state == (mode == 5 ? H_INDEX_PARTIAL : H_INDEX_NONE));
        history_filter_t f = {0};
        history_cursor_t c = {0};
        history_range_t gap;
        history_record_t r;
        assert(history_next(&f, &c, &r, &gap) == H_ERROR && !c.started);
        assert(history_export(&f, &c, H_BINARY, 17, collect, &s) == H_ERROR && !c.started);
        f.from = f.to = 1;
        assert(history_next(&f, &c, &r, &gap) == H_ERROR && !c.started);
        if (mode == 5) assert(get(2).event.sequence == 102);
        assert(!h_ack(&s, 0, 2) && !h_protect(&s, (history_range_t){1,1}, true));
        assert(!h_erase_record(&s, 1) && !h_maintain(&s) && erases == before);
    }
    memcpy(flash, backup, sizeof flash);
    mount_flash();
    assert(get(1).event.sequence == 101 && get(2).protected_record && s.status.ack[0] == 1);
    puts("PASS damaged first/middle/latest HM3, interrupted index, exact salvage, sync barrier");
}
static void stop_tests(void)
{
    reset();
    h_cache_t *c = pool(1);
    s.plan = 41;
    s.config.overflow = 3;
    s.status.quota = 1;
    c->incoming = item(OBS_ED, 1);
    h_consume(&s, c, false);
    assert(!h_drain(&s, c, 1, true) && s.status.stopped && c->stop_requested);
    esp_err_t busy[] = {ESP_ERR_INVALID_STATE, ESP_ERR_NO_MEM, ESP_ERR_TIMEOUT};
    for (int i = 0; i < 3; i++) {
        assert(h_stop_due(&s, c));
        h_stop_result(&s, c, busy[i], 0, false);
        assert(!h_stop_due(&s, c) && s.status.stop_state == H_STOP_RETRY);
        s.now = c->stop_at;
    }
    assert(h_stop_due(&s, c));
    h_stop_result(&s, c, ESP_ERR_TIMEOUT, 12, false);
    assert(!h_stop_due(&s, c) && s.status.stop_ticket == 12);
    h_stop_result(&s, c, ESP_ERR_TIMEOUT, 12, true);
    assert(!h_stop_due(&s, c) && s.status.stop_state == H_STOP_CANCELLED);
    s.now = c->stop_at;
    assert(h_stop_due(&s, c));
    h_stop_result(&s, c, ESP_ERR_NOT_FINISHED, 13, false);
    assert(!h_stop_due(&s, c));
    h_stop_result(&s, c, ESP_OK, 13, false);
    assert(s.status.stop_state == H_STOP_DONE && !h_stop_due(&s, c));
    for (int i = 0; i < 4; i++) {
        memset(c, 0, sizeof(*c));
        s.status.stopped = true;
        h_stop_request(&s, c);
        assert(h_stop_due(&s, c));
        if (i == 2) {
            h_stop_result(&s, c, ESP_ERR_NOT_FINISHED, 14, false);
            h_stop_result(&s, c, ESP_FAIL, 14, false);
        } else {
            h_stop_result(&s, c, ESP_ERR_INVALID_STATE, 0, false);
            if (!i) s.plan++;
            if (i == 1) s.status.stopped = false;
            if (i == 3)
                for (int j = 1; j < 12; j++) {
                    s.now = c->stop_at;
                    assert(h_stop_due(&s, c));
                    h_stop_result(&s, c, ESP_ERR_INVALID_STATE, 0, false);
                }
        }
        assert(!h_stop_due(&s, c));
        assert(s.status.stop_state == (i < 2 ? H_STOP_EXPIRED : H_STOP_FAILED));
    }
    free(c);
    puts("PASS Flash STOP, busy, timeout, cancellation, async success/failure, expiry and cap");
}
static void wear_tests(void)
{
    reset();
    assert(append(OBS_ED, 1) && s.status.control_program == 256);
    assert(h_ack(&s, 0, 1) && h_ack(&s, 0, 1) && s.status.control_program == 512);
    assert(h_protect(&s, (history_range_t){1, 1}, true) && s.status.control_program == 768);
    assert(h_protect(&s, (history_range_t){1, 1}, false) && s.status.control_program == 1024);
    uint64_t data = s.status.data_program;
    assert(h_erase_record(&s, 1) && s.status.data_program == data + 4);
    fail_erase = 0;
    partial = 16;
    assert(!h_maintain(&s));
    mount_flash();
    assert(s.status.retirement_program == 4 && s.status.control_program == 4 &&
           s.status.data_erases == 1 && s.status.data_program == 0);
    reset();
    memset(wear, 0, sizeof wear);
    memset(programmed, 0, sizeof programmed);
    s.config.rollup_s = 1;
    s.status.quota = 4096;
    strcpy(s.config.order, "5");
    for (unsigned i = 1; i <= 6100; i++) {
        s.maintenance = 4;
        assert(append(OBS_CHANNEL, i));
    }
    assert(s.status.control_program == programmed[0] && s.status.data_program == programmed[1]);
    assert(s.status.control_program + s.status.data_program == s.status.written);
    assert(s.status.rotation_program == 8ULL * s.status.control_erases);
    assert(s.status.retirement_program == 260ULL * s.status.data_erases);
    for (int group = 0; group <= 1; group++) {
        unsigned low = ~0u, high = 0, total = 0;
        for (unsigned j = group ? CONTROL : 0; j < (group ? PAGES : CONTROL); j++) {
            if (wear[j] < low) low = wear[j];
            if (wear[j] > high) high = wear[j];
            total += wear[j];
        }
        printf("wear %s bytes=%llu erases=%u min=%u max=%u\n",
               group ? "data" : "control", (unsigned long long)programmed[group], total, low, high);
        assert(total == (group ? s.status.data_erases : s.status.control_erases));
        assert(low >= 2 && high - low <= 1);
    }
    printf("retirement=%llu rotation=%llu\n", (unsigned long long)s.status.retirement_program,
           (unsigned long long)s.status.rotation_program);
}
static void preset_tests(void)
{
    probe_preset_t presets[] = {LONG_TERM, STORAGE_BALANCED, STATS_ONLY};
    for (unsigned p = 0; p < 3; p++) {
        reset();
        probe_config_t config;
        assert(!probe_preset(presets[p], &config));
        h_configure(&s, &config.storage);
        h_cache_t *c = pool(256);
        unsigned types[] = {OBS_STATS, OBS_CHANNEL, OBS_BLE, OBS_AP, OBS_ED, OBS_STATE};
        for (unsigned w = 1; w <= 20; w++) {
            s.now = w * 30000000LL;
            for (unsigned j = 0; j < 6; j++) {
                unsigned t = types[j];
                c->incoming = item(t, w);
                monitor_event_t *e = &c->incoming.event;
                e->meta.timestamp_us = s.now;
                if (t == OBS_CHANNEL) {
                    e->channel_stats.from_us = s.now - 30000000;
                    e->channel_stats.to_us = s.now;
                }
                if (t == OBS_STATS) {
                    e->stats.from_us = s.now - 30000000;
                    e->stats.to_us = s.now;
                }
                h_consume(&s, c, false);
            }
            assert(h_drain(&s, c, 256, false));
        }
        assert(h_drain(&s, c, 256, true));
        assert(s.status.count[OBS_STATS] == (p == 2 ? 5 : 20));
        assert(s.status.count[OBS_CHANNEL] == (p == 2 ? 5 : 20));
        unsigned merged = 0, bytes = 0;
        for (unsigned id = 1; id <= s.status.high_id; id++) {
            history_record_t row = get(id);
            if (row.event.meta.type == OBS_STATS || row.event.meta.type == OBS_CHANNEL) {
                merged += row.windows;
                bytes += H_HEADER + row.encoded_bytes;
            }
        }
        assert(merged == 40);
        printf("stats+channel HR3=%u windows=%u ", bytes, merged);
        printf("preset %d logical=%llu charged=%llu program=%llu saved/filtered", presets[p],
               (unsigned long long)s.status.logical, (unsigned long long)s.status.generated,
               (unsigned long long)s.status.written);
        for (unsigned j = 0; j < 6; j++)
            printf(" %u/%u", s.status.count[types[j]], s.status.filtered[types[j]]);
        puts("");
        free(c);
    }
}

static void block_flush(void)
{
    reset();
    h_cache_t *c = pool(64);
    s.config.block_bytes = 4096;
    s.config.compression = HCOMP_FAST;
    s.config.batch_kib = 1024;
    s.config.high = 100;
    for (unsigned i = 1; i <= 40; i++) {
        c->incoming = item(OBS_ED, i);
        h_consume(&s, c, false);
    }
    assert(s.status.records == 40 && s.status.high_id == 0);
    c->flushing = true;
    c->flush_to = c->serial;
    assert(h_drain(&s, c, 32, true) && s.status.high_id == 32 && s.status.records == 8);
    c->incoming = item(OBS_ED, 41);
    h_consume(&s, c, false);
    assert(h_drain(&s, c, 32, true) && s.status.high_id == 40 && s.status.records == 1);
    c->flushing = false;
    h_space(&s);
    assert(s.used_pages == 1 && s.status.block_rows == 40 && s.status.block_count == 2);
    s.now = c->deadline;
    assert(h_drain(&s, c, 32, false) && !s.status.pending && s.status.high_id == 41);
    mount_flash();
    for (unsigned i = 1; i <= 41; i++)
        assert(get(i).event.sequence == 100+i);
    free(c);
    puts("PASS HR4 cache flush fence, deadline, HR3 tail and remount");
}

int main(void)
{
    printf("host index+scratch=%zu record=%zu\n", sizeof(s), sizeof(history_record_t));
    fflush(stdout);
    block_flush();
    unknown_index();
    stop_tests();
    wear_tests();
    preset_tests();
    codec_tests();
    faults();
    sync_tests();
    policies();
    rollups();
    cache_tests();
    checkpoints();
    model();
    reuse_recovery();
    boundary_cuts();
    walk_tests();
    cache_retries();
    ram_cursors();
    pressure();
    retirement_cuts();
    rotation_cuts();
    exports();
    puts("history PASS");
    return 0;
}
