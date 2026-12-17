#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_rom_crc.h"
#include "lwip/sockets.h"
#include "management.h"
#include "mqtt_client.h"
#include "nvs.h"
#include <sys/param.h>
#include <time.h>

#define MAX_TARGETS 4
#define TARGETS_MAGIC 0x54475431u

typedef struct {
    bool used, enabled;
    char name[24];
    char url[161];
    char topic[65];
    char ack_topic[65];
    char token[65];
    uint16_t port;
    uint32_t timeout_ms, period_s, retry_s;
    uint8_t batch, format, source, client, ack_mode;
    uint16_t types;
    uint8_t protocol, band, channel;
} target_cfg_t;

typedef struct {
    uint32_t magic, crc;
    target_cfg_t items[MAX_TARGETS];
} targets_blob_t;

typedef struct {
    uint64_t sent_through, acked_through;
    uint32_t delivered, failures, retries;
    int64_t last_sent, next_at;
    esp_err_t last_error;
    bool reachable;
} target_rt_t;

static target_cfg_t targets[MAX_TARGETS];
static target_rt_t target_rt[MAX_TARGETS];
static bool targets_loaded;

static atomic_int mqtt_state;
static char mqtt_ack_buf[384];
static atomic_bool mqtt_ack_ready;

static void sync_primary_target(void) {
    if (!effective)
        return;
    target_cfg_t *t = &targets[0];
    t->used = true;
    if (!t->name[0])
        strcpy(t->name, "primary");
    t->enabled = effective->reporting.push != 0 && effective->target.url[0] != 0;
    strlcpy(t->url, effective->target.url, sizeof t->url);
    strlcpy(t->topic, effective->target.topic, sizeof t->topic);
    t->port = (uint16_t)effective->target.port;
    t->timeout_ms = effective->target.timeout_ms;
    t->period_s = effective->reporting.period_s;
    t->retry_s = effective->target.retry_s;
    t->batch = (uint8_t)effective->reporting.batch;
    t->format = (uint8_t)effective->reporting.format;
    t->source = effective->reporting.history ? 2 : 0;
    t->client = (uint8_t)effective->reporting.client;
    t->ack_mode = (uint8_t)effective->reporting.ack_mode;
}

static void targets_load(void) {
    if (targets_loaded)
        return;
    targets_loaded = true;
    targets_blob_t *blob = EXT(sizeof(*blob));
    if (blob) {
        nvs_handle_t h;
        if (!nvs_open("pr4", NVS_READONLY, &h)) {
            size_t len = sizeof(*blob);
            if (!nvs_get_blob(h, "targets", blob, &len) && len == sizeof(*blob) &&
                blob->magic == TARGETS_MAGIC &&
                esp_rom_crc32_le(0, (const uint8_t *)blob->items, sizeof blob->items) ==
                    blob->crc) {
                memcpy(targets, blob->items, sizeof targets);
            }
            nvs_close(h);
        }
        free(blob);
    }
    sync_primary_target();
}

static esp_err_t targets_save(void) {
    targets_blob_t *blob = EXT(sizeof(*blob));
    if (!blob)
        return ESP_ERR_NO_MEM;
    blob->magic = TARGETS_MAGIC;
    memcpy(blob->items, targets, sizeof blob->items);
    blob->crc = esp_rom_crc32_le(0, (const uint8_t *)blob->items, sizeof blob->items);
    nvs_handle_t h;
    esp_err_t e = nvs_open("pr4", NVS_READWRITE, &h);
    if (!e) {
        e = nvs_set_blob(h, "targets", blob, sizeof(*blob));
        if (!e)
            e = nvs_commit(h);
        nvs_close(h);
    }
    free(blob);
    return e;
}

