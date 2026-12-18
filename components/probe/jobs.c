#include "esp_rom_crc.h"
#include "management.h"
#include "plans.h"
#include <sys/param.h>
#include <time.h>

#define MAX_JOBS 8
#define JOBS_MAGIC_V1 0x4A4F4231u
#define JOBS_MAGIC 0x4A4F4232u

typedef struct {
    bool used, enabled;
    char name[24];
    uint32_t plan_gen;
    uint32_t mask, duration_s, period_s, minute, end_minute, days;
    uint32_t trigger, threshold, hold_s, cooldown_s, rounds;
    uint8_t action, conflict, priority;
    int8_t target_id;
} job_cfg_v1_t;

typedef struct {
    bool used, enabled;
    char name[24];
    uint32_t plan_gen;
    uint32_t mask, duration_s, period_s, minute, end_minute, days;
    uint32_t trigger, threshold, hold_s, cooldown_s, rounds;
    uint8_t action, conflict, priority;
    int8_t target_id;
    uint8_t miss_policy, max_retries;
    uint16_t grace_min, retry_s;
} job_cfg_t;

typedef enum {
    QSTATE_NONE = 0,
    QSTATE_WAITING_EXEC,
    QSTATE_WAITING_RES,
    QSTATE_STARTED,
    QSTATE_REPLACED,
    QSTATE_CANCELLED,
    QSTATE_EXPIRED,
    QSTATE_FAILED,
    QSTATE_COMPLETED
} queue_state_t;

typedef struct {
    bool valid;
    int id;
    uint32_t plan_gen;
    uint32_t instance_id;
    uint8_t trigger;
    bool manual;
    int32_t cal_day;
    int64_t expire_at;
} pending_job_t;

typedef struct {
    int32_t last_day;
    uint32_t last_day_gen;
    int64_t next_at, threshold_at, last_run_at, act_sample_at;
    uint32_t runs, failures, skipped, queued, completed, retry_count;
    uint32_t act_session, act_windows, act_mask;
    uint32_t rx_base[RF_COUNT];
    uint64_t listen_base[RF_COUNT];
    esp_err_t last_error;
    uint8_t queue_state;
    bool cancelled;
} job_rt_t;

esp_err_t shared_wifi_resume(void);

static job_cfg_t jobs[MAX_JOBS];
static job_rt_t job_rt[MAX_JOBS];
// The blob owns extension generations. Global job.* adoption adds a boot-local
// offset without changing the durable calendar CRC or the persisted blob.
static uint32_t primary_epoch;
static uint32_t plan_id(int id) {
    return jobs[id].plan_gen + (id == 0 ? primary_epoch : 0);
}
static plan_state_t jobs_state;
static uint32_t jobs_crc;

static int64_t stop_at, slice_at, paused_at, paused_ms, auto_next_at;
static uint32_t session, paused_session, run_seq, active_run_id, auto_attempts, pending_seq;
static int active_job_id = -1;
static pending_job_t queued_job, replace_job;
static uint32_t active_from_queue;
static int64_t last_stopped_at;
static esp_err_t job_result;
static bool scheduled, user_stopped;
static pause_reason_t pause_reason;
static auto_start_state_t auto_state;
static int64_t usb_at, ble_at;
static unsigned rounds, round_mask, round_start[RF_COUNT];
static uint32_t deadline_overruns, last_overrun_ms, window_defers, last_defer_reason;

static void invalidate_pending(pending_job_t *pj, int match_id, queue_state_t why);

