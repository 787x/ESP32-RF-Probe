#include "monitor_internal.h"
#include "radio.h"
#include "history_internal.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "filters.h"
#include "freertos/semphr.h"
#include <string.h>

typedef struct {
    uint8_t channels[MAX_CHANNELS];
    unsigned attempts, count, index, duration, remaining, weight;
    int64_t period, due, waiting;
} scan_t;
typedef struct {
    scan_t scans[RF_COUNT];
    probe_config_t config;
    unsigned mask, enabled;
} plan_t;
typedef enum { START, STOP, PAUSE, RESUME, APPLY, SELECT_MASK } operation_t;
typedef struct {
    plan_t plan;
    plan_t next_plan;
    radio_t radio;
    int64_t deadline, paused_at, confirmed;
    bool running, paused, cancelling, failed, early;
    uint64_t before;
} worker_state_t;
static worker_state_t *worker_mem;
#define worker (*worker_mem)
static monitor_status_t snapshot;
static int64_t transition_start, confirmed_at;
static SemaphoreHandle_t view, clients, done;
static QueueHandle_t commands;
static TaskHandle_t task;
static monitor_command_t history[8];
static uint32_t serial;
static bool committing, detached;
static TaskHandle_t control;
static uint32_t control_ticket;
void monitor_bind_control(void) { control = xTaskGetCurrentTaskHandle(); }
uint32_t management_ticket(void) { return control_ticket; }
static atomic_uint plan_epoch = 1;
static atomic_uint wait_ms = 4000;
static monitor_command_t *current(void)
{
    return &history[serial % 8];
}
static bool busy(void)
{
    return current()->state >= CMD_PENDING && current()->state <= CMD_CANCEL_REQUESTED;
}
#if defined(PROBE_TEST) || defined(PROBE_MANAGEMENT_TEST)
atomic_uint test_commit_delay;
#endif
#ifdef PROBE_MANAGEMENT_TEST
atomic_uint fail_command;
#endif
static bool accept(void)
{
    xSemaphoreTake(view, portMAX_DELAY);
    bool ok = current()->state != CMD_CANCEL_REQUESTED;
    committing = ok;
    xSemaphoreGive(view);
#if defined(PROBE_TEST) || defined(PROBE_MANAGEMENT_TEST)
    unsigned delay=atomic_exchange(&test_commit_delay,0);
    if(delay) vTaskDelay(pdMS_TO_TICKS(delay));
#endif
    return ok;
}
esp_err_t monitor_command(uint32_t id, monitor_command_t *out)
{
    if (!view || !out) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(view, portMAX_DELAY);
    if (!id) id = serial;
    *out = history[id % 8];
    xSemaphoreGive(view);
    return id && out->id == id ? ESP_OK : ESP_ERR_NOT_FOUND;
}
esp_err_t monitor_cancel(uint32_t id)
{
    if (!view) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(view, portMAX_DELAY);
    bool ok = id == serial && busy() && !committing;
    if (ok) current()->state = CMD_CANCEL_REQUESTED;
    xSemaphoreGive(view);
    return ok ? ESP_OK : ESP_ERR_INVALID_STATE;
}
static void shuffle(scan_t *w)
{
    for (unsigned i = w->count; i > 1; i--) {
        unsigned k = esp_random() % i;
        unsigned tmp = w->channels[i - 1];
        w->channels[i - 1] = w->channels[k];
        w->channels[k] = tmp;
    }
}
typedef struct {
    probe_config_t config;
    unsigned mask;
} request_state_t;
static request_state_t *request_mem;
#define request (*request_mem)
static atomic_bool initialized, initializing;

static void publish(const monitor_status_t *s)
{
    xSemaphoreTake(view, portMAX_DELAY);
    snapshot = *s;
    confirmed_at = s->active_since;
    transition_start = esp_timer_get_time();
    xSemaphoreGive(view);
    pipeline_state(s);
}
static const radio_ops_t drivers = {driver_begin, driver_end, esp_timer_get_time, publish};