static bool parse_ack_json(const char *body, uint64_t expected_gen, unsigned expected_client,
                           uint64_t max_through, uint64_t *out_through) {
    if (!body || !*body)
        return false;
    cJSON *root = cJSON_Parse(body);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return false;
    }
    cJSON *ack = ITEM(root, "ack");
    if (!cJSON_IsObject(ack))
        ack = root;
    uint64_t gen = 0, through = 0;
    uint32_t client = 99;
    const char *confirm = NULL;
    bool ok = opt_u64(ack, "generation", 0, &gen) && gen == expected_gen &&
              opt_u32(ack, "client", 99, 0, 3, &client) && client == expected_client &&
              ITEM(ack, "through") && opt_u64(ack, "through", 0, &through) && through > 0 &&
              through <= max_through && opt_str(ack, "confirm", "", &confirm) &&
              !strcmp(confirm, "DURABLE PREFIX");
    cJSON_Delete(root);
    if (ok)
        *out_through = through;
    return ok;
}

static void mqtt_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    if (id == MQTT_EVENT_CONNECTED)
        mqtt_state = 1;
    else if (id == MQTT_EVENT_PUBLISHED)
        mqtt_state = 2;
    else if (id == MQTT_EVENT_DATA) {
        esp_mqtt_event_handle_t ev = (esp_mqtt_event_handle_t)data;
        if (ev && ev->data && ev->data_len > 0 && ev->data_len < (int)sizeof(mqtt_ack_buf)) {
            memcpy(mqtt_ack_buf, ev->data, ev->data_len);
            mqtt_ack_buf[ev->data_len] = 0;
            mqtt_ack_ready = true;
        }
    } else if (id == MQTT_EVENT_ERROR)
        mqtt_state = -1;
}

static const char *content_type_for_format(uint8_t fmt) {
    switch (fmt) {
    case 0:
        return "application/octet-stream";
    case 1:
        return "application/cbor";
    case 3:
        return "text/csv";
    default:
        return "application/json";
    }
}

static esp_err_t deliver_target(const target_cfg_t *t, const char *data, int n, uint8_t fmt,
                                uint64_t gen, char *resp_buf, size_t resp_cap) {
    if (resp_buf && resp_cap)
        resp_buf[0] = 0;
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
                                        .timeout_ms = (int)t->timeout_ms,
                                        .disable_auto_redirect = true,
                                        .crt_bundle_attach = esp_crt_bundle_attach};
        esp_http_client_handle_t client = esp_http_client_init(&cfg);
        if (!client)
            return ESP_ERR_NO_MEM;
        esp_err_t e = esp_http_client_set_header(client, "Content-Type", content_type_for_format(fmt));
        if (!e && effective)
            e = esp_http_client_set_header(client, "X-Probe-Device", effective->system.name);
        if (!e && gen) {
            char gbuf[24], cbuf[8];
            snprintf(gbuf, sizeof gbuf, "%llu", (unsigned long long)gen);
            snprintf(cbuf, sizeof cbuf, "%u", (unsigned)t->client);
            esp_http_client_set_header(client, "X-Probe-Generation", gbuf);
            esp_http_client_set_header(client, "X-Probe-Client", cbuf);
        }
        if (!e && t->token[0]) {
            char auth[80];
            snprintf(auth, sizeof auth, "Bearer %s", t->token);
            e = esp_http_client_set_header(client, "Authorization", auth);
        }
        if (!e)
            e = esp_http_client_open(client, n);
        if (!e) {
            int w = esp_http_client_write(client, data, n);
            if (w != n)
                e = ESP_FAIL;
        }
        if (!e) {
            int content_len = esp_http_client_fetch_headers(client);
            int status_code = esp_http_client_get_status_code(client);
            if (resp_buf && resp_cap > 1) {
                int to_read = (int)MIN((size_t)(resp_cap - 1),
                                       content_len > 0 ? (size_t)content_len : resp_cap - 1);
                int r = esp_http_client_read(client, resp_buf, to_read);
                if (r > 0)
                    resp_buf[r] = 0;
            }
            if (status_code / 100 != 2)
                e = ESP_FAIL;
        }
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return e;
    }
    if (strncmp(t->url, "mqtt://", 7) && strncmp(t->url, "mqtts://", 8))
        return ESP_ERR_NOT_SUPPORTED;
    esp_mqtt_client_config_t cfg = {.broker.address.uri = t->url,
                                    .broker.verification.crt_bundle_attach = esp_crt_bundle_attach,
                                    .network.timeout_ms = (int)t->timeout_ms,
                                    .network.disable_auto_reconnect = true};
    if (t->token[0]) {
        cfg.credentials.username = effective ? effective->system.name : "probe";
        cfg.credentials.authentication.password = t->token;
    }
    esp_mqtt_client_handle_t client = esp_mqtt_client_init(&cfg);
    if (!client)
        return ESP_ERR_NO_MEM;
    mqtt_state = 0;
    mqtt_ack_ready = false;
    mqtt_ack_buf[0] = 0;
    esp_err_t e = esp_mqtt_client_register_event(client, ESP_EVENT_ANY_ID, mqtt_event, NULL);
    if (!e)
        e = esp_mqtt_client_start(client);
    int64_t deadline = NOW + t->timeout_ms;
    while (!e && !mqtt_state && NOW < deadline)
        vTaskDelay(1);
    if (!e && mqtt_state == 1 && t->ack_mode && t->ack_topic[0])
        esp_mqtt_client_subscribe(client, t->ack_topic, 1);
    if (!e && (mqtt_state != 1 || esp_mqtt_client_publish(client, t->topic, data, n, 1, 0) < 0))
        e = ESP_FAIL;
    while (!e && mqtt_state == 1 && NOW < deadline)
        vTaskDelay(1);
    if (!e && mqtt_state != 2)
        e = ESP_ERR_TIMEOUT;
    // Brief window to catch an immediate MQTT durable ACK reply if configured.
    if (!e && t->ack_mode && t->ack_topic[0] && resp_buf && resp_cap) {
        int64_t ack_end = MIN(deadline, NOW + 400);
        while (!mqtt_ack_ready && NOW < ack_end)
            vTaskDelay(1);
        if (mqtt_ack_ready)
            strlcpy(resp_buf, mqtt_ack_buf, resp_cap);
    }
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

