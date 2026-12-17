#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "monitor.h"
#include "history.h"
#include "cJSON.h"
typedef enum { RF_MANAGEMENT, RF_MONITOR, RF_HOME, RF_SURVEY } radio_owner_t;

#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif
#ifndef MAX
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#endif

static int64_t mock_now = 100000;
#define NOW (mock_now)
#define EXT(n) calloc(1, (n))
#define ESP_ERR_INVALID_RESPONSE 200
#define ESP_ERR_NVS_NOT_FOUND 201
#define ESP_ERR_NVS_TYPE_MISMATCH 202
#define NVS_READONLY 0
#define NVS_READWRITE 1
typedef int nvs_handle_t, nvs_type_t;

typedef enum {
    PAUSE_NONE,
    PAUSE_USER,
    PAUSE_AUTO_WINDOW,
    PAUSE_NET_RECOVERY,
    PAUSE_OTA
} pause_reason_t;
typedef enum {
    AUTO_NONE,
    AUTO_WAITING,
    AUTO_RETRY_WAIT,
    AUTO_STARTED,
    AUTO_PERMANENT_FAIL,
    AUTO_USER_CANCELLED
} auto_start_state_t;

static probe_config_t cfg_eff, cfg_start;
static probe_config_t *effective = &cfg_eff, *startup = &cfg_start;
static int64_t restart_at;
static unsigned revision = 1;
static bool online = false;
static bool mock_io_busy = false, mock_io_survey = false, mock_io_cancel = false;
static bool mock_config_ok = true, mock_ota_blocked = false, mock_clock_ok = true;
static uint32_t mock_pending_cmd = 0;
static monitor_status_t mock_mon;
static history_status_t mock_hist;
static int mock_start_calls, mock_stop_calls, mock_start_err, mock_nvs_day_err;
static int mock_last_start_mask;
static uint64_t mock_day_nvs[8];
static bool mock_day_present[8];

static void bump_revision(void) { revision++; }
static bool io_busy(void) { return mock_io_busy; }
static bool io_survey(void) { return mock_io_survey; }
static bool io_cancel_pending(void) { return mock_io_cancel; }
static void io_request_cancel(void) { mock_io_cancel = true; }
static bool io_post_report(int tid) { (void)tid; return !mock_io_busy; }
static bool config_operational(void) { return mock_config_ok; }
static bool ota_mutating_blocked(void) { return mock_ota_blocked; }
static uint32_t pending_command(void) { return mock_pending_cmd; }
static bool clock_trusted(void) { return mock_clock_ok; }
static bool network_needs_recovery(void) { return false; }
static bool network_ready_for_home(void) { return true; }
static esp_err_t network_grant(unsigned mask) { (void)mask; return ESP_OK; }
static radio_owner_t radio_current(void) { return RF_MANAGEMENT; }
static esp_err_t radio_grant(radio_owner_t o) { (void)o; return ESP_OK; }
static bool memory_available(unsigned extra) { (void)extra; return true; }
esp_err_t shared_wifi_resume(void) { return ESP_OK; }
static void report_local(const char *d, bool u, bool b) { (void)d; (void)u; (void)b; }
static esp_err_t report_execute(int tid, cJSON *out) { (void)tid; (void)out; return ESP_OK; }
esp_err_t monitor_cancel(uint32_t t) { (void)t; return ESP_OK; }
static int64_t esp_timer_get_time(void) { return mock_now * 1000LL; }
static size_t heap_caps_get_free_size(unsigned caps) { (void)caps; return 65536; }
#define MALLOC_CAP_INTERNAL 0
#define MALLOC_CAP_8BIT 0

esp_err_t monitor_status(monitor_status_t *m) { *m = mock_mon; return ESP_OK; }
esp_err_t history_status(history_status_t *h) { *h = mock_hist; return ESP_OK; }
esp_err_t monitor_start(unsigned mask) {
    mock_start_calls++;
    mock_last_start_mask = (int)mask;
    if (mock_start_err) return mock_start_err;
    mock_mon.phase = MON_ACTIVE;
    mock_mon.session++;
    mock_mon.mask = mask;
    return ESP_OK;
}
esp_err_t monitor_stop(void) {
    mock_stop_calls++;
    mock_mon.phase = MON_IDLE;
    return ESP_OK;
}
esp_err_t monitor_pause(void) { mock_mon.phase = MON_PAUSED; return ESP_OK; }
esp_err_t monitor_resume(void) { mock_mon.phase = MON_ACTIVE; return ESP_OK; }
static esp_err_t finish_command(esp_err_t e, bool apply, uint32_t *ticket) {
    (void)apply; (void)ticket; return e;
}

