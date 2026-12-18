#include "radio.h"
#include <stdatomic.h>
static atomic_int grant;
radio_grant_t radio_current(void){return atomic_load(&grant);}
esp_err_t radio_grant(radio_grant_t next)
{
    monitor_status_t s;
    if(monitor_status(&s)!=ESP_OK || (next==RF_BEACON && s.phase!=MON_IDLE)||s.owner||s.command.state==CMD_EXECUTING||
       s.command.state==CMD_PENDING||s.command.state==CMD_CANCEL_REQUESTED||
       (s.phase!=MON_IDLE&&s.phase!=MON_PAUSED))return ESP_ERR_INVALID_STATE;
    atomic_store(&grant,next);
    return ESP_OK;
}
// Single writer: the scheduler worker. Never hold the status lock across SDK calls.
rf_id_t radio_pick(radio_t *r, const bool ready[], const unsigned weights[])
{
    if (r->credit && ready[r->cursor]) {
        r->credit--;
        return r->cursor;
    }
    r->credit = 0;
    for (int i = 1; i < RF_COUNT; i++) {
        r->cursor = r->cursor % (RF_COUNT - 1) + 1;
        if (ready[r->cursor]) {
            r->credit = weights[r->cursor] - 1;
            return r->cursor;
        }
    }
    return RF_NONE;
}
esp_err_t radio_release(radio_t *r, int64_t completion)
{
    monitor_status_t *s = &r->status;
    rf_id_t id = s->owner;
    if (!id) return ESP_OK;
    radio_metrics_t *m = &s->radio[id];
    int64_t start = r->ops->now();
    if (s->phase == MON_ACTIVE) {
        int64_t until = completion ? completion : start;
        if (until > r->started) m->actual_us += until - r->started;
    }
    s->active_until = s->phase == MON_ACTIVE ? (completion ? completion : start) : 0;
    s->phase = MON_STOPPING;
    r->ops->publish(s);
    esp_err_t err = r->ops->end(id);
    int64_t elapsed = r->ops->now() - start;
    m->shutdown_us += elapsed;
    if (elapsed > 1000000 || err == ESP_ERR_TIMEOUT) m->timeouts++;
    if (err) {
        m->stop_errors++;
        m->error = err;
        s->phase = MON_FAULT;
    } else {
        s->owner = RF_NONE;
        s->channel = 0;
        s->phase = MON_READY;
    }
    r->ops->publish(s);
    return err;
}
esp_err_t radio_request(radio_t *r, rf_id_t id, uint8_t ch, const probe_config_t *c, unsigned us)
{
    monitor_status_t *s = &r->status;
    radio_grant_t g=radio_current();
    if(g!=RF_MONITOR && !(g==RF_HOME && id==RF_WIFI))return ESP_ERR_INVALID_STATE;
    if (s->owner || id <= RF_NONE || id >= RF_COUNT || s->phase != MON_READY)
        return ESP_ERR_INVALID_STATE;
    radio_metrics_t *m = &s->radio[id];
    s->owner = id;
    s->channel = ch;
    s->phase = MON_STARTING;
    m->planned_us += us;
    r->ops->publish(s);
    int64_t now = r->ops->now();
    esp_err_t err = r->ops->begin(id, ch, c);
    r->started = r->ops->now();
    m->startup_us += r->started - now;
    if (r->started - now > 1000000 || err == ESP_ERR_TIMEOUT) m->timeouts++;
    m->error = err;
    if (err) {
        m->start_errors++;

        radio_release(r, 0);
        return err;
    }
    m->switches++;
    s->active_since = r->started;
    s->phase = MON_ACTIVE;
    r->ops->publish(s);
    return ESP_OK;
}
