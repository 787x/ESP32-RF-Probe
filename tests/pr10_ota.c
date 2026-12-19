// Isolated destructive test only. The PR9 test build embeds the PR10 candidate.
#include "history_fixture.h"
#include "esp_heap_caps.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define VERIFY(x)                                                                                  \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            printf("PR10 FAIL %d\n", __LINE__);                                                    \
            return;                                                                                \
        }                                                                                          \
    } while (0)
#define GENERATION UINT64_C(0x1010a4a4)
static const esp_partition_t *part;
static uint8_t bounce[512];
static h_store_t *s;
static unsigned writes, erases;

static bool rd(unsigned off, void *dst, unsigned n)
{
    while (n) {
        unsigned k = n > sizeof(bounce) ? sizeof(bounce) : n;
        if (esp_partition_read(part, off, bounce, k))
            return false;
        memcpy(dst, bounce, k);
        off += k;
        dst = (uint8_t *)dst + k;
        n -= k;
    }
    return true;
}

static bool wr(unsigned off, const void *src, unsigned n)
{
    writes++;
    while (n) {
        unsigned k = n > sizeof(bounce) ? sizeof(bounce) : n;
        memcpy(bounce, src, k);
        if (esp_partition_write(part, off, bounce, k))
            return false;
        off += k;
        src = (const uint8_t *)src + k;
        n -= k;
    }
    return true;
}

static bool er(unsigned page)
{
    erases++;
    if (!(page % 32))
        vTaskDelay(1);
    return !esp_partition_erase_range(part, page * PAGE, PAGE);
}

static const h_io_t io = {rd, wr, er};
static bool read_id(uint64_t id, history_record_t *r)
{
    history_filter_t f = {.from = id, .to = id};
    history_cursor_t c = {0};
    history_range_t gap;
    return h_next(s, &f, &c, r, &gap) == H_RECORD && r->event.meta.id == id;
}

#if PROBE_SCHEMA == 10
static void install(const esp_partition_t *dst)
{
    extern const uint8_t image[] asm("_binary_hr4_bin_start");
    extern const uint8_t end[] asm("_binary_hr4_bin_end");
    esp_ota_handle_t handle;
    VERIFY(!esp_ota_begin(dst, end - image, &handle));
    for (const uint8_t *p = image; p < end;) {
        size_t n = end - p > 4096 ? 4096 : end - p;
        VERIFY(!esp_ota_write(handle, p, n));
        p += n;
        vTaskDelay(1);
    }
    VERIFY(!esp_ota_end(handle));
    VERIFY(!esp_ota_set_boot_partition(dst));
    printf("PR10 OTA install bytes=%u\n", (unsigned)(end - image));
    fflush(stdout);
    vTaskDelay(30);
    esp_restart();
}
#else
extern bool pending_verification(void);
static history_record_t *rows[H_ROWS];
static uint32_t lat[1024];

static int cmp_time(const void *x, const void *y)
{
    uint32_t a = *(const uint32_t *)x, b = *(const uint32_t *)y;
    return (a > b) - (a < b);
}

static void read_bench(uint64_t high);