static unsigned esp_rom_crc32_le(unsigned v, const unsigned char *p, size_t n) {
    while (n--) v = v * 31 + *p++;
    return v;
}
static unsigned char plan_blob[4096];
static size_t plan_size;
static int nvs_open(const char *ns, int mode, int *h) { (void)ns; (void)mode; *h = 1; return 0; }
static int nvs_find_key(int h, const char *k, int *t) { (void)h; (void)k; (void)t; return ESP_ERR_NVS_NOT_FOUND; }
static int nvs_commit(int h) { (void)h; return mock_nvs_day_err; }
static void nvs_close(int h) { (void)h; }
static int nvs_get_blob(int h, const char *k, void *dst, size_t *len) {
    (void)h; (void)k;
    if (!plan_size) return ESP_ERR_NVS_NOT_FOUND;
    memcpy(dst, plan_blob, plan_size); *len = plan_size; return 0;
}
static int nvs_set_blob(int h, const char *k, const void *src, size_t len) {
    (void)h; (void)k;
    memcpy(plan_blob, src, len); plan_size = len; return 0;
}
static int nvs_get_u64(int h, const char *k, uint64_t *out) {
    (void)h;
    int id = atoi(k + 3);
    if (id < 0 || id >= 8 || !mock_day_present[id]) return ESP_ERR_NVS_NOT_FOUND;
    *out = mock_day_nvs[id];
    return 0;
}
static int nvs_set_u64(int h, const char *k, uint64_t v) {
    (void)h;
    if (mock_nvs_day_err) return mock_nvs_day_err;
    int id = atoi(k + 3);
    if (id >= 0 && id < 8) { mock_day_nvs[id] = v; mock_day_present[id] = true; }
    return 0;
}
static int nvs_get_i32(int h, const char *k, int32_t *out) {
    (void)h; (void)k; (void)out; return ESP_ERR_NVS_NOT_FOUND;
}

#ifdef _WIN32
static struct tm *localtime_r(const time_t *t, struct tm *out) {
    localtime_s(out, t);
    return out;
}
#endif

#include "jobs.inc"

static void reset_env(void) {
    memset(jobs, 0, sizeof jobs);
    memset(job_rt, 0, sizeof job_rt);
    memset(&mock_mon, 0, sizeof mock_mon);
    memset(&mock_hist, 0, sizeof mock_hist);
    memset(mock_day_nvs, 0, sizeof mock_day_nvs);
    memset(mock_day_present, 0, sizeof mock_day_present);
    memset(&queued_job, 0, sizeof queued_job);
    memset(&replace_job, 0, sizeof replace_job);
    memset(&change, 0, sizeof change);
    plan_size = primary_epoch = retry_load = 0;
    delivery_job = -1;
    memset(&cfg_eff, 0, sizeof cfg_eff);
    jobs_state = PLAN_LOADED;
    jobs_crc = esp_rom_crc32_le(0, (const uint8_t *)jobs, sizeof jobs);
    active_job_id = -1;
    session = paused_session = active_run_id = rounds = 0;
    stop_at = slice_at = paused_at = 0;
    scheduled = user_stopped = false;
    pause_reason = PAUSE_NONE;
    auto_state = AUTO_NONE;
    auto_attempts = 0;
    mock_io_busy = mock_io_survey = mock_io_cancel = false;
    mock_start_calls = mock_stop_calls = mock_start_err = mock_nvs_day_err = 0;
    mock_hist.index_state = H_INDEX_COMPLETE;
    cfg_eff.wifi_monitor.enabled = 1;
    cfg_start.system.mode = SCHEDULED;
    cfg_start.net.offline_s = 60;
    cfg_start.net.window_s = 15;
    mock_now = 100000;
}