static void sync_primary_job(void) {
    if (!effective)
        return;
    job_cfg_t *j = &jobs[0];
    if (!j->used) {
        j->used = true;
        j->grace_min = 15;
        j->max_retries = 3;
        j->retry_s = 15;
    }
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

static esp_err_t load_error;
static int64_t retry_load;
static esp_err_t load_jobs(void) {
    if (jobs_state == PLAN_LOADED)
        return ESP_OK;
    if (NOW < retry_load)
        return load_error;
    retry_load = NOW + 5000;
    bool changed = false;
    load_error =
        reload_plan("jobs", JOBS_MAGIC, jobs, sizeof jobs, &jobs_state, &jobs_crc, &changed);
    if (load_error == ESP_ERR_INVALID_CRC) {
        // Attempt transparent migration from legacy v1 job blob.
        job_cfg_v1_t *v1 = EXT(sizeof(job_cfg_v1_t) * MAX_JOBS);
        if (v1 && read_plan("jobs", JOBS_MAGIC_V1, v1, sizeof(job_cfg_v1_t) * MAX_JOBS) == ESP_OK) {
            memset(jobs, 0, sizeof jobs);
            for (int i = 0; i < MAX_JOBS; i++) {
                memcpy(&jobs[i], &v1[i], sizeof(job_cfg_v1_t));
                jobs[i].grace_min = 15;
                jobs[i].max_retries = 3;
                jobs[i].retry_s = 30;
            }
            jobs_crc = esp_rom_crc32_le(0, (const uint8_t *)jobs, sizeof jobs);
            jobs_state = PLAN_LOADED;
            load_error = ESP_OK;
            changed = true;
        }
        free(v1);
    }
    if (load_error)
        return load_error;
    sync_primary_job();
    if (changed) {
        memset(job_rt, 0, sizeof job_rt);
        // Re-validate any pending queued/replacement job against newly adopted plans.
        if (queued_job.valid &&
            (queued_job.id < 0 || queued_job.id >= MAX_JOBS || !jobs[queued_job.id].used ||
             plan_id(queued_job.id) != queued_job.plan_gen ||
             (!queued_job.manual && !jobs[queued_job.id].enabled)))
            invalidate_pending(&queued_job, -1, QSTATE_CANCELLED);
        if (replace_job.valid &&
            (replace_job.id < 0 || replace_job.id >= MAX_JOBS || !jobs[replace_job.id].used ||
             plan_id(replace_job.id) != replace_job.plan_gen ||
             (!replace_job.manual && !jobs[replace_job.id].enabled)))
            invalidate_pending(&replace_job, -1, QSTATE_CANCELLED);
    }
    return ESP_OK;
}

esp_err_t jobs_ensure_loaded(void) {
    if (jobs_state == PLAN_LOADED)
        return ESP_OK;
    retry_load = 0;
    return load_jobs();
}

static esp_err_t publish_job(unsigned id, const job_cfg_t *next) {
    esp_err_t e = save_plan("jobs", JOBS_MAGIC, jobs, sizeof jobs, id, next, sizeof *next,
                            &jobs_state, &jobs_crc);
    if (jobs_state != PLAN_LOADED)
        load_error = e;
    if (!e)
        memset(&job_rt[id], 0, sizeof job_rt[id]);
    return e;
}

static bool day_already_reserved(int id, int32_t day) {
    nvs_handle_t h;
    if (nvs_open(PLAN_NS, NVS_READONLY, &h))
        return false;
    char k[16];
    snprintf(k, sizeof k, "day%d", id);
    uint64_t prev = 0;
    uint32_t identity = esp_rom_crc32_le(0, (uint8_t *)&jobs[id], sizeof jobs[id]);
    esp_err_t e = nvs_get_u64(h, k, &prev);
    bool reserved = false;
    if (e == ESP_ERR_NVS_NOT_FOUND) {
        int32_t old = 0;
        char legacy[16];
        snprintf(legacy, sizeof legacy, "jday%d", id);
        if (!nvs_get_i32(h, legacy, &old) && old >= day)
            reserved = true;
    } else if (!e && (prev >> 32) == identity && (uint32_t)prev >= (uint32_t)day) {
        reserved = true;
    }
    nvs_close(h);
    return reserved;
}

// Reserve a calendar occurrence durably before issuing its side effect.
static esp_err_t reserve_day(int id, int32_t day) {
    nvs_handle_t h;
    CHECK_RPC(nvs_open(PLAN_NS, NVS_READWRITE, &h));
    char k[16];
    snprintf(k, sizeof k, "day%d", id);
    uint64_t prev = 0;
    uint32_t identity = esp_rom_crc32_le(0, (uint8_t *)&jobs[id], sizeof jobs[id]);
    uint64_t stamp = ((uint64_t)identity << 32) | (uint32_t)day;
    esp_err_t e = nvs_get_u64(h, k, &prev);
    if (e == ESP_ERR_NVS_NOT_FOUND) {
        int32_t old = 0;
        char legacy[16];
        snprintf(legacy, sizeof legacy, "jday%d", id);
        e = nvs_get_i32(h, legacy, &old);
        if (e == ESP_ERR_NVS_NOT_FOUND)
            e = ESP_OK;
        if (!e && old >= day)
            e = ESP_ERR_INVALID_STATE;
    } else if (!e && (prev >> 32) == identity && (uint32_t)prev >= (uint32_t)day)
        e = ESP_ERR_INVALID_STATE;
    if (!e)
        e = nvs_set_u64(h, k, stamp);
    if (!e)
        e = nvs_commit(h);
    nvs_close(h);
    if (!e || e == ESP_ERR_INVALID_STATE) {
        job_rt[id].last_day = day;
        job_rt[id].last_day_gen = plan_id(id);
    }
    return e;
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
    primary_epoch++;
    invalidate_pending(&queued_job, 0, QSTATE_CANCELLED);
    invalidate_pending(&replace_job, 0, QSTATE_CANCELLED);
    job_rt[0].next_at = job_rt[0].threshold_at = 0;
    job_rt[0].act_session = job_rt[0].retry_count = 0;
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

static struct transition {
    enum { NONE, STARTING, PAUSING, RESUMING, STOPPING } op;
    int id;
    uint32_t plan_gen, from_queue;
    unsigned duration;
    pause_reason_t why;
    bool automatic, calendar;
    int32_t cal_day;
} change;
static int delivery_job = -1;
static uint32_t delivery_plan_gen;
static int32_t delivery_cal_day;
esp_err_t jobs_result(esp_err_t fallback) { return fallback ?: job_result; }
static esp_err_t start(unsigned mask, unsigned duration, unsigned count, int id, uint32_t *ticket);
static esp_err_t execute_job(int id, bool manual, int32_t cal_day, uint32_t *ticket,
                             bool *queued_out);
static bool calendar_window_open(int id, int32_t expected_day);

static void account(int id, esp_err_t e) {
    if (id < 0)
        return;
    job_rt_t *rt = job_rt + id;
    rt->last_error = e;
    if (e)
        rt->failures++;
    else {
        rt->runs++;
        rt->retry_count = 0;
        rt->last_run_at = NOW;
    }
}
static void record_calendar_reservation(int id, int32_t day) {
    esp_err_t re = reserve_day(id, day);
    if (re && re != ESP_ERR_INVALID_STATE) {
        job_rt[id].last_error = re;
        job_rt[id].failures++;
        // Keep in-memory guard so this boot does not double-fire on NVS write error.
        job_rt[id].last_day = day;
        job_rt[id].last_day_gen = plan_id(id);
    }
}
static void schedule_calendar_retry(int id, int32_t day) {
    if (id < 0 || id >= MAX_JOBS)
        return;
    const job_cfg_t *j = &jobs[id];
    job_rt_t *rt = &job_rt[id];
    // max_retries == 0 means no retries after the initial attempt.
    if (rt->cancelled || rt->retry_count >= j->max_retries) {
        record_calendar_reservation(id, day);
        rt->retry_count = 0;
        rt->next_at = NOW + 60000LL;
    } else {
        rt->retry_count++;
        uint32_t base = j->retry_s ? j->retry_s : 30;
        rt->next_at = NOW + (int64_t)base * 1000LL * (1 << MIN(rt->retry_count - 1, 2U));
    }
}
static void invalidate_pending(pending_job_t *pj, int match_id, queue_state_t why) {
    if (!pj->valid)
        return;
    if (match_id >= 0 && pj->id != match_id)
        return;
    pending_job_t old = *pj;
    pj->valid = false;
    if (old.id >= 0 && old.id < MAX_JOBS) {
        job_rt_t *rt = &job_rt[old.id];
        rt->queue_state = (uint8_t)why;
        if (why == QSTATE_REPLACED || why == QSTATE_EXPIRED)
            rt->skipped++;
        if ((why == QSTATE_REPLACED || why == QSTATE_FAILED) && old.trigger == 2 && old.cal_day &&
            jobs[old.id].used && plan_id(old.id) == old.plan_gen &&
            jobs[old.id].miss_policy == 1 && !rt->cancelled) {
            schedule_calendar_retry(old.id, old.cal_day);
        }
    }
}
static bool validate_pending(pending_job_t *pj) {
    if (!pj->valid)
        return false;
    if (pj->id < 0 || pj->id >= MAX_JOBS || !jobs[pj->id].used ||
        (!pj->manual && !jobs[pj->id].enabled) || plan_id(pj->id) != pj->plan_gen ||
        job_rt[pj->id].cancelled) {
        invalidate_pending(pj, -1, QSTATE_CANCELLED);
        return false;
    }
    if ((pj->expire_at && NOW >= pj->expire_at) ||
        (pj->trigger == 2 && pj->cal_day && !calendar_window_open(pj->id, pj->cal_day))) {
        invalidate_pending(pj, -1, QSTATE_EXPIRED);
        return false;
    }
    return true;
}
static bool try_launch_pending(pending_job_t *pj) {
    if (!validate_pending(pj))
        return false;
    if (io_busy() || pending_command() || !config_operational() || ota_mutating_blocked() ||
        restart_at || jobs_state != PLAN_LOADED) {
        job_rt[pj->id].queue_state = QSTATE_WAITING_RES;
        return false;
    }
    monitor_status_t m;
    monitor_status(&m);
    if (m.phase != MON_IDLE)
        return false;
    history_status_t h = {0};
    if (!history_status(&h) && h.stop_state != 0) {
        invalidate_pending(pj, -1, QSTATE_CANCELLED);
        return false;
    }
    pending_job_t item = *pj;
    pj->valid = false;
    const job_cfg_t *j = &jobs[item.id];
    esp_err_t e = start(j->mask, j->duration_s, j->rounds, item.id, NULL);
    if (e == ESP_ERR_NOT_FINISHED) {
        change.calendar = !item.manual;
        change.cal_day = item.cal_day;
        change.plan_gen = item.plan_gen;
        change.from_queue = item.instance_id;
        job_rt[item.id].queue_state = QSTATE_WAITING_EXEC;
    } else if (!e) {
        active_from_queue = item.instance_id;
        job_rt[item.id].queue_state = QSTATE_STARTED;
        if (item.trigger == 2 && item.cal_day && j->miss_policy == 1)
            record_calendar_reservation(item.id, item.cal_day);
    } else {
        job_rt[item.id].queue_state = QSTATE_FAILED;
        account(item.id, e);
        if (item.trigger == 2 && item.cal_day && j->miss_policy == 1)
            schedule_calendar_retry(item.id, item.cal_day);
    }
    job_result = e;
    return true;
}
void job_delivery_done(esp_err_t e) {
    int id = delivery_job;
    uint32_t gen = delivery_plan_gen;
    int32_t day = delivery_cal_day;
    delivery_job = -1;
    delivery_plan_gen = 0;
    delivery_cal_day = 0;
    account(id, e);
    if (!e && id >= 0) {
        job_rt[id].completed++;
        job_rt[id].queue_state = QSTATE_COMPLETED;
        if (day && jobs[id].used && plan_id(id) == gen && jobs[id].trigger == 2 &&
            jobs[id].miss_policy == 1)
            record_calendar_reservation(id, day);
    } else if (e && id >= 0) {
        job_rt[id].queue_state = QSTATE_FAILED;
        if (day && jobs[id].used && plan_id(id) == gen && jobs[id].trigger == 2 &&
            jobs[id].miss_policy == 1)
            schedule_calendar_retry(id, day);
    }
}
static void stopped(int64_t at) {
    active_from_queue = 0;
    if (active_run_id)
        last_stopped_at = at;
    if (active_job_id >= 0) {
        job_rt[active_job_id].completed++;
        job_rt[active_job_id].queue_state = QSTATE_COMPLETED;
    }
    pause_reason = PAUSE_NONE;
    paused_session = active_run_id = rounds = 0;
    scheduled = false;
    stop_at = 0;
    active_job_id = -1;
    if (paused_at) {
        paused_ms += at - paused_at;
        paused_at = 0;
    }
}
void jobs_complete(esp_err_t e, int64_t at) {
    struct transition t = change;
    change = (struct transition){0};
    job_result = e;
    if (t.op == PAUSING || t.op == RESUMING)
        for (int i = 0; i < MAX_JOBS; i++)
            job_rt[i].act_session = 0;
    if (t.op == STARTING) {
        account(t.id, e);
        if (t.automatic) {
            uint8_t max_r = jobs[0].max_retries;
            uint32_t base = jobs[0].retry_s ? jobs[0].retry_s : 5;
            if (!e)
                auto_state = AUTO_STARTED;
            else if (++auto_attempts > max_r)
                auto_state = AUTO_PERMANENT_FAIL;
            else {
                auto_state = AUTO_RETRY_WAIT;
                auto_next_at = NOW + (int64_t)base * 1000LL * (1 << MIN(auto_attempts - 1, 4U));
            }
        }
        if (t.id >= 0 && t.id < MAX_JOBS) {
            job_rt[t.id].queue_state = e ? QSTATE_FAILED : QSTATE_STARTED;
            if (t.cal_day && jobs[t.id].used && plan_id(t.id) == t.plan_gen &&
                jobs[t.id].trigger == 2 && jobs[t.id].miss_policy == 1) {
                if (!e)
                    record_calendar_reservation(t.id, t.cal_day);
                else
                    schedule_calendar_retry(t.id, t.cal_day);
            }
        }
        if (e && radio_current() == RF_MONITOR)
            radio_grant(RF_MANAGEMENT);
    }
    if (e) {
        if (replace_job.valid) {
            account(replace_job.id, e);
            invalidate_pending(&replace_job, -1, QSTATE_FAILED);
        }
        return;
    }
    monitor_status_t m;
    monitor_status(&m);
    if (t.op == STOPPING) {
        stopped(at);
        if (user_stopped) {
            invalidate_pending(&replace_job, -1, QSTATE_CANCELLED);
            invalidate_pending(&queued_job, -1, QSTATE_CANCELLED);
            user_stopped = false;
            return;
        }
        // Never bypass an active I/O lease to launch a queued or replacement job.
        if (replace_job.valid)
            try_launch_pending(&replace_job);
        else if (queued_job.valid)
            try_launch_pending(&queued_job);
    } else if (m.phase == MON_IDLE) {
        // An independent storage STOP may already have superseded this command.
        history_status_t h = {0};
        if (!history_status(&h) && h.stop_state != 0) {
            invalidate_pending(&replace_job, -1, QSTATE_CANCELLED);
            invalidate_pending(&queued_job, -1, QSTATE_CANCELLED);
        }
        stopped(at);
    } else if (t.op == STARTING) {
        session = m.session;
        stop_at = t.duration ? at + t.duration * 1000LL : 0;
        slice_at = at + startup->net.offline_s * 1000LL;
        pause_reason = PAUSE_NONE;
        active_job_id = t.id;
        active_run_id = ++run_seq;
        active_from_queue = t.from_queue;
        scheduled = t.calendar;
        user_stopped = false;
    } else if (m.session == session && t.op == PAUSING) {
        paused_session = m.session;
        paused_at = at;
        pause_reason = t.why;
        if (t.why == PAUSE_AUTO_WINDOW)
            slice_at = at + startup->net.window_s * 1000LL;
        if (t.why == PAUSE_NET_RECOVERY)
            radio_grant(RF_MANAGEMENT);
    } else if (m.session == session && t.op == RESUMING) {
        paused_ms += at - paused_at;
        paused_at = 0;
        pause_reason = PAUSE_NONE;
        slice_at = at + startup->net.offline_s * 1000LL;
    }
}
static esp_err_t track(struct transition t, esp_err_t e, uint32_t *ticket) {
    change = t;
    e = finish_command(e, false, ticket);
    if (e != ESP_ERR_NOT_FINISHED && e) {
        if (t.op == STARTING && radio_current() == RF_MONITOR)
            radio_grant(RF_MANAGEMENT);
        change = (struct transition){0};
    } else if (!e)
        jobs_complete(e, NOW);
    return e;
}
static esp_err_t start(unsigned mask, unsigned duration, unsigned count, int id, uint32_t *ticket) {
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
    return track((struct transition){.op = STARTING, .id = id, .duration = duration},
                 monitor_start(radio_current() == RF_HOME ? MON_WIFI : mask), ticket);
}
static esp_err_t pause_job(pause_reason_t why, uint32_t *ticket) {
    return track((struct transition){.op = PAUSING, .why = why}, monitor_pause(), ticket);
}
static esp_err_t resume_job(uint32_t *ticket) {
    monitor_status_t m;
    monitor_status(&m);
    if (m.phase != MON_PAUSED || m.session != paused_session)
        return ESP_ERR_INVALID_STATE;
    CHECK_RPC(network_grant(m.mask));
    if (radio_current() != RF_HOME && (m.mask & MON_WIFI))
        CHECK_RPC(shared_wifi_resume());
    return track((struct transition){.op = RESUMING}, monitor_resume(), ticket);
}
static esp_err_t stop_job(uint32_t *ticket) {
    esp_err_t e = track((struct transition){.op = STOPPING}, monitor_stop(), ticket);
    if (e && e != ESP_ERR_NOT_FINISHED)
        invalidate_pending(&replace_job, -1, QSTATE_FAILED);
    return e;
}

static int64_t pending_expiry(const job_cfg_t *j, bool manual) {
    if (manual)
        return NOW + 60000LL;
    if (j->trigger == 2)
        return NOW + (int64_t)(j->grace_min ? j->grace_min : 15) * 60000LL;
    if (j->trigger == 1)
        return NOW + (int64_t)MAX(j->period_s, 60u) * 1000LL;
    if (j->trigger >= 3)
        return NOW + (int64_t)MAX(j->cooldown_s ? j->cooldown_s : 60u, 60u) * 1000LL;
    return NOW + 60000LL;
}

// Keep the full diagnostic snapshot off the nested scheduling -> start call path.
#ifdef ESP_PLATFORM
__attribute__((noinline))
#endif
static bool monitor_idle_for_job(void) {
    monitor_status_t snapshot;
    return monitor_status(&snapshot)==ESP_OK && snapshot.phase==MON_IDLE;
}
static esp_err_t execute_job(int id, bool manual, int32_t cal_day, uint32_t *out_ticket,
                             bool *queued_out) {
    if (queued_out)
        *queued_out = false;
    if (id < 0 || id >= MAX_JOBS || !jobs[id].used)
        return ESP_ERR_INVALID_ARG;
    const job_cfg_t *j = &jobs[id];
    job_rt_t *rt = &job_rt[id];
    if (j->action == 1) {
        if (!io_post_report(j->target_id)) {
            rt->queue_state = QSTATE_FAILED;
            account(id, ESP_ERR_INVALID_STATE);
            return ESP_ERR_INVALID_STATE;
        }
        delivery_job = id;
        delivery_plan_gen = plan_id(id);
        delivery_cal_day = cal_day;
        rt->queued++;
        rt->queue_state = QSTATE_WAITING_EXEC;
        return ESP_ERR_NOT_FINISHED;
    }
    if (!monitor_idle_for_job()) {
        if (j->conflict == 2 && !manual) {
            validate_pending(&queued_job);
            if (!queued_job.valid || j->priority > jobs[queued_job.id].priority) {
                if (queued_job.valid)
                    invalidate_pending(&queued_job, -1, QSTATE_REPLACED);
                queued_job = (pending_job_t){.valid = true,
                                             .id = id,
                                             .plan_gen = plan_id(id),
                                             .instance_id = ++pending_seq,
                                             .trigger = j->trigger,
                                             .manual = false,
                                             .cal_day = cal_day,
                                             .expire_at = pending_expiry(j, false)};
                rt->queued++;
                rt->queue_state = io_busy() ? QSTATE_WAITING_RES : QSTATE_WAITING_EXEC;
                if (queued_out)
                    *queued_out = true;
                return ESP_OK;
            }
            rt->skipped++;
            return ESP_ERR_INVALID_STATE;
        }
        if (j->conflict != 1 ||
            (!manual && active_job_id >= 0 && j->priority < jobs[active_job_id].priority)) {
            rt->skipped++;
            return ESP_ERR_INVALID_STATE;
        }
        if (replace_job.valid)
            invalidate_pending(&replace_job, -1, QSTATE_REPLACED);
        replace_job = (pending_job_t){.valid = true,
                                      .id = id,
                                      .plan_gen = plan_id(id),
                                      .instance_id = ++pending_seq,
                                      .trigger = manual ? 0 : j->trigger,
                                      .manual = manual,
                                      .cal_day = cal_day,
                                      .expire_at = pending_expiry(j, manual)};
        rt->queue_state = QSTATE_WAITING_EXEC;
        // Replacement now owns the calendar outcome, including a synchronous
        // stop failure or a nested start from jobs_complete().
        if (queued_out)
            *queued_out = true;
        return stop_job(out_ticket);
    }
    if (io_busy()) {
        if (j->conflict == 2 && !manual) {
            validate_pending(&queued_job);
            if (!queued_job.valid || j->priority > jobs[queued_job.id].priority) {
                if (queued_job.valid)
                    invalidate_pending(&queued_job, -1, QSTATE_REPLACED);
                queued_job = (pending_job_t){.valid = true,
                                             .id = id,
                                             .plan_gen = plan_id(id),
                                             .instance_id = ++pending_seq,
                                             .trigger = j->trigger,
                                             .manual = false,
                                             .cal_day = cal_day,
                                             .expire_at = pending_expiry(j, false)};
                rt->queued++;
                rt->queue_state = QSTATE_WAITING_RES;
                if (queued_out)
                    *queued_out = true;
                return ESP_OK;
            }
        }
        rt->skipped++;
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t e = start(j->mask, j->duration_s, j->rounds, id, out_ticket);
    if (e == ESP_ERR_NOT_FINISHED) {
        change.calendar = !manual;
        change.cal_day = cal_day;
        change.plan_gen = plan_id(id);
        rt->queued++;
        rt->queue_state = QSTATE_WAITING_EXEC;
    } else if (!e) {
        rt->queue_state = QSTATE_STARTED;
    } else {
        rt->queue_state = QSTATE_FAILED;
        account(id, e);
    }
    return e;
}

esp_err_t jobs_command(const char *cmd, cJSON *p, cJSON *out) {
    if (!strncmp(cmd, "jobs.", 5))
        CHECK_RPC(load_jobs());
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
        user_stopped = true;
        invalidate_pending(&replace_job, -1, QSTATE_CANCELLED);
        invalidate_pending(&queued_job, -1, QSTATE_CANCELLED);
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
            NUM(r, "queued", rt->queued);
            NUM(r, "skipped", rt->skipped);
            NUM(r, "completed", rt->completed);
            NUM(r, "planGen", plan_id(i));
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
            NUM(r, "missPolicy", j->miss_policy);
            NUM(r, "graceMin", j->grace_min);
            NUM(r, "maxRetries", j->max_retries);
            NUM(r, "retryS", j->retry_s);
            NUM(r, "retryCount", rt->retry_count);
            NUM(r, "queueState", rt->queue_state);
            NUM(r, "cancelled", rt->cancelled);
            NUM(r, "primaryManaged", i == 0 ? 1 : 0);
            NUM(r, "runs", rt->runs);
            NUM(r, "failures", rt->failures);
            NUM(r, "lastError", rt->last_error);
            BIG(r, "lastRunAt", rt->last_run_at);
            BIG(r, "nextAt", rt->next_at);
        }
        return ESP_OK;
    }
    if (IS("jobs.cancel")) {
        uint32_t id = 0;
        if (!ITEM(p, "id") || !opt_u32(p, "id", 0, 0, MAX_JOBS - 1, &id))
            return ESP_ERR_INVALID_ARG;
        job_rt[id].cancelled = true;
        job_rt[id].act_session = 0;
        job_rt[id].threshold_at = 0;
        job_rt[id].retry_count = 0;
        invalidate_pending(&queued_job, (int)id, QSTATE_CANCELLED);
        invalidate_pending(&replace_job, (int)id, QSTATE_CANCELLED);
        if (id == 0 && (auto_state == AUTO_WAITING || auto_state == AUTO_RETRY_WAIT))
            auto_state = AUTO_USER_CANCELLED;
        NUM(out, "cancelled", 1);
        NUM(out, "persistent", 0);
        return ESP_OK;
    }
    if (IS("jobs.run")) {
        if (ota_mutating_blocked() || !config_operational())
            return ESP_ERR_INVALID_STATE;
        uint32_t id = 0;
        if (!ITEM(p, "id") || !opt_u32(p, "id", 0, 0, MAX_JOBS - 1, &id))
            return ESP_ERR_INVALID_ARG;
        job_rt[id].cancelled = false;
        esp_err_t e = execute_job((int)id, true, 0, &ticket, NULL);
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
        if ((int)id == active_job_id)
            return ESP_ERR_INVALID_STATE;
        esp_err_t e = publish_job(id, &(job_cfg_t){.plan_gen = jobs[id].plan_gen + 1});
        if (!e) {
            invalidate_pending(&queued_job, (int)id, QSTATE_CANCELLED);
            invalidate_pending(&replace_job, (int)id, QSTATE_CANCELLED);
        }
        return e;
    }
    if (IS("jobs.set")) {
        uint32_t id = 0;
        if (!ITEM(p, "id") || !opt_u32(p, "id", 0, 0, MAX_JOBS - 1, &id))
            return ESP_ERR_INVALID_ARG;
        if (id == 0) {
            // Slot 0 base schedule fields are owned by global config job.*; reject writes to them
            // here so accepted edits are never silently overwritten by sync_primary_job().
            static const char *const global_keys[] = {
                "enabled", "mask", "durationS", "periodS", "minute", "days",
                "trigger", "threshold", "holdS", "rounds", "action", "targetId"};
            for (size_t k = 0; k < sizeof(global_keys) / sizeof(global_keys[0]); k++)
                if (ITEM(p, global_keys[k]))
                    return ESP_ERR_NOT_SUPPORTED;
        }
        job_cfg_t next = jobs[id];
        if (!next.used) {
            next = (job_cfg_t){.used = true,
                               .enabled = true,
                               .mask = 7,
                               .threshold = 1,
                               .hold_s = 5,
                               .cooldown_s = 60,
                               .target_id = -1,
                               .miss_policy = 0,
                               .max_retries = 3,
                               .grace_min = 15,
                               .retry_s = 30};
            snprintf(next.name, sizeof next.name, "job-%u", (unsigned)id);
        }
        bool en = next.enabled;
        const char *name = next.name;
        uint32_t mask = next.mask, dur = next.duration_s, per = next.period_s, min = next.minute,
                 end_min = next.end_minute, days = next.days, trig = next.trigger,
                 thresh = next.threshold, hold = next.hold_s, cool = next.cooldown_s,
                 rnd = next.rounds, act = next.action, conf = next.conflict, prio = next.priority,
                 miss = next.miss_policy, grace = next.grace_min ? next.grace_min : 15,
                 max_r = next.max_retries, ret_s = next.retry_s ? next.retry_s : 30;
        int32_t tid = next.target_id;
        if (!opt_bool(p, "enabled", en, &en) || !opt_str(p, "name", name, &name) ||
            !opt_u32(p, "mask", mask, 1, 7, &mask) ||
            !opt_u32(p, "durationS", dur, 0, 604800, &dur) ||
            !opt_u32(p, "periodS", per, 0, 604800, &per) ||
            !opt_u32(p, "minute", min, 0, 1439, &min) ||
            !opt_u32(p, "endMinute", end_min, 0, 1440, &end_min) ||
            !opt_u32(p, "days", days, 0, 127, &days) || !opt_u32(p, "trigger", trig, 0, 5, &trig) ||
            !opt_u32(p, "threshold", thresh, 1, 10000000, &thresh) ||
            !opt_u32(p, "holdS", hold, 1, 86400, &hold) ||
            !opt_u32(p, "cooldownS", cool, 0, 86400, &cool) ||
            !opt_u32(p, "rounds", rnd, 0, 100000, &rnd) || !opt_u32(p, "action", act, 0, 1, &act) ||
            !opt_u32(p, "conflict", conf, 0, 2, &conf) ||
            !opt_u32(p, "priority", prio, 0, 3, &prio) ||
            !opt_u32(p, "missPolicy", miss, 0, 2, &miss) ||
            !opt_u32(p, "graceMin", grace, 1, 1440, &grace) ||
            !opt_u32(p, "maxRetries", max_r, 0, 12, &max_r) ||
            !opt_u32(p, "retryS", ret_s, 5, 3600, &ret_s))
            return ESP_ERR_INVALID_ARG;
        if (ITEM(p, "targetId")) {
            cJSON *tv = ITEM(p, "targetId");
            if (!cJSON_IsNumber(tv) || tv->valuedouble < -1 || tv->valuedouble > 3 ||
                tv->valuedouble != (int32_t)tv->valuedouble)
                return ESP_ERR_INVALID_ARG;
            tid = (int32_t)tv->valuedouble;
        }
        if (strlen(name) >= sizeof next.name || (id > 0 && ((trig == 1 && !per) || (trig == 2 && !days))))
            return ESP_ERR_INVALID_ARG;
        next.used = true;
        next.enabled = en;
        if (name != next.name)
            strcpy(next.name, name);
        next.plan_gen = jobs[id].plan_gen + 1;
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
        next.miss_policy = (uint8_t)miss;
        next.grace_min = (uint16_t)grace;
        next.max_retries = (uint8_t)max_r;
        next.retry_s = (uint16_t)ret_s;
        if ((int)id == active_job_id)
            return ESP_ERR_INVALID_STATE;
        esp_err_t e = publish_job(id, &next);
        if (!e) {
            invalidate_pending(&queued_job, (int)id, QSTATE_CANCELLED);
            invalidate_pending(&replace_job, (int)id, QSTATE_CANCELLED);
        }
        return e;
    }
    return ESP_ERR_NOT_SUPPORTED;
}

static bool calendar_window_open(int id, int32_t expected_day) {
    time_t now = time(NULL);
    if (!clock_trusted() || now < 1704067200)
        return false;
    const job_cfg_t *j = &jobs[id];
    struct tm tm;
    localtime_r(&now, &tm);
    int32_t day = tm.tm_year * 400 + tm.tm_yday;
    if (expected_day && day != expected_day)
        return false;
    if (!(j->days & (1u << tm.tm_wday)))
        return false;
    unsigned cur_min = (unsigned)(tm.tm_hour * 60 + tm.tm_min);
    unsigned win_end = j->end_minute > j->minute ? j->end_minute
                       : j->miss_policy == 1     ? MIN(1440u, j->minute + (j->grace_min ? j->grace_min : 15))
                                                 : j->minute + 1;
    return cur_min >= j->minute && cur_min < win_end;
}

static bool calendar_due(int id, int32_t *out_day) {
    time_t now = time(NULL);
    if (!clock_trusted() || now < 1704067200)
        return false;
    const job_rt_t *rt = &job_rt[id];
    if (rt->cancelled)
        return false;
    struct tm tm;
    localtime_r(&now, &tm);
    int32_t day = tm.tm_year * 400 + tm.tm_yday;
    if (rt->last_day_gen == plan_id(id) && day <= rt->last_day)
        return false;
    if (!calendar_window_open(id, day))
        return false;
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
        snprintf(
            data, cap,
            "{\"v\":1,\"event\":\"stats\",\"us\":\"%lld\",\"phase\":%u,\"mask\":%u,\"ch\":%u,"
            "\"listen\":[\"%llu\",\"%llu\",\"%llu\",\"%llu\"],\"csi\":%lu,\"drops\":%lu}",
            esp_timer_get_time(), m->phase, m->mask, m->channel,
            (unsigned long long)m->radio[1].actual_us, (unsigned long long)m->radio[2].actual_us,
            (unsigned long long)m->radio[3].actual_us, (unsigned long long)m->radio[4].actual_us,
            (unsigned long)m->csi_valid, (unsigned long)m->subscriber_drops);
    } else {
        snprintf(data, cap,
                 "{\"v\":1,\"event\":\"status\",\"us\":\"%lld\",\"phase\":%u,\"session\":%lu,"
                 "\"drops\":%lu}",
                 esp_timer_get_time(), m->phase, (unsigned long)m->session,
                 (unsigned long)m->subscriber_drops);
    }
}

