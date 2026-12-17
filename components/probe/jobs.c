#include "esp_rom_crc.h"
#include "management.h"
#include "nvs.h"
#include <sys/param.h>
#include <time.h>

#define MAX_JOBS 8
#define JOBS_MAGIC 0x4A4F4231u

typedef struct {
    bool used, enabled;
    char name[24];
    uint32_t plan_gen;
    uint32_t mask, duration_s, period_s, minute, end_minute, days;
    uint32_t trigger, threshold, hold_s, cooldown_s, rounds;
    uint8_t action, conflict, priority;
    int8_t target_id;
} job_cfg_t;

typedef struct {
    uint32_t magic, crc;
    job_cfg_t items[MAX_JOBS];
} jobs_blob_t;

typedef struct {
    int32_t last_day;
    uint32_t last_day_gen;
    int64_t next_at, threshold_at, last_run_at;
    uint32_t runs, failures;
    esp_err_t last_error;
} job_rt_t;

esp_err_t shared_wifi_resume(void);

static job_cfg_t jobs[MAX_JOBS];
static job_rt_t job_rt[MAX_JOBS];
static bool jobs_loaded;

static int64_t stop_at, slice_at, paused_at, paused_ms, auto_next_at;
static uint32_t session, paused_session, run_seq, active_run_id, auto_attempts;
static int active_job_id = -1;
static esp_err_t job_result;
static bool scheduled;
static pause_reason_t pause_reason;
static auto_start_state_t auto_state;
static int64_t usb_at, ble_at;
static unsigned rounds, round_mask, round_start[RF_COUNT];
#define MAX_AUTO_RETRIES 12

static void sync_primary_job(void) {
    if (!effective)
        return;
    job_cfg_t *j = &jobs[0];
    j->used = true;
    if (!j->name[0])
        strcpy(j->name, "primary");
    j->enabled = effective->job.trigger != 0;
    j->mask = effective->job.mask;
    j->duration_s = effective->job.duration_s;
    j->period_s = effective->job.period_s;
    j->minute = effective->job.minute;
    j->days = effective->job.days;
    j->trigger = effective->job.trigger;
    j->threshold = effective->job.threshold;
    j->hold_s = effective->job.hold_s;
    j->rounds = effective->job.rounds;
    j->action = (uint8_t)effective->job.action;
    j->target_id = -1;
}

static void load_jobs(void) {
    if (jobs_loaded)
        return;
    jobs_loaded = true;
    jobs_blob_t *blob = EXT(sizeof(*blob));
    if (blob) {
        nvs_handle_t h;
        if (!nvs_open("pr4", NVS_READONLY, &h)) {
            size_t len = sizeof(*blob);
            if (!nvs_get_blob(h, "jobs", blob, &len) && len == sizeof(*blob) &&
                blob->magic == JOBS_MAGIC &&
                esp_rom_crc32_le(0, (const uint8_t *)blob->items, sizeof blob->items) ==
                    blob->crc) {
                memcpy(jobs, blob->items, sizeof jobs);
            }
            // Restore persisted calendar day markers
            for (int i = 0; i < MAX_JOBS; i++) {
                char k[12];
                snprintf(k, sizeof k, "jday%d", i);
                int32_t d = 0;
                if (!nvs_get_i32(h, k, &d)) {
                    job_rt[i].last_day = d;
                    job_rt[i].last_day_gen = jobs[i].plan_gen;
                }
            }
            nvs_close(h);
        }
        free(blob);
    }
    sync_primary_job();
}

static esp_err_t save_jobs(void) {
    jobs_blob_t *blob = EXT(sizeof(*blob));
    if (!blob)
        return ESP_ERR_NO_MEM;
    blob->magic = JOBS_MAGIC;
    memcpy(blob->items, jobs, sizeof blob->items);
    blob->crc = esp_rom_crc32_le(0, (const uint8_t *)blob->items, sizeof blob->items);
    nvs_handle_t h;
    esp_err_t e = nvs_open("pr4", NVS_READWRITE, &h);
    if (!e) {
        e = nvs_set_blob(h, "jobs", blob, sizeof(*blob));
        if (!e)
            e = nvs_commit(h);
        nvs_close(h);
    }
    free(blob);
    return e;
}

