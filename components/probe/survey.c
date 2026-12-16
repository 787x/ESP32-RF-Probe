#include "survey.h"
#include <math.h>

// L-SIG RATE is the on-air code, not the wifi_phy_rate_t TX enum.
unsigned airtime_us(const wifi_obs_t *f, unsigned length, unsigned channel)
{
    if (!length || f->rate >= 16) return 0;
    if (f->phy == 0 && channel <= 14) {
        static const unsigned half[] = {2, 4, 11, 22, 0, 4, 11, 22};
        if (f->rate >= 8 || !half[f->rate]) return 0;
        unsigned r = half[f->rate];
        return (f->rate >= 5 ? 96 : 192) + (16 * length + r - 1) / r;
    }
    if (f->phy == 1) {
        static const unsigned bits[] = {0, 0, 0, 0, 0, 0, 0, 0, 192, 96, 48, 24, 216, 144, 72, 36};
        unsigned n = bits[f->rate];
        if (n) return 20 + 4 * ((16 + 8 * length + 6 + n - 1) / n) + (channel <= 14 ? 6 : 0);
    }
    return 0;
}
static void add(energy_stats_t *r, int v)
{
    if (!r->samples || r->min > v) r->min = v;
    if (!r->samples || r->max < v) r->max = v;
    r->sum += v;
    r->samples++;
}
void survey_observe(survey_t *s, monitor_channel_stats_t *a, const monitor_event_t *e, bool valid,
                    const probe_config_t *c, uint64_t key)
{
    if (e->meta.type == OBS_ED) {
        if (valid)
            add(&a->ed, e->dbm);
        else
            a->invalid++;
        return;
    }
    a->frames++;
    a->bytes += e->length;
    if (e->rssi != 127) {
        add(&a->rssi, e->rssi);
        unsigned bin = (e->rssi < 0 ? -e->rssi : 0) / c->scheduler.histogram_db;
        a->histogram[bin > 15 ? 15 : bin]++;
    }
    if (!valid) a->invalid++;
    if (e->meta.type == OBS_154) {
        if (valid) a->types[e->mac.type]++;
        add(&a->lqi, e->mac.lqi);
        return;
    }
    if (e->meta.type != OBS_WIFI) return;
    const wifi_obs_t *f = &e->wifi;
    if (f->phy < 16) a->phy[f->phy]++;
    if (f->rate < 32) a->rates[f->rate]++;
    add(&a->noise, f->noise);
    unsigned us = valid && c->wifi_monitor.airtime ? airtime_us(f, e->length, e->channel) : 0;
    if (us) {
        a->estimated++;
        a->estimated_bytes += e->length;
        a->airtime_us += us;
    } else {
        a->unknown++;
        a->unknown_bytes += e->length;
    }
    if (!valid) return;
    a->types[f->type]++;
    a->subtypes[f->type][f->subtype]++;
    a->retries += f->retry;
    if (f->truncated) a->incomplete = true;
    if (f->has_load) add(&a->bss_load, f->utilization);
    if (f->has_bssid && !(f->bssid[0] & 1)) {
        uint64_t *keys = s->keys[e->channel];
        for (unsigned i = 0; i < a->unique_bssid; i++)
            if (keys[i] == key) {
                if (f->has_load) s->loads[e->channel][i] = 1u + f->utilization;
                return;
            }
        if (a->unique_bssid < 128) {
            s->loads[e->channel][a->unique_bssid] = f->has_load ? 1u + f->utilization : 0;
            keys[a->unique_bssid++] = key;
        }
        else
            a->incomplete = true;
    }
}
void survey_charge(survey_t *s, monitor_stats_t *w, int64_t end)
{
    if (s->until && end > s->until) end = s->until;
    if (!s->owner || end <= s->since) return;
    int64_t start = s->since > w->from_us ? s->since : w->from_us;
    if (end > start) {
        w->listening_us[s->owner] += end - start;
        s->channels[s->owner][s->channel].listen_us += end - start;
    }
    s->since = end;
}
// Finalize only the intersection with this window. Never credit an
// unconfirmed tail retrospectively, even if a later poll succeeds.
void survey_settle(survey_t *s, monitor_stats_t *w, int64_t boundary)
{
    if (!s->owner) return;
    int64_t known = s->until > 0 ? s->until : s->confirmed;
    int64_t end = s->uncertain_end ? s->uncertain_end : s->until ? known : boundary;
    if (end > boundary) end = boundary;
    survey_charge(s, w, known < boundary ? known : boundary);
    int64_t start = s->since > w->from_us ? s->since : w->from_us;
    if (end > start) {
        monitor_channel_stats_t *a = &s->channels[s->owner][s->channel];
        a->uncertain_us += end - start;
        a->incomplete = true;
        s->since = end;
    }
}
void survey_close(monitor_channel_stats_t *a, rf_id_t id, unsigned ch, const monitor_stats_t *w,
                  const probe_config_t *c, bool unavailable)
{
    a->from_us = w->from_us;
    a->to_us = w->to_us;
    a->protocol = id;
    a->unavailable=unavailable;
    a->channel = ch;
    a->band = id == RF_BLE ? 0 : id == RF_WIFI && ch > 14 ? 5 : 24;
    a->histogram_db = c->scheduler.histogram_db;
    if (id == RF_WIFI)
        a->scope = c->wifi_monitor.management | c->wifi_monitor.control << 1 | c->wifi_monitor.data << 2;
    a->incomplete |= w->incomplete || a->dropped || ((a->frames || a->ed.samples) && !a->listen_us);
    a->state = a->incomplete                  ? SAMPLE_INCOMPLETE
               : unavailable                  ? SAMPLE_UNAVAILABLE
               : a->failures && !a->listen_us ? SAMPLE_FAILED
               : !a->listen_us                ? SAMPLE_NONE
               : a->frames || a->ed.samples   ? SAMPLE_ACTIVITY
                                              : SAMPLE_QUIET;
    a->coverage = w->to_us > w->from_us ? (float)a->listen_us / (w->to_us - w->from_us) : NAN;
    a->frames_s = a->listen_us ? 1e6f * a->frames / a->listen_us : NAN;
    a->bytes_s = a->listen_us ? 1e6f * a->bytes / a->listen_us : NAN;
    a->airtime_fraction = a->listen_us && a->estimated ? (float)a->airtime_us / a->listen_us : NAN;
    if(a->uncertain_us) a->frames_s=a->bytes_s=a->airtime_fraction=NAN;
    a->estimate_coverage = a->frames && id == RF_WIFI ? (float)a->estimated / a->frames : NAN;
}