// Time-bounded control operations that must run even while an I/O lease is active.
void jobs_urgent_tick(void) {
    if (!config_operational() || ota_mutating_blocked() || restart_at)
        return;
    validate_pending(&replace_job);
    validate_pending(&queued_job);
    monitor_status_t m;
    monitor_status(&m);
    if (m.phase == MON_IDLE) {
        history_status_t h = {0};
        if (!history_status(&h) && h.stop_state != 0) {
            invalidate_pending(&replace_job, -1, QSTATE_CANCELLED);
            invalidate_pending(&queued_job, -1, QSTATE_CANCELLED);
        }
        if (paused_at) {
            paused_ms += NOW - paused_at;
            paused_at = 0;
        }
        rounds = 0;
        scheduled = false;
        pause_reason = PAUSE_NONE;
        paused_session = 0;
        stop_at = 0;
        stopped(NOW);
    }
    if (!io_survey() && ((stop_at && NOW >= stop_at) || reached(&m)) && session == m.session) {
        if (stop_at && NOW > stop_at + 500) {
            deadline_overruns++;
            last_overrun_ms = (uint32_t)(NOW - stop_at);
        }
        job_result = stop_job(NULL);
        return;
    }
    // RF_HOME STA disconnect recovery: pause monitoring promptly even during I/O lease.
    if (!io_survey() && (m.phase == MON_ACTIVE || m.phase == MON_READY) &&
        network_needs_recovery()) {
        job_result = pause_job(PAUSE_NET_RECOVERY, NULL);
        return;
    }
    if (!io_busy() && pause_reason == PAUSE_NET_RECOVERY && m.phase == MON_PAUSED &&
        m.session == paused_session && network_ready_for_home()) {
        job_result = resume_job(NULL);
        return;
    }
    if (startup->net.policy == 2 && NOW >= slice_at) {
        if (pause_reason == PAUSE_AUTO_WINDOW && m.phase == MON_PAUSED &&
            m.session == paused_session) {
            if (io_busy()) {
                // Cooperatively cancel slow background I/O instead of stranding the window.
                if (!io_cancel_pending()) {
                    window_defers++;
                    last_defer_reason = 1;
                    io_request_cancel();
                }
            } else {
                job_result = resume_job(NULL);
                if (job_result)
                    slice_at = NOW + 5000;
            }
        } else if (!io_survey() && (m.phase == MON_ACTIVE || m.phase == MON_READY))
            job_result = pause_job(PAUSE_AUTO_WINDOW, NULL);
    }
    bool usb = effective->reporting.usb_s && NOW >= usb_at;
    bool ble = effective->reporting.ble_s && !io_survey() && NOW >= ble_at;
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
}