static void persist_job_day(int id, int32_t day) {
    nvs_handle_t h;
    if (!nvs_open("pr4", NVS_READWRITE, &h)) {
        char k[12];
        snprintf(k, sizeof k, "jday%d", id);
        if (!nvs_set_i32(h, k, day))
            nvs_commit(h);
        nvs_close(h);
    }
    job_rt[id].last_day = day;
    job_rt[id].last_day_gen = jobs[id].plan_gen;
}

static void capture_rounds(const monitor_status_t *m, unsigned mask, unsigned count) {
    rounds = count;
    round_mask = 0;
    if ((mask & MON_WIFI) && effective->wifi_monitor.enabled)
        round_mask |= 1 << RF_WIFI;
    if ((mask & MON_BLE) && effective->ble_monitor.enabled)
        round_mask |= 1 << RF_BLE;
    if ((mask & MON_154) && effective->ieee802154.enabled) {
        if (effective->ieee802154.receive_enabled)
            round_mask |= 1 << RF_154;
        if (effective->ieee802154.energy)
            round_mask |= 1 << RF_ED;
    }
    for (int i = 1; i < RF_COUNT; i++)
        round_start[i] = m->radio[i].rounds;
}

static bool reached(const monitor_status_t *m) {
    if (!rounds || !round_mask)
        return false;
    for (int i = 1; i < RF_COUNT; i++)
        if ((round_mask & (1 << i)) && m->radio[i].rounds - round_start[i] < rounds)
            return false;
    return true;
}

void jobs_changed(void) {
    jobs[0].plan_gen++;
    job_rt[0].next_at = job_rt[0].threshold_at = 0;
    scheduled = false;
    // Do NOT clear pause_reason / paused_session here: modifying future job plans
    // must not strand an active auto-management or network-recovery paused scan!
}

void jobs_boot(void) {
    load_jobs();
    auto_state = startup->system.mode == MONITOR_AUTO ? AUTO_WAITING : AUTO_NONE;
    auto_attempts = 0;
    auto_next_at = 0;
}

static unsigned auto_protocol_mask(void) {
    unsigned m = 0;
    if (!effective)
        return 0;
    if (effective->wifi_monitor.enabled)
        m |= MON_WIFI;
    if (effective->ble_monitor.enabled)
        m |= MON_BLE;
    if (effective->ieee802154.enabled &&
        (effective->ieee802154.receive_enabled || effective->ieee802154.energy))
        m |= MON_154;
    if ((startup->net.policy == 0 || startup->net.policy == 3) && online)
        m &= MON_WIFI;
    return m;
}

static esp_err_t start(unsigned mask, unsigned duration, unsigned count, int job_id,
                       uint32_t *out_ticket) {
    monitor_status_t m;
    monitor_status(&m);
    if (m.phase != MON_IDLE || !mask || mask > 7 || duration > 604800 || count > 100000)
        return ESP_ERR_INVALID_ARG;
    if (startup->net.policy == 3 && (mask != MON_WIFI || effective->wifi_monitor.order != 2))
        return ESP_ERR_NOT_SUPPORTED;
    CHECK_RPC(network_grant(mask));
    if (!memory_available(m.radio_stack ? 4096 : 18000)) {
        if (radio_current() == RF_MONITOR)
            radio_grant(RF_MANAGEMENT);
        return ESP_ERR_NO_MEM;
    }
    capture_rounds(&m, mask, count);
    esp_err_t e = finish_command(monitor_start(radio_current() == RF_HOME ? MON_WIFI : mask), false,
                                 out_ticket);
    if (!e) {
        monitor_status(&m);
        session = m.session;
        stop_at = duration ? NOW + duration * 1000LL : 0;
        slice_at = NOW + startup->net.offline_s * 1000LL;
        pause_reason = PAUSE_NONE;
        active_job_id = job_id;
        active_run_id = ++run_seq;
    } else if (e != ESP_ERR_NOT_FINISHED && radio_current() == RF_MONITOR) {
        radio_grant(RF_MANAGEMENT);
    }
    return e;
}

