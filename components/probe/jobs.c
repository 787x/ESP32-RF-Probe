#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "lwip/sockets.h"
#include "management.h"
#include "mqtt_client.h"
#include "nvs.h"
#include <time.h>

esp_err_t shared_wifi_resume(void);
static int64_t stop_at, slice_at, paused_at, paused_ms, job_at, threshold_at, report_at, last_sent;
static uint32_t session, paused_session;
static esp_err_t job_result, report_result;
static int last_day;
static bool scheduled, window;
static int64_t usb_at, ble_at;
static unsigned rounds, round_mask, round_start[RF_COUNT];
static bool boot_auto;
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
    job_at = threshold_at = 0;
    scheduled = false;
    window = false;
}
void jobs_boot(void) { boot_auto = startup->system.mode == MONITOR_AUTO; }

static esp_err_t start(unsigned mask, unsigned duration, unsigned count) {
    monitor_status_t m;
    monitor_status(&m);
    if (m.phase != MON_IDLE || !mask || mask > 7 || duration > 604800 || count > 100000)
        return ESP_ERR_INVALID_ARG;
    if ((startup->net.policy == 3 && (mask != 1 || effective->wifi_monitor.order != 2)))
        return ESP_ERR_NOT_SUPPORTED;
    CHECK_RPC(network_grant(mask));
    if (!memory_available(m.radio_stack ? 4096 : 18000))
        return ESP_ERR_NO_MEM;
    capture_rounds(&m, mask, count);
    esp_err_t e =
        finish_command(monitor_start(radio_current() == RF_HOME ? MON_WIFI : mask), false);
    if (!e) {
        monitor_status(&m);
        session = m.session;
        stop_at = duration ? NOW + duration * 1000LL : 0;
        slice_at = NOW + startup->net.offline_s * 1000LL;
        window = false;
    }
    return e;
}
static esp_err_t pause_job(bool automatic) {
    CHECK_RPC(finish_command(monitor_pause(), false));
    monitor_status_t m;
    monitor_status(&m);
    paused_session = m.session;
    paused_at = NOW;
    window = automatic;
    slice_at = NOW + startup->net.window_s * 1000LL;
    return ESP_OK;
}
static esp_err_t resume_job(void) {
    monitor_status_t m;
    monitor_status(&m);
    if (m.phase != MON_PAUSED || m.session != paused_session)
        return ESP_ERR_INVALID_STATE;
    CHECK_RPC(network_grant(m.mask));
    if (radio_current() != RF_HOME && (m.mask & MON_WIFI))
        CHECK_RPC(shared_wifi_resume());
    CHECK_RPC(finish_command(monitor_resume(), false));
    paused_ms += NOW - paused_at;
    paused_at = 0;
    window = false;
    slice_at = NOW + startup->net.offline_s * 1000LL;
    return ESP_OK;
}
static esp_err_t stop_job(void) {
    window = false;
    stop_at = 0;
    if (paused_at) {
        paused_ms += NOW - paused_at;
        paused_at = 0;
    }
    return finish_command(monitor_stop(), false);
}
esp_err_t send_status(void);
static esp_err_t report(void) {
    report_result = send_status();
    if (!report_result)
        last_sent = NOW;
    report_at =
        NOW + 1000LL * (report_result ? effective->target.retry_s : effective->reporting.period_s);
    return report_result;
}
esp_err_t jobs_command(const char *cmd, cJSON *p, cJSON *out) {
    if (IS("report"))
        return report();
    if (IS("cancel"))
        return monitor_cancel(number(p, "ticket", 0));
    if (IS("start"))
        return start(number(p, "mask", effective->job.mask),
                     number(p, "duration", effective->job.duration_s),
                     number(p, "rounds", effective->job.rounds));
    if (IS("stop"))
        return stop_job();
    if (IS("pause"))
        return pause_job(false);
    if (IS("resume"))
        return resume_job();
    return ESP_ERR_NOT_SUPPORTED;
}
static bool calendar(void) {
    time_t now = time(NULL);
    if (!clock_trusted() || now < 1704067200)
        return false;
    struct tm tm;
    localtime_r(&now, &tm);
    int day = tm.tm_year * 400 + tm.tm_yday;
    if (day <= last_day || !(effective->job.days & (1 << tm.tm_wday)) ||
        tm.tm_hour * 60 + tm.tm_min != effective->job.minute)
        return false;
    nvs_handle_t h;
    if (nvs_open("pr4", NVS_READWRITE, &h))
        return false;
    int32_t prev = 0;
    esp_err_t e = nvs_get_i32(h, "day", &prev);
    if (e == ESP_ERR_NVS_NOT_FOUND)
        e = ESP_OK;
    if (!e && day > prev) {
        e = nvs_set_i32(h, "day", day);
        if (!e)
            e = nvs_commit(h);
    }
    nvs_close(h);
    if (e)
        return false;
    last_day = day;
    return day > prev;
}
void jobs_tick(void) {
    if (updating || restart_at || upgrade_selected() || pending_verification())
        return;
    monitor_status_t m;
    monitor_status(&m);
    if (boot_auto) {
        boot_auto = false;
        job_result = start(MON_ALL, 0, 0);
        return;
    }
    if (m.phase == MON_IDLE) {
        if (paused_at) {
            paused_ms += NOW - paused_at;
            paused_at = 0;
        }
        rounds = 0;
        scheduled = false;
        window = false;
        stop_at = 0;
    }
    if (((stop_at && NOW >= stop_at) || reached(&m)) && session == m.session) {
        job_result = stop_job();
        return;
    }
    if (startup->net.policy == 2 && NOW >= slice_at) {
        if (window && m.phase == MON_PAUSED) {
            job_result = resume_job();
            if (job_result)
                slice_at = NOW + 5000;
        } else if (m.phase == MON_ACTIVE || m.phase == MON_READY)
            job_result = pause_job(true);
    }
    bool usb = effective->reporting.usb_s && NOW >= usb_at,
         ble = effective->reporting.ble_s && NOW >= ble_at;
    if (usb || ble) {
        char data[256];
        snprintf(data, sizeof data,
                 "{\"v\":1,\"event\":\"status\",\"us\":\"%lld\",\"phase\":%u,\"session\":%lu,"
                 "\"drops\":%lu}",
                 esp_timer_get_time(), m.phase, (unsigned long)m.session,
                 (unsigned long)m.subscriber_drops);
        report_local(data, usb, ble);
        if (usb)
            usb_at = NOW + effective->reporting.usb_s * 1000LL;
        if (ble)
            ble_at = NOW + effective->reporting.ble_s * 1000LL;
    }
    if (effective->reporting.push && NOW >= report_at && online)
        report();
    const typeof(effective->job) *j = &effective->job;
    if (startup->system.mode != SCHEDULED || !j->trigger || NOW < job_at)
        return;
    bool due = j->trigger == 1 || (j->trigger == 2 && calendar());
    if (j->trigger >= 3) {
        history_status_t h;
        if (history_status(&h) || h.index_state != H_INDEX_COMPLETE ||
            !(j->trigger == 3 ? h.writable < j->threshold : h.write_errors >= j->threshold)) {
            threshold_at = 0;
            return;
        }
        if (!threshold_at)
            threshold_at = NOW;
        due = NOW - threshold_at >= j->hold_s * 1000LL;
    }
    if (due) {
        threshold_at = 0;
        job_at = NOW + (j->period_s ?: 60) * 1000LL;
        job_result = j->action ? report() : start(j->mask, j->duration_s, j->rounds);
        scheduled = !job_result;
    }
}
void jobs_info(cJSON *o) {
    NUM(o, "scheduled", scheduled);
    NUM(o, "jobError", job_result);
    BIG(o, "jobAt", job_at);
    BIG(o, "stopAt", stop_at);
    NUM(o, "managementWindow", window);
    BIG(o, "sliceAt", slice_at);
    BIG(o, "pausedMs", paused_ms + (paused_at ? NOW - paused_at : 0));
    BIG(o, "lastSent", last_sent);
    BIG(o, "reportAt", report_at);
    NUM(o, "reportError", report_result);
}