// One outstanding occurrence per automatic plan. validate_pending checks
// expiry/day; the pending instance, not another scheduler pass, owns retries.
static bool outstanding(int id) {
    uint32_t gen = plan_id(id);
    return (queued_job.valid && queued_job.id == id && queued_job.plan_gen == gen) ||
           (replace_job.valid && replace_job.id == id && replace_job.plan_gen == gen) ||
           (change.op == STARTING && change.id == id && change.plan_gen == gen) ||
           (delivery_job == id && delivery_plan_gen == gen);
}

// PR2 exposes cumulative counters, not timestamped one-second buckets.
// Close once on the first poll after 1s. Never extrapolate across missed windows.
static bool activity_due(const job_cfg_t *j, job_rt_t *rt, const monitor_status_t *m) {
    int64_t now = NOW, elapsed = now - rt->act_sample_at;
    // READY/STARTING/STOPPING also occur between normal PR2 dwell periods.
    // Only counter deltas confer sampling credit across those transitions.
    if (!m->session || m->phase == MON_IDLE || m->phase == MON_PAUSED || m->phase == MON_FAULT) {
        rt->act_session = rt->act_windows = 0;
        return false;
    }
    bool reset = rt->act_session != m->session || rt->act_mask != j->mask ||
                 elapsed < 0 || elapsed >= 2000;
    uint64_t received = 0;
    bool sampled = false;
    for (int r = RF_WIFI; r < RF_COUNT; r++) {
        unsigned mask = r == RF_WIFI ? MON_WIFI : r == RF_BLE ? MON_BLE : MON_154;
        if (!(j->mask & mask))
            continue;
        uint32_t rx = m->counts[r].received;
        uint64_t listen = m->radio[r].actual_us;
        if (rx < rt->rx_base[r] || listen < rt->listen_base[r])
            reset = true;
        else if (listen > rt->listen_base[r]) {
            sampled = true;
            received += rx - rt->rx_base[r];
        }
    }
    if (reset || elapsed >= 1000) {
        rt->act_session = m->session;
        rt->act_mask = j->mask;
        rt->act_sample_at = now;
        for (int r = RF_WIFI; r < RF_COUNT; r++) {
            rt->rx_base[r] = m->counts[r].received;
            rt->listen_base[r] = m->radio[r].actual_us;
        }
        if (reset || !sampled || received < j->threshold)
            rt->act_windows = 0;
        else if (rt->act_windows < j->hold_s)
            rt->act_windows++;
    }
    // An unselected winner remains eligible until the next window boundary.
    return rt->act_windows && rt->act_windows >= j->hold_s;
}