static esp_err_t pause_job(pause_reason_t why, uint32_t *out_ticket) {
    CHECK_RPC(finish_command(monitor_pause(), false, out_ticket));
    monitor_status_t m;
    monitor_status(&m);
    paused_session = m.session;
    paused_at = NOW;
    pause_reason = why;
    if (why == PAUSE_AUTO_WINDOW)
        slice_at = NOW + startup->net.window_s * 1000LL;
    if (why == PAUSE_NET_RECOVERY)
        radio_grant(RF_MANAGEMENT);
    return ESP_OK;
}

static esp_err_t resume_job(uint32_t *out_ticket) {
    monitor_status_t m;
    monitor_status(&m);
    if (m.phase != MON_PAUSED || m.session != paused_session)
        return ESP_ERR_INVALID_STATE;
    CHECK_RPC(network_grant(m.mask));
    if (radio_current() != RF_HOME && (m.mask & MON_WIFI))
        CHECK_RPC(shared_wifi_resume());
    CHECK_RPC(finish_command(monitor_resume(), false, out_ticket));
    paused_ms += NOW - paused_at;
    paused_at = 0;
    pause_reason = PAUSE_NONE;
    slice_at = NOW + startup->net.offline_s * 1000LL;
    return ESP_OK;
}

static esp_err_t stop_job(uint32_t *out_ticket) {
    pause_reason = PAUSE_NONE;
    paused_session = 0;
    stop_at = 0;
    rounds = 0;
    active_job_id = -1;
    if (paused_at) {
        paused_ms += NOW - paused_at;
        paused_at = 0;
    }
    return finish_command(monitor_stop(), false, out_ticket);
}

static esp_err_t execute_job(int id, bool manual, uint32_t *out_ticket) {
    if (id < 0 || id >= MAX_JOBS || !jobs[id].used)
        return ESP_ERR_INVALID_ARG;
    const job_cfg_t *j = &jobs[id];
    job_rt_t *rt = &job_rt[id];
    esp_err_t e;
    if (j->action == 1) {
        e = io_post_report(j->target_id) ? ESP_OK : ESP_ERR_TIMEOUT;
    } else {
        monitor_status_t m;
        monitor_status(&m);
        if (m.phase != MON_IDLE) {
            if (j->conflict == 1 && (manual || active_job_id < 0 ||
                                     j->priority >= jobs[active_job_id].priority)) {
                CHECK_RPC(stop_job(out_ticket));
            } else {
                return j->conflict == 0 ? ESP_OK : ESP_ERR_INVALID_STATE;
            }
        }
        e = start(j->mask, j->duration_s, j->rounds, id, out_ticket);
    }
    rt->last_error = e;
    if (!e) {
        rt->runs++;
        rt->last_run_at = NOW;
        scheduled = !manual;
    } else {
        rt->failures++;
    }
    return e;
}

