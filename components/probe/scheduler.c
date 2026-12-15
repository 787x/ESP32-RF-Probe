#include "monitor_internal.h"
#include "radio.h"
#include "filters.h"
#include "freertos/semphr.h"
#include <string.h>

typedef struct {
    uint8_t channels[32];
    unsigned count, index, duration, remaining, weight;
    int64_t period, due, waiting;
} scan_t;
typedef struct {
    scan_t scans[RF_COUNT];
    probe_config_t config;
    unsigned mask, enabled;
} plan_t;
typedef enum { START, STOP, PAUSE, RESUME, APPLY, SELECT_MASK } operation_t;
static struct {
    plan_t plan;
    radio_t radio;
    int64_t deadline, paused_at;
    bool running, paused, cancelling;
} worker;
static monitor_status_t snapshot;
static int64_t transition_start;
static SemaphoreHandle_t view, clients, done;
static QueueHandle_t commands;
static struct {
    probe_config_t config;
    unsigned mask;
    esp_err_t result;
} request;
static atomic_bool initialized, initializing;

static void publish(const monitor_status_t *s)
{
    xSemaphoreTake(view, portMAX_DELAY);
    snapshot = *s;
    transition_start = esp_timer_get_time();
    xSemaphoreGive(view);
    pipeline_state(s);
}
static const radio_ops_t drivers = {driver_begin, driver_end, esp_timer_get_time, publish};