static void device_bench(void)
{
    for (unsigned run = 0; run < 16; run++) {
        unsigned profile = run / 4, m = run % 4;
        // Erase only the sectors used by the preceding isolated run.
        for (unsigned u = 0; u < s->used_pages; u++)
            VERIFY(er(s->occupied[u]));
        for (unsigned i = 0; i < CONTROL; i++)
            VERIFY(er(i));
        VERIFY(h_mount(s, io, GENERATION) && s->status.state == H_BLANK);
        probe_config_t cfg = probe_defaults();
        if (profile)
            VERIFY(!probe_preset(profile == 1   ? LONG_TERM
                                 : profile == 2 ? STATS_ONLY
                                                : STORAGE_BALANCED,
                                 &cfg));
        cfg.storage.enabled = 1;
        cfg.storage.compression = m & 1 ? HCOMP_BALANCED : HCOMP_MAX;
        cfg.storage.block_bytes = m < 2 ? 0 : (m & 1 ? 4096 : 8192);
        h_configure(s, &cfg.storage);
        rng_state = 0x12345678u;
        unsigned hash = 0, samples = 0;
        for (unsigned t = 0; t < STORAGE_TYPES; t++) {
            if (profile && s->rules[t].dest != 2)
                continue;
            for (unsigned j = 0; j < H_ROWS; j++) {
                *rows[j] = make_record(t, j % 3);
                rows[j]->event.meta.boot_id = 0x1010101010101010ULL;
                rows[j]->event.meta.timestamp_us = (int64_t)(j + 1) * 1000000;
                rows[j]->event.sequence = 11 + j;
                rows[j]->event.window_id = 100 + j;
                rows[j]->generation = GENERATION;
                rows[j]->event.meta.id = 1 + s->status.high_id + j;
                unsigned n = h_encode(&s->codec, rows[j], false);
                VERIFY(n);
                hash = hash * 31 + h_crc(s->codec.wire, n);
            }
            for (unsigned j = 0; j < H_ROWS;) {
                int64_t start = esp_timer_get_time();
                unsigned n = h_append_batch(s, rows + j, H_ROWS - j);
                VERIFY(n);
                lat[samples++] = esp_timer_get_time() - start;
                j += n;
                vTaskDelay(1);
            }
            for (unsigned j = 0; j < H_ROWS; j++) {
                VERIFY(read_id(rows[j]->event.meta.id, &s->next));
                VERIFY(records_equal(&s->codec, rows[j], &s->next));
            }
        }
        qsort(lat, samples, sizeof(*lat), cmp_time);
        h_space(s);
        printf("PR10 BENCH profile=%u mode=%u target=%lu hash=%08x raw=%llu span=%llu pages=%u "
               "blocks=%lu rows=%lu data=%llu control=%llu enc=%llu dec=%llu "
               "batches=%u append_p95=%lu append_p99=%lu\n",
               profile, (unsigned)cfg.storage.compression, (unsigned long)cfg.storage.block_bytes,
               hash, s->status.comp_raw_bytes, s->status.comp_span_bytes, s->used_pages,
               (unsigned long)s->status.block_count, (unsigned long)s->status.block_rows,
               s->status.data_program, s->status.control_program, s->status.comp_encode_us,
               s->status.comp_decode_us, samples, (unsigned long)lat[samples * 95 / 100],
               (unsigned long)lat[samples * 99 / 100]);
    }

    // Force the full physical directory without writing dummy sector headers.
    s->config.overflow = 1;
    for (unsigned j = 0; j < H_ROWS; j++)
        *rows[j] = make_record(OBS_ED, 1);
    for (unsigned i = 0; i < 2304; i++) {
        for (unsigned j = 0; j < H_ROWS; j++) {
            rows[j]->event.meta.timestamp_us = (i * H_ROWS + j) * 10000LL;
            rows[j]->event.sequence = i * H_ROWS + j;
        }
        VERIFY(h_append_batch(s, rows, H_ROWS) == H_ROWS);
        if (!(i % 128))
            printf("PR10 DENSE pages=%u high=%llu\n", s->used_pages, s->status.high_id);
        if (!(i % 8))
            vTaskDelay(1);
    }
    unsigned iterations = 0;
    while (s->free_pages > 1 && iterations < 16000) {
        for (unsigned j = 0; j < 3; j++) {
            *rows[j] = make_record(OBS_CSI, 2);
            rows[j]->event.meta.timestamp_us = iterations * 1000LL + j;
        }
        VERIFY(h_append_batch(s, rows, 3) == 3);
        iterations++;
        if (!(iterations % 200))
            printf("PR10 FILL pages=%u high=%llu\n", s->used_pages, s->status.high_id);
        vTaskDelay(1);
    }
    VERIFY(s->free_pages == 1);
    read_bench(s->status.high_id);
}