esp_err_t jobs_command(const char *cmd, cJSON *p, cJSON *out) {
    load_jobs();
    sync_primary_job();
    uint32_t ticket = 0;
    if (IS("report")) {
        uint32_t tid = UINT32_MAX;
        if (ITEM(p, "target") && !opt_u32(p, "target", 0, 0, 3, &tid))
            return ESP_ERR_INVALID_ARG;
        return report_execute(tid == UINT32_MAX ? -1 : (int)tid, out);
    }
    if (IS("cancel")) {
        uint32_t t = 0;
        if (!ITEM(p, "ticket") || !opt_u32(p, "ticket", 0, 1, UINT32_MAX, &t))
            return ESP_ERR_INVALID_ARG;
        return monitor_cancel(t);
    }
    if (IS("start")) {
        uint32_t mask = effective->job.mask, dur = effective->job.duration_s,
                 cnt = effective->job.rounds;
        if (!opt_u32(p, "mask", mask, 1, 7, &mask) ||
            !opt_u32(p, "duration", dur, 0, 604800, &dur) ||
            !opt_u32(p, "rounds", cnt, 0, 100000, &cnt))
            return ESP_ERR_INVALID_ARG;
        if (auto_state == AUTO_WAITING || auto_state == AUTO_RETRY_WAIT)
            auto_state = AUTO_USER_CANCELLED;
        esp_err_t e = start(mask, dur, cnt, -1, &ticket);
        if (ticket)
            NUM(out, "ticket", ticket);
        return e;
    }
    if (IS("stop")) {
        if (auto_state == AUTO_WAITING || auto_state == AUTO_RETRY_WAIT)
            auto_state = AUTO_USER_CANCELLED;
        esp_err_t e = stop_job(&ticket);
        if (ticket)
            NUM(out, "ticket", ticket);
        return e;
    }
    if (IS("pause")) {
        if (auto_state == AUTO_WAITING || auto_state == AUTO_RETRY_WAIT)
            auto_state = AUTO_USER_CANCELLED;
        esp_err_t e = pause_job(PAUSE_USER, &ticket);
        if (ticket)
            NUM(out, "ticket", ticket);
        return e;
    }
    if (IS("resume")) {
        esp_err_t e = resume_job(&ticket);
        if (ticket)
            NUM(out, "ticket", ticket);
        return e;
    }
    if (IS("jobs.list")) {
        cJSON *arr = cJSON_AddArrayToObject(out, "jobs");
        if (!arr)
            return ESP_ERR_NO_MEM;
        for (int i = 0; i < MAX_JOBS; i++) {
            if (!jobs[i].used)
                continue;
            const job_cfg_t *j = &jobs[i];
            const job_rt_t *rt = &job_rt[i];
            cJSON *r = cJSON_CreateObject();
            if (!r || !cJSON_AddItemToArray(arr, r)) {
                cJSON_Delete(r);
                return ESP_ERR_NO_MEM;
            }
            NUM(r, "id", i);
            NUM(r, "enabled", j->enabled);
            STR(r, "name", j->name);
            NUM(r, "planGen", j->plan_gen);
            NUM(r, "mask", j->mask);
            NUM(r, "durationS", j->duration_s);
            NUM(r, "periodS", j->period_s);
            NUM(r, "minute", j->minute);
            NUM(r, "endMinute", j->end_minute);
            NUM(r, "days", j->days);
            NUM(r, "trigger", j->trigger);
            NUM(r, "threshold", j->threshold);
            NUM(r, "holdS", j->hold_s);
            NUM(r, "cooldownS", j->cooldown_s);
            NUM(r, "rounds", j->rounds);
            NUM(r, "action", j->action);
            NUM(r, "conflict", j->conflict);
            NUM(r, "priority", j->priority);
            NUM(r, "targetId", j->target_id);
            NUM(r, "runs", rt->runs);
            NUM(r, "failures", rt->failures);
            NUM(r, "lastError", rt->last_error);
            BIG(r, "lastRunAt", rt->last_run_at);
            BIG(r, "nextAt", rt->next_at);
        }
        return ESP_OK;
    }
    if (IS("jobs.run")) {
        if (ota_mutating_blocked() || !config_operational())
            return ESP_ERR_INVALID_STATE;
        uint32_t id = 0;
        if (!ITEM(p, "id") || !opt_u32(p, "id", 0, 0, MAX_JOBS - 1, &id))
            return ESP_ERR_INVALID_ARG;
        esp_err_t e = execute_job((int)id, true, &ticket);
        if (ticket)
            NUM(out, "ticket", ticket);
        NUM(out, "runId", active_run_id);
        return e;
    }
    if (ota_mutating_blocked())
        return ESP_ERR_INVALID_STATE;
    if (IS("jobs.delete")) {
        uint32_t id = 0;
        if (!ITEM(p, "id") || !opt_u32(p, "id", 0, 1, MAX_JOBS - 1, &id))
            return ESP_ERR_INVALID_ARG;
        memset(&jobs[id], 0, sizeof jobs[id]);
        memset(&job_rt[id], 0, sizeof job_rt[id]);
        return save_jobs();
    }
    if (IS("jobs.set")) {
        uint32_t id = 0;
        if (!ITEM(p, "id") || !opt_u32(p, "id", 0, 1, MAX_JOBS - 1, &id))
            return ESP_ERR_INVALID_ARG;
        job_cfg_t next = jobs[id];
        if (!next.used) {
            next = (job_cfg_t){.used = true,
                               .enabled = true,
                               .mask = 7,
                               .threshold = 1,
                               .hold_s = 5,
                               .cooldown_s = 60,
                               .target_id = -1};
            snprintf(next.name, sizeof next.name, "job-%u", (unsigned)id);
        }
        bool en = next.enabled;
        const char *name = next.name;
        uint32_t mask = next.mask, dur = next.duration_s, per = next.period_s,
                 min = next.minute, end_min = next.end_minute, days = next.days,
                 trig = next.trigger, thresh = next.threshold, hold = next.hold_s,
                 cool = next.cooldown_s, rnd = next.rounds, act = next.action,
                 conf = next.conflict, prio = next.priority;
        int32_t tid = next.target_id;
        if (!opt_bool(p, "enabled", en, &en) || !opt_str(p, "name", name, &name) ||
            !opt_u32(p, "mask", mask, 1, 7, &mask) ||
            !opt_u32(p, "durationS", dur, 0, 604800, &dur) ||
            !opt_u32(p, "periodS", per, 0, 604800, &per) ||
            !opt_u32(p, "minute", min, 0, 1439, &min) ||
            !opt_u32(p, "endMinute", end_min, 0, 1440, &end_min) ||
            !opt_u32(p, "days", days, 0, 127, &days) ||
            !opt_u32(p, "trigger", trig, 0, 4, &trig) ||
            !opt_u32(p, "threshold", thresh, 1, 10000000, &thresh) ||
            !opt_u32(p, "holdS", hold, 1, 86400, &hold) ||
            !opt_u32(p, "cooldownS", cool, 0, 86400, &cool) ||
            !opt_u32(p, "rounds", rnd, 0, 100000, &rnd) ||
            !opt_u32(p, "action", act, 0, 1, &act) ||
            !opt_u32(p, "conflict", conf, 0, 2, &conf) ||
            !opt_u32(p, "priority", prio, 0, 3, &prio))
            return ESP_ERR_INVALID_ARG;
        if (ITEM(p, "targetId")) {
            cJSON *tv = ITEM(p, "targetId");
            if (!cJSON_IsNumber(tv) || tv->valuedouble < -1 || tv->valuedouble > 3 ||
                tv->valuedouble != (int32_t)tv->valuedouble)
                return ESP_ERR_INVALID_ARG;
            tid = (int32_t)tv->valuedouble;
        }
        if (strlen(name) >= sizeof next.name || (trig == 1 && !per) || (trig == 2 && !days))
            return ESP_ERR_INVALID_ARG;
        next.used = true;
        next.enabled = en;
        strcpy(next.name, name);
        next.plan_gen++;
        next.mask = mask;
        next.duration_s = dur;
        next.period_s = per;
        next.minute = min;
        next.end_minute = end_min;
        next.days = days;
        next.trigger = trig;
        next.threshold = thresh;
        next.hold_s = hold;
        next.cooldown_s = cool;
        next.rounds = rnd;
        next.action = (uint8_t)act;
        next.conflict = (uint8_t)conf;
        next.priority = (uint8_t)prio;
        next.target_id = (int8_t)tid;
        jobs[id] = next;
        job_rt[id].next_at = 0;
        job_rt[id].threshold_at = 0;
        return save_jobs();
    }
    return ESP_ERR_NOT_SUPPORTED;
}