// 1. Queued job MUST NOT bypass active I/O lease on timed stop, then launches after release.
static void test_queue_respects_io_lease(void) {
    reset_env();
    jobs[1] = (job_cfg_t){.used = true, .enabled = true, .plan_gen = 1, .mask = 1, .duration_s = 4,
                          .period_s = 60, .trigger = 1, .conflict = 0, .priority = 1, .max_retries = 0};
    jobs[2] = (job_cfg_t){.used = true, .enabled = true, .plan_gen = 1, .mask = 1, .duration_s = 10,
                          .period_s = 60, .trigger = 1, .conflict = 2, .priority = 2, .max_retries = 0};
    bool queued = false;
    assert(execute_job(1, false, 0, NULL, &queued) == ESP_OK && !queued);
    assert(active_job_id == 1 && mock_mon.phase == MON_ACTIVE);
    // Queue job 2 while job 1 is running.
    assert(execute_job(2, false, 0, NULL, &queued) == ESP_OK && queued);
    assert(queued_job.valid && queued_job.id == 2 && queued_job.plan_gen == 1);
    // Slow I/O lease becomes active; job 1 reaches deadline.
    mock_io_busy = true;
    mock_now += 5000;
    jobs_urgent_tick();
    // Job 1 MUST stop, but job 2 MUST NOT start while I/O lease is held!
    assert(mock_stop_calls == 1 && mock_mon.phase == MON_IDLE && active_job_id == -1);
    assert(mock_start_calls == 1);
    assert(queued_job.valid && queued_job.id == 2 && job_rt[2].queue_state == QSTATE_WAITING_RES);
    // Release I/O lease: jobs_tick() launches still-valid job 2.
    mock_io_busy = false;
    jobs_tick();
    assert(mock_start_calls == 2 && active_job_id == 2 && !queued_job.valid);
    assert(job_rt[2].queue_state == QSTATE_STARTED);
    puts("PASS queued job waits for I/O lease release after timed stop");
}

// 2. Slot deletion/reuse, modification, expiry, and higher-priority replacement.
static void test_queue_identity_and_lifecycle(void) {
    reset_env();
    jobs[1] = (job_cfg_t){.used = true, .enabled = true, .plan_gen = 1, .mask = 1, .duration_s = 30, .conflict = 0};
    jobs[2] = (job_cfg_t){.used = true, .enabled = true, .plan_gen = 5, .mask = 1, .duration_s = 10, .period_s = 60, .trigger = 1, .conflict = 2, .priority = 1};
    jobs[3] = (job_cfg_t){.used = true, .enabled = true, .plan_gen = 1, .mask = 1, .duration_s = 10, .period_s = 60, .trigger = 1, .conflict = 2, .priority = 3};
    bool q = false;
    assert(execute_job(1, false, 0, NULL, &q) == ESP_OK);
    // Queue job 2 (plan_gen=5), then replace with higher-priority job 3.
    assert(execute_job(2, false, 0, NULL, &q) == ESP_OK && q);
    assert(execute_job(3, false, 0, NULL, &q) == ESP_OK && q);
    assert(queued_job.valid && queued_job.id == 3);
    assert(job_rt[2].queue_state == QSTATE_REPLACED && job_rt[2].skipped == 1);
    // Modify job 3 (plan_gen bumps 1 -> 2): old queued request MUST be invalidated.
    jobs[3].plan_gen = 2;
    assert(!validate_pending(&queued_job));
    assert(!queued_job.valid && job_rt[3].queue_state == QSTATE_CANCELLED);
    // Re-queue job 2, then delete and reuse slot 2 with new plan_gen=6.
    assert(execute_job(2, false, 0, NULL, &q) == ESP_OK && q);
    jobs[2].plan_gen = 6;
    mock_mon.phase = MON_IDLE; active_job_id = -1;
    assert(!try_launch_pending(&queued_job));
    assert(mock_start_calls == 1); // Slot 2 new job NOT started!
    // Expiry test: queue job 2, advance past expire_at, must expire and NOT launch.
    mock_mon.phase = MON_ACTIVE; active_job_id = 1;
    assert(execute_job(2, false, 0, NULL, &q) == ESP_OK && q);
    mock_now = queued_job.expire_at + 1000;
    mock_mon.phase = MON_IDLE; active_job_id = -1;
    assert(!try_launch_pending(&queued_job));
    assert(job_rt[2].queue_state == QSTATE_EXPIRED && mock_start_calls == 1);
    puts("PASS queued job plan_gen, slot reuse, priority replacement and expiry");
}