static esp_err_t prepare(plan_t *p, const probe_config_t *c, unsigned mask)
{
    *p = (plan_t){.mask = mask, .config = *c};
    const typeof(c->ieee802154) *m = &c->ieee802154;
    scan_t *w = &p->scans[RF_WIFI], *b = &p->scans[RF_BLE], *a = &p->scans[RF_154],
           *e = &p->scans[RF_ED];
    if (!c->wifi_monitor.enabled) mask &= ~MON_WIFI;
    if (!c->ble_monitor.enabled) mask &= ~MON_BLE;
    if (!m->enabled) mask &= ~MON_154;
    if (!mask) return ESP_ERR_INVALID_STATE;
    p->enabled = mask;
    rf_id_t failed;
    esp_err_t err = driver_prepare(c, mask, w->channels, &w->count, &failed);
    if (err) {
        monitor_status_t *s = &worker.radio.status;
        s->failed_driver = failed;
        s->radio[failed].start_errors++;
        if (err == ESP_ERR_TIMEOUT) s->radio[failed].timeouts++;
        if (err == ESP_ERR_NO_MEM) s->driver_alloc_failures++;
        ESP_LOGE("scheduler", "prepare radio=%d error=%s", failed, esp_err_to_name(err));
        return err;
    }
    if (c->wifi_monitor.order == 1) shuffle(w);
    TRY(pipeline_prepare(c, mask));
    b->count = !!(mask & MON_BLE);
    if (mask & MON_154) {
        a->channels[0] = m->channel;
        a->count = *m->channels ? channels(m->channels, a->channels, false, 0, 0) : 1;
        *e = *a;
        if (*m->ed_channels) e->count = channels(m->ed_channels, e->channels, false, 0, 0);
        if (!m->receive_enabled) a->count = 0;
        if (!m->energy) e->count = 0;
    }
    w->duration = c->wifi_monitor.dwell_ms * 1000;
    b->duration = c->ble_monitor.scan_duration_ms * 1000;
    a->duration = m->dwell_ms * 1000;
    e->duration = m->ed_us;
    w->weight = c->scheduler.wifi_weight;
    b->weight = c->scheduler.ble_weight;
    a->weight = e->weight = c->scheduler.ieee_weight;
    unsigned seconds[] = {0, c->wifi_monitor.scan_s, c->ble_monitor.scan_s, m->scan_s, m->ed_s};
    int64_t now = esp_timer_get_time();
    for (int i = 1; i < RF_COUNT; i++) {
        scan_t *j = &p->scans[i];
        j->due = j->waiting = now;
        j->period = (seconds[i] ? seconds[i] : c->scheduler.scan_s) * 1000000LL;
        if (!c->scheduler.policy) j->weight = 1;
    }
    return ESP_OK;
}
static void phase(monitor_phase_t phase)
{
    monitor_status_t *s = &worker.radio.status;
    s->phase = phase;
    s->mask = worker.running ? worker.plan.enabled : 0;
    s->stats_s = worker.plan.config.scheduler.stats_s;
    if (phase == MON_IDLE && !s->stats_s) s->stats_s = 30;
    publish(s);
}
static void advance(rf_id_t id, int64_t now, bool failed);
static esp_err_t release_window(bool control)
{
    radio_t *r = &worker.radio;
    rf_id_t id = r->status.owner;
    if (!id) return ESP_OK;
    radio_metrics_t *m = &r->status.radio[id];
    int64_t end = id == RF_ED ? ed_finished() : 0;
    if (id == RF_ED && !end && control && r->status.phase == MON_ACTIVE) {
        while (!end && esp_timer_get_time() < worker.deadline) {
            vTaskDelay(1);
            end = ed_finished();
        }
    }
    if (id == RF_ED && !end && r->status.phase == MON_ACTIVE) {
        worker.early = true;
        m->timeouts++;
        m->error = ESP_ERR_TIMEOUT;
        end = -1;
    }
    if (end < 0 && end != -1) {
        worker.early = true;
        m->error = ESP_FAIL;
        m->interrupted++;
    }
    unsigned ch = r->status.channel;
    if (id!=RF_ED && r->status.phase==MON_ACTIVE && (worker.early || (control && !driver_active(id)))) {
        worker.early=true;
        m->error=ESP_ERR_INVALID_STATE;
        end=worker.confirmed > r->started ? worker.confirmed : r->started;
        pipeline_uncertain(id,ch,end,esp_timer_get_time());
    }
    esp_err_t err = radio_release(r, end);
    if (err) return err;
    scan_t *j = &worker.plan.scans[id];
    uint64_t elapsed = m->actual_us - worker.before;
    if (!worker.failed) {
        if (id == RF_ED)
            j->remaining = end > 0 ? 0 : j->remaining;
        else
            j->remaining = elapsed >= j->remaining ? 0 : j->remaining - elapsed;
    }
    if (worker.early) pipeline_result(id, ch, m->error);
    advance(id, esp_timer_get_time(), worker.failed || worker.early);
    worker.failed = worker.early = false;
    return ESP_OK;
}
static esp_err_t change(operation_t op)
{
    radio_t *r = &worker.radio;
    if (op == SELECT_MASK && !worker.running) return ESP_ERR_INVALID_STATE;
    if (op == START && worker.running) return ESP_ERR_INVALID_STATE;
    if (op == PAUSE && (!worker.running || worker.paused)) return ESP_ERR_INVALID_STATE;
    if (op == RESUME && (!worker.running || !worker.paused)) return ESP_ERR_INVALID_STATE;
    if (op == STOP) {
        if (!accept()) return ESP_ERR_TIMEOUT;
        worker.cancelling = true;
    } else if (worker.cancelling)
        return ESP_ERR_INVALID_STATE;
    if (op == STOP) {
        while (release_window(true))
            vTaskDelay(pdMS_TO_TICKS(worker.plan.config.scheduler.recovery_ms ?: 100));
    } else TRY(release_window(true));
    if (op == PAUSE || op == RESUME) {
        if (!accept()) return ESP_ERR_TIMEOUT;
    }
    if (op == STOP) {
        worker.cancelling = false;
        pipeline_finish(MON_IDLE);
        worker.running = worker.paused = false;
        phase(MON_IDLE);
        return ESP_OK;
    }
    if (op == PAUSE) {
        pipeline_finish(MON_PAUSED);
        worker.paused_at = esp_timer_get_time();
        worker.paused = true;
        phase(MON_PAUSED);
        return ESP_OK;
    }
    if (op == RESUME) {
        int64_t gap = esp_timer_get_time() - worker.paused_at;
        for (int i = 1; i < RF_COUNT; i++) {
            worker.plan.scans[i].due += gap;
            worker.plan.scans[i].waiting += gap;
        }
        worker.paused = false;
        pipeline_begin(&worker.plan.config, worker.plan.enabled, false, false, false);
        phase(MON_READY);
        return ESP_OK;
    }
    if (op == SELECT_MASK) request.config = worker.plan.config;
    if (op == APPLY) {
        unsigned enabled = (request.config.wifi_monitor.enabled ? MON_WIFI : 0) |
                           (request.config.ble_monitor.enabled ? MON_BLE : 0) |
                           (request.config.ieee802154.enabled ? MON_154 : 0);
        if (!worker.running || !(enabled & worker.plan.mask)) {
            if (!accept()) return ESP_ERR_TIMEOUT;
            worker.running = worker.paused = false;
            r->status.plan_error = ESP_OK;
            r->status.failed_driver = RF_NONE;
            worker.plan.config = request.config;
            pipeline_begin(&request.config, 0, false, false, true);
            driver_commit_plan(0);
            pipeline_prepare(&request.config, 0);
            phase(MON_IDLE);
            return ESP_OK;
        }
    }
    r->status.failed_driver = RF_NONE;
    plan_t *next = &worker.next_plan;
    r->status.restore_error = ESP_OK;

    esp_err_t err = prepare(next, &request.config, op == APPLY ? worker.plan.mask : request.mask);
    if (!err && !accept()) err = ESP_ERR_TIMEOUT;
    r->status.plan_error = err;
    if (err) {
        if (worker.running) {
            // The SDK may already have changed filter/country. Restore before resuming.
            r->status.restore_error = prepare(next, &worker.plan.config, worker.plan.mask);
            if (r->status.restore_error) {
                pipeline_finish(MON_FAULT);
                worker.running = false;
                phase(MON_FAULT);
                return err;
            }
            driver_commit_plan(worker.plan.enabled);
        }
        phase(worker.running ? (worker.paused ? MON_PAUSED : MON_READY) : MON_IDLE);
        return err;
    }
    if (worker.paused) worker.paused_at = esp_timer_get_time();
    worker.plan = *next;
    worker.running = true;
    r->cursor = r->credit = 0;
    pipeline_begin(&next->config, next->enabled, worker.paused, op == START, op == APPLY || op == START);
    driver_commit_plan(next->enabled);
    phase(worker.paused ? MON_PAUSED : MON_READY);
    return ESP_OK;
}
static void advance(rf_id_t id, int64_t now, bool failed)
{
    scan_t *j = &worker.plan.scans[id];
    j->waiting = now;
    const probe_config_t *c = &worker.plan.config;
    if (failed) {
        radio_metrics_t *m = &worker.radio.status.radio[id];
        if (j->attempts++ < c->scheduler.retries && j->remaining) {
            m->retries++;
            return;
        }
        m->skipped++;
        j->remaining = 0;
    }
    if (!j->remaining) j->attempts = 0;
    if (!j->remaining && ++j->index == j->count) {
        worker.radio.status.radio[id].rounds++;
        j->index = 0;
        if (id == RF_WIFI && c->wifi_monitor.order == 2) {
            j->due = now;
            return;
        }
        if (id == RF_WIFI && c->wifi_monitor.order == 1) shuffle(j);
        j->due += j->period;
        if (j->due < now) {
            worker.radio.status.radio[id].overruns++;
            j->due = now;
        }
        j->waiting = j->due;
    }
}
static TickType_t schedule(void)
{
    radio_t *r = &worker.radio;
    monitor_status_t *s = &r->status;
    const probe_config_t *c = &worker.plan.config;
    int64_t now = esp_timer_get_time();
    if (s->owner) {
        rf_id_t id = s->owner;
        int64_t end = id == RF_ED ? ed_finished() : 0;
        bool active = s->phase == MON_ACTIVE && driver_active(id);
        if (active && id != RF_ED) {
            worker.confirmed = now;
            xSemaphoreTake(view,portMAX_DELAY);
            confirmed_at = now;
            xSemaphoreGive(view);
            pipeline_confirm(now);
        }
        if (active && !end && now < worker.deadline) return 1;
        // With no competitor, renew the fixed reservation without toggling promiscuous RX.
        if (active && id == RF_WIFI && c->wifi_monitor.order == 2 && worker.plan.enabled == MON_WIFI) {
            unsigned us = wifi_dwell(c, s->channel) * 1000;
            worker.deadline += us;
            s->radio[id].planned_us += us;
            pipeline_extend(s->channel, us);
            xSemaphoreTake(view, portMAX_DELAY);
            snapshot.radio[id].planned_us = s->radio[id].planned_us;
            xSemaphoreGive(view);
            return 1;
        }
        if (s->phase == MON_ACTIVE && !active) {
            s->radio[id].error = ESP_ERR_INVALID_STATE;
            s->radio[id].interrupted++;
            worker.early = true;
        }
        if (release_window(false)) return pdMS_TO_TICKS(c->scheduler.recovery_ms);
        if (worker.cancelling) {
            pipeline_finish(MON_IDLE);
            worker.running = worker.paused = worker.cancelling = false;
            phase(MON_IDLE);
            return portMAX_DELAY;
        }
    }
    if (!worker.running || worker.paused) return portMAX_DELAY;
    if (uxQueueMessagesWaiting(ingress.frames) >= c->scheduler.backlog ||
        uxQueueMessagesWaiting(ingress.short_frames) > 12)
        return 1;
    bool ready[RF_COUNT] = {0};
    unsigned weights[RF_COUNT] = {0};
    now = esp_timer_get_time();
    for (int i = 1; i < RF_COUNT; i++) {
        scan_t *j = &worker.plan.scans[i];
        ready[i] = j->count && now >= j->due && !(i == RF_ED && ed_pending_cancel());
        weights[i] = j->weight;
    }
    // Once a window has exceeded its budget, serve the oldest waiter before
    // granting extra weighted slices. Active driver operations are never overlapped.
    rf_id_t id = RF_NONE;
    int64_t oldest = now - c->scheduler.max_wait_ms * 1000LL;
    for (int i = 1; i < RF_COUNT; i++) {
        if (ready[i] && worker.plan.scans[i].waiting < oldest) {
            oldest = worker.plan.scans[i].waiting;
            id = i;
        }
    }
    if (id) {
        r->credit = 0;
        r->cursor = id;
    } else
        id = radio_pick(r, ready, weights);
    if (!id) return 1;
    scan_t *j = &worker.plan.scans[id];
    radio_metrics_t *m = &s->radio[id];
    int64_t wait = now - j->waiting;
    m->wait_us += wait;
    if (wait > c->scheduler.max_wait_ms * 1000LL) {
        m->delayed++;
        m->timeouts++;
    }
    if (!j->remaining)
        j->remaining = id == RF_WIFI ? wifi_dwell(c, j->channels[j->index]) * 1000 : j->duration;
    unsigned slice = c->scheduler.slice_ms * 1000;
    unsigned us = id == RF_ED || j->remaining < slice ? j->remaining : slice;
    worker.before = m->actual_us;
    pipeline_plan(id, j->channels[j->index], us, wait);
    esp_err_t err = radio_request(r, id, j->channels[j->index], c, us);
    pipeline_result(id, j->channels[j->index], err);
    worker.failed = err && s->owner;
    if (err) {
        ESP_LOGW("scheduler", "radio=%d ch=%d start=%s", id, j->channels[j->index],
                 esp_err_to_name(err));
        if (!s->owner) advance(id, esp_timer_get_time(), true);
        return 1;
    }
    worker.confirmed=r->started;
    worker.deadline = r->started + us + (id == RF_ED ? c->scheduler.ed_grace_ms * 1000 : 0);
    return 1;
}
static void scheduler(void *arg)
{
    TickType_t wait = portMAX_DELAY;
    for (;;) {
        operation_t op;
        if (xQueueReceive(commands, &op, wait)) {
            xSemaphoreTake(view, portMAX_DELAY);
            bool cancelled = current()->state == CMD_CANCEL_REQUESTED;
            if (!cancelled) current()->state = CMD_EXECUTING;
            xSemaphoreGive(view);
            esp_err_t result;
#ifdef PROBE_MANAGEMENT_TEST
            if (atomic_exchange(&fail_command,0)) result=ESP_FAIL;
            else
#endif
            result = cancelled ? ESP_ERR_TIMEOUT : change(op);
            xSemaphoreTake(view, portMAX_DELAY);
            if (!result && (op == START || op == APPLY))
                atomic_store(&wait_ms, request.config.scheduler.command_ms);
            if (detached && op == APPLY) {
                xSemaphoreGive(view);
                if (!probe_finish_pending(serial, result) && !result) result = ESP_ERR_INVALID_STATE;
                xSemaphoreTake(view, portMAX_DELAY);
            }
            if (!result) atomic_fetch_add(&plan_epoch,1);
            current()->result = result;
            current()->state =
                current()->state == CMD_CANCEL_REQUESTED && result ? CMD_CANCELLED : CMD_FINISHED;
            current()->finished_us = esp_timer_get_time();
            xSemaphoreGive(done);
            xSemaphoreGive(view);
        }
        wait = schedule();
    }
}
esp_err_t monitor_init(void)
{
    if (atomic_load(&initialized)) return ESP_OK;
    if (atomic_exchange(&initializing, true)) return ESP_ERR_INVALID_STATE;
    esp_err_t err = pipeline_init();
    if (!err) {
        if (!worker_mem)
            worker_mem = heap_caps_calloc(1, sizeof(*worker_mem), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!request_mem)
            request_mem = heap_caps_calloc(1, sizeof(*request_mem), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!clients) clients = xSemaphoreCreateMutex();
        if (!view) view = xSemaphoreCreateMutex();
        if (!done) done = xSemaphoreCreateBinary();
        if (!commands) commands = xQueueCreate(1, sizeof(operation_t));
        if (!worker_mem || !request_mem || !clients || !view || !done || !commands) {
            err = ESP_ERR_NO_MEM;
        } else {
            worker.radio.ops = &drivers;
            if (xTaskCreate(scheduler, "radio", 8192, NULL, 6, &task) != pdPASS)
                err = ESP_ERR_NO_MEM;
        }
    }
    atomic_store(&initialized, !err);
    atomic_store(&initializing, false);
    return err;
}
static _Thread_local uint32_t last_submission;
uint32_t submitted_ticket(void){return last_submission;}
static esp_err_t submit(operation_t op, const probe_config_t *c, unsigned mask, uint32_t *ticket, uint32_t expected)
{
    if (!atomic_load(&initialized)) return ESP_ERR_INVALID_STATE;
    if (c) TRY(probe_validate(c));
    if (!xSemaphoreTake(clients, pdMS_TO_TICKS(100))) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(view, portMAX_DELAY);
    if (busy() || (expected && expected != atomic_load(&plan_epoch))) {
        xSemaphoreGive(view);
        xSemaphoreGive(clients);
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(done, 0);
    if (!++serial) serial++;
    last_submission=serial;
    *current() = (monitor_command_t){.id = serial,
                                     .state = CMD_PENDING,
                                     .submitted_us = esp_timer_get_time(),
                                     .result = ESP_ERR_NOT_FINISHED};
    committing = detached = false;
    if (c) request.config = *c;
    request.mask = mask;
    if (!xQueueSend(commands, &op, 0)) {
        current()->state = CMD_FINISHED;
        current()->result = ESP_FAIL;
    }
    // Publish the actual ticket before the radio task can observe the submission.
    // History STOP_MONITOR and non-management callers retain their synchronous contract.
    if (xTaskGetCurrentTaskHandle() == control && !expected && busy()) {
        control_ticket = serial;
        detached = op == APPLY;
        if (ticket) *ticket = serial;
        xSemaphoreGive(view);
        xSemaphoreGive(clients);
        return ESP_ERR_NOT_FINISHED;
    }
    xSemaphoreGive(view);
    xSemaphoreTake(done, pdMS_TO_TICKS(atomic_load(&wait_ms)));
    xSemaphoreTake(view, portMAX_DELAY);
    // After the commit point only local, infallible plan publication remains.
    esp_err_t result =
        busy() ? (committing ? ESP_ERR_NOT_FINISHED : ESP_ERR_TIMEOUT)
               : current()->result;
    detached = busy() && committing && ticket;
    if (detached || (expected && ticket)) *ticket = serial;
    if (busy() && !committing) current()->state = CMD_CANCEL_REQUESTED;
    xSemaphoreGive(view);
    xSemaphoreGive(clients);
    return result;
}
static esp_err_t command(operation_t op, const probe_config_t *c, unsigned mask)
{
    return submit(op, c, mask, NULL, 0);
}
esp_err_t monitor_apply_locked(const probe_config_t *cfg, uint32_t *ticket)
{
    *ticket = 0;
    if (!atomic_load(&initialized)) return ESP_OK;
    return submit(APPLY, cfg, 0, ticket, 0);
}
esp_err_t monitor_start_locked(const probe_config_t *c, unsigned mask)
{
    TRY(monitor_init());
    return command(START, c, mask);
}
esp_err_t monitor_shutdown_locked(void)
{
    if (!atomic_load(&initialized)) return ESP_OK;
    return monitor_stop();
}
esp_err_t monitor_apply(const probe_config_t *c)
{
    return c ? probe_save(c) : ESP_ERR_INVALID_ARG;
}
esp_err_t monitor_set_mask(unsigned mask)
{
    if (mask & ~MON_ALL) return ESP_ERR_INVALID_ARG;
    return mask ? command(SELECT_MASK, NULL, mask) : monitor_stop();
}
uint32_t monitor_plan_epoch(void) { return atomic_load(&plan_epoch); }
esp_err_t monitor_stop_epoch(uint32_t expected, uint32_t *ticket)
{
    if (ticket) *ticket = 0;
    if (!expected) return ESP_ERR_INVALID_STATE;
    return submit(STOP, NULL, 0, ticket, expected);
}
esp_err_t monitor_stop(void)
{
    return command(STOP, NULL, 0);
}
esp_err_t monitor_pause(void)
{
    return command(PAUSE, NULL, 0);
}
esp_err_t monitor_resume(void)
{
    return command(RESUME, NULL, 0);
}
esp_err_t monitor_status(monitor_status_t *out)
{
    if (!out) return ESP_ERR_INVALID_ARG;
    *out = (monitor_status_t){0};
    if (atomic_load(&initialized)) {
        xSemaphoreTake(view, portMAX_DELAY);
        *out = snapshot;
        if (out->phase == MON_ACTIVE && out->owner != RF_ED) {
            int64_t elapsed = confirmed_at - out->active_since;
            if (elapsed > 0) out->radio[out->owner].actual_us += elapsed;
        }
        out->command = *current();
        out->radio_stack = uxTaskGetStackHighWaterMark(task);
        out->transition_overdue = (out->phase == MON_STARTING || out->phase == MON_STOPPING) &&
                                  esp_timer_get_time() - transition_start > 1000000;
        out->transition_overdue |= busy() && esp_timer_get_time() - current()->submitted_us > 1000000;
        xSemaphoreGive(view);
    }
    out->ed_quarantined = ed_pending_cancel();
    pipeline_status(out);
    return ESP_OK;
}