static bool calendar_due(int id, int32_t *out_day) {
    time_t now = time(NULL);
    if (!clock_trusted() || now < 1704067200)
        return false;
    const job_cfg_t *j = &jobs[id];
    const job_rt_t *rt = &job_rt[id];
    struct tm tm;
    localtime_r(&now, &tm);
    int32_t day = tm.tm_year * 400 + tm.tm_yday;
    if (rt->last_day_gen == j->plan_gen && day <= rt->last_day)
        return false;
    if (!(j->days & (1u << tm.tm_wday)))
        return false;
    unsigned cur_min = (unsigned)(tm.tm_hour * 60 + tm.tm_min);
    if (j->end_minute > j->minute) {
        if (cur_min < j->minute || cur_min >= j->end_minute)
            return false;
    } else if (cur_min != j->minute) {
        return false;
    }
    *out_day = day;
    return true;
}

static void format_local_push(char *data, size_t cap, uint32_t mode, const monitor_status_t *m) {
    if (mode == 1) {
        history_status_t h = {0};
        esp_err_t he = history_status(&h);
        snprintf(data, cap,
                 "{\"v\":1,\"event\":\"summary\",\"us\":\"%lld\",\"phase\":%u,\"session\":%lu,"
                 "\"rx\":[%lu,%lu,%lu,%lu],\"used\":%lu,\"writable\":%lu,\"pending\":%lu,"
                 "\"internal\":%u,\"drops\":%lu}",
                 esp_timer_get_time(), m->phase, (unsigned long)m->session,
                 (unsigned long)m->counts[1].received, (unsigned long)m->counts[2].received,
                 (unsigned long)m->counts[3].received, (unsigned long)m->counts[4].received,
                 he ? 0UL : (unsigned long)h.occupied, he ? 0UL : (unsigned long)h.writable,
                 he ? 0UL : (unsigned long)h.pending,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned long)m->subscriber_drops);
    } else if (mode == 2) {
        snprintf(data, cap,
                 "{\"v\":1,\"event\":\"stats\",\"us\":\"%lld\",\"phase\":%u,\"mask\":%u,\"ch\":%u,"
                 "\"listen\":[\"%llu\",\"%llu\",\"%llu\",\"%llu\"],\"csi\":%lu,\"drops\":%lu}",
                 esp_timer_get_time(), m->phase, m->mask, m->channel,
                 (unsigned long long)m->radio[1].actual_us,
                 (unsigned long long)m->radio[2].actual_us,
                 (unsigned long long)m->radio[3].actual_us,
                 (unsigned long long)m->radio[4].actual_us, (unsigned long)m->csi_valid,
                 (unsigned long)m->subscriber_drops);
    } else {
        snprintf(data, cap,
                 "{\"v\":1,\"event\":\"status\",\"us\":\"%lld\",\"phase\":%u,\"session\":%lu,"
                 "\"drops\":%lu}",
                 esp_timer_get_time(), m->phase, (unsigned long)m->session,
                 (unsigned long)m->subscriber_drops);
    }
}

