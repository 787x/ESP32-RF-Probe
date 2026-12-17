#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "lwip/sockets.h"
#include "management.h"
#include "mqtt_client.h"
#include "nvs.h"
#include <time.h>

static atomic_int mqtt_state;
static void mqtt_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    if (id == MQTT_EVENT_CONNECTED)
        mqtt_state = 1;
    if (id == MQTT_EVENT_PUBLISHED)
        mqtt_state = 2;
    if (id == MQTT_EVENT_ERROR)
        mqtt_state = -1;
}
static esp_err_t deliver(const char *data, int n) {
    const typeof(effective->target) *t = &effective->target;
    if (!strncmp(t->url, "udp://", 6)) {
        struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(t->port)};
        if (!inet_aton(t->url + 6, &to.sin_addr))
            return ESP_ERR_INVALID_ARG;
        int fd = socket(AF_INET, SOCK_DGRAM, 0);
        if (fd < 0)
            return ESP_FAIL;
        int yes = 1;
        setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &yes, sizeof yes);
        int sent = sendto(fd, data, n, MSG_DONTWAIT, (struct sockaddr *)&to, sizeof to);
        close(fd);
        return sent == n ? ESP_OK : ESP_FAIL;
    }
    if (!memory_available(!strncmp(t->url, "mqtt", 4) ? 19000 : 9500))
        return ESP_ERR_NO_MEM;
    if (!strncmp(t->url, "http://", 7) || !strncmp(t->url, "https://", 8)) {
        esp_http_client_config_t cfg = {.url = t->url,
                                        .method = HTTP_METHOD_POST,
                                        .timeout_ms = t->timeout_ms,
                                        .disable_auto_redirect = true,
                                        .crt_bundle_attach = esp_crt_bundle_attach};
        esp_http_client_handle_t client = esp_http_client_init(&cfg);
        if (!client)
            return ESP_ERR_NO_MEM;
        esp_err_t e = esp_http_client_set_header(client, "Content-Type", "application/json");
        if (!e)
            e = esp_http_client_set_post_field(client, data, n);
        if (!e)
            e = esp_http_client_perform(client);
        if (!e && esp_http_client_get_status_code(client) / 100 != 2)
            e = ESP_FAIL;
        esp_http_client_cleanup(client);
        return e;
    }
    if (strncmp(t->url, "mqtt://", 7) && strncmp(t->url, "mqtts://", 8))
        return ESP_ERR_NOT_SUPPORTED;
    esp_mqtt_client_config_t cfg = {.broker.address.uri = t->url,
                                    .broker.verification.crt_bundle_attach = esp_crt_bundle_attach,
                                    .network.timeout_ms = t->timeout_ms,
                                    .network.disable_auto_reconnect = true};
    esp_mqtt_client_handle_t client = esp_mqtt_client_init(&cfg);
    if (!client)
        return ESP_ERR_NO_MEM;
    mqtt_state = 0;
    esp_err_t e = esp_mqtt_client_register_event(client, ESP_EVENT_ANY_ID, mqtt_event, NULL);
    if (!e)
        e = esp_mqtt_client_start(client);
    int64_t deadline = NOW + t->timeout_ms;
    while (!e && !mqtt_state && NOW < deadline)
        vTaskDelay(1);
    if (!e && (mqtt_state != 1 || esp_mqtt_client_publish(client, t->topic, data, n, 1, 0) < 0))
        e = ESP_FAIL;
    while (!e && mqtt_state == 1 && NOW < deadline)
        vTaskDelay(1);
    if (!e && mqtt_state != 2)
        e = ESP_ERR_TIMEOUT;
    esp_mqtt_client_destroy(client);
    return e;
}

typedef struct {
    char data[12288];
    size_t used;
} payload_t;
static bool collect(void *ctx, const void *data, size_t n) {
    payload_t *p = ctx;
    if (n >= sizeof p->data - p->used)
        return false;
    memcpy(p->data + p->used, data, n);
    p->used += n;
    return true;
}
static uint64_t sent_through;
static unsigned delivered;
void delivery_info(cJSON *o) {
    BIG(o, "sentThrough", sent_through);
    NUM(o, "delivered", delivered);
}
static esp_err_t sync_batch(history_status_t *h) {
    if (h->index_state != H_INDEX_COMPLETE)
        return ESP_ERR_INVALID_STATE;
    const typeof(effective->reporting) *r = &effective->reporting;
    history_cursor_t cursor = {.generation = h->generation, .after = h->ack[r->client]};
    payload_t *p = EXT(sizeof(*p));
    if (!p)
        return ESP_ERR_NO_MEM;
    int64_t end = NOW + effective->target.timeout_ms;
    esp_err_t result = ESP_OK;
    delivered = 0;
    for (unsigned i = 0; i < r->batch && NOW < end; i++) {
        p->used = 0;
        history_result_t rc =
            history_export(&(history_filter_t){0}, &cursor, H_JSONL, 512, collect, p);
        if (rc == H_END)
            break;
        if (rc == H_MORE)
            continue;
        if (rc != H_RECORD && rc != H_GAP) {
            result = ESP_ERR_INVALID_STATE;
            break;
        }
        p->data[p->used] = 0;
        result = deliver(p->data, p->used);
        if (result)
            break;
        if (rc == H_GAP) {
            result = ESP_ERR_NOT_FOUND;
            break;
        }
        sent_through = cursor.after;
        delivered++;
    }
    free(p);
    return result;
}
esp_err_t send_status(void) {

    if (!online || updating)
        return ESP_ERR_INVALID_STATE;
    monitor_status_t m;
    monitor_status(&m);
    history_status_t h;
    CHECK_RPC(history_status(&h));
    if (effective->reporting.history)
        return sync_batch(&h);
    char data[384];
    int n = snprintf(data, sizeof data,
                     "{\"v\":1,\"us\":\"%lld\",\"session\":%lu,\"phase\":%u,\"rx\":[%lu,%lu,%"
                     "lu],\"pending\":%lu,\"index\":%u,\"lost\":%lu}",
                     esp_timer_get_time(), (unsigned long)m.session, m.phase,
                     (unsigned long)m.counts[1].received, (unsigned long)m.counts[2].received,
                     (unsigned long)m.counts[3].received, (unsigned long)h.pending, h.index_state,
                     (unsigned long)m.subscriber_drops);
    return deliver(data, n);
}
