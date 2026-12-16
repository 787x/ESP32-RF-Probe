#pragma once
#include "history_cache.h"

// The stop latch belongs to one cache and one scheduler plan. Only retry
// pre-commit failures. An accepted operation owns its ticket until terminal.
static inline void h_stop_request(h_store_t *s, h_cache_t *c)
{
    if (c->stop_requested || c->stop_sent)
        return;
    c->stop_requested = true;
    c->stop_epoch = s->plan;
    s->status.stop_state = H_STOP_PENDING;
    s->status.stop_plan = s->plan;
    s->status.stop_attempts = s->status.stop_ticket = 0;
    s->status.stop_result = ESP_ERR_NOT_FINISHED;
}
static inline bool h_stop_due(h_store_t *s, h_cache_t *c)
{
    history_status_t *st = &s->status;
    if (!c->stop_requested || st->stop_state == H_STOP_RUNNING)
        return false;
    if (!st->stopped || c->stop_epoch != s->plan) {
        st->stop_state = H_STOP_EXPIRED;
        st->stop_result = ESP_ERR_INVALID_STATE;
        c->stop_requested = false;
        c->stop_sent = true;
        return false;
    }
    if (s->now < c->stop_at)
        return false;
    st->stop_state = H_STOP_SUBMITTING;
    st->stop_ticket = 0;
    st->stop_attempts++;
    return true;
}
static inline void h_stop_result(h_store_t *s, h_cache_t *c, esp_err_t rc,
                                 uint32_t ticket, bool cancelled)
{
    history_status_t *st = &s->status;
    st->stop_result = rc;
    st->stop_ticket = ticket;
    if (ticket && !cancelled && (rc == ESP_ERR_NOT_FINISHED ||
        (rc == ESP_ERR_TIMEOUT && st->stop_state == H_STOP_SUBMITTING))) {
        st->stop_state = H_STOP_RUNNING;
        return;
    }
    if (!rc)
        st->stop_state = H_STOP_DONE;
    else if (c->stop_epoch != s->plan || !st->stopped)
        st->stop_state = H_STOP_EXPIRED;
    else if (st->stop_attempts < 12 && (cancelled || (!ticket &&
             (rc == ESP_ERR_INVALID_STATE || rc == ESP_ERR_TIMEOUT || rc == ESP_ERR_NO_MEM)))) {
        st->stop_state = cancelled ? H_STOP_CANCELLED : H_STOP_RETRY;
        unsigned shift = st->stop_attempts > 5 ? 4 : st->stop_attempts - 1;
        c->stop_at = s->now + (250000LL << shift);
        return;
    } else
        st->stop_state = H_STOP_FAILED;
    c->stop_requested = false;
    c->stop_sent = true;
}
