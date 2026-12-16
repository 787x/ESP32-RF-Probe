#include "history_store.h"
#include <string.h>
#define META 256u
#define COMMIT 0x314d4f43u
#define LIVE 0xffffffffu
#define STATUS s->status
static bool blank(const uint8_t *p, unsigned n)
{
    while (n--)
        if (*p++ != 255)
            return false;
    return true;
}
static bool fault(h_store_t *s, history_state_t state)
{
    STATUS.state = state;
    STATUS.error = state == H_IO ? ESP_FAIL : ESP_ERR_INVALID_CRC;
    if (state == H_IO)
        STATUS.io_errors++;
    else
        STATUS.recovery_errors++;
    return false;
}
static bool fetch(h_store_t *s, unsigned off, void *p, unsigned n)
{
    return s->io.read(off, p, n) || fault(s, H_IO);
}
static bool program(h_store_t *s, unsigned off, const void *p, unsigned n)
{
    if (!s->io.write(off, p, n)) {
        STATUS.write_errors++;
        return fault(s, H_IO);
    }
    STATUS.written += n;
    return true;
}
static bool erase(h_store_t *s, unsigned i)
{
    if (!s->io.erase(i)) {
        STATUS.erase_errors++;
        return fault(s, H_IO);
    }
    STATUS.erased += PAGE;
    return true;
}
static bool budget(h_store_t *s, unsigned bytes)
{
    if (!s->config.limit_kib || STATUS.written + bytes <= s->config.limit_kib * 1024ULL)
        return true;
    STATUS.write_limited = true;
    return false;
}
static bool writable(h_store_t *s) { return STATUS.state == H_READY; }
// Rotate immutable metadata snapshots. The last published slot is never erased first.
static bool checkpoint(h_store_t *s)
{
    if (!writable(s) || !budget(s, META) || s->serial == UINT64_MAX)
        return false;
    unsigned slot = s->serial ? (s->slot + 1) % (CONTROL * PAGE / META) : 0;
    unsigned off = slot * META;
    if (!(off % PAGE) && s->serial && !erase(s, off / PAGE))
        return false;
    if (off % PAGE) {
        if (!fetch(s, off, s->buf, META))
            return false;
        if (!blank(s->buf, META)) {
            slot = ((off / PAGE + 1) % CONTROL) * PAGE / META;
            off = slot * META;
            if (!erase(s, off / PAGE))
                return false;
        }
    }
    uint8_t *p = s->buf;
    memset(p, 0, META);
    memcpy(p, "HM3\1", 4);
    h_put(p + 4, STATUS.generation, 8);
    h_put(p + 12, s->serial + 1, 8);
    h_put(p + 20, STATUS.high_id, 8);
    for (int i = 0; i < 4; i++)
        h_put(p + 28 + i * 8, STATUS.ack[i], 8);
    for (int i = 0; i < LOCKS; i++) {
        h_put(p + 60 + 16 * i, s->locks[i].first, 8);
        h_put(p + 68 + 16 * i, s->locks[i].last, 8);
    }
    h_put(p + 248, h_crc(p, 248), 4);
    h_put(p + 252, COMMIT, 4);
    if (!program(s, off, p, 252) || !program(s, off + 252, p + 252, 4) ||
        !fetch(s, off, s->codec.raw, META))
        return false;
    if (memcmp(p, s->codec.raw, META))
        return fault(s, H_IO);
    s->slot = slot;
    s->serial++;
    s->checkpoint = STATUS.high_id;
    return true;
}
static bool metadata(h_store_t *s)
{
    for (unsigned i = 0; i < CONTROL; i++) {
        if (!fetch(s, i * PAGE, s->buf, PAGE))
            return false;
        for (unsigned j = 0; j < PAGE; j += META) {
            uint8_t *p = s->buf + j;
            if (blank(p, META))
                continue;
            if (memcmp(p, "HM3\1", 4))
                return fault(s, H_INCOMPATIBLE);
            if (h_get(p + 252, 4) != COMMIT) {
                if (blank(p + 252, 4)) {
                    STATUS.recovery_errors++;
                    continue;
                }
                fault(s, H_CORRUPT);
                continue;
            }
            if (h_get(p + 248, 4) != h_crc(p, 248)) {
                fault(s, H_CORRUPT);
                continue;
            }
            uint64_t g = h_get(p + 4, 8), serial = h_get(p + 12, 8);
            if (!g || !serial || (s->serial && STATUS.generation != g))
                return fault(s, H_CORRUPT);
            if (serial <= s->serial)
                continue;
            STATUS.generation = g;
            s->serial = serial;
            s->slot = (i * PAGE + j) / META;
            STATUS.high_id = s->checkpoint = h_get(p + 20, 8);
            for (int k = 0; k < 4; k++)
                STATUS.ack[k] = h_get(p + 28 + 8 * k, 8);
            for (int k = 0; k < LOCKS; k++)
                s->locks[k] =
                    (history_range_t){h_get(p + 60 + 16 * k, 8), h_get(p + 68 + 16 * k, 8)};
        }
    }
    return true;
}
static bool locked(h_store_t *s, uint64_t id)
{
    for (int i = 0; i < LOCKS; i++)
        if (id >= s->locks[i].first && id <= s->locks[i].last)
            return true;
    return false;
}
static bool archived(h_store_t *s, uint64_t id)
{
    for (int i = 0; i < 4; i++)
        if ((s->config.ack_mask & (1u << i)) && STATUS.ack[i] < id)
            return false;
    return true;
}
bool h_ack(h_store_t *s, unsigned client, uint64_t through)
{
    if (client >= 4 || through > STATUS.high_id || !writable(s))
        return false;
    uint64_t old = STATUS.ack[client];
    if (through <= old)
        return true;
    STATUS.ack[client] = through;
    if (checkpoint(s))
        return true;
    STATUS.ack[client] = old;
    return false;
}
bool h_protect(h_store_t *s, history_range_t r, bool enable)
{
    if (!r.first || r.last < r.first || r.last > STATUS.high_id || !writable(s))
        return false;
    int empty = -1;
    for (int i = 0; i < LOCKS; i++) {
        history_range_t old = s->locks[i];
        if (!old.first)
            empty = i;
        if (old.first == r.first && old.last == r.last) {
            if (enable)
                return true;
            s->locks[i] = (history_range_t){0};
            if (checkpoint(s))
                return true;
            s->locks[i] = old;
            return false;
        }
    }
    if (!enable)
        return true;
    if (empty < 0)
        return false;
    s->locks[empty] = r;
    if (checkpoint(s))
        return true;
    s->locks[empty] = (history_range_t){0};
    return false;
}
void h_configure(h_store_t *s, const storage_config_t *c)
{
    s->config = *c;
    STATUS.enabled = c->enabled;
    STATUS.full = STATUS.stopped = STATUS.write_limited = false;
    STATUS.quota = c->quota_bytes < (PAGES - CONTROL - 1) * PAGE ? c->quota_bytes
                                                                 : (PAGES - CONTROL - 1) * PAGE;
    for (int i = 0; i < STORAGE_TYPES; i++)
        history_rule(c->rule[i], s->rules + i);
}
static void account(h_store_t *s, h_page_t *a, unsigned j, bool add)
{
    int n = add ? (int)a->size[j] : -(int)a->size[j];
    STATUS.live += n;
    STATUS.bytes[a->type] += n;
    STATUS.count[a->type] += add ? 1 : -1;
    a->live += n;
}
static unsigned span(unsigned n) { return ((n + 3) & ~3u) + 8; }
static void occupy(h_store_t *s, unsigned page)
{
    if (!s->allocated[page]) {
        s->occupied[s->used_pages++] = page;
        s->allocated[page] = true;
    }
}
static void index_record(h_store_t *s, h_page_t *a, const history_record_t *r, unsigned n,
                         bool live)
{
    const monitor_event_t *e = &r->event;
    unsigned j = a->count++;
    unsigned page = a - s->pages;
    occupy(s, page);
    if (live) {
        uint16_t *hint = &s->recent[e->meta.id % RECENT];
        if (!*hint || s->pages[*hint / SLOTS].ids[*hint % SLOTS] < e->meta.id)
            *hint = page * SLOTS + j;
    }
    if (!j) {
        a->boot = e->meta.boot_id;
        a->first_us = e->meta.type == OBS_CHANNEL ? e->channel_stats.from_us
                      : e->meta.type == OBS_STATS ? e->stats.from_us
                                                  : e->meta.timestamp_us;
        a->type = e->meta.type;
        a->channel = e->channel;
        a->protocol = r->protocol;
        a->rolled = r->rolled;
    }
    if (a->boot != e->meta.boot_id)
        a->mixed = true;
    if (e->meta.timestamp_us > a->last_us)
        a->last_us = e->meta.timestamp_us;
    a->ids[j] = live ? e->meta.id : 0;
    a->offset[j] = a->used;
    a->size[j] = span(n);
    a->used += span(n);
    if (live)
        account(s, a, j, true);
    if (e->meta.id > STATUS.high_id)
        STATUS.high_id = e->meta.id;
}
static bool scan(h_store_t *s, unsigned i)
{
    if (!fetch(s, i * PAGE, s->buf, PAGE))
        return false;
    h_page_t *a = s->pages + i;
    if (blank(s->buf, PAGE)) {
        s->free_pages++;
        return true;
    }
    occupy(s, i);
    if (!s->serial)
        return fault(s, H_INCOMPATIBLE);
    while (a->used < PAGE) {
        unsigned left = PAGE - a->used;
        uint8_t *p = s->buf + a->used;
        if (blank(p, left))
            break;
        if (a->count == SLOTS || left < H_HEADER || memcmp(p, "HR3\1", 4))
            return fault(s, H_CORRUPT);
        unsigned n = H_HEADER + h_get(p + 20, 2);
        if (n > H_MAX || span(n) > left || h_get(p + span(n) - 8, 4) != COMMIT) {
            a->sealed = true;
            STATUS.recovery_errors++;
            // Never recycle an ambiguous tail. A fully erased commit word is an interrupted append.
            if (n > H_MAX || span(n) > left || !blank(p + span(n) - 8, left - span(n) + 8))
                return fault(s, H_CORRUPT);
            break;
        }
        memcpy(s->codec.wire, p, n);
        history_record_t *r = &s->work;
        uint32_t tag = h_get(p + span(n) - 4, 4);
        if (!h_decode(&s->codec, r, n) || r->generation != STATUS.generation || !r->event.meta.id ||
            r->pending || r->token || (tag && tag != LIVE) ||
            (a->count && (a->type != r->event.meta.type || a->rolled != r->rolled))) {
            // The commit tag establishes a plausible frame boundary. All later frames
            // must still pass independent CRC and generation checks. No more writes.
            fault(s, H_CORRUPT);
            a->sealed = true;
            a->used += span(n);
            continue;
        }
        index_record(s, a, r, n, tag == LIVE);
        if (r->event.meta.id == STATUS.high_id)
            s->head = i;
    }
    return true;
}
static bool read_at(h_store_t *s, unsigned i, unsigned j, history_record_t *r)
{
    h_page_t *a = s->pages + i;
    unsigned n = a->size[j] - 8;
    if (!fetch(s, i * PAGE + a->offset[j], s->codec.wire, n))
        return false;
    unsigned length = H_HEADER + h_get(s->codec.wire + 20, 2);
    if (length > n || !h_decode(&s->codec, r, length) || r->generation != STATUS.generation ||
        r->event.meta.id != a->ids[j])
        return fault(s, H_CORRUPT);
    r->protected_record = locked(s, a->ids[j]);
    r->archived = archived(s, a->ids[j]);
    STATUS.reads++;
    return true;
}
static bool release(h_store_t *s, unsigned i, unsigned reason)
{
    h_page_t *a = s->pages + i;
    if (!writable(s) || a->sealed)
        return false;
    if (STATUS.high_id > s->checkpoint) {
        for (unsigned j = 0; j < a->count; j++)
            if (a->ids[j] == STATUS.high_id && !checkpoint(s))
                return false;
    }
    if (!erase(s, i))
        return false;
    STATUS.last_eviction = reason;
    STATUS.last_evicted_type = a->type;
    for (unsigned j = 0; j < a->count; j++)
        if (a->ids[j]) {
            account(s, a, j, false);
            STATUS.evicted[reason]++;
        }
    for (unsigned u = 0; u < s->used_pages; u++)
        if (s->occupied[u] == i) {
            s->occupied[u] = s->occupied[--s->used_pages];
            break;
        }
    s->allocated[i] = false;
    memset(a, 0, sizeof(*a));
    s->free_pages++;
    return true;
}
static bool replay(h_store_t *s)
{
    for (unsigned i = CONTROL; i < PAGES; i++) {
        h_page_t *a = s->pages + i;
        if (!a->rolled)
            continue;
        for (unsigned j = 0; j < a->count; j++)
            if (a->ids[j]) {
                history_record_t *r = &s->work;
                if (!read_at(s, i, j, r))
                    return false;
                unsigned k = r->subject;
                if (k < CONTROL || k >= PAGES || k == i)
                    return fault(s, H_CORRUPT);
                h_page_t *old = s->pages + k;
                if (STATUS.state == H_CORRUPT) {
                    // Interrupted erase can leave just a subset of the old IDs.
                    for (unsigned l = 0; l < old->count; l++)
                        if (old->ids[l] && old->ids[l] >= r->value && old->ids[l] <= r->end) {
                            account(s, old, l, false);
                            old->ids[l] = 0;
                        }
                    continue;
                }
                if (old->count && old->ids[0] == r->value) {
                    if (old->ids[old->count - 1] != r->end || old->type != a->type || old->rolled)
                        return fault(s, H_CORRUPT);
                    if (!release(s, k, 4))
                        return false;
                }
            }
    }
    return true;
}
bool h_mount(h_store_t *s, h_io_t io, uint64_t generation)
{
    memset(s, 0, sizeof(*s));
    s->io = io;
    STATUS.total = PROBE_HISTORY_BYTES;
    STATUS.state = H_READY;
    if (!metadata(s))
        return false;
    for (unsigned i = CONTROL; i < PAGES; i++)
        if (!scan(s, i) && STATUS.state == H_IO)
            return false;
    if (STATUS.state != H_READY) {
        if (STATUS.state == H_CORRUPT)
            replay(s);
        return false;
    }
    if (!s->serial) {
        if (STATUS.recovery_errors)
            return fault(s, H_CORRUPT);
        STATUS.state = H_BLANK;
        STATUS.generation = generation;
        return generation != 0;
    }
    return replay(s);
}
bool h_format(h_store_t *s, uint64_t generation)
{
    if (!generation || generation == STATUS.generation)
        return false;
    for (unsigned i = PAGES; i--;)
        if (!erase(s, i))
            return false;
    storage_config_t c = s->config;
    if (!h_mount(s, s->io, generation))
        return false;
    h_configure(s, &c);
    STATUS.state = H_READY;
    return checkpoint(s);
}
bool h_erase_record(h_store_t *s, uint64_t id)
{
    if (!id || !writable(s) || locked(s, id))
        return false;
    for (unsigned u = 0; u < s->used_pages; u++) {
        unsigned i = s->occupied[u];
        h_page_t *a = s->pages + i;
        for (unsigned j = 0; j < a->count; j++)
            if (a->ids[j] == id) {
                if (id == STATUS.high_id && id > s->checkpoint && !checkpoint(s))
                    return false;
                if (!budget(s, 4))
                    return false;
                uint32_t zero = 0;
                if (!program(s, i * PAGE + a->offset[j] + a->size[j] - 4, &zero, 4))
                    return false;
                account(s, a, j, false);
                a->ids[j] = 0;
                STATUS.evicted[0]++;
                return true;
            }
    }
    return false;
}

