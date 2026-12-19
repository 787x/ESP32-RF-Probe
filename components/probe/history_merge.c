#include "history_codec.h"
#include <math.h>
#include <limits.h>
// On overflow the caller retains the two originals. Only merge into scratch.
#define ADD(x, y)                                                                                  \
    do {                                                                                           \
        if (UINT32_MAX - (x) < (y))                                                                \
            return false;                                                                          \
        (x) += (y);                                                                                \
    } while (0)
#define ADD64(x, y)                                                                                \
    do {                                                                                           \
        if (UINT64_MAX - (x) < (y))                                                                \
            return false;                                                                          \
        (x) += (y);                                                                                \
    } while (0)
#define SUM(x, y)                                                                                  \
    do {                                                                                           \
        if (((y) > 0 && (x) > INT64_MAX - (y)) || ((y) < 0 && (x) < INT64_MIN - (y)))              \
            return false;                                                                          \
        (x) += (y);                                                                                \
    } while (0)
#define EXTREMA(a, b, n)                                                                           \
    do {                                                                                           \
        if ((b)->n) {                                                                              \
            if (!(a)->n || (a)->min > (b)->min)                                                    \
                (a)->min = (b)->min;                                                               \
            if (!(a)->n || (a)->max < (b)->max)                                                    \
                (a)->max = (b)->max;                                                               \
        }                                                                                          \
    } while (0)