// 3. Calendar retry job queuing does NOT reserve day; maxRetries=0 does 0 retries; NVS failure reported.
static void test_calendar_and_max_retries_zero(void) {
    reset_env();
    time_t now_t = time(NULL);
    struct tm tm;
    localtime_r(&now_t, &tm);
    int32_t today = tm.tm_year * 400 + tm.tm_yday;
    unsigned cur_min = (unsigned)(tm.tm_hour * 60 + tm.tm_min);
    // Job 1 active, Job 2 calendar miss_policy=1 conflict=2 max_retries=0.
    jobs[1] = (job_cfg_t){.used = true, .enabled = true, .plan_gen = 1, .mask = 1, .duration_s = 30};
    jobs[2] = (job_cfg_t){.used = true, .enabled = true, .plan_gen = 1, .mask = 1, .duration_s = 10,
                          .minute = cur_min, .days = 127, .trigger = 2, .conflict = 2, .priority = 2,
                          .miss_policy = 1, .grace_min = 15, .max_retries = 0, .retry_s = 10};
    bool q = false;
    assert(execute_job(1, false, 0, NULL, &q) == ESP_OK);
    // jobs_tick queues calendar job 2; MUST NOT reserve_day yet!
    jobs_tick();
    assert(queued_job.valid && queued_job.id == 2 && queued_job.cal_day == today);
    assert(!mock_day_present[2]);
    pending_job_t saved = queued_job;
    for (int n = 0; n < 200; n++) {
        mock_now += 25;
        jobs_tick();
        assert(queued_job.valid && queued_job.instance_id == saved.instance_id &&
               queued_job.plan_gen == saved.plan_gen && queued_job.expire_at == saved.expire_at);
        assert(!job_rt[2].skipped && !job_rt[2].failures && !job_rt[2].retry_count &&
               job_rt[2].queued == 1 && !mock_day_present[2]);
    }
    job_cfg_t calendar = jobs[2];
    // Now job 1 stops, but start() fails -> max_retries=0 means NO retry, reserves day immediately.
    mock_start_err = ESP_ERR_NO_MEM;
    mock_mon.phase = MON_IDLE; active_job_id = -1;
    jobs_tick();
    assert(job_rt[2].failures == 1 && job_rt[2].retry_count == 0);
    assert(mock_day_present[2]); // Exhausted 0 retries -> marked done for today.
    for (int fail = 0; fail <= 2; fail++) {
        reset_env();
        jobs[2] = calendar;
        jobs[2].max_retries = 1;
        mock_mon.phase = MON_ACTIVE;
        jobs_tick();
        uint32_t instance = queued_job.instance_id;
        for (int n = 0; n < 50; n++) { mock_now += 40; jobs_tick(); }
        assert(!job_rt[2].retry_count && !mock_day_present[2]);
        if (fail == 2) {
            jobs[3] = calendar;
            jobs[3].priority++;
            jobs_tick();
            assert(queued_job.id == 3 && job_rt[2].queue_state == QSTATE_REPLACED &&
                   job_rt[2].retry_count == 1 && job_rt[2].skipped == 1);
            continue;
        }
        mock_mon.phase = MON_IDLE;
        mock_start_err = fail ? ESP_ERR_NO_MEM : 0;
        jobs_tick();
        if (fail) {
            assert(job_rt[2].retry_count == 1 && !mock_day_present[2]);
            mock_start_err = 0;
            mock_now += 9999;
            jobs_tick();
            assert(mock_start_calls == 1);
            mock_now++;
            jobs_tick();
        } else {
            assert(active_from_queue == instance);
        }
        jobs_tick();
        assert(mock_start_calls == 1 + fail && mock_day_present[2] && job_rt[2].runs == 1);
    }
    // Test NVS reserve_day failure reporting on miss_policy=0.
    reset_env();
    jobs[3] = (job_cfg_t){.used = true, .enabled = true, .plan_gen = 1, .mask = 1, .duration_s = 10,
                          .minute = cur_min, .days = 127, .trigger = 2, .miss_policy = 0};
    mock_nvs_day_err = ESP_FAIL;
    jobs_tick();
    assert(mock_start_calls == 0); // Did not run when pre-reservation failed!
    assert(job_rt[3].last_error == ESP_FAIL && job_rt[3].failures == 1);
    puts("PASS calendar retry queuing defers reservation, maxRetries=0 and NVS error reporting");
}

