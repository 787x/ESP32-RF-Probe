#include "history_internal.h"
#include "history_summary.h"
#include "history_codec.h"
#include "management.h"
#include "esp_random.h"
#include <ctype.h>
#include <stdlib.h>

// RP1 dispatch serializes non-IO requests. Only the worker writes unpublished groups.
enum { RUNNING, READY, CANCELLED, EXPIRED, STALE, FAILED };
static struct {
    summary_table_t *table;
    summary_snapshot_t snap;
    uint32_t id, timeout, stack, copied;
    int64_t start, end, accessed;
    uint64_t gaps;
    atomic_uint state, progress;
    atomic_bool cancel;
} job;

static bool same_snapshot(const summary_snapshot_t *s)
{
    return job.snap.epoch == s->epoch &&
           (job.table->options.filter.cache ||
            (job.snap.generation == s->generation && job.snap.deletions == s->deletions));
}

static int order_token(const void *a, const void *b)
{
    uint64_t x = ((const history_record_t *)a)->token, y = ((const history_record_t *)b)->token;
    return (x > y) - (x < y);
}

static void worker(void *unused)
{
    summary_options_t *o = &job.table->options;
    history_filter_t f = o->filter;
    history_cursor_t cur = {.generation = job.snap.generation};
    int64_t yield_at = NOW + 32;
    unsigned state = READY;
    if (!f.to || f.to > job.snap.high)
        f.to = job.snap.high;
    while (!f.cache && f.to && f.from <= f.to) {
        if (atomic_load(&job.cancel)) {
            state = CANCELLED;
            break;
        }
        if (NOW - job.start >= job.timeout) {
            state = EXPIRED;
            break;
        }
        history_result_t rc = summary_step(&job.snap, job.table, &f, &cur, &job.gaps);
        if (job.table->allocation_failed) {
            state = FAILED;
            break;
        }
        if (rc == H_END)
            break;
        if (rc != H_MORE) {
            state = rc == H_STALE ? STALE : FAILED;
            break;
        }
        atomic_store(&job.progress, (unsigned)(100.0 * cur.after / f.to));
        if (NOW >= yield_at) {
            vTaskDelay(1);
            yield_at = NOW + 32;
        }
    }
    job.copied = f.cache ? 0 : summary_detach();
    if (state == READY && job.snap.count) {
        qsort(job.snap.ram, job.snap.count, sizeof(history_record_t), order_token);
        for (unsigned i = 0; i < job.snap.count; i++) {
            history_record_t *r = job.snap.ram + i;
            if (r->token >= o->filter.from && (!o->filter.to || r->token <= o->filter.to) &&
                h_match(r, &o->filter))
                summary_add(job.table, r);
        }
    }
    if (job.table->allocation_failed)
        state = FAILED;
    free(job.snap.ram);
    job.snap.ram = NULL;
    summary_snapshot_t now;
    if (state == READY && (summary_snapshot(&now, NULL) || !same_snapshot(&now)))
        state = STALE;
    if (atomic_load(&job.cancel))
        state = CANCELLED;
    if (NOW - job.start >= job.timeout)
        state = EXPIRED;
    job.stack = uxTaskGetStackHighWaterMark(NULL);
    job.accessed = job.end = NOW;
    atomic_store(&job.state, state);
    vTaskDelete(NULL);
}

static bool metric(cJSON *v, const char *name, const summary_metric_t *m)
{
    if (!m->n)
        return true;
    double values[] = {m->n, m->min, m->sum / m->n, m->max};
    cJSON *a = cJSON_CreateDoubleArray(values, 4);
    if (a && cJSON_AddItemToObject(v, name, a))
        return true;
    cJSON_Delete(a);
    return false;
}

static bool counts(cJSON *v, const char *name, const uint64_t *data, unsigned n)
{
    cJSON *a = cJSON_AddArrayToObject(v, name);
    if (!a)
        return false;
    for (unsigned i = 0; i < n; i++) {
        cJSON *item = cJSON_CreateNumber(data[i]);
        if (!item || !cJSON_AddItemToArray(a, item)) {
            cJSON_Delete(item);
            return false;
        }
    }
    return true;
}

