#include "history_store.h"
#include <string.h>
#ifdef ESP_PLATFORM
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#endif
#define META 256u
#define COMMIT 0x314d4f43u
#define RETIRED (COMMIT & ~1u)
#define ROTATE_START 2u
#define ROTATE_DONE 64u
#define ROTATION (ROTATE_START | ROTATE_DONE)
#define CONTROL_COST (META + 8u)
#define PER_PAGE (PAGE / META)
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
    STATUS.index_state = H_INDEX_NONE;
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
    if (off < CONTROL * PAGE) {
        STATUS.control_program += n;
        if (n == 4 && off == s->slot * META + 252 && s->marker &&
            ((s->marker ^ h_get(p, 4)) & ROTATION))
            STATUS.rotation_program += n;
        else if (s->retire)
            STATUS.retirement_program += n;
    } else
        STATUS.data_program += n;
    return true;
}
static bool erase(h_store_t *s, unsigned i)
{
    if (!s->io.erase(i)) {
        STATUS.erase_errors++;
        return fault(s, H_IO);
    }
    STATUS.erased += PAGE;
    if (i < CONTROL)
        STATUS.control_erases++;
    else
        STATUS.data_erases++;
    return true;
}
static bool budget(h_store_t *s, unsigned bytes)
{
    if (!s->config.limit_kib || STATUS.written + bytes <= s->config.limit_kib * 1024ULL)
        return true;
    STATUS.write_limited = true;
    return false;
}
static bool writable(h_store_t *s)
{
    return STATUS.state == H_READY;
}
// All transitions clear exactly one NOR bit. The previous committed slot
// witnesses rotation even when the target sector is only partially erased.
static bool mark(h_store_t *s, uint32_t word)
{
    unsigned off = s->slot * META + 252;
    h_put(s->buf, word, 4);
    if (!program(s, off, s->buf, 4) || !fetch(s, off, s->buf, 4))
        return false;
    if (h_get(s->buf, 4) != word)
        return fault(s, H_IO);
    s->marker = word;
    return true;
}
static bool rotate(h_store_t *s, unsigned page)
{
    if (!fetch(s, page * PAGE, s->buf, PAGE))
        return false;
    if (s->marker & ROTATE_START) {
        if (blank(s->buf, PAGE))
            return true;
        if (!mark(s, s->marker & ~ROTATE_START))
            return false;
    }
    if (!erase(s, page) || !fetch(s, page * PAGE, s->buf, PAGE))
        return false;
    if (!blank(s->buf, PAGE))
        return fault(s, H_IO);
    return mark(s, s->marker & ~ROTATE_DONE);
}
// Never erase the page containing the most recent snapshot.
static bool checkpoint(h_store_t *s)
{
    if (!writable(s) || !budget(s, META) || s->serial == UINT64_MAX)
        return false;
    unsigned slot = s->serial || s->initial_torn ? (s->slot + 1) % (CONTROL * PER_PAGE) : 0;
    unsigned off = slot * META;
    for (unsigned tries = 0; tries <= 2 * PER_PAGE; tries++) {
        if (!(off % PAGE) && s->serial && (s->marker & ROTATE_DONE)) {
            if (off / PAGE != (s->slot / PER_PAGE + 1) % CONTROL || !budget(s, CONTROL_COST) ||
                !rotate(s, off / PAGE))
                return false;
            break;
        }
        if (!fetch(s, off, s->buf, META))
            return false;
        if (blank(s->buf, META))
            break;
        if (tries == 2 * PER_PAGE || (off / PAGE != s->slot / PER_PAGE && (off + META) % PAGE == 0))
            return fault(s, H_CORRUPT);
        slot = (slot + 1) % (CONTROL * PER_PAGE);
        off = slot * META;
    }
    uint8_t *p = s->buf;
    memset(p, 0, META);
    memcpy(p, "HM3\2", 4);
    h_put(p + 188, s->retire, 4);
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
    s->marker = COMMIT;
    s->slot = slot;
    s->serial++;
    s->checkpoint = STATUS.high_id;
    return true;
}
static bool torn(const uint8_t *p, const char *magic)
{
    if (blank(p, 4))
        return false;
    for (unsigned i = 0; i < 4; i++)
        if (p[i] != (uint8_t)magic[i])
            return (p[i] & magic[i]) == magic[i] && blank(p + i + 1, 3 - i);
    return true;
}
static bool metadata(h_store_t *s)
{
    unsigned damaged = 0, incomplete = 0;
    uint16_t skipped[CONTROL] = {0};
    for (unsigned i = 0; i < CONTROL; i++) {
        if (!fetch(s, i * PAGE, s->buf, PAGE))
            return false;
        for (unsigned j = 0; j < PAGE; j += META) {
            uint8_t *p = s->buf + j;
            if (blank(p, META))
                continue;
            if (h_get(p + 252, 4) != COMMIT && (h_get(p + 252, 4) & COMMIT) == COMMIT &&
                ((torn(p, "HM3\2") || torn(p, "HM3\1")) &&
                 ((!memcmp(p, "HM3\2", 4) || !memcmp(p, "HM3\1", 4)) || blank(p + 4, META - 4))) &&
                (blank(p + 252, 4) || h_get(p + 248, 4) == h_crc(p, 248))) {
                skipped[i] |= 1u << (j / META);
                incomplete++;
                continue;
            }
            uint32_t word = h_get(p + 252, 4);
            bool completed = p[3] == 2 && h_get(p + 188, 4) && (word | ROTATION) == RETIRED;
            if ((!completed && (word | ROTATION) != COMMIT) || (word & ROTATION) == ROTATE_START ||
                h_get(p + 248, 4) != h_crc(p, 248)) {
                damaged |= 1u << i;
                continue;
            }
            if (memcmp(p, "HM3\1", 4) && memcmp(p, "HM3\2", 4))
                return fault(s, H_INCOMPATIBLE);
            uint64_t g = h_get(p + 4, 8), serial = h_get(p + 12, 8);
            if (!g || !serial || (s->serial && STATUS.generation != g))
                return fault(s, H_CORRUPT);
            if (serial <= s->serial)
                continue;
            STATUS.generation = g;
            s->serial = serial;
            s->marker = word;
            s->retire = !completed && p[3] == 2 ? h_get(p + 188, 4) : 0;
            if (s->retire && (s->retire < CONTROL || s->retire >= PAGES))
                return fault(s, H_CORRUPT);
            s->slot = (i * PAGE + j) / META;
            STATUS.high_id = s->checkpoint = h_get(p + 20, 8);
            for (int k = 0; k < 4; k++)
                STATUS.ack[k] = h_get(p + 28 + 8 * k, 8);
            for (int k = 0; k < LOCKS; k++)
                s->locks[k] =
                    (history_range_t){h_get(p + 60 + 16 * k, 8), h_get(p + 68 + 16 * k, 8)};
        }
    }
    unsigned page = s->slot / PER_PAGE, index = s->slot % PER_PAGE;
    bool rotating = s->serial && (s->marker & ROTATION) == ROTATE_DONE;
    if (damaged && (!rotating || damaged != (1u << ((page + 1) % CONTROL))))
        return fault(s, s->serial ? H_CORRUPT : H_INCOMPATIBLE);
    if (rotating) {
        if (((skipped[page] | ((2u << index) - 1)) & UINT16_MAX) != UINT16_MAX)
            return fault(s, H_CORRUPT);
        if (!rotate(s, (page + 1) % CONTROL))
            return false;
    }
    if (!s->serial && incomplete) {
        if (incomplete >= CONTROL * PER_PAGE)
            return fault(s, H_CORRUPT);
        for (unsigned slot = 0; slot < incomplete; slot++)
            if (!(skipped[slot / PER_PAGE] & (1u << (slot % PER_PAGE))))
                return fault(s, H_CORRUPT);
        s->initial_torn = true;
        s->slot = incomplete - 1;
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
    for (unsigned i = 0; i < s->used_pages; i++)
        s->pages[s->occupied[i]].incompatible = false;
    s->config = *c;
    STATUS.enabled = c->enabled;
    STATUS.comp_mode_active =
        (uint8_t)(s->legacy_only && c->compression > HCOMP_LEGACY ? HCOMP_LEGACY : c->compression);
    STATUS.comp_legacy_locked = s->legacy_only;
    STATUS.full = STATUS.stopped = STATUS.write_limited = false;
    STATUS.quota = c->quota_bytes < (PAGES - CONTROL - 1) * PAGE ? c->quota_bytes
                                                                 : (PAGES - CONTROL - 1) * PAGE;
    for (int i = 0; i < STORAGE_TYPES; i++) {
        history_rule(c->rule[i], s->rules + i);
        if (!s->rules[i].dest || c->mode == 1 || (c->mode != 2 && s->rules[i].dest == 1))
            s->rules[i].min = 0;
    }
}
static uint64_t base_id(const h_page_t *a, unsigned j)
{
    return a->hr4 ? a->first + a->id.delta[j] : a->id.legacy[j];
}
static unsigned unit_bytes(const h_page_t *a, unsigned j)
{
    unsigned high = (a->length_high[j / 4] >> (2 * (j % 4))) & 3;
    return (1 + a->length_low[j] + (high << 8)) * 4;
}

static unsigned share(h_page_t *a, unsigned j, unsigned row)
{
    return (unit_bytes(a, j)) / a->unit[j].rows +
           (row < (unit_bytes(a, j)) % a->unit[j].rows);
}
static uint64_t row_id(h_page_t *a, unsigned j, unsigned row)
{
    return j < a->count && row < a->unit[j].rows && (a->mask[j] & (1u << row)) ? base_id(a, j) + row
                                                                               : 0;
}
static void account(h_store_t *s, h_page_t *a, unsigned j, unsigned row, bool add)
{
    int n = (int)share(a, j, row);
    if (!add) {
        s->removals++;
        n = -n;
    }
    STATUS.live += n;
    STATUS.bytes[a->type] += n;
    STATUS.count[a->type] += add ? 1 : -1;
    a->live += n;
}
static unsigned span(unsigned n)
{
    return ((n + 3) & ~3u) + 8;
}
static void occupy(h_store_t *s, unsigned page)
{
    if (!s->allocated[page]) {
        s->occupied[s->used_pages++] = page;
        s->allocated[page] = true;
    }
}
// Upper bound by first ID is only a hint: interleaved pages can overlap.
static unsigned upper_page(const h_store_t *s, uint64_t id)
{
    unsigned lo = 0, hi = s->sorted_count;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        if (s->pages[s->by_first[mid]].first <= id)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

static void index_unit(h_store_t *s, h_page_t *a, const history_record_t *rows, unsigned count,
                       unsigned bytes, uint32_t mask, bool hr4)
{
    const monitor_event_t *e = &rows->event;
    unsigned j = a->count++, page = a - s->pages;
    occupy(s, page);
    a->incompatible = false;
    if (!j) {
        a->min_stamp = a->last_us = e->meta.timestamp_us;
        a->boot = e->meta.boot_id;
        a->first_us = e->meta.type == OBS_CHANNEL ? e->channel_stats.from_us
                      : e->meta.type == OBS_STATS ? e->stats.from_us
                                                  : e->meta.timestamp_us;
        a->type = e->meta.type;
        a->channel = e->channel;
        a->protocol = rows->protocol;
        a->rolled = rows->rolled;
        a->hr4 = hr4;
    }
    if (!j) {
        a->first = e->meta.id;
        unsigned pos = upper_page(s, a->first);
        memmove(s->by_first + pos + 1, s->by_first + pos,
                (s->sorted_count - pos) * sizeof(uint16_t));
        s->by_first[pos] = page;
        s->sorted_count++;
    }
    if (hr4)
        a->id.delta[j] = e->meta.id - a->first;
    else
        a->id.legacy[j] = e->meta.id;
    a->mask[j] = mask & (UINT32_MAX >> (32 - count));
    a->unit[j].start_word = a->used / 4;
    unsigned length = bytes / 4 - 1, shift = 2 * (j % 4);
    a->length_low[j] = (uint8_t)length;
    a->length_high[j / 4] = (a->length_high[j / 4] & ~(3u << shift)) | ((length >> 8) << shift);
    a->unit[j].rows = count;
    a->used += bytes;
    for (unsigned l = 0; l < count; l++) {
        e = &rows[l].event;
        if (e->meta.timestamp_us < a->min_stamp)
            a->min_stamp = e->meta.timestamp_us;
        if (rows[l].protocol != a->protocol || e->channel != a->channel)
            a->mixed_radio = true;
        if (a->boot != e->meta.boot_id)
            a->mixed = true;
        if (e->meta.timestamp_us > a->last_us)
            a->last_us = e->meta.timestamp_us;
        if (row_id(a, j, l)) {
            s->recent[e->meta.id % RECENT] = (page * H_BLOCKS + j) * H_ROWS + l;
            account(s, a, j, l, true);
        }
        if (e->meta.id > STATUS.high_id)
            STATUS.high_id = e->meta.id;
    }
}
static void index_record(h_store_t *s, h_page_t *a, const history_record_t *r, unsigned n,
                         bool live)
{
    index_unit(s, a, r, 1, span(n), live, false);
}
// A broken length cannot establish a boundary. Read-only salvage accepts
// only aligned units with their own CRC, generation and commit.
static bool resync_block(h_store_t *s, unsigned i)
{
    h_page_t *a = &s->pages[i];
    a->sealed = true;
    fault(s, H_CORRUPT);
    for (unsigned off = a->used + 4; off + 64 <= PAGE; off += 4) {
        uint8_t *p = s->buf + off;
        if (memcmp(p, "HR4\1", 4))
            continue;
        unsigned n = H_HEADER + h_get(p + 20, 2), span4 = h_block_span(n);
        if (span4 <= PAGE - off && h_get(p + span4 - 8, 4) == COMMIT &&
            h_unpack(s, p, n, i * PAGE + off)) {
            a->used = off;
            return true;
        }
    }
    return false;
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
        if ((!a->count || a->hr4) && left >= H_HEADER && torn(p, "HR4\1") &&
            (!memcmp(p, "HR4\1", 4) || blank(p + 4, left - 4))) {
            unsigned n = H_HEADER + h_get(p + 20, 2), bytes = h_block_span(n);
            if (a->count >= H_BLOCKS || (a->count && !a->hr4))
                return fault(s, H_CORRUPT);
            if (bytes > left || h_get(p + bytes - 8, 4) != COMMIT) {
                a->sealed = true;
                STATUS.recovery_errors++;
                if (bytes > left ? !blank(p + 22, left - 22)
                                 : ((h_get(p + bytes - 8, 4) & COMMIT) != COMMIT ||
                                    !blank(p + bytes - 4, left - bytes + 4))) {
                    if (resync_block(s, i))
                        continue;
                    return false;
                }
                break;
            }
            if (!h_unpack(s, p, n, i * PAGE + a->used) ||
                (a->count && (a->type != p[24] || h_get(p + 12, 8) - a->first > UINT32_MAX ||
                              base_id(a, a->count - 1) + (a->unit[a->count - 1].rows - 1u) >=
                                  h_get(p + 12, 8)))) {
                // A damaged length may point at the commit of a later intact block.
                if (resync_block(s, i))
                    continue;
                return false;
            }
            index_unit(s, a, s->block.rows, p[26], bytes, h_get(p + bytes - 4, 4), true);
            if (s->block.rows[p[26] - 1].event.meta.id == STATUS.high_id)
                s->head = i;
            continue;
        }
        if (a->hr4 || a->count == SLOTS || left < H_HEADER || !torn(p, "HR3\1")) {
            if ((a->hr4 || !a->count) && resync_block(s, i))
                continue;
            return fault(s, H_CORRUPT);
        }
        unsigned n = H_HEADER + h_get(p + 20, 2);
        if (n > H_MAX || span(n) > left || h_get(p + span(n) - 8, 4) != COMMIT) {
            a->sealed = true;
            STATUS.recovery_errors++;
            if (n > H_MAX || span(n) > left) {
                if (!blank(p + 22, left - 22) || (memcmp(p, "HR3\1", 4) && !blank(p + 4, left - 4)))
                    return fault(s, H_CORRUPT);
            } else {
                uint8_t *mark = p + span(n) - 8;
                if (memcmp(p, "HR3\1", 4) || h_get(p + 4, 8) != STATUS.generation ||
                    !h_get(p + 12, 8) || (h_get(mark, 4) & COMMIT) != COMMIT ||
                    !blank(mark + 4, left - span(n) + 4))
                    return fault(s, H_CORRUPT);
                if (!blank(mark, 4)) {
                    memcpy(s->codec.wire, p, n);
                    if (!h_decode(&s->codec, &s->work, n) ||
                        s->work.generation != STATUS.generation)
                        return fault(s, H_CORRUPT);
                }
            }
            break;
        }
        memcpy(s->codec.wire, p, n);
        history_record_t *r = &s->work;
        uint32_t tag = h_get(p + span(n) - 4, 4);
        if (!h_decode(&s->codec, r, n) || r->generation != STATUS.generation || !r->event.meta.id ||
            r->pending || r->token ||
            (a->count && (a->type != r->event.meta.type || a->rolled != r->rolled))) {
            // The commit tag establishes a plausible frame boundary. All later frames
            // must still pass independent CRC and generation checks. No more writes.
            fault(s, H_CORRUPT);
            a->sealed = true;
            a->used += span(n);
            continue;
        }
        // A partial tombstone remains live until explicit retry.
        index_record(s, a, r, n, tag != 0);
        if (r->event.meta.id == STATUS.high_id)
            s->head = i;
    }
    return true;
}
static h_page_t *view_page(h_store_t *s, unsigned i)
{
    return i < PAGES ? &s->pages[i] : &s->view->images[i - PAGES].index;
}

static bool invalid_unit(h_store_t *s, unsigned page)
{
    if (page < PAGES)
        return fault(s, H_CORRUPT);
    // The original sector may already have been reused. A bad private copy
    // invalidates this view only, never the live index or writer.
    s->view->stale = true;
    s->block.key = 0;
    return false;
}

static bool read_unit(h_store_t *s, unsigned i, unsigned slot, history_record_t *r)
{
    h_page_t *a = view_page(s, i);
    const uint8_t *image = i < PAGES ? NULL : s->view->images[i - PAGES].data;
    unsigned j = slot / H_ROWS, l = slot % H_ROWS;
    if (a->count > (a->hr4 ? H_BLOCKS : SLOTS) || j >= a->count || !a->unit[j].rows ||
        a->unit[j].rows > (a->hr4 ? H_ROWS : 1))
        return invalid_unit(s, i);
    unsigned bytes = unit_bytes(a, j);
    if (bytes < (a->hr4 ? 64 : H_HEADER + 8) || bytes + (4u * a->unit[j].start_word) > PAGE ||
        (!a->hr4 && bytes > H_MAX + 8))
        return invalid_unit(s, i);
    uint64_t id = row_id(a, j, l);
    if (!id)
        return invalid_unit(s, i);
    if (a->hr4) {
        unsigned key = i * PAGE + (4u * a->unit[j].start_word);
        if (s->block.key != key) {
            if (image)
                memcpy(s->buf, image + key % PAGE, bytes);
            else if (!fetch(s, key, s->buf, bytes))
                return false;
            unsigned len = H_HEADER + h_get(s->buf + 20, 2);
            if (h_block_span(len) != bytes || h_get(s->buf + bytes - 8, 4) != COMMIT ||
                !(h_get(s->buf + bytes - 4, 4) & (1u << l)) || !h_unpack(s, s->buf, len, key))
                return invalid_unit(s, i);
        } else
            STATUS.block_cache_hits++;
        *r = s->block.rows[l];
        if (s->block.count != a->unit[j].rows || r->event.meta.id != id ||
            r->generation != STATUS.generation || r->event.meta.type != a->type)
            return invalid_unit(s, i);
        r->protected_record = locked(s, id);
        r->archived = archived(s, id);
        STATUS.reads++;
        return true;
    }
    unsigned n = bytes - 8;
    if (image)
        memcpy(s->codec.wire, image + 4u * a->unit[j].start_word, n);
    else if (!fetch(s, i * PAGE + (4u * a->unit[j].start_word), s->codec.wire, n))
        return false;
    unsigned length = H_HEADER + h_get(s->codec.wire + 20, 2);
#ifdef ESP_PLATFORM
    int64_t t0 = esp_timer_get_time();
#endif
    bool dec_ok = length <= n && h_decode(&s->codec, r, length);
#ifdef ESP_PLATFORM
    int64_t t1 = esp_timer_get_time();
    if (dec_ok && t1 >= t0)
        STATUS.comp_decode_us += (uint64_t)(t1 - t0);
#endif
    if (!dec_ok || r->generation != STATUS.generation || r->event.meta.id != base_id(a, j))
        return invalid_unit(s, i);
    r->protected_record = locked(s, base_id(a, j));
    r->archived = archived(s, base_id(a, j));
    STATUS.reads++;
    return true;
}
static bool read_at(h_store_t *s, unsigned i, unsigned slot, history_record_t *r)
{
    if (i < CONTROL || i >= PAGES)
        return fault(s, H_CORRUPT);
    return read_unit(s, i, slot, r);
}

// Capture before the first destructive operation. Reuse the retirement verification read.
// A failed optional copy invalidates only this query, never the writer.
static void preserve(h_store_t *s, h_page_t *a, const uint8_t *data)
{
    h_view_t *v = s->view;
    if (!v || v->stale || !a->live || a->first > v->high)
        return;
    unsigned i = a - s->pages;
    if (v->initialized && v->source[i] != i)
        return; // Already frozen or absent at query start.
    unsigned last = a->count - 1;
    if (base_id(a, last) + (a->unit[last].rows - 1u) <= v->after)
        return;
    if (v->count == v->capacity) {
        v->stale = true;
        return;
    }
    v->source[i] = PAGES + v->count;
    h_image_t *copy = &v->images[v->count++];
    copy->index = *a;
    if (data)
        memcpy(copy->data, data, PAGE);
    else if (!s->io.read((unsigned)(a - s->pages) * PAGE, copy->data, PAGE))
        v->stale = true;
}

// No new allocation until the completion bit has committed.
static bool complete_retirement(h_store_t *s)
{
    unsigned i = s->retire;
    if (!fetch(s, i * PAGE, s->buf, PAGE))
        return false;
    preserve(s, &s->pages[i], s->buf);
    // A newer incarnation can never be the object of this intent.
    if (!memcmp(s->buf, "HR4\1", 4) && h_get(s->buf + 12, 8) > s->checkpoint) {
        unsigned n = H_HEADER + h_get(s->buf + 20, 2);
        if (h_block_span(n) <= PAGE && h_get(s->buf + h_block_span(n) - 8, 4) == COMMIT &&
            h_unpack(s, s->buf, n, i * PAGE))
            return fault(s, H_CORRUPT);
    }
    if (!memcmp(s->buf, "HR3\1", 4) && h_get(s->buf + 12, 8) > s->checkpoint) {
        unsigned n = H_HEADER + h_get(s->buf + 20, 2);
        if (n <= H_MAX && h_get(s->buf + span(n) - 8, 4) == COMMIT) {
            memcpy(s->codec.wire, s->buf, n);
            if (h_decode(&s->codec, &s->work, n))
                return fault(s, H_CORRUPT);
        }
    }
    if (!blank(s->buf, PAGE) && (!erase(s, i) || !fetch(s, i * PAGE, s->buf, PAGE)))
        return false;
    if (!blank(s->buf, PAGE))
        return fault(s, H_IO);
    // Single NOR 1->0 transition after erase verification. The immutable
    // snapshot and its CRC stay intact. Never allocate before readback.
    if (!mark(s, s->marker & RETIRED))
        return false;
    s->retire = 0;
    return true;
}
static bool release(h_store_t *s, unsigned i, unsigned reason)
{
    h_page_t *a = s->pages + i;
    if (!writable(s) || !budget(s, (CONTROL_COST + 4)))
        return false;
    s->retire = i;
    if (!checkpoint(s)) {
        s->retire = 0;
        return false;
    }
    if (!complete_retirement(s))
        return false;
    STATUS.last_eviction = reason;
    STATUS.last_evicted_type = a->type;
    for (unsigned j = 0; j < a->count; j++)
        for (unsigned l = 0; l < a->unit[j].rows; l++)
            if (row_id(a, j, l)) {
                account(s, a, j, l, false);
                STATUS.evicted[reason]++;
            }
    s->block.key = 0;
    for (unsigned u = 0; u < s->used_pages; u++)
        if (s->occupied[u] == i) {
            s->occupied[u] = s->occupied[--s->used_pages];
            break;
        }
    for (unsigned pos = 0; pos < s->sorted_count; pos++)
        if (s->by_first[pos] == i) {
            s->sorted_count--;
            memmove(s->by_first + pos, s->by_first + pos + 1,
                    (s->sorted_count - pos) * sizeof(uint16_t));
            break;
        }
    s->allocated[i] = false;
    memset(a, 0, sizeof(*a));
    s->free_pages++;
    return true;
}
// A committed Channel rollup is also its redo record. The ID interval
// contains interleaved channels, so retire only the exact (protocol,channel)
// run. Deleted bits make interruption and repeated replay idempotent.
static bool finish_channel(h_store_t *s, unsigned i, const history_record_t *summary)
{
    h_page_t *a = &s->pages[i];
    uint32_t remove[H_BLOCKS] = {0};
    unsigned bytes = 0;
    for (unsigned j = 0; j < a->count; j++) {
        for (unsigned l = 0; l < a->unit[j].rows; l++) {
            uint64_t id = row_id(a, j, l);
            if (!id || id < summary->value || id > summary->end)
                continue;
            if (!read_at(s, i, j * H_ROWS + l, &s->next))
                return false;
            if (s->next.protocol != summary->protocol ||
                s->next.event.channel != summary->event.channel)
                continue;
            if (locked(s, id))
                return fault(s, H_CORRUPT);
            remove[j] |= 1u << l;
            bytes += share(a, j, l);
        }
    }
    if (!bytes)
        return true;
    if (writable(s) && bytes == a->live)
        return release(s, i, 4);
    preserve(s, a, NULL);
    for (unsigned j = 0; j < a->count; j++) {
        if (!remove[j])
            continue;
        if (writable(s)) {
            unsigned off = i * PAGE + (4u * a->unit[j].start_word) + unit_bytes(a, j) - 4;
            if (!fetch(s, off, s->buf, 4))
                return false;
            uint32_t word = (uint32_t)h_get(s->buf, 4) & ~remove[j];
            h_put(s->buf, word, 4);
            if (!program(s, off, s->buf, 4) || !fetch(s, off, s->buf, 4))
                return false;
            if (h_get(s->buf, 4) != word)
                return fault(s, H_IO);
            STATUS.delete_program += 4;
        }
        for (unsigned l = 0; l < a->unit[j].rows; l++)
            if (remove[j] & (1u << l)) {
                account(s, a, j, l, false);
                STATUS.evicted[4]++;
            }
        a->mask[j] &= ~remove[j];
    }
    return true;
}

static bool replay(h_store_t *s)
{
    for (unsigned i = CONTROL; i < PAGES; i++) {
        h_page_t *a = s->pages + i;
        if (!a->rolled)
            continue;
        for (unsigned j = 0; j < a->count; j++)
            if (a->mask[j]) {
                history_record_t *r = &s->work;
                if (!read_at(s, i, j * H_ROWS, r))
                    return false;
                unsigned k = r->subject;
                if (k < CONTROL || k >= PAGES || k == i)
                    return fault(s, H_CORRUPT);
                h_page_t *old = s->pages + k;
                if (old->hr4 && old->type == OBS_CHANNEL && a->type == OBS_CHANNEL) {
                    if (!finish_channel(s, k, r))
                        return false;
                    continue;
                }
                if (STATUS.state == H_CORRUPT) {
                    // Interrupted erase can leave just a subset of the old IDs.
                    for (unsigned l = 0; l < old->count; l++)
                        for (unsigned m = 0; m < old->unit[l].rows; m++) {
                            uint64_t id = row_id(old, l, m);
                            if (id && id >= r->value && id <= r->end) {
                                account(s, old, l, m, false);
                                old->mask[l] &= ~(1u << m);
                            }
                        }
                    continue;
                }
                if (old->count && base_id(old, 0) == r->value) {
                    if (base_id(old, old->count - 1) + (old->unit[old->count - 1].rows - 1u) !=
                            r->end ||
                        old->type != a->type || old->rolled)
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
    h_comp_ctx_t *saved_comp = s->codec.comp;
    bool saved_legacy = s->legacy_only;
    memset(s, 0, sizeof(*s));
    s->codec.comp = saved_comp;
    s->legacy_only = saved_legacy;
    s->io = io;
    STATUS.index_bytes =
        sizeof(s->pages) + sizeof(s->recent) + sizeof(s->by_first) + sizeof(s->sorted_count) + sizeof(s->occupied) + sizeof(s->allocated);
    STATUS.block_cache_bytes = sizeof(s->block);
    STATUS.total = PROBE_HISTORY_BYTES;
    STATUS.state = H_READY;
    if (!metadata(s) || (s->retire && !complete_retirement(s)))
        return false;
    STATUS.index_state = H_INDEX_SCANNING;
#ifdef ESP_PLATFORM
    int64_t yield_at = esp_timer_get_time() + 50000;
#endif
    for (unsigned i = CONTROL; i < PAGES; i++) {
        if (!scan(s, i) && STATUS.state == H_IO)
            return false;
#ifdef ESP_PLATFORM
        if (esp_timer_get_time() >= yield_at) {
            vTaskDelay(1);
            yield_at = esp_timer_get_time() + 50000;
        }
#endif
    }
    if (STATUS.state != H_READY) {
        if (STATUS.state == H_CORRUPT && s->serial && replay(s))
            STATUS.index_state = H_INDEX_PARTIAL;
        return false;
    }
    if (!s->serial) {
        if (STATUS.recovery_errors)
            return fault(s, H_CORRUPT);
        STATUS.state = H_BLANK;
        STATUS.generation = generation;
        if (!generation)
            return fault(s, H_CORRUPT);
    } else if (!replay(s))
        return false;
    STATUS.index_state = H_INDEX_COMPLETE;
    return true;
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
            if (id >= base_id(a, j) && id - base_id(a, j) < a->unit[j].rows &&
                row_id(a, j, id - base_id(a, j))) {
                unsigned l = id - base_id(a, j);
                if (a->hr4) {
                    s->block.key = 0;
                    if (!read_at(s, i, j * H_ROWS + l, &s->work))
                        return false;
                }
                if (id == STATUS.high_id && id > s->checkpoint && !checkpoint(s))
                    return false;
                if (!budget(s, 4))
                    return false;
                unsigned off = i * PAGE + (4u * a->unit[j].start_word) + (unit_bytes(a, j)) - 4;
                if (!fetch(s, off, s->buf, 4))
                    return false;
                uint32_t word = a->hr4 ? (uint32_t)h_get(s->buf, 4) & ~(1u << l) : 0;
                h_put(s->buf, word, 4);
                if (!program(s, off, s->buf, 4) || !fetch(s, off, s->buf, 4))
                    return false;
                if (h_get(s->buf, 4) != word)
                    return fault(s, H_IO);
                STATUS.delete_program += 4;
                account(s, a, j, l, false);
                a->mask[j] &= ~(1u << l);
                s->deletions++;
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
    STATUS.occupied = STATUS.block_count = STATUS.block_rows = STATUS.block_span = 0;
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
        if (!a->sealed && a->count && (!a->hr4 || (s->config.block_bytes && !s->legacy_only)) &&
            a->count < (a->hr4 ? H_BLOCKS : SLOTS) &&
            PAGE - a->used >= (a->hr4 ? 64 : span(H_HEADER + 20)))
            STATUS.writable += PAGE - a->used;
        else
            STATUS.overhead += PAGE - a->used;
        for (unsigned j = 0; j < a->count; j++) {
            if (a->hr4) {
                STATUS.block_count++;
                STATUS.block_rows += a->unit[j].rows;
                STATUS.block_span += (unit_bytes(a, j));
            }
            if (!a->mask[j])
                continue;
            uint64_t first = base_id(a, j), last = first + (a->unit[j].rows - 1u);
            for (unsigned l = 0; l < a->unit[j].rows && !row_id(a, j, l); l++)
                first++;
            for (unsigned l = a->unit[j].rows; l && !row_id(a, j, l - 1); l--)
                last--;
            if (!STATUS.oldest || first < STATUS.oldest)
                STATUS.oldest = first;
            if (STATUS.newest < last)
                STATUS.newest = last;
            for (unsigned k = 0; k < LOCKS; k++) {
                if (s->locks[k].last < first || s->locks[k].first > last)
                    continue;
                for (unsigned l = 0; l < a->unit[j].rows; l++) {
                    uint64_t id = row_id(a, j, l);
                    if (id && locked(s, id))
                        STATUS.protected_bytes += share(a, j, l);
                }
                break;
            }
        }
    }
    if (STATUS.readonly)
        STATUS.writable = 0;
}
static bool age(h_store_t *s, h_page_t *a, uint64_t seconds)
{
    return seconds && s->boot && a->boot == s->boot && !a->mixed && s->now >= a->last_us &&
           ((uint64_t)s->now - (uint64_t)a->last_us) >= seconds * 1000000;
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
            if (!a->live || (same && t != k))
                continue;
            history_rule_t rule = s->rules[k];
            if (STATUS.bytes[k] - a->live < rule.min * 1024u)
                continue;
            unsigned days = rule.days ? rule.days : s->config.retention_days;
            if (reason == 1 && (days == 3651 || !age(s, a, days * 86400ULL)))
                continue;
            if (reason == 3 && (rule.priority >= s->rules[t].priority))
                continue;
            if (reason == 4 && ((k != OBS_STATS && k != OBS_CHANNEL) || a->rolled ||
                                (a->count == 1 && a->unit[0].rows < 2) || a->incompatible ||
                                (a->used != a->live && !(a->hr4 && k == OBS_CHANNEL)) ||
                                !age(s, a, s->config.age_s)))
                continue;
            uint64_t first = 0, last = 0;
            bool blocked = false;
            for (unsigned j = 0; j < a->count; j++)
                for (unsigned l = 0; l < a->unit[j].rows; l++) {
                    uint64_t id = row_id(a, j, l);
                    if (!id)
                        continue;
                    if (!first)
                        first = id;
                    last = id;
                    if (locked(s, id) || (reason == 2 && !archived(s, id))) {
                        blocked = true;
                        break;
                    }
                }
            // Within a strategy prefer a borrower, without bypassing protection or
            // minima.
            bool over = (s->config.soft_mask & (1u << k)) && STATUS.bytes[k] > rule.quota * 1024u;
            if (blocked || (borrowed && !over) ||
                (over == borrowed &&
                 ((reason == 3 && rule.priority > priority) ||
                  ((reason != 3 || rule.priority == priority) && first >= oldest))))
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
static bool fits(h_store_t *s, const h_page_t *a, const history_record_t *r, unsigned bytes,
                 bool hr4, int64_t last_us)
{
    unsigned t = r->event.meta.type;
    if (a->hr4 != hr4 || a->type != t || a->rolled != r->rolled || a->used + bytes > PAGE ||
        a->count >= (hr4 ? H_BLOCKS : SLOTS) ||
        (hr4 && STATUS.high_id + 1 - a->first > UINT32_MAX) || a->boot != r->event.meta.boot_id)
        return false;
    if (!hr4 && t == OBS_CHANNEL &&
        (a->channel != r->event.channel || a->protocol != r->protocol))
        return false;
    if (!r->rolled && s->config.rollup_s && (t == OBS_STATS || (!hr4 && t == OBS_CHANNEL)) &&
        ((uint64_t)last_us - (uint64_t)a->first_us > 1000000ULL * s->config.rollup_s ||
         (t == OBS_STATS ? r->event.stats.from_us : r->event.channel_stats.from_us) !=
             a->last_us))
        return false;
    return true;
}
static unsigned destination(h_store_t *s, history_record_t *r, unsigned bytes, unsigned exclude,
                            bool hr4, int64_t last_us)
{
    unsigned empty = 0, best = 0;
    uint64_t newest = 0;
    for (unsigned u = 0; u < s->used_pages; u++) {
        unsigned i = s->occupied[u];
        h_page_t *a = s->pages + i;
        if (i == exclude || a->sealed || !a->count)
            continue;
        if (!fits(s, a, r, bytes, hr4, last_us))
            continue;
        if (hr4 ? (!best || a->used > s->pages[best].used) : base_id(a, a->count - 1) > newest) {
            newest = base_id(a, a->count - 1);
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
static bool commit_block(h_store_t *s, unsigned i, unsigned count)
{
    h_block_t *b = &s->block;
    h_page_t *a = &s->pages[i];
    unsigned off = i * PAGE + a->used, n = b->length, bytes = h_block_span(n);
    uint8_t tag[4];
    h_put(tag, COMMIT, 4);
    if (!budget(s, n + 4) || !program(s, off, b->wire, n) || !fetch(s, off, s->buf, bytes))
        return false;
    if (memcmp(s->buf, b->wire, n) || !blank(s->buf + n, bytes - n) ||
        !h_unpack(s, s->buf, n, off) || b->count != count)
        return fault(s, H_IO);
    if (!program(s, off + bytes - 8, tag, 4) || !fetch(s, off + bytes - 8, s->buf, 4))
        return false;
    if (h_get(s->buf, 4) != COMMIT)
        return fault(s, H_IO);
    if (!a->count) {
        s->free_pages--;
        s->head = i;
    }
    index_unit(s, a, b->rows, count, bytes, UINT32_MAX, true);
    unsigned t = a->type;
    STATUS.flushed += count;
    STATUS.generated += bytes;
    STATUS.comp_span_bytes += bytes;
    STATUS.comp_type_span[t] += bytes;
    STATUS.logical += n;
    for (unsigned l = 0; l < count; l++) {
        history_record_t *r = &b->rows[l];
        STATUS.comp_raw_bytes += r->raw_bytes;
        STATUS.comp_enc_bytes += r->encoded_bytes;
        STATUS.comp_type_raw[t] += r->raw_bytes;
        STATUS.comp_type_enc[t] += r->encoded_bytes;
        STATUS.comp_codec_count[r->codec]++;
        STATUS.compressed++;
        if (r->raw_bytes > r->encoded_bytes)
            STATUS.saved_bytes += r->raw_bytes - r->encoded_bytes;
    }
    STATUS.last_commit_us = s->now;
    STATUS.full = false;
    return true;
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
    unsigned rec_span = span(n);
    unsigned rec_type = r->event.meta.type;
    if (!r->rolled)
        STATUS.generated += rec_span;
    STATUS.comp_raw_bytes += r->raw_bytes;
    STATUS.comp_enc_bytes += r->encoded_bytes;
    STATUS.comp_span_bytes += rec_span;
    if (r->codec < HCODEC_COUNT)
        STATUS.comp_codec_count[r->codec]++;
    if (rec_type < STORAGE_TYPES) {
        STATUS.comp_type_raw[rec_type] += r->raw_bytes;
        STATUS.comp_type_enc[rec_type] += r->encoded_bytes;
        STATUS.comp_type_span[rec_type] += rec_span;
    }
    if (s->last_encode.fallback_no_gain)
        STATUS.comp_fallbacks++;
    if (s->last_encode.fallback_pressure)
        STATUS.comp_pressure_fallbacks++;
    if (s->last_encode.fallback_budget)
        STATUS.comp_budget_fallbacks++;
    if (s->last_encode.fallback_memory)
        STATUS.comp_memory_fallbacks++;
    if (r->codec) {
        STATUS.compressed++;
        if (r->raw_bytes > r->encoded_bytes)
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
    int ov = h_comp_type_override(s->config.comp_types, r->event.meta.type);
    unsigned mode = ov >= 0 ? (unsigned)ov : s->config.compression;
    h_comp_policy_t pol = {
        .mode = (uint8_t)mode,
        .algo = (uint8_t)s->config.comp_algo,
        .level = (uint8_t)(s->config.comp_level ? s->config.comp_level : 6),
        .under_pressure = s->under_pressure,
        .legacy_only = s->legacy_only,
        .budget_us = s->config.comp_budget_us,
    };
    STATUS.comp_mode_active =
        (uint8_t)(s->legacy_only && s->config.compression > HCOMP_LEGACY ? HCOMP_LEGACY
                                                                         : s->config.compression);
    STATUS.comp_legacy_locked = s->legacy_only;
    unsigned n = h_encode_ex(&s->codec, r, &pol, &s->last_encode);
    STATUS.comp_encode_us += s->last_encode.encode_us;
    if (!n)
        STATUS.comp_errors++;
    return n;
}
// A bounded predecessor table finds a mergeable run in a single page walk.
// Only encoder scratch is reused here. read_at never uses the trial buffer.
static unsigned channel_run(h_store_t *s, unsigned i, history_record_t *r)
{
    h_page_t *a = &s->pages[i];
    uint8_t *prev = s->block.trial;
    _Static_assert(178 * RF_COUNT * 2 <= PAGE, "channel predecessors");
    memset(prev, 0, 178 * RF_COUNT * 2);
    unsigned bytes = 0;
    for (unsigned j = 0; j < a->count; j++) {
        for (unsigned l = 0; l < a->unit[j].rows; l++) {
            uint64_t id = row_id(a, j, l);
            if (!id)
                continue;
            if (!read_at(s, i, j * H_ROWS + l, &s->next))
                return 0;
            unsigned ch = s->next.event.channel, proto = s->next.protocol;
            if (ch >= 178 || proto >= RF_COUNT)
                return 0;
            unsigned candidate = 0;
            if (!bytes) {
                uint8_t *entry = prev + 2 * (ch * RF_COUNT + proto);
                unsigned slot = h_get(entry, 2);
                h_put(entry, 1 + j * H_ROWS + l, 2);
                if (!slot)
                    continue;
                slot--;
                if (!read_at(s, i, slot, &s->work))
                    return 0;
                candidate = share(a, slot / H_ROWS, slot % H_ROWS);
                s->work.value = s->work.event.meta.id;
            } else {
                if (ch != r->event.channel || proto != r->protocol)
                    continue;
                s->work = *r;
            }
            if (!h_merge(&s->work, &s->next) ||
                (uint64_t)s->work.event.meta.timestamp_us -
                        (uint64_t)s->work.event.channel_stats.from_us >
                    s->config.rollup_s * 1000000ULL) {
                if (bytes)
                    return bytes;
                continue;
            }
            *r = s->work;
            r->end = id;
            bytes += candidate + share(a, j, l);
        }
    }
    return bytes;
}

static bool rollup(h_store_t *s, unsigned i)
{
    h_page_t *a = s->pages + i;
    history_record_t *r = &s->aggregate;
    bool channels = a->hr4 && a->type == OBS_CHANNEL;
    unsigned replaced = a->live;
    if (channels) {
        replaced = channel_run(s, i, r);
        if (!replaced)
            return false;
    } else {
        if (!read_at(s, i, 0, r))
            return false;
        for (unsigned j = 0; j < a->count; j++)
            for (unsigned l = !j; l < a->unit[j].rows; l++)
                if (!read_at(s, i, j * H_ROWS + l, &s->next) || !h_merge(r, &s->next))
                    return false;
        int64_t start =
            a->type == OBS_STATS ? r->event.stats.from_us : r->event.channel_stats.from_us;
        if ((uint64_t)r->event.meta.timestamp_us - (uint64_t)start >
            1000000ULL * s->config.rollup_s)
            return false;
        r->value = base_id(a, 0);
        r->end = base_id(a, a->count - 1) + (a->unit[a->count - 1].rows - 1u);
    }
    r->rolled = true;
    r->subject = i;
    r->reason = 4;
    unsigned n = prepare(s, r);
    if (!n || span(n) >= replaced || !writable(s))
        return false;
    unsigned k = destination(s, r, span(n), i, false, r->event.meta.timestamp_us);
    if (k && replaced < a->live && !s->pages[k].count && s->free_pages <= 1)
        return false;
    if (!k) {
        STATUS.error = ESP_ERR_NOT_FINISHED;
        return false;
    }
    if (!budget(s, n + 4 + (CONTROL_COST + 4)) || !commit(s, r, k, n))
        return false;
    STATUS.rollups++;
    // A verified replacement is the commit point. Mount completes a pending
    // retirement.
    if (!(channels ? finish_channel(s, i, r) : release(s, i, 4)))
        return fault(s, H_IO);
    return true;
}
// Evacuate sparse protected survivors. The first durable intent designates the
// spare as disposable. Only a second, newer intent can switch ownership to it.
// Encode sparse IDs as singleton units so gaps cannot be resurrected.
typedef struct {
    const history_record_t *record;
    unsigned need, destination, reserve, program;
    bool hr4, migrated;
    int64_t last_us;
} append_plan_t;

static bool evacuate(h_store_t *s, unsigned src, unsigned reason, const append_plan_t *plan,
                     history_victim_t *preview)
{
    h_page_t *a = &s->pages[src];
    history_range_t victims = {0};
    unsigned dst = 0, kept = 0, bytes = 0, removed = 0;
    for (unsigned k = 1; k <= PAGES - CONTROL; k++) {
        unsigned i = CONTROL + (src - CONTROL + k) % (PAGES - CONTROL);
        if (!s->allocated[i]) {
            dst = i;
            break;
        }
    }
    if (!dst || !a->hr4 || s->legacy_only || s->under_pressure)
        return false;
    int ov = h_comp_type_override(s->config.comp_types, a->type);
    unsigned mode = ov >= 0 ? (unsigned)ov : s->config.compression;
    bool compact = s->config.block_bytes && mode >= HCOMP_FAST;
    // Swapping sectors cannot increase the free count. If the existing tail
    // disappears, the replacement itself must accommodate the pending write.
    bool require_tail = plan && s->free_pages <= 1 &&
                        (!plan->destination || plan->destination == src ||
                         !s->pages[plan->destination].count);
    if (require_tail && (compact != plan->hr4 || a->type != plan->record->event.meta.type ||
                         a->boot != plan->record->event.meta.boot_id))
        return false;
    h_page_t projected = {.hr4 = compact, .type = a->type};
    uint8_t *image = s->block.migration;
    memset(image, 255, PAGE);
    for (unsigned j = 0; j < a->count; j++) {
        for (unsigned l = 0; l < a->unit[j].rows; l++) {
            uint64_t id = row_id(a, j, l);
            if (!id)
                continue;
            if (reason && !locked(s, id) && (reason != 2 || archived(s, id))) {
                if (!removed)
                    victims.first = id;
                victims.last = id;
                removed++;
                continue;
            }
            if (++kept > SLOTS || !read_at(s, src, j * H_ROWS + l, &s->work))
                return false;
            if (require_tail) {
                const monitor_event_t *e = &s->work.event;
                if (kept == 1) {
                    projected.first = id;
                    projected.boot = e->meta.boot_id;
                    projected.channel = e->channel;
                    projected.protocol = s->work.protocol;
                    projected.first_us = a->type == OBS_STATS ? e->stats.from_us
                                                             : e->channel_stats.from_us;
                    projected.last_us = e->meta.timestamp_us;
                }
                if (e->meta.timestamp_us > projected.last_us)
                    projected.last_us = e->meta.timestamp_us;
            }
            unsigned n, unit;
            const uint8_t *wire;
            if (compact) {
                history_record_t *row = &s->work;
                if (!h_pack(s, &row, 1, mode, H_INPUT, id))
                    return false;
                n = s->block.length;
                unit = h_block_span(n);
                wire = s->block.wire;
                if (!h_unpack(s, s->block.wire, n, 0))
                    return fault(s, H_CORRUPT);
            } else {
                n = h_encode(&s->codec, &s->work, mode != HCOMP_OFF);
                unit = span(n);
                wire = s->codec.wire;
            }
            if (!n || bytes + unit > PAGE / 2)
                return false;
            memcpy(image + bytes, wire, n);
            bytes += unit;
            h_put(image + bytes - 8, COMMIT, 4);
        }
    }
    if (require_tail) {
        projected.used = bytes;
        projected.count = kept;
        if (!fits(s, &projected, plan->record, plan->need, plan->hr4, plan->last_us))
            return false;
    }
    // A background sweep must free at least half a page of occupied space.
    // Foreground eviction must reduce live charges and remove a real victim.
    if (!kept || (reason ? (!removed || bytes >= a->live) : bytes + PAGE / 2 > a->used))
        return false;
    unsigned t = a->type, after = STATUS.bytes[t] - a->live + bytes;
    unsigned reserve = s->config.free_kib * 1024u;
    for (unsigned k = 0; k < STORAGE_TYPES; k++)
        if (k != t && s->rules[k].min * 1024u > STATUS.bytes[k])
            reserve += s->rules[k].min * 1024u - STATUS.bytes[k];
    if (after < s->rules[t].min * 1024u ||
        (bytes > a->live && (STATUS.live - a->live + bytes + reserve > STATUS.quota ||
                             (s->rules[t].quota && !(s->config.soft_mask & (1u << t)) &&
                              after > s->rules[t].quota * 1024u))) ||
        (plan && STATUS.live - a->live + bytes + plan->need + plan->reserve > STATUS.quota))
        return false;
    // Every survivor type stays above its minimum, so the append reserve is unchanged.
    if (plan && t == plan->record->event.meta.type && s->rules[t].quota &&
        !(s->config.soft_mask & (1u << t)) && after + plan->need > s->rules[t].quota * 1024u)
        return false;
    unsigned cost = bytes + 2 * CONTROL_COST + 4 + (plan ? plan->program : 0);
    if (preview) {
        if (s->config.limit_kib && STATUS.written + cost > s->config.limit_kib * 1024ULL)
            return false;
        *preview = (history_victim_t){victims, t, reason, a->live - bytes};
        return true;
    }
    if (!budget(s, cost))
        return false;
    s->retire = dst;
    if (!checkpoint(s)) {
        s->retire = 0;
        return false;
    }
    if (!program(s, dst * PAGE, image, bytes) || !fetch(s, dst * PAGE, s->buf, PAGE))
        return false;
    STATUS.migration_program += bytes;
    if (memcmp(image, s->buf, PAGE))
        return fault(s, H_IO);
    if (!release(s, src, reason))
        return fault(s, H_IO);
    STATUS.evicted[reason] -= kept;
    s->free_pages--;
    return scan(s, dst) && writable(s);
}

static bool reclaim(h_store_t *s, unsigned t, bool same, const char *order,
                    append_plan_t *plan, history_victim_t *preview)
{
    if ((!preview && !s->maintenance) || !writable(s))
        return false;
    if (!preview)
        s->maintenance--;
    history_victim_t v;
    while (*order) {
        // Exhaust this policy before considering a less restrictive one.
        char policy[] = {*order, 0};
        unsigned i = find_victim(s, t, same, policy, &v);
        if (!i) {
            unsigned reason = *order++ - '0';
            if ((!plan && !preview) || (reason != 5 && reason != 2))
                continue;
            for (unsigned u = 0; u < s->used_pages; u++) {
                unsigned src = s->occupied[u];
                h_page_t *a = s->pages + src;
                if (!a->hr4 || !a->live || (same && a->type != t) ||
                    (reason == 2 && !archived(s, a->first)))
                    continue;
                if (evacuate(s, src, reason, plan, preview)) {
                    if (plan)
                        plan->migrated = true;
                    return true;
                }
                if (!writable(s) || STATUS.write_limited)
                    return false;
            }
            continue;
        }
        if (preview) {
            *preview = v;
            return true;
        }
        if (v.reason != 4)
            return release(s, i, v.reason);
        if (rollup(s, i))
            return true;
        if (!writable(s) || STATUS.write_limited || STATUS.error == ESP_ERR_NOT_FINISHED)
            return false;
        s->pages[i].incompatible = true;
        if (!s->maintenance) {
            STATUS.error = ESP_ERR_NOT_FINISHED;
            return false;
        }
        s->maintenance--;
    }
    return false;
}
bool h_victim(h_store_t *s, unsigned t, history_victim_t *out)
{
    if (t >= STORAGE_TYPES || !writable(s) || STATUS.write_limited)
        return false;
    unsigned max = s->rules[t].quota * 1024u;
    bool same = max && !(s->config.soft_mask & (1u << t)) && STATUS.bytes[t] >= max;
    if (!same && s->free_pages <= 1) {
        for (unsigned u = 0; u < s->used_pages; u++) {
            h_page_t *a = s->pages + s->occupied[u];
            if (!a->live) {
                *out = (history_victim_t){{0, 0}, a->type, 0, PAGE};
                return true;
            }
        }
    }
    return !s->config.overflow && reclaim(s, t, same, s->config.order, NULL, out);
}
bool h_maintain(h_store_t *s)
{
    if (STATUS.write_limited || s->config.mode == 1 || !s->config.cleanup || !s->config.enabled ||
        !writable(s) || !s->maintenance)
        return false;
    for (unsigned u = 0; u < s->used_pages; u++) {
        unsigned i = s->occupied[u];
        h_page_t *a = s->pages + i;
        if (!a->live) {
            s->maintenance--;
            return release(s, i, 0);
        }
    }
    STATUS.error = ESP_OK;
    if (s->used_pages && !s->under_pressure && !s->legacy_only) {
        unsigned i = s->occupied[s->sweep++ % s->used_pages];
        h_page_t *a = &s->pages[i];
        if (a->hr4 && a->used >= 3 * PAGE / 4 && a->live < PAGE / 4) {
            s->maintenance--;
            return evacuate(s, i, 0, NULL, NULL);
        }
    }
    return reclaim(s, 0, false, s->config.age_s ? "14" : "1", NULL, NULL);
}
static unsigned append(h_store_t *s, history_record_t *r, history_record_t **rows, unsigned count)
{
    unsigned t = r->event.meta.type;
    if (t >= STORAGE_TYPES)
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
        unsigned take = 0, n = 0;
        if (count > 1 && !s->legacy_only && !s->under_pressure && s->config.block_bytes &&
            s->config.block_bytes <= H_INPUT && STATUS.high_id != UINT64_MAX) {
            int ov = h_comp_type_override(s->config.comp_types, t);
            unsigned mode = ov >= 0 ? (unsigned)ov : s->config.compression;
            if (mode >= HCOMP_FAST) {
                unsigned target = s->config.block_bytes;
                while (count > 1) {
                    take = h_pack(s, rows, count, mode, target, STATUS.high_id + 1);
                    if (take > 1) {
                        n = s->block.length;
                        break;
                    }
                    take = 0;
                    count /= 2;
                }
            }
        }
        if (!take)
            n = prepare(s, r);
        if (take && s->config.limit_kib && STATUS.written + n + 4 > s->config.limit_kib * 1024ULL) {
            count = take / 2;
            continue;
        }
        if (!n || !budget(s, n + 4))
            return false;
        unsigned need = take ? h_block_span(n) : span(n);
        int64_t last_us =
            take ? rows[take - 1]->event.meta.timestamp_us : r->event.meta.timestamp_us;
        unsigned k = destination(s, r, need, 0, take != 0, last_us);
        // Try a smaller prefix only when it could use an existing page tail.
        if (take >= 4 && (!k || !s->pages[k].count) && need >= 512) {
            unsigned tail = destination(s, r, need * 2 / 3, 0, true, last_us);
            if (tail && s->pages[tail].count) {
                count = take * 2 / 3;
                continue;
            }
        }
        unsigned reserve = s->config.free_kib * 1024u;
        for (unsigned i = 0; i < STORAGE_TYPES; i++)
            if (i != t && s->rules[i].min * 1024u > STATUS.bytes[i])
                reserve += s->rules[i].min * 1024u - STATUS.bytes[i];
        unsigned max = s->rules[t].quota * 1024u;
        bool soft = (s->config.soft_mask & (1u << t)) != 0;
        bool same = !soft && max && STATUS.bytes[t] + need > max;
        if ((!soft && max && need > max) || need + reserve > STATUS.quota) {
            if (!take)
                break;
            count = take / 2;
            continue;
        }
        if (!same && STATUS.live + need + reserve <= STATUS.quota && k &&
            (s->pages[k].count || s->free_pages > 1))
            return take ? (commit_block(s, k, take) ? take : 0) : commit(s, r, k, n);
        if (take && s->config.overflow) {
            count = take / 2;
            continue;
        }
        if (!k || (!s->pages[k].count && s->free_pages <= 1)) {
            unsigned garbage = 0;
            for (unsigned u = 0; u < s->used_pages; u++)
                if (!s->pages[s->occupied[u]].live) {
                    garbage = s->occupied[u];
                    break;
                }
            if (garbage) {
                if (!s->maintenance) {
                    STATUS.error = ESP_ERR_NOT_FINISHED;
                    return false;
                }
                s->maintenance--;
                if (!release(s, garbage, 0))
                    return false;
                continue;
            }
        }
        if (s->config.overflow)
            break;
        if (!s->maintenance) {
            STATUS.error = ESP_ERR_NOT_FINISHED;
            return false;
        }
        if (!budget(s, n + 4 + CONTROL_COST + 4))
            return false;
        // Migration reuses both codec buffers. Preserve the exact budgeted bytes:
        // retrying compression under a time limit may select a larger encoding.
        uint8_t *wire = take ? s->block.wire : s->codec.wire;
        memcpy(s->block.pending_wire, wire, n);
        append_plan_t plan = {r, need, k, reserve, n + 4, take != 0, false, last_us};
        if (!reclaim(s, t, same, s->config.order, &plan, NULL)) {
            if (STATUS.error || STATUS.write_limited)
                return false;
            if (take) {
                count = take / 2;
                continue;
            }
            break;
        }
        if (plan.migrated) {
            memcpy(wire, s->block.pending_wire, n);
            s->block.length = n;
            k = destination(s, r, need, 0, take != 0, last_us);
            if (!k || (!s->pages[k].count && s->free_pages <= 1))
                return fault(s, H_CORRUPT);
            return take ? (commit_block(s, k, take) ? take : 0) : commit(s, r, k, n);
        }
    }
    STATUS.full = STATUS.state == H_READY && !STATUS.write_limited;
    if (STATUS.full && s->config.overflow >= 2)
        STATUS.stopped = true;
    return false;
}
bool h_append(h_store_t *s, history_record_t *r)
{
    return append(s, r, NULL, 1) != 0;
}

unsigned h_append_batch(h_store_t *s, history_record_t **rows, unsigned count)
{
    if (!count || count > H_ROWS)
        return 0;
    s->single = *rows[0];
    return append(s, &s->single, rows, count);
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
        return c->filter_hash == hash && c->limit <= (f->to ? f->to : UINT64_MAX) &&
               (!f->reverse || c->after <= c->limit);
    if (c->done || c->limit)
        return false;
    c->filter_hash = hash;
    return true;
}
// Merge the monotone ID streams of the original pages. A retired page keeps
// its heap entry and switches to its frozen image. Newly allocated pages never enter.
static bool advance_front(h_store_t *s, h_front_t *front, uint64_t after)
{
    h_view_t *v = s->view;
    h_page_t *p = view_page(s, v->source[front->page]);
    unsigned j = front->slot / H_ROWS, l = front->slot % H_ROWS;
    for (; j < p->count; ++j, l = 0) {
        uint64_t base = base_id(p, j);
        if (base > v->high)
            break;
        if (base + (p->unit[j].rows - 1u) <= after)
            continue;
        for (; l < p->unit[j].rows; ++l) {
            uint64_t id = row_id(p, j, l);
            if (id > after && id <= v->high) {
                front->id = id;
                front->slot = j * H_ROWS + l;
                return true;
            }
        }
    }
    v->source[front->page] = 0;
    return false;
}

static void sift_front(h_view_t *v, unsigned i)
{
    h_front_t entry = v->heap[i];
    for (unsigned child; (child = 2 * i + 1) < v->size; i = child) {
        if (child + 1 < v->size && v->heap[child + 1].id < v->heap[child].id)
            child++;
        if (entry.id <= v->heap[child].id)
            break;
        v->heap[i] = v->heap[child];
    }
    v->heap[i] = entry;
}

void h_open_view(h_store_t *s)
{
    h_view_t *v = s->view;
    for (unsigned u = 0; u < s->used_pages; u++) {
        unsigned page = s->occupied[u];
        v->source[page] = page;
        h_front_t entry = {.page = page};
        if (s->pages[page].live && advance_front(s, &entry, v->after))
            v->heap[v->size++] = entry;
    }
    for (unsigned i = v->size / 2; i--;)
        sift_front(v, i);
    v->initialized = true;
}

static history_result_t next_indexed(h_store_t *s, const history_filter_t *f, history_cursor_t *c,
                                     history_record_t *r, history_range_t *gap,
                                     h_visit_fn visit, void *context)
{

    if (c->epoch || !h_cursor(f, c) ||
        (c->started && (!c->generation || c->limit > STATUS.high_id)) ||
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
        unsigned hint = s->recent[target % RECENT];
        unsigned page = hint / (H_BLOCKS * H_ROWS), slot = hint % (H_BLOCKS * H_ROWS);
        if (visit && s->view) {
            h_view_t *v = s->view;
            if (!v->initialized)
                h_open_view(s);
            while (v->size && v->heap[0].id < target) {
                if (!advance_front(s, v->heap, c->after)) {
                    v->size--;
                    v->heap[0] = v->heap[v->size];
                }
                if (v->size)
                    sift_front(v, 0);
            }
            if (v->size) {
                best = v->heap[0].id;
                page = v->source[v->heap[0].page];
                slot = v->heap[0].slot;
            }
        } else if (hint && page < PAGES &&
            row_id(&s->pages[page], slot / H_ROWS, slot % H_ROWS) == target && target <= c->limit &&
            target >= f->from)
            best = target;
        else
            // Only exact live IDs can short-circuit the fallback search.
            for (unsigned u = 0; u <= s->used_pages; u++) {
                unsigned pos = u ? 0 : upper_page(s, target);
                unsigned i = u ? s->occupied[u - 1] : pos ? s->by_first[pos - 1] : 0;
                h_page_t *a = s->pages + i;
                if (!a->live)
                    continue;
                unsigned last = a->count - 1;
                if ((!f->reverse && base_id(a, last) + (a->unit[last].rows - 1u) < target) ||
                    (f->reverse && base_id(a, 0) > target))
                    continue;
                for (unsigned j = 0; j < a->count; j++) {
                    uint64_t base = base_id(a, j);
                    if ((!f->reverse &&
                         (base + (a->unit[j].rows - 1u) < target || (best && base >= best))) ||
                        (f->reverse && (base > target || base + (a->unit[j].rows - 1u) <= best)))
                        continue;
                    if (target >= base && target - base < a->unit[j].rows &&
                        row_id(a, j, target - base) == target) {
                        best = target;
                        page = i;
                        slot = j * H_ROWS + (unsigned)(target - base);
                        break;
                    }
                    for (unsigned l = 0; l < a->unit[j].rows; l++) {
                        uint64_t id = row_id(a, j, l);
                        if (!id || id > c->limit || id < f->from)
                            continue;
                        if (f->reverse ? (id > target || id <= best)
                                       : (id < target || (best && id >= best)))
                            continue;
                        best = id;
                        page = i;
                        slot = j * H_ROWS + l;
                    }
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
        // Predict the adjacent slot, including block boundaries. Always revalidate.
        unsigned j = slot / H_ROWS, l = slot % H_ROWS;
        h_page_t *candidate = view_page(s, page);
        if (page < PAGES && (f->reverse ? (j || l) : (l + 1 < candidate->unit[j].rows || j + 1 < candidate->count))) {
            uint64_t adjacent = f->reverse ? best - 1 : best + 1;
            unsigned next = f->reverse
                ? (l ? slot - 1 : (j - 1) * H_ROWS + candidate->unit[j-1].rows - 1)
                : (l + 1 < candidate->unit[j].rows ? slot + 1 : (j + 1) * H_ROWS);
            s->recent[adjacent % RECENT] = page * H_BLOCKS * H_ROWS + next;
        }
        if ((f->types && !(f->types & (1u << candidate->type))) ||
            (f->boot && !candidate->mixed && f->boot != candidate->boot) ||
            (!candidate->mixed_radio &&
             ((f->protocol && f->protocol != candidate->protocol) ||
              (f->channel && f->channel != candidate->channel))) ||
            (!f->utc && f->until_us && candidate->min_stamp >= f->until_us) ||
            (!f->utc && f->since_us && candidate->last_us < f->since_us)) {
            c->after = f->reverse ? best - 1 : best;
            if (visit && candidate->hr4) {
                while (++l < candidate->unit[j].rows && c->after < c->limit &&
                       row_id(candidate, j, l) == c->after + 1)
                    c->after++;
            }
            continue;
        }
        if (!read_unit(s, page, slot, r))
            return page >= PAGES ? H_STALE : H_ERROR;
        c->after = f->reverse ? best - 1 : best;
        if (!visit) {
            if (h_match(r, f))
                return H_RECORD;
            continue;
        }
        if (h_match(r, f))
            visit(context, r);
        // read_at validated the whole HR4 block. Consume the contiguous live
        // suffix before releasing its cache. Never jump over a tombstone.
        if (candidate->hr4) {
            for (++l; l < candidate->unit[j].rows && c->after < c->limit; ++l) {
                uint64_t id = row_id(candidate, j, l);
                if (!id || id != c->after + 1)
                    break;
                history_record_t *row = &s->block.rows[l];
                if (row->event.meta.id != id || row->generation != STATUS.generation ||
                    row->event.meta.type != candidate->type) {
                    if (page >= PAGES) {
                        invalid_unit(s, page);
                        return H_STALE;
                    }
                    return H_ERROR;
                }
                c->after = id;
                STATUS.block_cache_hits++;
                STATUS.reads++;
                if (h_match(row, f))
                    visit(context, row);
            }
        }
        return H_MORE;
    }
    return H_MORE;
}

history_result_t h_visit(h_store_t *s, const history_filter_t *f, history_cursor_t *c,
                         history_range_t *gap, h_visit_fn visit, void *context)
{
    if (!visit || f->cache || f->reverse || STATUS.index_state != H_INDEX_COMPLETE)
        return H_ERROR;
    if (s->view && s->view->stale)
        return H_STALE;
    history_result_t rc = next_indexed(s, f, c, &s->next, gap, visit, context);
    if (s->view)
        s->view->after = c->after;
    return rc;
}

history_result_t h_next(h_store_t *s, const history_filter_t *f, history_cursor_t *c,
                        history_record_t *r, history_range_t *gap)
{
    bool salvage = STATUS.index_state == H_INDEX_PARTIAL && f->from && f->from == f->to;
    if (!salvage && STATUS.index_state != H_INDEX_COMPLETE)
        return H_ERROR;
    history_cursor_t trial = *c;
    history_result_t rc = next_indexed(s, f, &trial, r, gap, NULL, NULL);
    if (rc == H_ERROR || (salvage && rc != H_RECORD))
        return H_ERROR;
    *c = trial;
    return rc;
}
