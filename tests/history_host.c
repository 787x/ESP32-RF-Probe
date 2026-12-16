#include "history_cache.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static unsigned char flash[PROBE_HISTORY_BYTES], backup[PROBE_HISTORY_BYTES];
static int fail_write = -1, fail_read = -1, fail_erase = -1, partial;
static unsigned erases, writes;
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
            assert(good || s.status.state == H_CORRUPT);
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
    flash[s.head * PAGE + s.pages[s.head].offset[1] + 28] ^= 1;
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
    flash[s.head*PAGE+s.pages[s.head].offset[2]+28]^=1;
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
static void exports(void)
{
    reset();
    for (unsigned i = 0; i < STORAGE_TYPES; i++)
        assert(append(i, i + 1));
    for (unsigned fmt = 0; fmt < 4; fmt++) {
        char path[32];
        sprintf(path, "export%u", fmt);
        output = fopen(path, "wb");
        assert(output);
        history_cursor_t c = {0};
        history_filter_t f = {0};
        assert(history_export(&f, &c, fmt, 17, collect, &s) == H_ERROR && !c.started);
        for (unsigned i = 0; i < STORAGE_TYPES; i++)
            assert(history_export(&f, &c, fmt, 17, collect, NULL) == H_RECORD);
        assert(history_export(&f, &c, fmt, 17, collect, NULL) == H_END);
        fclose(output);
    }
    puts("PASS streaming exports, cancellation and retry");
}
int main(void)
{
    printf("host index+scratch=%zu record=%zu\n", sizeof(s), sizeof(history_record_t));
    fflush(stdout);
    codec_tests();
    faults();
    sync_tests();
    policies();
    rollups();
    cache_tests();
    checkpoints();
    model();
    exports();
    puts("history PASS");
    return 0;
}