static bool emit(cJSON *v, const summary_group_t *g)
{
    const summary_key_t *k = &g->key;
    char boot[24];
    snprintf(boot, sizeof boot, "%llu", (unsigned long long)k->boot);
    if (!STR(v, "boot", boot))
        return false;
    if (!NUM(v, "bucket", k->bucket))
        return false;
    if (!NUM(v, "type", k->type))
        return false;
    if (!NUM(v, "protocol", k->protocol))
        return false;
    if (!NUM(v, "band", k->band))
        return false;
    if (!NUM(v, "channel", k->channel))
        return false;
    if (!NUM(v, "first", g->first))
        return false;
    if (!NUM(v, "last", g->last))
        return false;
    if (!NUM(v, "records", g->records))
        return false;
    if (!NUM(v, "snapshots", g->snapshots))
        return false;
    if (!NUM(v, "unsynced", g->unsynced))
        return false;
    if (!NUM(v, "rolled", g->rolled))
        return false;
    if (!NUM(v, "missing", g->missing))
        return false;
    if (!NUM(v, "storageLossPeak", g->storage_peak))
        return false;
    if (!NUM(v, "session", k->session))
        return false;
    if (!NUM(v, "revision", k->revision))
        return false;
    if (g->stats_rows) {
        if (!NUM(v, "statsRows", g->stats_rows))
            return false;
        if (!NUM(v, "incompleteStats", g->stats_incomplete))
            return false;
        if (!counts(v, "protocolListen", g->stats_listen, RF_COUNT))
            return false;
        if (!counts(v, "received", g->received, RF_COUNT))
            return false;
        if (!counts(v, "losses", g->losses, RF_COUNT))
            return false;
    }
    if (*k->identity) {
        if (!STR(v, "identity", k->identity))
            return false;
        if (!NUM(v, "addrType", k->addr_type))
            return false;
    }
    if (g->gen) {
        if (!STR(v, "ssid", g->ssid))
            return false;
        if (!STR(v, "country", g->country))
            return false;
        if (g->country_count && g->country_missing && !NUM(v, "mixedMissing", 1))
            return false;
        if (g->country_count > 1) {
            char list[SUMMARY_CODES * 4] = {0};
            for (unsigned i = 0; i < g->country_count; i++) {
                if (i)
                    strcat(list, ",");
                strcat(list, g->codes[i]);
            }
            if (!STR(v, "countries", list) || !NUM(v, "codesTruncated", g->codes_truncated))
                return false;
        }
        if (!NUM(v, "primary", g->primary))
            return false;
        if (!NUM(v, "width", g->width))
            return false;
        if (!NUM(v, "center0", g->center))
            return false;
        if (!NUM(v, "gen", g->gen))
            return false;
        if (!NUM(v, "sec", g->sec))
            return false;
        if (!NUM(v, "changes", g->changes))
            return false;
    }
    if (!metric(v, "signal", &g->signal))
        return false;
    if (!metric(v, "noise", &g->noise))
        return false;
    if (!metric(v, "energy", &g->ed))
        return false;
    if (!metric(v, "load", &g->load))
        return false;
    if (!metric(v, "clients", &g->stations))
        return false;
    if (!g->windows)
        return true;
    if (!NUM(v, "listen", g->listen))
        return false;
    if (!NUM(v, "planned", g->planned))
        return false;
    if (!NUM(v, "valid", g->valid))
        return false;
    if (!NUM(v, "unknownWindows", g->unknown_windows) || !NUM(v, "scopes", g->scopes))
        return false;
    if (!NUM(v, "windows", g->windows))
        return false;
    if (!NUM(v, "rejected", g->rejected))
        return false;
    if (!NUM(v, "crossings", g->crossings))
        return false;
    if (!NUM(v, "dropped", g->dropped))
        return false;
    if (!g->listen)
        return true;
    if (!NUM(v, "frames", g->frames))
        return false;
    if (!NUM(v, "fps", g->frames * 1e6 / g->listen))
        return false;
    if (!NUM(v, "airUs", g->air))
        return false;
    if (!NUM(v, "estimated", g->estimated))
        return false;
    if (!NUM(v, "unknown", g->unknown))
        return false;
    if (!counts(v, "rateUs", g->rate_us, 12))
        return false;
    if (!counts(v, "frameTypes", g->types, 8))
        return false;
    if (!counts(v, "phy", g->phy, 16))
        return false;
    if (!counts(v, "subtypes", g->subtypes, 48))
        return false;
    return true;
}