static esp_err_t sync_batch(const target_cfg_t *t, target_rt_t *rt, history_status_t *h) {
    if (h->index_state != H_INDEX_COMPLETE)
        return ESP_ERR_INVALID_STATE;
    if (!strncmp(t->url, "udp://", 6))
        return ESP_ERR_NOT_SUPPORTED;
    bool filtered = t->types || t->protocol || t->band || t->channel;
    history_filter_t f = {.types = t->types,
                          .protocol = t->protocol,
                          .band = t->band,
                          .channel = t->channel};
    uint64_t start_after = MAX(h->ack[t->client], rt->sent_through);
    if (rt->sent_through > h->high_id)
        start_after = h->ack[t->client];
    history_cursor_t cursor = {.generation = h->generation, .after = start_after};
    payload_t *p = EXT(sizeof(*p));
    if (!p)
        return ESP_ERR_NO_MEM;
    char resp[384];
    int64_t end = NOW + t->timeout_ms * 2LL;
    esp_err_t result = ESP_OK;
    uint64_t pending_ack = 0;
    uint8_t fmt = t->format <= 3 ? t->format : 2;
    unsigned batch = t->batch ? t->batch : 4;
    for (unsigned i = 0; i < batch && NOW < end; i++) {
        p->used = 0;
        history_result_t rc = history_export(&f, &cursor, fmt, 512, collect, p);
        if (rc == H_END)
            break;
        if (rc == H_MORE)
            continue;
        if (rc != H_RECORD && rc != H_GAP) {
            result = ESP_ERR_INVALID_STATE;
            break;
        }
        p->data[p->used] = 0;
        result = deliver_target(t, p->data, (int)p->used, fmt, h->generation, resp, sizeof resp);
        if (result)
            break;
        rt->reachable = true;
        if (rc == H_GAP) {
            result = ESP_ERR_NOT_FOUND;
            break;
        }
        rt->sent_through = cursor.after;
        rt->delivered++;
        // Only explicit receiver durable-prefix confirmation advances cumulative ACK,
        // and never for filtered queries.
        if (t->ack_mode && !filtered) {
            uint64_t acked = 0;
            if (parse_ack_json(resp, h->generation, t->client, rt->sent_through, &acked) &&
                acked > pending_ack)
                pending_ack = acked;
        }
    }
    free(p);
    if (pending_ack > h->ack[t->client]) {
        if (history_ack(h->generation, t->client, pending_ack) == ESP_OK)
            rt->acked_through = pending_ack;
    }
    return result;
}