static bool energy(energy_stats_t *a, const energy_stats_t *b)
{
    EXTREMA(a, b, samples);
    ADD(a->samples, b->samples);
    SUM(a->sum, b->sum);
    return true;
}
static bool total(monitor_stats_t *a, const monitor_stats_t *b)
{
    if (a->to_us != b->from_us || a->mask != b->mask || a->phase != b->phase)
        return false;
    a->to_us = b->to_us;
    a->incomplete |= b->incomplete;
    ADD(a->unassigned, b->unassigned);
    ADD(a->stale_callbacks, b->stale_callbacks);
    ADD(a->overflow, b->overflow);
    a->unique_bssid = a->unique_ssid = UINT32_MAX;
    for (int i = 0; i < 5; i++) {
        ADD64(a->listening_us[i], b->listening_us[i]);
        monitor_counts_t *x = &a->counts[i];
        const monitor_counts_t *y = &b->counts[i];
        EXTREMA(x, y, accepted);
        SUM(x->sum, y->sum);
        if (y->last_us > x->last_us)
            x->last_us = y->last_us;
        ADD(x->fragments, y->fragments);
        ADD(x->received, y->received);
        ADD(x->parsed, y->parsed);
        ADD(x->invalid, y->invalid);
        ADD(x->filtered, y->filtered);
        ADD(x->duplicates, y->duplicates);
        ADD(x->dropped, y->dropped);
        ADD(x->allocation_failures, y->allocation_failures);
        ADD(x->accepted, y->accepted);
    }
    for (int i = 0; i < 3; i++)
        ADD(a->wifi_type[i], b->wifi_type[i]);
    for (int i = 0; i < 178; i++)
        ADD(a->wifi_channel[i], b->wifi_channel[i]);
    for (int i = 0; i < 16; i++)
        if (!energy(&a->ed[i], &b->ed[i]))
            return false;
    return true;
}
static bool channel(monitor_channel_stats_t *a, const monitor_channel_stats_t *b)
{
    if (a->to_us != b->from_us || a->scope != b->scope || a->histogram_db != b->histogram_db ||
        a->protocol != b->protocol || a->band != b->band || a->channel != b->channel ||
        a->unavailable != b->unavailable)
        return false;
    a->to_us = b->to_us;
    if (b->last_success_us > a->last_success_us)
        a->last_success_us = b->last_success_us;
    a->incomplete |= b->incomplete;
    a->unique_bssid = UINT32_MAX;
    ADD(a->visits, b->visits);
    ADD(a->successes, b->successes);
    ADD(a->failures, b->failures);
    ADD(a->frames, b->frames);
    ADD(a->invalid, b->invalid);
    ADD(a->filtered, b->filtered);
    ADD(a->duplicates, b->duplicates);
    ADD(a->dropped, b->dropped);
    ADD(a->retries, b->retries);
    ADD(a->estimated, b->estimated);
    ADD(a->unknown, b->unknown);
    ADD64(a->estimated_bytes, b->estimated_bytes);
    ADD64(a->unknown_bytes, b->unknown_bytes);
    ADD64(a->uncertain_us, b->uncertain_us);
    ADD64(a->planned_us, b->planned_us);
    ADD64(a->listen_us, b->listen_us);
    ADD64(a->wait_us, b->wait_us);
    ADD64(a->bytes, b->bytes);
    ADD64(a->airtime_us, b->airtime_us);
    for (int i = 0; i < 8; i++)
        ADD(a->types[i], b->types[i]);
    for (int i = 0; i < 16; i++)
        ADD(a->histogram[i], b->histogram[i]);
    for (int i = 0; i < 16; i++)
        ADD(a->phy[i], b->phy[i]);
    for (int i = 0; i < 32; i++)
        ADD(a->rates[i], b->rates[i]);
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 16; j++)
            ADD(a->subtypes[i][j], b->subtypes[i][j]);
    if (!energy(&a->rssi, &b->rssi))
        return false;
    if (!energy(&a->noise, &b->noise))
        return false;
    if (!energy(&a->bss_load, &b->bss_load))
        return false;
    if (!energy(&a->bss_by_ap, &b->bss_by_ap))
        return false;
    if (!energy(&a->lqi, &b->lqi))
        return false;
    if (!energy(&a->ed, &b->ed))
        return false;
    a->state = a->incomplete    ? SAMPLE_INCOMPLETE
               : a->unavailable ? SAMPLE_UNAVAILABLE
               : !a->listen_us  ? (a->failures ? SAMPLE_FAILED : SAMPLE_NONE)
                                : (a->frames || a->ed.samples ? SAMPLE_ACTIVITY : SAMPLE_QUIET);
    a->coverage = a->to_us > a->from_us ? (float)a->listen_us / ((uint64_t)a->to_us - (uint64_t)a->from_us) : NAN;
    bool timed = a->listen_us && !a->uncertain_us;
    a->frames_s = timed ? 1e6f * a->frames / a->listen_us : NAN;
    a->bytes_s = timed ? 1e6f * a->bytes / a->listen_us : NAN;
    a->airtime_fraction = timed && a->estimated ? (float)a->airtime_us / a->listen_us : NAN;
    a->estimate_coverage =
        a->frames && a->protocol == RF_WIFI ? (float)a->estimated / a->frames : NAN;
    return true;
}
bool h_merge(history_record_t *a, const history_record_t *b)
{
    monitor_event_t *x = &a->event;
    const monitor_event_t *y = &b->event;
    if (x->meta.type != y->meta.type || x->meta.boot_id != y->meta.boot_id ||
        x->meta.session != y->meta.session || x->meta.revision != y->meta.revision ||
        x->meta.wall_time_valid != y->meta.wall_time_valid ||
        (x->meta.wall_time_valid &&
         (uint64_t)x->meta.wall_us - (uint64_t)x->meta.timestamp_us !=
          (uint64_t)y->meta.wall_us - (uint64_t)y->meta.timestamp_us) ||
        a->reader != b->reader || !b->first_window || x->window_id != b->first_window - 1)
        return false;
    if (x->meta.type == OBS_STATS) {
        if (!total(&x->stats, &y->stats))
            return false;
    } else if (x->meta.type != OBS_CHANNEL || !channel(&x->channel_stats, &y->channel_stats))
        return false;
    ADD(a->windows, b->windows);
    ADD(a->delivery_missing, b->delivery_missing);
    if (b->storage_missing > a->storage_missing)
        a->storage_missing = b->storage_missing;
    x->meta.timestamp_us = y->meta.timestamp_us;
    x->meta.wall_us = y->meta.wall_us;
    x->window_id = y->window_id;
    x->sequence = y->sequence;
    x->partial |= y->partial;
    x->attribution_uncertain |= y->attribution_uncertain;
    x->batch_index = x->batch_count = x->generated = x->delivery_window = 0;
    return true;
}