static void release_result(void)
{
    if (job.table)
        summary_reset(job.table);
    free(job.table);
    job.table = NULL;
    job.id = 0;
}

void summary_tick(void)
{
    if (!job.table)
        return;
    unsigned state = atomic_load(&job.state);
    if (state != RUNNING && (state == CANCELLED || NOW - job.accessed >= 60000))
        release_result();
}

static esp_err_t start(cJSON *p, const history_filter_t *f, cJSON *out)
{
    summary_options_t o;
    memset(&o, 0, sizeof(o));
    o.filter = *f;
    const char *group, *identity, *country;
    uint32_t timeout;
    if (!opt_str(p, "group", "spectrum", &group) || !opt_str(p, "identity", "", &identity) ||
        !opt_str(p, "country", "", &country) ||
        !opt_u32(p, "capacity", 512, 1, SUMMARY_MAX, &o.capacity) ||
        !opt_u32(p, "bucket", 0, 0, 2592000, &o.seconds) ||
        !opt_u32(p, "timeout", 300, 1, 900, &timeout) || !opt_bool(p, "split", false, &o.split) ||
        !opt_bool(p, "combined", false, &o.combined) ||
        (o.combined && (f->from || f->to || f->cache)))
        return ESP_ERR_INVALID_ARG;
    if (!strcmp(group, "spectrum"))
        o.device = o.channel = true;
    else if (!strcmp(group, "device"))
        o.device = true;
    else if (!strcmp(group, "ssid"))
        o.ssid = true;
    else if (!strcmp(group, "channel"))
        o.channel = true;
    else if (!strcmp(group, "band"))
        o.band = true;
    else if (!strcmp(group, "protocol"))
        o.protocol = true;
    else if (!strcmp(group, "type"))
        o.type = true;
    else if (strcmp(group, "all"))
        return ESP_ERR_INVALID_ARG;
    if (o.channel || o.device || o.ssid)
        o.band = true;
    if (o.band)
        o.protocol = true;
    if (o.protocol)
        o.type = true;
    unsigned n = strlen(identity);
    if (n > 64 || (n & 1) || (!o.ssid && n && n != 12))
        return ESP_ERR_INVALID_ARG;
    for (unsigned i = 0; i < n; i++) {
        if (!isxdigit((unsigned char)identity[i]))
            return ESP_ERR_INVALID_ARG;
        o.identity[i] = tolower((unsigned char)identity[i]);
    }
    unsigned cn = strlen(country);
    if (cn) {
        if (cn == 4 && toupper((unsigned char)country[0]) == 'N' &&
            toupper((unsigned char)country[1]) == 'O' &&
            toupper((unsigned char)country[2]) == 'N' &&
            toupper((unsigned char)country[3]) == 'E') {
            strcpy(o.country, "NONE");
        } else if ((cn == 2 || cn == 3) && isalnum((unsigned char)country[0]) &&
                   isalnum((unsigned char)country[1])) {
            o.country[0] = (char)toupper((unsigned char)country[0]);
            o.country[1] = (char)toupper((unsigned char)country[1]);
            if (cn == 3) {
                char env = (char)toupper((unsigned char)country[2]);
                if (env != 'I' && env != 'O' && env != 'X')
                    return ESP_ERR_INVALID_ARG;
                o.country[2] = env;
            }
        } else {
            return ESP_ERR_INVALID_ARG;
        }
    }
    if (job.table && atomic_load(&job.state) == RUNNING)
        return ESP_ERR_INVALID_STATE;
    summary_snapshot_t snap;
    if (job.table && !f->cache && !o.combined && atomic_load(&job.state) == READY &&
        NOW - job.end < 60000 && !memcmp(&o, &job.table->options, sizeof o) &&
        !summary_snapshot(&snap, NULL) && same_snapshot(&snap) &&
        snap.removals == job.snap.removals && snap.high == job.snap.high) {
        NUM(out, "cached", 1);
        return ESP_OK;
    }
    release_result();
    CHECK_RPC(summary_snapshot(&snap, &o));
    job.table = EXT(sizeof(summary_table_t));
    if (!job.table) {
        if (!f->cache)
            summary_detach();
        free(snap.ram);
        return ESP_ERR_NO_MEM;
    }
    memcpy(&job.table->options, &o, sizeof o);
    job.snap = snap;
    job.id = esp_random() | 1u;
    job.timeout = timeout * 1000;
    job.gaps = 0;
    job.start = NOW;
    atomic_store(&job.state, RUNNING);
    atomic_store(&job.progress, 0);
    atomic_store(&job.cancel, false);
    // A self-deleting worker's stack is reclaimed by the idle task. A RAM
    // snapshot can finish before the next request, with its stack still pending.
    for (unsigned attempt = 0; attempt < 3; attempt++) {
        if (xTaskCreate(worker, "summary", 8192, NULL, 3, NULL) == pdPASS)
            return ESP_OK;
        if (attempt < 2)
            vTaskDelay(2);
    }
    if (!f->cache)
        summary_detach();
    free(snap.ram);
    release_result();
    return ESP_ERR_NO_MEM;
}

