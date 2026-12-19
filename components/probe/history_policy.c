#include "history_policy.h"
#include <string.h>
static bool comp_overrides_valid(const char *s)
{
    if (!s || !*s)
        return true;
    for (const char *p = s; *p;) {
        if (*p < '0' || *p > '9')
            return false;
        unsigned t = 0;
        while (*p >= '0' && *p <= '9') {
            t = t * 10 + (unsigned)(*p++ - '0');
            if (t >= STORAGE_TYPES)
                return false;
        }
        if (*p++ != ':')
            return false;
        if (*p < '0' || *p > '4')
            return false;
        p++;
        if (*p == ',') {
            p++;
            if (!*p)
                return false;
        } else if (*p)
            return false;
    }
    return true;
}
bool history_rule(const char *s, history_rule_t *out)
{
    const unsigned max[] = {2, 2, 9, 1000, 3651, 8064, 8064};
    unsigned a[7] = {0};
    for (unsigned i = 0; i < 7; i++) {
        if (*s < '0' || *s > '9')
            return false;
        do {
            a[i] = a[i] * 10 + (*s++ - '0');
            if (a[i] > max[i])
                return false;
        } while (*s >= '0' && *s <= '9');
        if (*s++ != (i == 6 ? 0 : ','))
            return false;
    }
    *out = (history_rule_t){a[0], a[1], a[2], a[3], a[4], a[5], a[6]};
    return !a[5] || a[6] <= a[5];
}
bool history_valid(const storage_config_t *s)
{
    if (s->retry_s > s->retry_ttl_s || s->high <= s->low || s->batch_kib > s->cache_kib || s->cache_kib + s->reserve_kib > 8192 ||
        (s->limit_kib && s->warn_kib > s->limit_kib) || (!!s->age_s != !!s->rollup_s))
        return false;
    unsigned total = s->free_kib;
    for (unsigned i = 0; i < STORAGE_TYPES; i++) {
        history_rule_t r;
        if (!history_rule(s->rule[i], &r) || (i != 2 && r.detail == 2) ||
            (i >= 6 && (!r.detail || (i != 7 && r.hz))) || (r.quota > s->quota_bytes / 1024))
            return false;
        if ((s->soft_mask & (1u << i)) && !r.quota)
            return false;
        if (r.dest && s->mode != 1 && (s->mode == 2 || r.dest == 2))
            total += r.min;
    }
    if (total > s->quota_bytes / 1024 || total > 7996)
        return false;
    for (const char *p = s->order; *p; p++)
        if (*p < '1' || *p > '5' || strchr(p + 1, *p) || (*p == '4' && !s->age_s))
            return false;
    if ((s->block_bytes && s->block_bytes < 512) || !comp_overrides_valid(s->comp_types))
        return false;
    return true;
}
void history_field(probe_field_t *f)
{
    const char *k = f->name + 8;
    f->apply = "storage-commit";
    if (strcmp(k, "enabled"))
        f->dependency = "storage.enabled";
    if (!strcmp(k, "compensate"))
        f->dependency = "storage.enabled && storage.changes && (AP or BLE enabled)";
    if (!strcmp(k, "retry_s") || !strcmp(k, "retry_ttl_s")) {
        f->dependency = "storage.enabled && storage.changes && storage.compensate";
        f->format = "retry_s <= retry_ttl_s";
    }
    if (!strcmp(k, "mode"))
        f->choices = "hybrid|ram|flash";
    if (!strcmp(k, "compression")) {
        f->choices = "off|legacy|fast|balanced|max";
        f->apply = "live";
    }
    if (!strcmp(k, "block_bytes")) {
        f->apply = "live";
        f->format = "0 HR3, 512..16384 HR4 compact bytes";
    }
    if (!strcmp(k, "comp_algo")) {
        f->choices = "auto|cfe|lz4|deflate";
        f->apply = "live";
    }
    if (!strcmp(k, "comp_level") || !strcmp(k, "comp_budget_us") || !strcmp(k, "comp_types"))
        f->apply = "live";
    if (!strcmp(k, "comp_budget_us"))
        f->format = "0 unbounded, else soft per-record or per-block DEFLATE budget";
    if (!strcmp(k, "comp_types"))
        f->format = "type:mode-csv (type 0..11, mode 0..4)";
    if (!strcmp(k, "overflow"))
        f->choices = "ordered|drop|stop-recording|stop-monitor";
    if (!strcmp(k, "ram_full"))
        f->choices = "drop|oldest|low-priority|stop-recording|stop-monitor";
    if (!strcmp(k, "order"))
        f->format = "unique digits: 1 expired 2 ACK 3 low priority 4 rollup 5 oldest";
    if (!strncmp(k, "rule[", 5))
        f->format = "dest(0 off/1 RAM/2 flash),detail(0 meta/1 parsed/2 CSI "
                    "IQ),priority(0-9),Hz(0-1000),days(0 inherit/3651 unlimited),maxKiB,minKiB";
    if (!strcmp(k, "soft_mask"))
        f->format = "one bit per storage.rule index, 1 allows borrowing above maxKiB";
    if (!strcmp(k, "query_budget"))
        f->format = "IDs per cursor step, blocks per filtered summary step";
    if (!strcmp(k, "order"))
        f->dependency = "overflow=ordered, 4 requires age_s and rollup_s";
    if (!strcmp(k, "channel"))
        f->format = "0 all, 1..177 exact channel";
    if (!strcmp(k, "retention_days"))
        f->format = "0 unlimited";
    if (!strcmp(k, "snapshot_s") || !strcmp(k, "warn_kib") || !strcmp(k, "limit_kib"))
        f->format = "0 disabled";
    if (!strcmp(k, "stats_s"))
        f->format = "0 source window, otherwise merge contiguous windows";
    if (!strcmp(k, "rule[2]"))
        f->dependency = "CSI enabled: summary needs csi_summary, IQ needs csi_raw";
    if (!strcmp(k, "protocols"))
        f->format = "mask WiFi=1 BLE=2 MAC=4 ED=8, 0 all";
    if (!strcmp(k, "bands"))
        f->format = "mask 2.4=1 5=2, 0 all";
    if (!strcmp(k, "ack_mask"))
        f->format = "all selected clients 0..3";
    if (!strcmp(k, "age_s") || !strcmp(k, "rollup_s"))
        f->dependency = "age_s and rollup_s both zero or both positive";
    if (!strcmp(k, "batch_kib"))
        f->dependency = "<= cache_kib";
    if (!strcmp(k, "low"))
        f->dependency = "< high";
}