// 4. Wireless activity trigger (trigger=5): session reset, pause, zero listen delta, priority contention.
static void test_wireless_activity_trigger(bool expired) {
    reset_env();
    // Job 2 (prio 1, Wi-Fi mask=1) and Job 3 (prio 3, Wi-Fi mask=1), both trigger=5, threshold=5, hold_s=2.
    jobs[2] = (job_cfg_t){.used = true, .enabled = true, .plan_gen = 1, .mask = 1, .action = 1,
                          .target_id = 0, .trigger = 5, .threshold = 5, .hold_s = 2, .cooldown_s = 60, .priority = 1};
    jobs[3] = (job_cfg_t){.used = true, .enabled = true, .plan_gen = 1, .mask = 1, .action = 1,
                          .target_id = 0, .trigger = 5, .threshold = 5, .hold_s = 2, .cooldown_s = 60, .priority = 3};
    mock_mon.phase = MON_ACTIVE; mock_mon.session = 1;
    mock_mon.counts[RF_WIFI].received = 100; mock_mon.radio[RF_WIFI].actual_us = 100000;
    // First tick in session 1 establishes baseline -> MUST NOT trigger on old cumulative rx=100!
    jobs_tick();
    assert(delivery_job == -1 && job_rt[2].rx_base[RF_WIFI] == 100 && job_rt[3].rx_base[RF_WIFI] == 100);
    // Session resets to 2 with rx=2 (< 100): MUST NOT underflow/false-trigger!
    mock_mon.session = 2; mock_mon.counts[RF_WIFI].received = 2; mock_mon.radio[RF_WIFI].actual_us = 50000;
    mock_now += 1000;
    jobs_tick();
    assert(delivery_job == -1 && job_rt[2].act_session == 2 && job_rt[2].rx_base[RF_WIFI] == 2);
    // Paused: MUST NOT accumulate hold_s.
    mock_mon.phase = MON_PAUSED; mock_mon.counts[RF_WIFI].received = 50; mock_mon.radio[RF_WIFI].actual_us = 150000;
    mock_now += 1000;
    jobs_tick();
    assert(delivery_job == -1 && !job_rt[2].act_session && !job_rt[2].act_windows);
    // Active with new valid listen time & rx delta >= 5 for 2s continuous holdS:
    mock_mon.phase = MON_ACTIVE;
    mock_mon.counts[RF_WIFI].received = 10; mock_mon.radio[RF_WIFI].actual_us = 200000;
    mock_now += 1000;
    jobs_tick(); // resume establishes a fresh baseline
    assert(delivery_job == -1 && !job_rt[2].act_windows && !job_rt[3].act_windows);
    mock_mon.counts[RF_WIFI].received = 20; mock_mon.radio[RF_WIFI].actual_us = 300000;
    mock_now += 1000;
    jobs_tick(); // t+1s: still < 2s holdS
    assert(delivery_job == -1);
    mock_mon.counts[RF_WIFI].received = 30; mock_mon.radio[RF_WIFI].actual_us = 400000;
    mock_now += 1000;
    jobs_tick(); // t+2s: BOTH due! Higher-priority Job 3 wins!
    assert(delivery_job == 3);
    assert(job_rt[3].rx_base[RF_WIFI] == 30);
    assert(job_rt[2].act_windows == 2 && !job_rt[3].act_windows);
    // A short wait preserves eligibility. A full silent window revokes it.
    job_delivery_done(ESP_OK);
    mock_now += expired ? 1000 : 50;
    mock_mon.radio[RF_WIFI].actual_us += 1000;
    jobs_tick();
    assert(delivery_job == (expired ? -1 : 2));
    assert(!job_rt[2].act_windows);
    puts(expired ? "PASS unselected activity expires on a silent window" :
                   "PASS wireless activity trigger session reset, pause, holdS and priority preservation");
}