void jobs_tick(void) {
    if (!config_operational() || ota_mutating_blocked() || restart_at)
        return;
    load_jobs();
    sync_primary_job();
    monitor_status_t m;
    monitor_status(&m);
    if ((auto_state == AUTO_WAITING || auto_state == AUTO_RETRY_WAIT) && NOW >= auto_next_at) {
        if (m.phase != MON_IDLE) {
            auto_state = AUTO_STARTED;
        } else if ((startup->net.policy == 0 || startup->net.policy == 3) &&
                   startup->transport.wifi && !network_ready_for_home()) {
            // Wait for STA/AP readiness before entering RF_HOME
            auto_state = AUTO_WAITING;
            auto_next_at = NOW + 2000;
        } else {
            unsigned mask = auto_protocol_mask();
            if (!mask) {
                auto_state = AUTO_PERMANENT_FAIL;
                job_result = ESP_ERR_INVALID_STATE;
            } else {
                esp_err_t e = start(mask, 0, 0, -1, NULL);
                job_result = e;
                if (!e) {
                    auto_state = AUTO_STARTED;
                } else if (e == ESP_ERR_NOT_SUPPORTED || e == ESP_ERR_INVALID_ARG) {
                    auto_state = AUTO_PERMANENT_FAIL;
                } else if (++auto_attempts >= MAX_AUTO_RETRIES) {
                    auto_state = AUTO_PERMANENT_FAIL;
                } else {
                    auto_state = AUTO_RETRY_WAIT;
                    auto_next_at = NOW + 5000LL * (1 << MIN(auto_attempts - 1, 4U));
                }
            }
        }
        return;
    }
    if (m.phase == MON_IDLE) {
        if (paused_at) {
            paused_ms += NOW - paused_at;
            paused_at = 0;
        }
        rounds = 0;
        scheduled = false;
        pause_reason = PAUSE_NONE;
        paused_session = 0;
        stop_at = 0;
        active_job_id = -1;
    }
    if (((stop_at && NOW >= stop_at) || reached(&m)) && session == m.session) {
        job_result = stop_job(NULL);
        return;
    }
    // RF_HOME STA disconnect recovery: pause monitoring so network_tick() can reconnect STA,
    // then resume automatically once IP is restored (unless user stopped it).
    if ((m.phase == MON_ACTIVE || m.phase == MON_READY) && network_needs_recovery()) {
        job_result = pause_job(PAUSE_NET_RECOVERY, NULL);
        return;
    }
    if (pause_reason == PAUSE_NET_RECOVERY && m.phase == MON_PAUSED && m.session == paused_session &&
        network_ready_for_home()) {
        job_result = resume_job(NULL);
        return;
    }
    if (startup->net.policy == 2 && NOW >= slice_at) {
        if (pause_reason == PAUSE_AUTO_WINDOW && m.phase == MON_PAUSED &&
            m.session == paused_session) {
            job_result = resume_job(NULL);
            if (job_result)
                slice_at = NOW + 5000;
        } else if (m.phase == MON_ACTIVE || m.phase == MON_READY)
            job_result = pause_job(PAUSE_AUTO_WINDOW, NULL);
    }
    bool usb = effective->reporting.usb_s && NOW >= usb_at;
    bool ble = effective->reporting.ble_s && NOW >= ble_at;
    if (usb) {
        char data[448];
        format_local_push(data, sizeof data, effective->reporting.usb_mode, &m);
        report_local(data, true, false);
        usb_at = NOW + effective->reporting.usb_s * 1000LL;
    }
    if (ble) {
        char data[448];
        format_local_push(data, sizeof data, effective->reporting.ble_mode, &m);
        report_local(data, false, true);
        ble_at = NOW + effective->reporting.ble_s * 1000LL;
    }
    if (startup->system.mode != SCHEDULED)
        return;
    for (int i = 0; i < MAX_JOBS; i++) {
        const job_cfg_t *j = &jobs[i];
        job_rt_t *rt = &job_rt[i];
        if (!j->used || !j->enabled || !j->trigger || NOW < rt->next_at)
            continue;
        bool due = false;
        int32_t cal_day = 0;
        if (j->trigger == 1) {
            due = true;
        } else if (j->trigger == 2) {
            due = calendar_due(i, &cal_day);
        } else if (j->trigger >= 3) {
            history_status_t h;
            if (history_status(&h) || h.index_state != H_INDEX_COMPLETE ||
                !(j->trigger == 3 ? h.writable < j->threshold : h.write_errors >= j->threshold)) {
                rt->threshold_at = 0;
                continue;
            }
            if (!rt->threshold_at)
                rt->threshold_at = NOW;
            due = NOW - rt->threshold_at >= (int64_t)j->hold_s * 1000LL;
        }
        if (!due)
            continue;
        rt->threshold_at = 0;
        esp_err_t e = execute_job(i, false, NULL);
        job_result = e;
        // Only consume calendar day if the job actually started (or conflict policy is skip).
        if (j->trigger == 2 && (!e || j->conflict == 0))
            persist_job_day(i, cal_day);
        uint32_t wait_s = j->trigger >= 3 ? (j->cooldown_s ?: (j->period_s ?: 60))
                                          : (j->period_s ?: 60);
        rt->next_at = NOW + (int64_t)wait_s * 1000LL;
        break;
    }
}

void jobs_info(cJSON *o) {
    load_jobs();
    NUM(o, "scheduled", scheduled);
    NUM(o, "activeJob", active_job_id);
    NUM(o, "activeRun", active_run_id);
    NUM(o, "autoState", auto_state);
    NUM(o, "autoAttempts", auto_attempts);
    NUM(o, "pauseReason", pause_reason);
    NUM(o, "jobError", job_result);
    BIG(o, "jobAt", job_rt[0].next_at);
    BIG(o, "stopAt", stop_at);
    NUM(o, "managementWindow", pause_reason == PAUSE_AUTO_WINDOW);
    BIG(o, "sliceAt", slice_at);
    BIG(o, "pausedMs", paused_ms + (paused_at ? NOW - paused_at : 0));
}