static esp_err_t prepare(plan_t *p, const probe_config_t *c, unsigned mask)
{
    *p = (plan_t){.mask = mask, .config = *c};
    const typeof(c->ieee802154) *m = &c->ieee802154;
    scan_t *w = &p->scans[RF_WIFI], *b = &p->scans[RF_BLE], *a = &p->scans[RF_154], *e = &p->scans[RF_ED];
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
        ESP_LOGE("scheduler", "prepare radio=%d error=%s", failed, esp_err_to_name(err));
        return err;
    }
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
    publish(s);
}
static esp_err_t change(operation_t op)
{
    radio_t *r = &worker.radio;
    if (op == SELECT_MASK && !worker.running) return ESP_ERR_INVALID_STATE;
    if (op == START && worker.running) return ESP_ERR_INVALID_STATE;
    if (op == PAUSE && (!worker.running || worker.paused)) return ESP_ERR_INVALID_STATE;
    if (op == RESUME && (!worker.running || !worker.paused)) return ESP_ERR_INVALID_STATE;
    if (op == STOP)
        worker.cancelling = true;
    else if (worker.cancelling)
        return ESP_ERR_INVALID_STATE;
    rf_id_t interrupted = r->status.owner;
    int64_t left = worker.deadline - esp_timer_get_time();
    TRY(radio_release(r, interrupted == RF_ED ? ed_finished() : 0));
    if (op == STOP) {
        worker.cancelling = false;
        worker.running = worker.paused = false;
        phase(MON_IDLE);
        return ESP_OK;
    }
    if (op == PAUSE) {
        if (interrupted && interrupted != RF_ED && left > 0)
            worker.plan.scans[interrupted].remaining += (unsigned)left;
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
        phase(MON_READY);
        return ESP_OK;
    }
    if (op == SELECT_MASK) request.config = worker.plan.config;
    if (op == APPLY) {
        unsigned enabled = (request.config.wifi_monitor.enabled ? MON_WIFI : 0) |
                           (request.config.ble_monitor.enabled ? MON_BLE : 0) |
                           (request.config.ieee802154.enabled ? MON_154 : 0);
        if (!worker.running || !(enabled & worker.plan.mask)) {
            worker.running = worker.paused = false;
            r->status.plan_error = ESP_OK;
            r->status.failed_driver = RF_NONE;
            worker.plan.config = request.config;
            pipeline_config(&request.config);
            phase(MON_IDLE);
            return ESP_OK;
        }
    }
    r->status.failed_driver = RF_NONE;
    plan_t next;
    if (worker.paused) worker.paused_at = esp_timer_get_time();
    esp_err_t err = prepare(&next, &request.config, op == APPLY ? worker.plan.mask : request.mask);
    r->status.plan_error = err;
    if (err) {
        if (worker.running) {
            // The SDK may already have changed filter/country. Restore before resuming.
            plan_t rollback;
            if (prepare(&rollback, &worker.plan.config, worker.plan.mask)) {
                worker.running = false;
                phase(MON_FAULT);
                return err;
            }
            worker.plan = rollback;
        }
        phase(worker.running ? (worker.paused ? MON_PAUSED : MON_READY) : MON_IDLE);
        return err;
    }
    worker.plan = next;
    worker.running = true;
    r->cursor = r->credit = 0;
    pipeline_config(&next.config);
    phase(worker.paused ? MON_PAUSED : MON_READY);
    return ESP_OK;
}
static void advance(rf_id_t id, int64_t now, bool failed)
{
    scan_t *j = &worker.plan.scans[id];
    j->waiting = now;
    if (failed) j->remaining = 0;
    if (!j->remaining && ++j->index == j->count) {
        j->index = 0;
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
        if (active && !end && now < worker.deadline) return 1;
        if (s->phase == MON_ACTIVE) {
            if (id == RF_ED && !end) {
                s->radio[id].timeouts++;
                s->radio[id].error = ESP_ERR_TIMEOUT;
                end = -1; // No ED completion timestamp, do not charge the watchdog grace period.
            }
            if (!active) {
                s->radio[id].error = ESP_ERR_INVALID_STATE;
                s->radio[id].interrupted++;
            }
        }
        if (radio_release(r, end)) return pdMS_TO_TICKS(100);
        if (worker.cancelling) {
            worker.running = worker.paused = worker.cancelling = false;
            phase(MON_IDLE);
            return portMAX_DELAY;
        }
        advance(id, esp_timer_get_time(), false);
    }
    if (!worker.running || worker.paused) return portMAX_DELAY;
    if (uxQueueMessagesWaiting(ingress.frames) > 18 || uxQueueMessagesWaiting(ingress.short_frames) > 12)
        return 1;
    bool ready[RF_COUNT] = {0};
    unsigned weights[RF_COUNT] = {0};
    now = esp_timer_get_time();
    for (int i = 1; i < RF_COUNT; i++) {
        scan_t *j = &worker.plan.scans[i];
        ready[i] = j->count && now >= j->due;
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
    if (!j->remaining) j->remaining = j->duration;
    unsigned slice = c->scheduler.slice_ms * 1000;
    unsigned us = id == RF_ED || j->remaining < slice ? j->remaining : slice;
    j->remaining -= us;
    esp_err_t err = radio_request(r, id, j->channels[j->index], c, us);
    if (err) {
        ESP_LOGW("scheduler", "radio=%d ch=%d start=%s", id, j->channels[j->index], esp_err_to_name(err));
        if (!s->owner) advance(id, esp_timer_get_time(), true);
        return 1;
    }
    worker.deadline = r->started + us + (id == RF_ED ? 100000 : 0);
    return 1;
}
static void scheduler(void *arg)
{
    TickType_t wait = portMAX_DELAY;
    for (;;) {
        operation_t op;
        if (xQueueReceive(commands, &op, wait)) {
            request.result = change(op);
            xSemaphoreGive(done);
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
        if (!clients) clients = xSemaphoreCreateMutex();
        if (!view) view = xSemaphoreCreateMutex();
        if (!done) done = xSemaphoreCreateBinary();
        if (!commands) commands = xQueueCreate(1, sizeof(operation_t));
        worker.radio.ops = &drivers;
        if (!clients || !view || !done || !commands ||
            xTaskCreate(scheduler, "radio", 10240, NULL, 6, NULL) != pdPASS)
            err = ESP_ERR_NO_MEM;
    }
    atomic_store(&initialized, !err);
    atomic_store(&initializing, false);
    return err;
}
static esp_err_t command(operation_t op, const probe_config_t *c, unsigned mask)
{
    if (!atomic_load(&initialized)) return ESP_ERR_INVALID_STATE;
    if (c) TRY(probe_validate(c));
    xSemaphoreTake(clients, portMAX_DELAY);
    if (c) request.config = *c;
    request.mask = mask;
    xQueueSend(commands, &op, portMAX_DELAY);
    xSemaphoreTake(done, portMAX_DELAY);
    esp_err_t result = request.result;
    xSemaphoreGive(clients);
    return result;
}
esp_err_t monitor_start_locked(const probe_config_t *c, unsigned mask)
{
    TRY(monitor_init());
    return command(START, c, mask);
}
esp_err_t monitor_commit_locked(const probe_config_t *c)
{
    if (!atomic_load(&initialized)) return ESP_OK;
    return c ? command(APPLY, c, 0) : monitor_stop();
}
esp_err_t monitor_apply(const probe_config_t *c) { return c ? probe_save(c) : ESP_ERR_INVALID_ARG; }
esp_err_t monitor_set_mask(unsigned mask)
{
    if (mask & ~MON_ALL) return ESP_ERR_INVALID_ARG;
    return mask ? command(SELECT_MASK, NULL, mask) : monitor_stop();
}
esp_err_t monitor_stop(void) { return command(STOP, NULL, 0); }
esp_err_t monitor_pause(void) { return command(PAUSE, NULL, 0); }
esp_err_t monitor_resume(void) { return command(RESUME, NULL, 0); }
esp_err_t monitor_status(monitor_status_t *out)
{
    if (!out) return ESP_ERR_INVALID_ARG;
    *out = (monitor_status_t){0};
    if (atomic_load(&initialized)) {
        xSemaphoreTake(view, portMAX_DELAY);
        *out = snapshot;
        out->transition_overdue = (out->phase == MON_STARTING || out->phase == MON_STOPPING) &&
                                  esp_timer_get_time() - transition_start > 1000000;
        xSemaphoreGive(view);
    }
    pipeline_status(out);
    return ESP_OK;
}