static void test_primary(void) {
    reset_env();
    cfg_eff.job.trigger = cfg_eff.job.mask = 1;
    cfg_eff.job.period_s = 1;
    jobs[0].conflict = 2;
    mock_mon.phase = MON_ACTIVE;
    jobs_tick();
    pending_job_t old = queued_job;
    assert(old.valid && !old.id && !old.plan_gen);
    for (int i = 0; i < 6; i++) {
        mock_now += 1000;
        sync_primary_job();
        jobs_tick();
        assert(queued_job.instance_id == old.instance_id && !job_rt[0].skipped);
    }
    pause_reason = PAUSE_AUTO_WINDOW;
    paused_session = session = 9;
    active_run_id = 7;
    stop_at = mock_now + 20000;
    replace_job = old;
    cfg_eff.job.duration_s = 12;
    jobs_changed();
    sync_primary_job();
    assert(!queued_job.valid && !replace_job.valid && !validate_pending(&old));
    assert(pause_reason == PAUSE_AUTO_WINDOW && paused_session == 9 &&
           active_run_id == 7 && stop_at == mock_now + 20000);
    jobs_tick();
    old = queued_job;
    assert(old.valid && old.plan_gen == 1);
    job_cfg_t candidate = jobs[0];
    candidate.plan_gen++;
    mock_nvs_day_err = ESP_FAIL;
    assert(publish_job(0, &candidate) != ESP_OK);
    assert(queued_job.valid && plan_id(0) == old.plan_gen);
    mock_nvs_day_err = 0;
    assert(jobs_ensure_loaded() == ESP_OK && !queued_job.valid);
    assert(plan_id(0) == 2 && !validate_pending(&old));
    assert(jobs_ensure_loaded() == ESP_OK && plan_id(0) == 2);
    puts("PASS primary epoch, queue cancellation, pause preservation and uncertain commit reload");
}

static void test_windows(void) {
    reset_env();
    jobs[2] = (job_cfg_t){.used=true,.enabled=true,.trigger=5,.action=1,.mask=1,
                          .threshold=5,.hold_s=2,.cooldown_s=3};
    mock_mon.phase = MON_ACTIVE;
    mock_mon.session = 1;
    jobs_tick();
    for (int n = 1; n <= 80; n++) {
        mock_now += 25;
        mock_mon.phase = n % 7 == 1 ? MON_READY : n % 7 == 2 ? MON_STARTING :
                         n % 7 == 0 ? MON_STOPPING : MON_ACTIVE;
        mock_mon.radio[RF_WIFI].actual_us += 1000;
        if (!(n % 8)) mock_mon.counts[RF_WIFI].received++;
        jobs_tick();
        if (n < 80) assert(delivery_job == -1 && job_rt[2].act_windows == n / 40);
    }
    assert(delivery_job == 2 && mock_now == 102000);
    job_delivery_done(ESP_OK);
    mock_now += 3000;
    jobs_tick();
    int delays[] = {1010, 1000, 1110, 2000, 1000, 1000, 1000, 999, 43, 1020};
    unsigned rx[] = {100,100,105,205,210,UINT32_MAX,5,9,10,15};
    int windows[] = {1,0,1,0,0,1,0,0,1,0};
    for (int i = 0; i < 10; i++) {
        mock_now += delays[i];
        if (i != 4) mock_mon.radio[RF_WIFI].actual_us += 100;
        mock_mon.counts[RF_WIFI].received = rx[i];
        jobs_tick();
        assert(job_rt[2].act_windows == windows[i]);
        assert(delivery_job == (i == 9 ? 2 : -1));
    }
    job_delivery_done(ESP_OK);
    mock_now += 3000;
    jobs_tick();
    mock_now += 1000;
    mock_mon.radio[RF_WIFI].actual_us += 100;
    mock_mon.counts[RF_WIFI].received += 10;
    jobs_tick();
    assert(job_rt[2].act_windows == 1);
    jobs[2].mask = MON_BLE;
    mock_now += 1000;
    mock_mon.radio[RF_BLE].actual_us = 5000;
    mock_mon.counts[RF_BLE].received = 100;
    jobs_tick();
    assert(!job_rt[2].act_windows && delivery_job == -1);
    puts("PASS 25ms polls, burst, silence, cooldown, missed windows, no listen, wrap, irregular cadence");
}

int main(void) {
    test_primary();
    test_windows();
    test_queue_respects_io_lease();
    test_queue_identity_and_lifecycle();
    test_calendar_and_max_retries_zero();
    test_wireless_activity_trigger(false);
    test_wireless_activity_trigger(true);
    return 0;
}