esp_err_t summary_rpc(cJSON *p, cJSON *out, const history_filter_t *f)
{
    uint32_t id, offset;
    bool cancel;
    if (!opt_u32(p, "job", 0, 1, UINT32_MAX, &id) ||
        !opt_u32(p, "offset", 0, 0, SUMMARY_MAX, &offset) || !opt_bool(p, "cancel", false, &cancel))
        return ESP_ERR_INVALID_ARG;
    if (id) {
        cJSON *v;
        cJSON_ArrayForEach(v, p)
        {
            if (strcmp(v->string, "cmd") && strcmp(v->string, "job") &&
                strcmp(v->string, "offset") && strcmp(v->string, "cancel"))
                return ESP_ERR_INVALID_ARG;
        }
    }
    if (!id) {
        if (offset || cancel)
            return ESP_ERR_INVALID_ARG;
        CHECK_RPC(start(p, f, out));
    } else if (!job.table || job.id != id)
        return ESP_ERR_INVALID_STATE;
    NUM(out, "job", job.id);
    BIG(out, "generation", job.snap.generation);
    BIG(out, "high", job.snap.high);
    BIG(out, "serial", job.snap.serial);
    unsigned state = atomic_load(&job.state);
    if (cancel) {
        atomic_store(&job.cancel, true);
        if (state != RUNNING)
            release_result();
        STR(out, "state", "cancelled");
        return ESP_OK;
    }
    if (state == READY) {
        summary_snapshot_t now;
        CHECK_RPC(summary_snapshot(&now, NULL));
        if (!same_snapshot(&now))
            state = STALE;
    }
    const char *states[] = {"running", "ready", "cancelled", "timeout", "stale", "failed"};
    STR(out, "state", states[state]);
    NUM(out, "progress", state == READY ? 100 : atomic_load(&job.progress));
    NUM(out, "ms", (state == RUNNING ? NOW : job.end) - job.start);
    if (state != RUNNING)
        NUM(out, "stackFree", job.stack);
    if (state != RUNNING)
        NUM(out, "copiedPages", job.copied);
    if (state != READY) {
        if (state != RUNNING)
            release_result();
        return ESP_OK;
    }
    if (offset > job.table->count)
        return ESP_ERR_INVALID_ARG;
    job.accessed = NOW;
    summary_table_t *t = job.table;
    BIG(out, "gaps", job.gaps);
    NUM(out, "skipped", t->skipped);
    NUM(out, "overflow", t->overflow);
    NUM(out, "total", t->count);
    NUM(out, "seconds", t->options.seconds);
    cJSON *rows = cJSON_AddArrayToObject(out, "rows");
    if (!rows)
        return ESP_ERR_NO_MEM;
    for (unsigned i = 0; i < 6 && offset < t->count; i++) {
        cJSON *v = cJSON_CreateObject();
        if (!v || !cJSON_AddItemToArray(rows, v)) {
            cJSON_Delete(v);
            return ESP_ERR_NO_MEM;
        }
        if (!emit(v, summary_group(t, offset++)))
            return ESP_ERR_NO_MEM;
    }
    NUM(out, "next", offset);
    return ESP_OK;
}