static esp_err_t run_one_target(int idx) {
    targets_load();
    sync_primary_target();
    if (idx < 0 || idx >= MAX_TARGETS || !targets[idx].used || !targets[idx].url[0])
        return ESP_ERR_INVALID_ARG;
    if (!online || updating)
        return ESP_ERR_INVALID_STATE;
    const target_cfg_t *t = &targets[idx];
    target_rt_t *rt = &target_rt[idx];
    monitor_status_t m;
    monitor_status(&m);
    history_status_t h;
    esp_err_t he = history_status(&h);
    esp_err_t e;
    if (t->source == 2) {
        if (he)
            e = he;
        else
            e = sync_batch(t, rt, &h);
    } else {
        char data[512];
        int n;
        if (t->source == 1) {
            n = snprintf(data, sizeof data,
                         "{\"v\":1,\"device\":\"%s\",\"us\":\"%lld\",\"session\":%lu,\"phase\":%u,"
                         "\"mask\":%u,\"ch\":%u,\"rx\":[%lu,%lu,%lu,%lu],\"used\":%lu,"
                         "\"writable\":%lu,\"pending\":%lu,\"index\":%u,\"lost\":%lu,"
                         "\"internal\":%u}",
                         effective ? effective->system.name : "probe", esp_timer_get_time(),
                         (unsigned long)m.session, m.phase, m.mask, m.channel,
                         (unsigned long)m.counts[1].received, (unsigned long)m.counts[2].received,
                         (unsigned long)m.counts[3].received, (unsigned long)m.counts[4].received,
                         he ? 0UL : (unsigned long)h.occupied, he ? 0UL : (unsigned long)h.writable,
                         he ? 0UL : (unsigned long)h.pending, he ? 0U : h.index_state,
                         (unsigned long)m.subscriber_drops,
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        } else {
            n = snprintf(data, sizeof data,
                         "{\"v\":1,\"device\":\"%s\",\"us\":\"%lld\",\"session\":%lu,\"phase\":%u,"
                         "\"rx\":[%lu,%lu,%lu],\"pending\":%lu,\"index\":%u,\"lost\":%lu}",
                         effective ? effective->system.name : "probe", esp_timer_get_time(),
                         (unsigned long)m.session, m.phase, (unsigned long)m.counts[1].received,
                         (unsigned long)m.counts[2].received, (unsigned long)m.counts[3].received,
                         he ? 0UL : (unsigned long)h.pending, he ? 0U : h.index_state,
                         (unsigned long)m.subscriber_drops);
        }
        e = deliver_target(t, data, n, 2, 0, NULL, 0);
        if (!e) {
            rt->delivered++;
            rt->reachable = true;
        }
    }
    rt->last_error = e;
    if (!e) {
        rt->last_sent = NOW;
        rt->retries = 0;
        rt->next_at = NOW + (int64_t)(t->period_s ?: 60) * 1000LL;
    } else {
        rt->failures++;
        rt->retries++;
        rt->reachable = false;
        unsigned shift = MIN(rt->retries - 1, 4U);
        rt->next_at = NOW + (int64_t)(t->retry_s ?: 30) * 1000LL * (1 << shift);
    }
    return e;
}

esp_err_t report_execute(int target_index, cJSON *out) {
    targets_load();
    sync_primary_target();
    if (target_index >= 0) {
        esp_err_t e = run_one_target(target_index);
        if (out) {
            NUM(out, "target", target_index);
            BIG(out, "sentThrough", target_rt[target_index].sent_through);
            BIG(out, "ackedThrough", target_rt[target_index].acked_through);
            NUM(out, "delivered", target_rt[target_index].delivered);
        }
        return e;
    }
    // target_index < 0: run all enabled targets (or target 0 if explicitly triggered)
    esp_err_t first_err = ESP_OK;
    bool ran = false;
    for (int i = 0; i < MAX_TARGETS; i++) {
        if (!targets[i].used || !targets[i].url[0])
            continue;
        if (!targets[i].enabled && i != 0)
            continue;
        if (i == 0 && !targets[0].url[0])
            continue;
        ran = true;
        esp_err_t e = run_one_target(i);
        if (e && !first_err)
            first_err = e;
    }
    return ran ? first_err : ESP_ERR_INVALID_STATE;
}

void report_tick(void) {
    if (!config_operational() || ota_mutating_blocked() || !online || restart_at || io_busy())
        return;
    targets_load();
    sync_primary_target();
    for (int i = 0; i < MAX_TARGETS; i++) {
        if (targets[i].used && targets[i].enabled && targets[i].url[0] &&
            NOW >= target_rt[i].next_at) {
            if (io_post_report(i)) {
                // Prevent duplicate enqueue while io_worker executes.
                target_rt[i].next_at = NOW + (int64_t)(targets[i].retry_s ?: 30) * 1000LL;
                break;
            }
        }
    }
}

void delivery_info(cJSON *o) {
    targets_load();
    sync_primary_target();
    BIG(o, "sentThrough", target_rt[0].sent_through);
    BIG(o, "ackedThrough", target_rt[0].acked_through);
    NUM(o, "delivered", target_rt[0].delivered);
    NUM(o, "targetReachable", target_rt[0].reachable);
    NUM(o, "reportError", target_rt[0].last_error);
    BIG(o, "lastSent", target_rt[0].last_sent);
    BIG(o, "reportAt", target_rt[0].next_at);
}

static bool valid_target_url(const char *url) {
    if (!url || !*url)
        return false;
    if (strncmp(url, "udp://", 6) && strncmp(url, "http://", 7) && strncmp(url, "https://", 8) &&
        strncmp(url, "mqtt://", 7) && strncmp(url, "mqtts://", 8))
        return false;
    const char *sep = strstr(url, "://");
    return sep && sep[3] && !strchr(url, ' ') && !strpbrk(url, "@?#");
}

esp_err_t report_command(const char *cmd, cJSON *p, cJSON *out) {
    targets_load();
    sync_primary_target();
    if (IS("targets.list")) {
        cJSON *arr = cJSON_AddArrayToObject(out, "targets");
        if (!arr)
            return ESP_ERR_NO_MEM;
        for (int i = 0; i < MAX_TARGETS; i++) {
            const target_cfg_t *t = &targets[i];
            const target_rt_t *rt = &target_rt[i];
            if (!t->used)
                continue;
            cJSON *r = cJSON_CreateObject();
            if (!r || !cJSON_AddItemToArray(arr, r)) {
                cJSON_Delete(r);
                return ESP_ERR_NO_MEM;
            }
            NUM(r, "id", i);
            NUM(r, "enabled", t->enabled);
            STR(r, "name", t->name);
            STR(r, "url", t->url);
            STR(r, "topic", t->topic);
            STR(r, "ackTopic", t->ack_topic);
            NUM(r, "hasToken", t->token[0] != 0);
            NUM(r, "port", t->port);
            NUM(r, "timeoutMs", t->timeout_ms);
            NUM(r, "periodS", t->period_s);
            NUM(r, "retryS", t->retry_s);
            NUM(r, "batch", t->batch);
            NUM(r, "format", t->format);
            NUM(r, "source", t->source);
            NUM(r, "client", t->client);
            NUM(r, "ackMode", t->ack_mode);
            NUM(r, "types", t->types);
            NUM(r, "protocol", t->protocol);
            NUM(r, "band", t->band);
            NUM(r, "channel", t->channel);
            BIG(r, "sentThrough", rt->sent_through);
            BIG(r, "ackedThrough", rt->acked_through);
            NUM(r, "delivered", rt->delivered);
            NUM(r, "failures", rt->failures);
            NUM(r, "reachable", rt->reachable);
            NUM(r, "lastError", rt->last_error);
        }
        return ESP_OK;
    }
    if (updating || pending_verification() || upgrade_selected())
        return ESP_ERR_INVALID_STATE;
    if (IS("targets.delete")) {
        uint32_t id = 0;
        if (!ITEM(p, "id") || !opt_u32(p, "id", 0, 1, MAX_TARGETS - 1, &id))
            return ESP_ERR_INVALID_ARG;
        memset(&targets[id], 0, sizeof targets[id]);
        memset(&target_rt[id], 0, sizeof target_rt[id]);
        return targets_save();
    }
    if (IS("targets.set")) {
        uint32_t id = 0;
        if (!ITEM(p, "id") || !opt_u32(p, "id", 0, 1, MAX_TARGETS - 1, &id))
            return ESP_ERR_INVALID_ARG;
        target_cfg_t next = targets[id];
        if (!next.used) {
            next = (target_cfg_t){.used = true,
                                  .port = 9010,
                                  .timeout_ms = 3000,
                                  .period_s = 60,
                                  .retry_s = 30,
                                  .batch = 4,
                                  .format = 2,
                                  .source = 0,
                                  .client = (uint8_t)(id % 4),
                                  .ack_mode = 1};
            snprintf(next.name, sizeof next.name, "target-%u", (unsigned)id);
            strcpy(next.topic, "probe/status");
        }
        bool en = next.enabled;
        const char *name = next.name, *url = next.url, *topic = next.topic,
                   *ack_topic = next.ack_topic, *token = NULL;
        uint32_t port = next.port, timeout_ms = next.timeout_ms, period_s = next.period_s,
                 retry_s = next.retry_s, batch = next.batch, fmt = next.format,
                 source = next.source, client = next.client, ack_mode = next.ack_mode,
                 types = next.types, proto = next.protocol, band = next.band, ch = next.channel;
        if (!opt_bool(p, "enabled", en, &en) || !opt_str(p, "name", name, &name) ||
            !opt_str(p, "url", url, &url) || !opt_str(p, "topic", topic, &topic) ||
            !opt_str(p, "ackTopic", ack_topic, &ack_topic) ||
            !opt_u32(p, "port", port, 1, 65535, &port) ||
            !opt_u32(p, "timeoutMs", timeout_ms, 500, 30000, &timeout_ms) ||
            !opt_u32(p, "periodS", period_s, 1, 86400, &period_s) ||
            !opt_u32(p, "retryS", retry_s, 1, 3600, &retry_s) ||
            !opt_u32(p, "batch", batch, 1, 32, &batch) ||
            !opt_u32(p, "format", fmt, 0, 3, &fmt) ||
            !opt_u32(p, "source", source, 0, 2, &source) ||
            !opt_u32(p, "client", client, 0, 3, &client) ||
            !opt_u32(p, "ackMode", ack_mode, 0, 1, &ack_mode) ||
            !opt_u32(p, "types", types, 0, 4095, &types) ||
            !opt_u32(p, "protocol", proto, 0, 4, &proto) ||
            !opt_u32(p, "band", band, 0, 24, &band) || (band && band != 5 && band != 24) ||
            !opt_u32(p, "channel", ch, 0, 177, &ch))
            return ESP_ERR_INVALID_ARG;
        if (ITEM(p, "token") && !opt_str(p, "token", "", &token))
            return ESP_ERR_INVALID_ARG;
        if (!valid_target_url(url) || (source == 2 && !strncmp(url, "udp://", 6)))
            return ESP_ERR_INVALID_ARG;
        if (strlen(name) >= sizeof next.name || strlen(url) >= sizeof next.url ||
            strlen(topic) >= sizeof next.topic || strlen(ack_topic) >= sizeof next.ack_topic)
            return ESP_ERR_INVALID_SIZE;
        next.used = true;
        next.enabled = en;
        strcpy(next.name, name);
        strcpy(next.url, url);
        strcpy(next.topic, topic);
        strcpy(next.ack_topic, ack_topic);
        if (token) {
            if (strlen(token) >= sizeof next.token)
                return ESP_ERR_INVALID_SIZE;
            strcpy(next.token, token);
        }
        next.port = (uint16_t)port;
        next.timeout_ms = timeout_ms;
        next.period_s = period_s;
        next.retry_s = retry_s;
        next.batch = (uint8_t)batch;
        next.format = (uint8_t)fmt;
        next.source = (uint8_t)source;
        next.client = (uint8_t)client;
        next.ack_mode = (uint8_t)ack_mode;
        next.types = (uint16_t)types;
        next.protocol = (uint8_t)proto;
        next.band = (uint8_t)band;
        next.channel = (uint8_t)ch;
        targets[id] = next;
        target_rt[id].next_at = 0;
        return targets_save();
    }
    return ESP_ERR_NOT_SUPPORTED;
}