static void read_bench(uint64_t high)
{
    int64_t begin = esp_timer_get_time();
    VERIFY(h_mount(s, io, GENERATION) && high == s->status.high_id);
    int64_t mount = esp_timer_get_time() - begin;
    for (unsigned i = 0; i < 1024; i++) {
        int64_t tick = esp_timer_get_time();
        VERIFY(read_id(xrand() % high + 1, &s->next));
        lat[i] = esp_timer_get_time() - tick;
        if (!(i % 32))
            vTaskDelay(1);
    }
    qsort(lat, 1024, sizeof(*lat), cmp_time);
    history_filter_t f = {0};
    history_cursor_t c = {0};
    history_range_t gap;
    begin = esp_timer_get_time();
    for (unsigned i = 0; i < high; i++) {
        VERIFY(h_next(s, &f, &c, &s->next, &gap) == H_RECORD && s->next.event.meta.id == i + 1);
        if (!(i % 128))
            vTaskDelay(1);
    }
    printf("PR10 FULL pages=%u high=%llu mount_us=%lld random_p95=%lu random_p99=%lu "
           "walk_us=%lld index=%lu psram_min=%lu internal_min=%lu stack=%lu\n",
           s->used_pages, high, mount, (unsigned long)lat[972], (unsigned long)lat[1013],
           esp_timer_get_time() - begin, (unsigned long)s->status.index_bytes,
           (unsigned long)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM),
           (unsigned long)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
           (unsigned long)uxTaskGetStackHighWaterMark(NULL));
    printf("PR10 DEVICE PASS\n");
}
#endif

static void run_test(void)
{
    const esp_partition_t *app = esp_ota_get_running_partition();
    const esp_partition_t *dst = esp_ota_get_next_update_partition(NULL);
    part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40, "history");
    VERIFY(part && !part->encrypted && part->address == 0x820000 &&
           part->size == PROBE_HISTORY_BYTES);
    s = heap_caps_calloc(1, sizeof(*s), MALLOC_CAP_SPIRAM);
    VERIFY(s && app && dst);
    h_codec_init(&s->codec, true);
    VERIFY(s->codec.comp);
#ifdef PROBE_PR11_BENCH
    // A reboot after a successful fill must never erase the fixture again.
    if (h_mount(s, io, GENERATION) && s->status.high_id == 79638 &&
        s->status.generation == GENERATION && s->used_pages == 1999) {
        read_bench(79638);
        return;
    }
    for (unsigned j = 0; j < H_ROWS; j++) {
        rows[j] = heap_caps_malloc(sizeof(*rows[j]), MALLOC_CAP_SPIRAM);
        VERIFY(rows[j]);
    }
    VERIFY(!esp_partition_erase_range(part, 0, part->size));
    device_bench();
    return;
#endif
    probe_config_t cfg = probe_defaults();
    cfg.storage.enabled = 1;
    cfg.storage.compression = HCOMP_MAX;
    bool mounted = h_mount(s, io, 123);
    printf("PR10 OTA schema=%d slot=%s mounted=%d high=%llu state=%u\n", PROBE_SCHEMA, app->label,
           mounted, s->status.high_id, s->status.state);
#if PROBE_SCHEMA == 10
    VERIFY(app->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_0);
    if (s->status.generation != GENERATION) {
        h_configure(s, &cfg.storage);
        VERIFY(h_format(s, GENERATION));
        history_record_t row = make_record(OBS_ED, 1);
        VERIFY(h_append(s, &row));
        install(dst);
        return;
    }
    if (mounted) {
        VERIFY(s->status.high_id == 3);
        for (unsigned i = 1; i <= 3; i++) {
            VERIFY(read_id(i, &s->next));
            history_record_t r = make_record(OBS_ED, 1);
            r.generation = GENERATION;
            r.event.meta.id = i;
            VERIFY(records_equal(&s->codec, &r, &s->next));
        }
        printf("PR10 ROLLBACK PR9 read IDs 1..3 PASS\n");
    } else {
        h_space(s);
        VERIFY(s->status.readonly && s->status.state == H_CORRUPT && !writes && !erases);
        VERIFY(!h_append(s, &s->next));
        printf("PR10 DOWNGRADE PR9 readonly writes=0 erases=0 PASS\n");
        VERIFY(!esp_ota_mark_app_valid_cancel_rollback());
    }
    VERIFY(!esp_ota_set_boot_partition(dst));
    fflush(stdout);
    vTaskDelay(30);
    esp_restart();