void jobs_tick(void) {
    if (!config_operational() || ota_mutating_blocked() || restart_at)
        return;
    bool plans_ready = load_jobs() == ESP_OK;
    sync_primary_job();
    if (plans_ready && !pending_command() && !io_busy()) {
        if (try_launch_pending(&replace_job))
            return;
        if (try_launch_pending(&queued_job))
            return;
    }
    monitor_status_t m;
    monitor_status(&m);
    if ((auto_state == AUTO_WAITING || auto_state == AUTO_RETRY_WAIT) && NOW >= auto_next_at) {
        if (m.phase != MON_IDLE) {
            auto_state = AUTO_STARTED;
        } else if ((startup->net.policy == 0 || startup->net.policy == 3) &&
                   startup->transport.wifi && !network_ready_for_home()) {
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
                uint8_t max_r = jobs[0].max_retries;
                uint32_t base = jobs[0].retry_s ? jobs[0].retry_s : 5;
                if (e == ESP_ERR_NOT_FINISHED)
                    change.automatic = true;
                else if (!e) {
                    auto_state = AUTO_STARTED;
                } else if (e == ESP_ERR_NOT_SUPPORTED || e == ESP_ERR_INVALID_ARG) {
                    auto_state = AUTO_PERMANENT_FAIL;
                } else if (++auto_attempts > max_r) {
                    auto_state = AUTO_PERMANENT_FAIL;
                } else {
                    auto_state = AUTO_RETRY_WAIT;
                    auto_next_at = NOW + (int64_t)base * 1000LL * (1 << MIN(auto_attempts - 1, 4U));
                }
            }
        }
        return;
    }
    if (!plans_ready || pending_command() || startup->system.mode != SCHEDULED)
        return;
    // Select the highest-priority due job (ties broken by lowest ID).
    int best = -1;
    int32_t best_day = 0;
    for (int i = 0; i < MAX_JOBS; i++) {
        const job_cfg_t *j = &jobs[i];
        job_rt_t *rt = &job_rt[i];
        if (!j->used || !j->enabled || !j->trigger || rt->cancelled || NOW < rt->next_at ||
            outstanding(i))
            continue;
        bool due = false;
        int32_t cal_day = 0;
        if (j->trigger == 1) {
            due = true;
        } else if (j->trigger == 2) {
            due = calendar_due(i, &cal_day);
        } else if (j->trigger == 3 || j->trigger == 4) {
            history_status_t h;
            if (history_status(&h) || h.index_state != H_INDEX_COMPLETE ||
                !(j->trigger == 3 ? h.writable < j->threshold : h.write_errors >= j->threshold)) {
                rt->threshold_at = 0;
                continue;
            }
            if (!rt->threshold_at)
                rt->threshold_at = NOW;
            due = NOW - rt->threshold_at >= (int64_t)j->hold_s * 1000LL;
        } else if (j->trigger == 5) {
            due = activity_due(j, rt, &m);
        }
        if (!due)
            continue;
        if (best < 0 || j->priority > jobs[best].priority) {
            best = i;
            best_day = cal_day;
        }
    }
    if (best < 0)
        return;
    const job_cfg_t *j = &jobs[best];
    job_rt_t *rt = &job_rt[best];
    rt->threshold_at = 0;
    esp_err_t e = ESP_OK;
    if (j->trigger == 2) {
        if (j->miss_policy == 1) {
            if (day_already_reserved(best, best_day)) {
                rt->last_day = best_day;
                rt->last_day_gen = plan_id(best);
                return;
            }
        } else if (j->miss_policy == 2 && m.phase != MON_IDLE && j->conflict == 0) {
            rt->skipped++;
            record_calendar_reservation(best, best_day);
            rt->next_at = NOW + 60000LL;
            return;
        } else {
            e = reserve_day(best, best_day);
            if (e) {
                rt->last_error = e;
                if (e != ESP_ERR_INVALID_STATE)
                    rt->failures++;
            }
        }
    }
    bool queued = false;
    if (!e) {
        e = execute_job(best, false, best_day, NULL, &queued);
        if (j->trigger == 5) {
            rt->act_session = rt->act_windows = 0;
        }
        if (j->trigger == 2 && j->miss_policy == 1) {
            if (queued || e == ESP_ERR_NOT_FINISHED) {
                // Do NOT reserve_day yet: calendar occurrence is only reserved once actually started/delivered.
                job_result = e;
                return;
            } else if (!e) {
                record_calendar_reservation(best, best_day);
            } else {
                schedule_calendar_retry(best, best_day);
                job_result = e;
                return;
            }
        }
    }
    job_result = e;
    uint32_t wait_s =
        j->trigger >= 3 ? (j->cooldown_s ?: (j->period_s ?: 60)) : (j->period_s ?: 60);
    rt->next_at = NOW + (int64_t)wait_s * 1000LL;
}