void h_space(h_store_t *s)
{
    STATUS.oldest = STATUS.newest = STATUS.protected_bytes = STATUS.reclaimable = 0;
    STATUS.writable = s->free_pages > 1 ? (s->free_pages - 1) * PAGE : 0;
    STATUS.overhead = CONTROL * PAGE;
    STATUS.blank_bytes = s->free_pages * PAGE;
    STATUS.occupied = 0;
    STATUS.readonly = STATUS.state != H_READY && STATUS.state != H_BLANK;
    STATUS.degraded =
        STATUS.readonly || STATUS.recovery_errors || STATUS.full || STATUS.write_limited;
    memcpy(STATUS.protected_ranges, s->locks, sizeof(s->locks));
    for (unsigned u = 0; u < s->used_pages; u++) {
        unsigned i = s->occupied[u];
        h_page_t *a = s->pages + i;
        if (!a->count && !a->sealed)
            continue;
        STATUS.occupied += a->used;
        STATUS.reclaimable += a->used - a->live;
        if (!a->sealed && a->count < SLOTS && PAGE - a->used >= span(H_HEADER + 108))
            STATUS.writable += PAGE - a->used;
        else
            STATUS.overhead += PAGE - a->used;
        for (unsigned j = 0; j < a->count; j++) {
            uint64_t id = a->ids[j];
            if (!id)
                continue;
            if (locked(s, id))
                STATUS.protected_bytes += a->size[j];
            if (!STATUS.oldest || id < STATUS.oldest)
                STATUS.oldest = id;
            if (STATUS.newest < id)
                STATUS.newest = id;
        }
    }
}
static bool age(h_store_t *s, h_page_t *a, uint64_t seconds)
{
    return seconds && s->boot && a->boot == s->boot && !a->mixed && s->now >= a->last_us &&
           (uint64_t)(s->now - a->last_us) >= seconds * 1000000;
}
static unsigned find_victim(h_store_t *s, unsigned t, bool same, const char *order,
                            history_victim_t *out)
{
    for (; *order; order++) {
        unsigned reason = *order - '0', pick = 0, priority = 10;
        uint64_t oldest = UINT64_MAX;
        bool borrowed = false;
        for (unsigned u = 0; u < s->used_pages; u++) {
            unsigned i = s->occupied[u];
            h_page_t *a = s->pages + i;
            unsigned k = a->type;
            if (!a->live || a->sealed || (same && t != k))
                continue;
            history_rule_t rule = s->rules[k];
            if (STATUS.bytes[k] - a->live < rule.min * 1024u)
                continue;
            unsigned days = rule.days ? rule.days : s->config.retention_days;
            if (reason == 1 && (days == 3651 || !age(s, a, days * 86400ULL)))
                continue;
            if (reason == 3 && (rule.priority >= s->rules[t].priority || rule.priority > priority))
                continue;
            if (reason == 4 &&
                ((k != OBS_STATS && k != OBS_CHANNEL) || a->rolled || a->count < 2 ||
                 a->incompatible || a->used != a->live || !age(s, a, s->config.age_s)))
                continue;
            uint64_t first = 0, last = 0;
            bool blocked = false;
            for (unsigned j = 0; j < a->count; j++)
                if (a->ids[j]) {
                    uint64_t id = a->ids[j];
                    if (!first)
                        first = id;
                    last = id;
                    if (locked(s, id) || (reason == 2 && !archived(s, id))) {
                        blocked = true;
                        break;
                    }
                }
            // Within a strategy prefer a borrower, without bypassing protection or minima.
            bool over = (s->config.soft_mask & (1u << k)) && STATUS.bytes[k] > rule.quota * 1024u;
            if (blocked || (borrowed && !over) ||
                (over == borrowed && (reason != 3 || rule.priority == priority) && first >= oldest))
                continue;
            borrowed = over;
            pick = i;
            oldest = first;
            priority = rule.priority;
            *out = (history_victim_t){{first, last}, k, reason, a->live};
        }
        if (pick)
            return pick;
    }
    return 0;
}
bool h_victim(h_store_t *s, unsigned t, history_victim_t *out)
{
    return t < STORAGE_TYPES && !s->config.overflow &&
           find_victim(s, t, false, s->config.order, out);
}
static unsigned destination(h_store_t *s, history_record_t *r, unsigned bytes, unsigned exclude)
{
    unsigned t = r->event.meta.type, empty = 0, best = 0;
    uint64_t newest = 0;
    for (unsigned u = 0; u < s->used_pages; u++) {
        unsigned i = s->occupied[u];
        h_page_t *a = s->pages + i;
        if (i == exclude || a->sealed || !a->count)
            continue;
        if (a->type != t || a->rolled != r->rolled || a->used + bytes > PAGE || a->count >= SLOTS ||
            a->boot != r->event.meta.boot_id)
            continue;
        if (t == OBS_CHANNEL && (a->channel != r->event.channel || a->protocol != r->protocol))
            continue;
        if (!r->rolled && s->config.rollup_s && (t == OBS_STATS || t == OBS_CHANNEL) &&
            (r->event.meta.timestamp_us - a->first_us > 1000000LL * s->config.rollup_s ||
             (t == OBS_STATS ? r->event.stats.from_us : r->event.channel_stats.from_us) !=
                 a->last_us))
            continue;
        if (a->ids[a->count - 1] > newest) {
            newest = a->ids[a->count - 1];
            best = i;
        }
    }
    if (best)
        return best;
    for (unsigned x = 1; x <= PAGES - CONTROL; x++) {
        unsigned i =
            CONTROL + ((s->head >= CONTROL ? s->head - CONTROL : 0) + x) % (PAGES - CONTROL);
        if (!s->allocated[i]) {
            empty = i;
            break;
        }
    }
    return empty;
}
static bool commit(h_store_t *s, history_record_t *r, unsigned i, unsigned n)
{
    h_page_t *a = s->pages + i;
    unsigned off = i * PAGE + a->used;
    if (!budget(s, n + 4))
        return false;
    uint8_t tag[4];
    h_put(tag, COMMIT, 4);
    if (!program(s, off, s->codec.wire, n) || !program(s, off + span(n) - 8, tag, 4) ||
        !fetch(s, off, s->buf, span(n)))
        return false;
    if (memcmp(s->buf, s->codec.wire, n) || memcmp(s->buf + span(n) - 8, tag, 4) ||
        !blank(s->buf + span(n) - 4, 4))
        return fault(s, H_IO);
    if (!a->count) {
        s->free_pages--;
        s->head = i;
    }
    index_record(s, a, r, n, true);
    STATUS.flushed++;
    STATUS.logical += n;
    if (!r->rolled)
        STATUS.generated += span(n);
    if (r->codec) {
        STATUS.compressed++;
        STATUS.saved_bytes += r->raw_bytes - r->encoded_bytes;
    }
    STATUS.last_commit_us = s->now;
    STATUS.full = false;
    r->persistent = true;
    return true;
}
static unsigned prepare(h_store_t *s, history_record_t *r)
{
    if (STATUS.high_id == UINT64_MAX)
        return 0;
    r->generation = STATUS.generation;
    r->event.meta.id = STATUS.high_id + 1;
    r->token = 0;
    r->pending = false;
    return h_encode(&s->codec, r, s->config.compression);
}
static bool rollup(h_store_t *s, unsigned i)
{
    h_page_t *a = s->pages + i;
    history_record_t *r = &s->aggregate;
    if (!read_at(s, i, 0, r))
        return false;
    for (unsigned j = 1; j < a->count; j++) {
        if (!read_at(s, i, j, &s->next) || !h_merge(r, &s->next))
            return false;
    }
    int64_t start = a->type == OBS_STATS ? r->event.stats.from_us : r->event.channel_stats.from_us;
    if (r->event.meta.timestamp_us - start > 1000000LL * s->config.rollup_s)
        return false;
    r->rolled = true;
    r->value = a->ids[0];
    r->end = a->ids[a->count - 1];
    r->subject = i;
    r->reason = 4;
    unsigned n = prepare(s, r);
    if (!n || span(n) >= a->live || !writable(s))
        return false;
    unsigned k = destination(s, r, span(n), i);
    if (!k || !commit(s, r, k, n))
        return false;
    STATUS.rollups++;
    // A verified replacement is the commit point. Mount completes a pending retirement.
    if (!release(s, i, 4))
        return fault(s, H_IO);
    return true;
}
static bool reclaim(h_store_t *s, unsigned t, bool same, const char *order)
{
    if (!s->maintenance || !writable(s))
        return false;
    s->maintenance--;
    history_victim_t v;
    while (*order) {
        unsigned i = find_victim(s, t, same, order, &v);
        if (!i)
            return false;
        if (v.reason != 4)
            return release(s, i, v.reason);
        if (rollup(s, i))
            return true;
        if (!writable(s))
            return false;
        s->pages[i].incompatible = true;
        order = strchr(order, '4') + 1;
    }
    return false;
}
bool h_maintain(h_store_t *s)
{
    if (s->config.mode == 1 || !s->config.cleanup || !s->config.enabled || !writable(s) ||
        !s->maintenance)
        return false;
    for (unsigned u = 0; u < s->used_pages; u++) {
        unsigned i = s->occupied[u];
        h_page_t *a = s->pages + i;
        if (a->count && !a->live && !a->sealed) {
            s->maintenance--;
            return release(s, i, 0);
        }
    }
    return reclaim(s, 0, false, s->config.age_s ? "14" : "1");
}
bool h_append(h_store_t *s, history_record_t *r)
{
    unsigned t = r->event.meta.type;
    if (t >= STORAGE_TYPES || STATUS.stopped)
        return false;
    if (STATUS.state == H_BLANK) {
        STATUS.state = H_READY;
        if (!checkpoint(s)) {
            if (STATUS.state == H_READY)
                STATUS.state = H_BLANK;
            return false;
        }
    }
    if (STATUS.state == H_READY)
        STATUS.error = ESP_OK;
    while (writable(s)) {
        unsigned n = prepare(s, r);
        if (!n || !budget(s, n + 4))
            return false;
        unsigned need = span(n), k = destination(s, r, need, 0);
        unsigned reserve = s->config.free_kib * 1024u;
        for (unsigned i = 0; i < STORAGE_TYPES; i++)
            if (i != t && s->rules[i].min * 1024u > STATUS.bytes[i])
                reserve += s->rules[i].min * 1024u - STATUS.bytes[i];
        unsigned max = s->rules[t].quota * 1024u;
        bool soft = (s->config.soft_mask & (1u << t)) != 0;
        bool same = !soft && max && STATUS.bytes[t] + need > max;
        if ((!soft && max && need > max) || need + reserve > STATUS.quota)
            break;
        if (!same && STATUS.live + need + reserve <= STATUS.quota && k &&
            (s->pages[k].count || s->free_pages > 1))
            return commit(s, r, k, n);
        if (s->config.overflow)
            break;
        if (!s->maintenance) {
            STATUS.error = ESP_ERR_NOT_FINISHED;
            return false;
        }
        if (!reclaim(s, t, same, s->config.order))
            break;
    }
    STATUS.full = STATUS.state == H_READY;
    if (STATUS.full && s->config.overflow >= 2)
        STATUS.stopped = true;
    return false;
}
bool h_cursor(const history_filter_t *f, history_cursor_t *c)
{
    // Explicit field order avoids hashing ABI padding.
    uint8_t bytes[64] = {0};
    h_put(bytes, f->from, 8);
    h_put(bytes + 8, f->to, 8);
    h_put(bytes + 16, f->boot, 8);
    h_put(bytes + 24, f->since_us, 8);
    h_put(bytes + 32, f->until_us, 8);
    h_put(bytes + 40, f->types, 4);
    h_put(bytes + 44, f->session, 4);
    h_put(bytes + 48, f->revision, 4);
    bytes[52] = f->protocol;
    bytes[53] = f->band;
    bytes[54] = f->channel;
    bytes[55] = f->utc;
    bytes[56] = f->reverse;
    bytes[57] = f->cache;
    uint32_t hash = h_crc(bytes, sizeof(bytes));
    if (c->started)
        return c->filter_hash == hash;
    c->filter_hash = hash;
    return true;
}
history_result_t h_next(h_store_t *s, const history_filter_t *f, history_cursor_t *c,
                        history_record_t *r, history_range_t *gap)
{
    if (STATUS.state != H_READY && STATUS.state != H_BLANK &&
        !(STATUS.state == H_CORRUPT && s->serial))
        return H_ERROR;
    if (!h_cursor(f, c) || (c->started && (!c->generation || c->limit > STATUS.high_id)) ||
        (!c->started && c->after && (!c->generation || c->after > STATUS.high_id)))
        return H_STALE;
    if (c->generation && c->generation != STATUS.generation)
        return H_STALE;
    if (!c->started) {
        c->generation = STATUS.generation;
        c->started = true;
        c->limit = STATUS.high_id;
        if (f->to && f->to < c->limit)
            c->limit = f->to;
        if (!f->reverse && f->from && c->after < f->from - 1)
            c->after = f->from - 1;
        if (f->reverse && (!c->after || c->after > c->limit))
            c->after = c->limit;
    }
    for (unsigned budget = 0; budget < (s->config.query_budget ? s->config.query_budget : 16);
         budget++) {
        if (c->done || (!f->reverse && c->after >= c->limit) ||
            (f->reverse && (!c->after || c->after < f->from))) {
            c->done = true;
            return H_END;
        }
        uint64_t target = f->reverse ? c->after : c->after + 1, best = 0;
        unsigned hint = s->recent[target % RECENT], page = hint / SLOTS, slot = hint % SLOTS;
        if (hint && s->pages[page].ids[slot] == target && target <= c->limit && target >= f->from)
            best = target;
        else
            for (unsigned u = 0; u < s->used_pages; u++) {
                unsigned i = s->occupied[u];
                h_page_t *a = s->pages + i;
                if (!a->live)
                    continue;
                if (!f->reverse && a->ids[a->count - 1] && a->ids[a->count - 1] < target)
                    continue;
                if (f->reverse && a->ids[0] > target)
                    continue;
                for (unsigned j = 0; j < a->count; j++) {
                    uint64_t id = a->ids[j];
                    if (!id || id > c->limit || id < f->from)
                        continue;
                    if (f->reverse ? (id > target || id <= best)
                                   : (id < target || (best && id >= best)))
                        continue;
                    best = id;
                    page = i;
                    slot = j;
                }
                if (best == target)
                    break;
            }
        if (best != target) {
            if (f->reverse) {
                gap->first = best ? best + 1 : f->from ? f->from : 1;
                gap->last = target;
                c->after = gap->first - 1;
            } else {
                gap->first = target;
                gap->last = best ? best - 1 : c->limit;
                c->after = gap->last;
            }
            return H_GAP;
        }
        if (f->types && !(f->types & (1u << s->pages[page].type))) {
            c->after = f->reverse ? best - 1 : best;
            continue;
        }
        if (!read_at(s, page, slot, r))
            return H_ERROR;
        c->after = f->reverse ? best - 1 : best;
        if (h_match(r, f))
            return H_RECORD;
    }
    return H_MORE;
}