#else
    VERIFY(app->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_1 && mounted &&
           s->status.generation == GENERATION && pending_verification());
    s->legacy_only = pending_verification();
    cfg.storage.block_bytes = 8192;
    h_configure(s, &cfg.storage);
    for (unsigned j = 0; j < H_ROWS; j++) {
        rows[j] = heap_caps_malloc(sizeof(*rows[j]), MALLOC_CAP_SPIRAM);
        VERIFY(rows[j]);
        *rows[j] = make_record(OBS_ED, 1);
    }
    if (s->status.high_id == 1) {
        for (unsigned i = 2; i <= 3; i++) {
            VERIFY(h_append_batch(s, rows, H_ROWS) == 1 && read_id(i, &s->next));
            VERIFY(s->next.codec <= HCODEC_ZERO_RLE);
        }
        printf("PR10 PENDING legacy PASS\n");
        fflush(stdout);
        vTaskDelay(30);
        esp_ota_mark_app_invalid_rollback_and_reboot();
        VERIFY(false);
    }
    VERIFY(!esp_ota_mark_app_valid_cancel_rollback());
    s->legacy_only = pending_verification();
    VERIFY(!s->legacy_only);
    if (s->status.high_id == 3) {
        for (unsigned j = 0; j < H_ROWS; j++) {
            rows[j]->event.meta.timestamp_us += 1000 * j;
            rows[j]->event.meta.wall_us += 7919 * j;
            rows[j]->event.sequence += j * j;
            rows[j]->event.dbm = -90 + j;
        }
        VERIFY(h_append_batch(s, rows, H_ROWS) == H_ROWS);
        VERIFY(h_protect(s, (history_range_t){5, 5}, true));
        VERIFY(h_erase_record(s, 6) && !h_erase_record(s, 5));
        VERIFY(h_ack(s, 0, 34));
        printf("PR10 CONFIRMED HR4 PASS\n");
        VERIFY(!esp_ota_set_boot_partition(dst));
        fflush(stdout);
        vTaskDelay(30);
        esp_restart();
    }
    VERIFY(s->status.high_id == 35 && read_id(5, &s->next) && s->next.protected_record &&
           !read_id(6, &s->next) && s->status.ack[0] == 34);
    printf("PR10 UPGRADE retained PASS\n");
    VERIFY(h_protect(s, (history_range_t){1, 1}, true));
    strcpy(s->config.order, "5");
    s->status.quota = s->status.live;
    s->maintenance = 4;
    VERIFY(h_append_batch(s, rows, 2) == 2 && s->status.migration_program);
    printf("PR10 MIGRATION bytes=%llu\n", s->status.migration_program);
    VERIFY(h_mount(s, io, 123) && s->status.high_id == 37 && read_id(5, &s->next) &&
           s->next.protected_record && !read_id(6, &s->next) && !read_id(7, &s->next) &&
           s->status.ack[0] == 34);
    printf("PR10 MIGRATION remount PASS\n");
    device_bench();
#endif
}

static void worker(void *arg)
{
    vTaskDelay(200);
    run_test();
    vTaskDelete(NULL);
}

void history_test(void)
{
    if (xTaskCreate(worker, "hr4-ota", 32768, NULL, 5, NULL) != pdPASS)
        printf("PR10 FAIL stack\n");
}