void jobs_info(cJSON *o) {
    NUM(o, "jobsError", load_error);
    NUM(o, "jobsState", jobs_state);
    NUM(o, "scheduled", scheduled);
    NUM(o, "activeJob", active_job_id);
    NUM(o, "queuedJob", queued_job.valid ? queued_job.id : -1);
    NUM(o, "queuedGen", queued_job.valid ? queued_job.plan_gen : 0);
    NUM(o, "queuedInstance", queued_job.valid ? queued_job.instance_id : 0);
    NUM(o, "queuedState", queued_job.valid ? job_rt[queued_job.id].queue_state : 0);
    NUM(o, "replaceJob", replace_job.valid ? replace_job.id : -1);
    NUM(o, "activeRun", active_run_id);
    NUM(o, "activeFromQueue", active_from_queue);
    BIG(o, "lastStoppedAt", last_stopped_at);
    NUM(o, "autoState", auto_state);
    NUM(o, "autoAttempts", auto_attempts);
    NUM(o, "pauseReason", pause_reason);
    NUM(o, "jobError", job_result);
    NUM(o, "deadlineOverruns", deadline_overruns);
    NUM(o, "lastOverrunMs", last_overrun_ms);
    NUM(o, "windowDefers", window_defers);
    NUM(o, "lastDeferReason", last_defer_reason);
    BIG(o, "jobAt", job_rt[0].next_at);
    BIG(o, "stopAt", stop_at);
    NUM(o, "managementWindow", pause_reason == PAUSE_AUTO_WINDOW);
    BIG(o, "sliceAt", slice_at);
    BIG(o, "pausedMs", paused_ms + (paused_at ? NOW - paused_at : 0));
}
