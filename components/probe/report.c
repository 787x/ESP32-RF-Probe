#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_rom_crc.h"
#include "lwip/sockets.h"
#include "management.h"
#include "mqtt_client.h"
#include "plans.h"
#include <sys/param.h>
#include <time.h>
#include "esp_mac.h"
#include "esp_random.h"
#include "mbedtls/sha256.h"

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
    uint64_t generation, sent_through, confirmed, acked_through, gap, query;
    esp_err_t ack_error;
    uint32_t delivered, failures, retries;
    int64_t last_sent, next_at;
    esp_err_t last_error;
    bool reachable;
} target_rt_t;

static target_cfg_t targets[MAX_TARGETS];
static target_rt_t target_rt[MAX_TARGETS];
static plan_state_t targets_state;
static uint32_t targets_crc;

// Control publishes an immutable configuration lease. Progress is private to
// the worker until its completion mailbox is consumed by the control task.
static target_rt_t work[MAX_TARGETS];
static char device[13], transaction[33];
static esp_err_t prepared;
static void nonce(void) {
    uint8_t v[16];
    esp_fill_random(v, sizeof v);
    for (int i = 0; i < 16; i++)
        sprintf(transaction + 2 * i, "%02x", v[i]);
}

static void sync_primary_target(void) {
    if (!effective)
        return;
    target_cfg_t *t = &targets[0];
    target_cfg_t old = *t;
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
    if (memcmp(&old, t, sizeof old))
        memset(target_rt, 0, sizeof *target_rt);
}

static esp_err_t load_error;
static int64_t retry_load;
static esp_err_t targets_load(void) {
    if (targets_state == PLAN_LOADED)
        return ESP_OK;
    if (NOW < retry_load)
        return load_error;
    retry_load = NOW + 5000;
    bool changed = false;
    load_error = reload_plan("targets", TARGETS_MAGIC, targets, sizeof targets, &targets_state,
                             &targets_crc, &changed);
    if (load_error)
        return load_error;
    if (changed)
        memset(target_rt, 0, sizeof target_rt);
    sync_primary_target();
    return ESP_OK;
}

esp_err_t targets_ensure_loaded(void) {
    if (targets_state == PLAN_LOADED)
        return ESP_OK;
    retry_load = 0;
    return targets_load();
}

static esp_err_t publish_target(unsigned id, const target_cfg_t *next) {
    esp_err_t e = save_plan("targets", TARGETS_MAGIC, targets, sizeof targets, id, next,
                            sizeof *next, &targets_state, &targets_crc);
    if (targets_state != PLAN_LOADED)
        load_error = e;
    if (!e)
        memset(&target_rt[id], 0, sizeof target_rt[id]);
    return e;
}

esp_err_t report_validate_primary(const probe_config_t *c) {
    if (!c)
        return ESP_ERR_INVALID_ARG;
    if (c->reporting.history && !strncmp(c->target.url, "udp://", 6))
        return ESP_ERR_INVALID_ARG;
    if (c->reporting.push && c->reporting.history && c->reporting.ack_mode && c->target.url[0]) {
        if (strncmp(c->target.url, "https://", 8) && strncmp(c->target.url, "mqtts://", 8))
            return ESP_ERR_NOT_SUPPORTED;
        if (targets_state != PLAN_LOADED) {
            if (io_busy())
                return ESP_ERR_INVALID_STATE;
            CHECK_RPC(targets_ensure_loaded());
        }
        if (targets[0].types || targets[0].protocol || targets[0].band || targets[0].channel)
            return ESP_ERR_NOT_SUPPORTED;
        if (!strncmp(c->target.url, "mqtts://", 8) &&
            (!targets[0].ack_topic[0] || strpbrk(targets[0].ack_topic, "#+")))
            return ESP_ERR_NOT_SUPPORTED;
    }
    return ESP_OK;
}

void report_prepare(void) {
    prepared = targets_load();
    if (prepared)
        return;
    sync_primary_target();
    memcpy(work, target_rt, sizeof work);
    uint8_t mac[6];
    prepared = esp_efuse_mac_get_default(mac);
    if (!prepared)
        for (unsigned i = 0; i < 6; i++)
            sprintf(device + 2 * i, "%02x", mac[i]);
}
void report_complete(void) {
    if (!prepared)
        memcpy(target_rt, work, sizeof work);
}

static bool parse_ack_json(const char *body, uint64_t generation, unsigned client, uint64_t id) {
    if (!body || !*body || strstr(body, "\\u0000"))
        return false;
    cJSON *root = cJSON_ParseWithOpts(body, NULL, true);
    cJSON *ack = ITEM(root, "ack");
    uint64_t g = 0, n = 0;
    bool ok = cJSON_IsObject(ack) && !strcmp(str(ack, "device"), device) &&
              !strcmp(str(ack, "tx"), transaction) && number(ack, "client", 99) == client &&
              decimal(str(ack, "generation"), &g) && g == generation &&
              decimal(str(ack, "through"), &n) && n == id &&
              !strcmp(str(ack, "confirm"), "DURABLE PREFIX");
    cJSON *v;
    cJSON_ArrayForEach(v, root) if (v != ITEM(root, v->string)) ok = false;
    cJSON_ArrayForEach(v, ack) if (v != ITEM(ack, v->string)) ok = false;
    cJSON_Delete(root);
    return ok;
}

static bool parse_migrate_json(const char *body, uint64_t generation, unsigned client,
                               uint64_t expected_through) {
    if (!body || !*body || strstr(body, "\\u0000"))
        return false;
    cJSON *root = cJSON_ParseWithOpts(body, NULL, true);
    cJSON *ack = ITEM(root, "ack");
    uint64_t g = 0, n = 0;
    bool ok = cJSON_IsObject(ack) && !strcmp(str(ack, "device"), device) &&
              !strcmp(str(ack, "tx"), transaction) && number(ack, "client", 99) == client &&
              decimal(str(ack, "generation"), &g) && g == generation &&
              decimal(str(ack, "through"), &n) && n >= expected_through &&
              !strcmp(str(ack, "confirm"), "MIGRATE PREFIX");
    cJSON *v;
    cJSON_ArrayForEach(v, root) if (v != ITEM(root, v->string)) ok = false;
    cJSON_ArrayForEach(v, ack) if (v != ITEM(ack, v->string)) ok = false;
    cJSON_Delete(root);
    return ok;
}

typedef struct {
    const char *topic;
    atomic_int connected, sub, pub;
    QueueHandle_t replies;
    int used, total;
    char data[384];
} mqtt_rx_t;
static void mqtt_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    mqtt_rx_t *r = arg;
    esp_mqtt_event_handle_t ev = data;
    if (id == MQTT_EVENT_CONNECTED)
        r->connected = 1;
    if (id == MQTT_EVENT_ERROR || id == MQTT_EVENT_DISCONNECTED)
        r->connected = -1;
    if (id == MQTT_EVENT_SUBSCRIBED)
        r->sub = ev->data_len && (uint8_t)ev->data[0] >= 128 ? -1 : ev->msg_id;
    if (id == MQTT_EVENT_PUBLISHED)
        r->pub = ev->msg_id;
    if (id != MQTT_EVENT_DATA || !r->replies)
        return;
    if (!ev->current_data_offset) {
        r->used = r->total = 0;
        if (!ev->topic || ev->topic_len != (int)strlen(r->topic) ||
            memcmp(ev->topic, r->topic, ev->topic_len) || ev->retain || ev->total_data_len <= 0 ||
            ev->total_data_len >= (int)sizeof r->data)
            return;
        r->total = ev->total_data_len;
    }
    if (!r->total || ev->total_data_len != r->total || ev->current_data_offset != r->used ||
        ev->data_len <= 0 || ev->data_len > r->total - r->used ||
        memchr(ev->data, 0, ev->data_len)) {
        r->total = 0;
        return;
    }
    memcpy(r->data + r->used, ev->data, ev->data_len);
    r->used += ev->data_len;
    if (r->used == r->total) {
        r->data[r->used] = 0;
        xQueueSend(r->replies, r->data, 0);
        r->total = 0;
    }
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
                                uint64_t gen, uint64_t record, char *resp_buf, size_t resp_cap) {
    nonce();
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
        esp_err_t e =
            esp_http_client_set_header(client, "Content-Type", content_type_for_format(fmt));
        if (!e && effective)
            e = esp_http_client_set_header(client, "X-Probe-Device", device);
        if (!e && gen) {
            char gbuf[24], cbuf[8];
            snprintf(gbuf, sizeof gbuf, "%llu", (unsigned long long)gen);
            snprintf(cbuf, sizeof cbuf, "%u", (unsigned)t->client);
            e = esp_http_client_set_header(client, "X-Probe-Generation", gbuf);
            if (!e)
                e = esp_http_client_set_header(client, "X-Probe-Client", cbuf);
            if (!e)
                e = esp_http_client_set_header(client, "X-Probe-Tx", transaction);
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
            if (resp_buf && content_len > 0 && content_len < (int)resp_cap) {
                int got = 0;
                while (got < content_len) {
                    int r = esp_http_client_read(client, resp_buf + got, content_len - got);
                    if (r <= 0)
                        break;
                    got += r;
                }
                if (got != content_len || memchr(resp_buf, 0, got) ||
                    !esp_http_client_is_complete_data_received(client))
                    got = 0;
                resp_buf[got] = 0;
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
        cfg.credentials.username = effective ? device : "probe";
        cfg.credentials.authentication.password = t->token;
    }
    esp_mqtt_client_handle_t client = esp_mqtt_client_init(&cfg);
    if (!client)
        return ESP_ERR_NO_MEM;
    bool reliable = gen && t->ack_mode;
    mqtt_rx_t r = {.topic = t->ack_topic};
    char *wire = NULL;
    esp_err_t e = ESP_OK;
    if (reliable) {
        r.replies = xQueueCreate(2, sizeof r.data);
        wire = EXT(n + 128);
        if (!wire || !r.replies)
            e = ESP_ERR_NO_MEM;
        else {
            int len = snprintf(wire, 128, "RP1 %s %llu %u %s\n", device, (unsigned long long)gen,
                               t->client, transaction);
            memcpy(wire + len, data, n);
            data = wire;
            n += len;
        }
    }
    if (!e)
        e = esp_mqtt_client_register_event(client, ESP_EVENT_ANY_ID, mqtt_event, &r);
    if (!e)
        e = esp_mqtt_client_start(client);
    int64_t deadline = NOW + t->timeout_ms;
    while (!e && !r.connected && NOW < deadline && !io_cancel_pending())
        vTaskDelay(1);
    if (!e && r.connected != 1)
        e = ESP_ERR_TIMEOUT;
    if (!e && reliable) {
        int sub = esp_mqtt_client_subscribe(client, t->ack_topic, 1);
        while (sub > 0 && !r.sub && r.connected == 1 && NOW < deadline && !io_cancel_pending())
            vTaskDelay(1);
        if (sub <= 0 || r.sub != sub)
            e = ESP_ERR_TIMEOUT;
    }
    if (!e) {
        int pub = esp_mqtt_client_publish(client, t->topic, data, n, 1, 0);
        while (pub > 0 && !r.pub && r.connected == 1 && NOW < deadline && !io_cancel_pending())
            vTaskDelay(1);
        if (pub <= 0 || r.pub != pub)
            e = ESP_ERR_TIMEOUT;
    }
    while (!e && reliable && r.connected == 1 && NOW < deadline && !io_cancel_pending()) {
        if (xQueueReceive(r.replies, resp_buf, 1) &&
            parse_ack_json(resp_buf, gen, t->client, record))
            break;
    }
    esp_mqtt_client_destroy(client);
    if (r.replies)
        vQueueDelete(r.replies);
    free(wire);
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

// A PR3 cumulative client cannot be silently reassigned to another receiver.
static esp_err_t bind_archive(const target_cfg_t *t, const history_status_t *h) {
    if (t->client >= 4 || t->types || t->protocol || t->band || t->channel ||
        (strncmp(t->url, "https://", 8) && strncmp(t->url, "mqtts://", 8)) ||
        (!strncmp(t->url, "mqtts:", 6) && (!*t->ack_topic || strpbrk(t->ack_topic, "#+"))))
        return ESP_ERR_NOT_SUPPORTED;
    for (unsigned i = 0; i < MAX_TARGETS; i++)
        if (targets + i != t && targets[i].used && targets[i].source == 2 && targets[i].ack_mode &&
            targets[i].client == t->client && targets[i].url[0])
            return ESP_ERR_INVALID_STATE;
    char key[12], identity[384];
    snprintf(key, sizeof key, "dest%u", t->client);
    int n = snprintf(identity, sizeof identity, "%s|%llu|%u|%u:%s%u:%s", device,
                     (unsigned long long)h->generation, (unsigned)(t - targets),
                     (unsigned)strlen(t->url), t->url, (unsigned)strlen(t->topic), t->topic);
    uint8_t hash[32], saved[32];
    if (n < 0 || n >= sizeof identity || mbedtls_sha256((uint8_t *)identity, n, hash, 0))
        return ESP_FAIL;
    nvs_handle_t handle;
    CHECK_RPC(nvs_open(PLAN_NS, NVS_READWRITE, &handle));
    size_t size = sizeof saved;
    esp_err_t e = nvs_get_blob(handle, key, saved, &size);
    if (!e && size != sizeof saved)
        e = ESP_ERR_INVALID_SIZE;
    if (e == ESP_ERR_NVS_NOT_FOUND || (!e && memcmp(saved, hash, size))) {
        e = h->ack[t->client] ? ESP_ERR_INVALID_STATE
                              : nvs_set_blob(handle, key, hash, sizeof hash);
        if (!e)
            e = nvs_commit(handle);
    }
    nvs_close(handle);
    return e;
}

static esp_err_t sync_batch(const target_cfg_t *t, target_rt_t *rt, history_status_t *h) {
    if (h->index_state != H_INDEX_COMPLETE)
        return ESP_ERR_INVALID_STATE;
    if (!strncmp(t->url, "udp://", 6))
        return ESP_ERR_NOT_SUPPORTED;
    if (t->client >= 4)
        return ESP_ERR_INVALID_ARG;
    if (rt->generation != h->generation) {
        *rt = (target_rt_t){.generation = h->generation};
    }
    if (t->ack_mode) {
        CHECK_RPC(bind_archive(t, h));
        rt->acked_through = h->ack[t->client];
    }
    rt->ack_error = 0;
    rt->gap = 0;
    history_filter_t f = {
        .types = t->types, .protocol = t->protocol, .band = t->band, .channel = t->channel};
    uint64_t start_after = t->ack_mode ? h->ack[t->client] : rt->query;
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
    for (unsigned i = 0; i < batch && NOW < end && !io_cancel_pending(); i++) {
        p->used = 0;
        history_result_t rc = history_export(&f, &cursor, fmt, 512, collect, p);
        if (rc == H_END)
            break;
        if (rc == H_MORE) {
            if (!t->ack_mode)
                rt->query = cursor.after;
            continue;
        }
        if (rc != H_RECORD && rc != H_GAP) {
            result = ESP_ERR_INVALID_STATE;
            break;
        }
        if (rc == H_GAP) {
            rt->gap = cursor.after;
            if (!t->ack_mode) {
                rt->query = cursor.after;
                continue;
            }
            result = ESP_ERR_NOT_FOUND;
            break;
        }
        if (t->ack_mode && cursor.after != start_after + 1) {
            result = ESP_ERR_INVALID_RESPONSE;
            break;
        }
        p->data[p->used] = 0;
        result = deliver_target(t, p->data, (int)p->used, fmt, h->generation, cursor.after, resp,
                                sizeof resp);
        if (result)
            break;
        rt->reachable = true;
        rt->sent_through = rt->query = cursor.after;
        rt->delivered++;
        if (t->ack_mode) {
            if (!parse_ack_json(resp, h->generation, t->client, cursor.after)) {
                result = rt->ack_error = ESP_ERR_INVALID_RESPONSE;
                break;
            }
            rt->confirmed = pending_ack = cursor.after;
            start_after = cursor.after;
        }
    }
    if (!result && io_cancel_pending())
        result = ESP_ERR_TIMEOUT;
    free(p);
    if (pending_ack > h->ack[t->client]) {
        esp_err_t e = history_ack(h->generation, t->client, pending_ack);
        if (e)
            return rt->ack_error = e;
        rt->acked_through = pending_ack;
    }
    return result;
}

static esp_err_t run_one_target(int idx) {
    if (idx < 0 || idx >= MAX_TARGETS || !targets[idx].used || !targets[idx].url[0])
        return ESP_ERR_INVALID_ARG;
    if (!online || updating)
        return ESP_ERR_INVALID_STATE;
    const target_cfg_t *t = &targets[idx];
    target_rt_t *rt = &work[idx];
    struct {
        monitor_status_t m;
        history_status_t h;
        char data[512];
    } *ctx = EXT(sizeof(*ctx));
    if (!ctx)
        return ESP_ERR_NO_MEM;
    monitor_status(&ctx->m);
    esp_err_t he = history_status(&ctx->h);
    esp_err_t e;
    if (t->source == 2) {
        if (he)
            e = he;
        else
            e = sync_batch(t, rt, &ctx->h);
    } else {
        int n;
        if (t->source == 1) {
            n = snprintf(ctx->data, sizeof ctx->data,
                         "{\"v\":1,\"device\":\"%s\",\"us\":\"%lld\",\"session\":%lu,\"phase\":%u,"
                         "\"mask\":%u,\"ch\":%u,\"rx\":[%lu,%lu,%lu,%lu],\"used\":%lu,"
                         "\"writable\":%lu,\"pending\":%lu,\"index\":%u,\"lost\":%lu,"
                         "\"internal\":%u}",
                         effective ? device : "probe", esp_timer_get_time(),
                         (unsigned long)ctx->m.session, ctx->m.phase, ctx->m.mask, ctx->m.channel,
                         (unsigned long)ctx->m.counts[1].received,
                         (unsigned long)ctx->m.counts[2].received,
                         (unsigned long)ctx->m.counts[3].received,
                         (unsigned long)ctx->m.counts[4].received,
                         he ? 0UL : (unsigned long)ctx->h.occupied,
                         he ? 0UL : (unsigned long)ctx->h.writable,
                         he ? 0UL : (unsigned long)ctx->h.pending, he ? 0U : ctx->h.index_state,
                         (unsigned long)ctx->m.subscriber_drops,
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        } else {
            n = snprintf(ctx->data, sizeof ctx->data,
                         "{\"v\":1,\"device\":\"%s\",\"us\":\"%lld\",\"session\":%lu,\"phase\":%u,"
                         "\"rx\":[%lu,%lu,%lu],\"pending\":%lu,\"index\":%u,\"lost\":%lu}",
                         effective ? device : "probe", esp_timer_get_time(),
                         (unsigned long)ctx->m.session, ctx->m.phase,
                         (unsigned long)ctx->m.counts[1].received,
                         (unsigned long)ctx->m.counts[2].received,
                         (unsigned long)ctx->m.counts[3].received,
                         he ? 0UL : (unsigned long)ctx->h.pending, he ? 0U : ctx->h.index_state,
                         (unsigned long)ctx->m.subscriber_drops);
        }
        e = deliver_target(t, ctx->data, n, 2, 0, 0, NULL, 0);
        if (!e) {
            rt->delivered++;
            rt->reachable = true;
        }
    }
    free(ctx);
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
    if (prepared)
        return prepared;
    if (target_index >= MAX_TARGETS)
        return ESP_ERR_INVALID_ARG;
    if (target_index >= 0) {
        esp_err_t e = run_one_target(target_index);
        if (out) {
            NUM(out, "target", target_index);
            BIG(out, "sentThrough", work[target_index].sent_through);
            BIG(out, "ackedThrough", work[target_index].acked_through);
            NUM(out, "delivered", work[target_index].delivered);
        }
        return e;
    }
    // target_index < 0: run all enabled targets (or target 0 if explicitly triggered)
    esp_err_t first_err = ESP_OK;
    bool ran = false;
    for (int i = 0; i < MAX_TARGETS; i++) {
        if (!targets[i].used || !targets[i].url[0])
            continue;
        if (!targets[i].enabled && (i != 0 || !out))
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
    if (!config_operational() || ota_mutating_blocked() || !network_ready_for_home() ||
        restart_at || io_busy())
        return;
    if (targets_load())
        return;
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
    NUM(o, "targetsError", load_error);
    NUM(o, "targetsState", targets_state);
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

static bool compute_dest_hash(const target_cfg_t *t, uint64_t gen, uint8_t hash[32]) {
    if (!device[0]) {
        uint8_t mac[6];
        if (esp_efuse_mac_get_default(mac))
            return false;
        for (unsigned i = 0; i < 6; i++)
            sprintf(device + 2 * i, "%02x", mac[i]);
    }
    char identity[384];
    int n = snprintf(identity, sizeof identity, "%s|%llu|%u|%u:%s%u:%s", device,
                     (unsigned long long)gen, (unsigned)(t - targets), (unsigned)strlen(t->url),
                     t->url, (unsigned)strlen(t->topic), t->topic);
    return n > 0 && n < (int)sizeof identity && !mbedtls_sha256((uint8_t *)identity, n, hash, 0);
}

static void query_dest_bind(const target_cfg_t *t, uint64_t gen, bool *bound, bool *match) {
    *bound = *match = false;
    uint8_t hash[32], saved[32];
    if (!compute_dest_hash(t, gen, hash))
        return;
    nvs_handle_t handle;
    if (nvs_open(PLAN_NS, NVS_READONLY, &handle))
        return;
    char key[12];
    snprintf(key, sizeof key, "dest%u", t->client);
    size_t size = sizeof saved;
    esp_err_t e = nvs_get_blob(handle, key, saved, &size);
    nvs_close(handle);
    if (!e && size == sizeof saved) {
        *bound = true;
        *match = memcmp(saved, hash, sizeof saved) == 0;
    }
}

static esp_err_t verify_archive_prefix(const target_cfg_t *t, uint64_t gen, uint64_t through) {
    if (!online || updating)
        return ESP_ERR_INVALID_STATE;
    if (!memory_available(!strncmp(t->url, "mqtt", 4) ? 19000 : 9500))
        return ESP_ERR_NO_MEM;
    nonce();
    char resp[384] = {0};
    if (!strncmp(t->url, "https://", 8)) {
        esp_http_client_config_t cfg = {.url = t->url,
                                        .method = HTTP_METHOD_POST,
                                        .timeout_ms = (int)t->timeout_ms,
                                        .disable_auto_redirect = true,
                                        .crt_bundle_attach = esp_crt_bundle_attach};
        esp_http_client_handle_t client = esp_http_client_init(&cfg);
        if (!client)
            return ESP_ERR_NO_MEM;
        char gbuf[24], cbuf[8], tbuf[24];
        snprintf(gbuf, sizeof gbuf, "%llu", (unsigned long long)gen);
        snprintf(cbuf, sizeof cbuf, "%u", (unsigned)t->client);
        snprintf(tbuf, sizeof tbuf, "%llu", (unsigned long long)through);
        esp_err_t e = esp_http_client_set_header(client, "X-Probe-Action", "verify-prefix");
        if (!e)
            e = esp_http_client_set_header(client, "X-Probe-Device", device);
        if (!e)
            e = esp_http_client_set_header(client, "X-Probe-Generation", gbuf);
        if (!e)
            e = esp_http_client_set_header(client, "X-Probe-Client", cbuf);
        if (!e)
            e = esp_http_client_set_header(client, "X-Probe-Tx", transaction);
        if (!e)
            e = esp_http_client_set_header(client, "X-Probe-Expected-Through", tbuf);
        if (!e && t->token[0]) {
            char auth[80];
            snprintf(auth, sizeof auth, "Bearer %s", t->token);
            e = esp_http_client_set_header(client, "Authorization", auth);
        }
        if (!e)
            e = esp_http_client_open(client, 0);
        if (!e) {
            int content_len = esp_http_client_fetch_headers(client);
            int status_code = esp_http_client_get_status_code(client);
            if (content_len > 0 && content_len < (int)sizeof resp) {
                int got = 0;
                while (got < content_len) {
                    int r = esp_http_client_read(client, resp + got, content_len - got);
                    if (r <= 0)
                        break;
                    got += r;
                }
                if (got != content_len || memchr(resp, 0, got) ||
                    !esp_http_client_is_complete_data_received(client))
                    got = 0;
                resp[got] = 0;
            }
            if (status_code / 100 != 2)
                e = ESP_FAIL;
        }
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        if (e)
            return e;
        return parse_migrate_json(resp, gen, t->client, through) ? ESP_OK
                                                                 : ESP_ERR_INVALID_RESPONSE;
    }
    if (!strncmp(t->url, "mqtts://", 8)) {
        esp_mqtt_client_config_t cfg = {.broker.address.uri = t->url,
                                        .broker.verification.crt_bundle_attach =
                                            esp_crt_bundle_attach,
                                        .network.timeout_ms = (int)t->timeout_ms,
                                        .network.disable_auto_reconnect = true};
        if (t->token[0]) {
            cfg.credentials.username = device;
            cfg.credentials.authentication.password = t->token;
        }
        esp_mqtt_client_handle_t client = esp_mqtt_client_init(&cfg);
        if (!client)
            return ESP_ERR_NO_MEM;
        mqtt_rx_t r = {.topic = t->ack_topic, .replies = xQueueCreate(2, sizeof r.data)};
        esp_err_t e = r.replies ? ESP_OK : ESP_ERR_NO_MEM;
        if (!e)
            e = esp_mqtt_client_register_event(client, ESP_EVENT_ANY_ID, mqtt_event, &r);
        if (!e)
            e = esp_mqtt_client_start(client);
        int64_t deadline = NOW + t->timeout_ms;
        while (!e && !r.connected && NOW < deadline && !io_cancel_pending())
            vTaskDelay(1);
        if (!e && r.connected != 1)
            e = ESP_ERR_TIMEOUT;
        if (!e) {
            int sub = esp_mqtt_client_subscribe(client, t->ack_topic, 1);
            while (sub > 0 && !r.sub && r.connected == 1 && NOW < deadline && !io_cancel_pending())
                vTaskDelay(1);
            if (sub <= 0 || r.sub != sub)
                e = ESP_ERR_TIMEOUT;
        }
        if (!e) {
            char msg[160];
            int len = snprintf(msg, sizeof msg, "RP1-VERIFY %s %llu %u %s %llu\n", device,
                               (unsigned long long)gen, t->client, transaction,
                               (unsigned long long)through);
            int pub = esp_mqtt_client_publish(client, t->topic, msg, len, 1, 0);
            while (pub > 0 && !r.pub && r.connected == 1 && NOW < deadline && !io_cancel_pending())
                vTaskDelay(1);
            if (pub <= 0 || r.pub != pub)
                e = ESP_ERR_TIMEOUT;
        }
        bool matched = false;
        while (!e && r.connected == 1 && NOW < deadline && !io_cancel_pending()) {
            if (xQueueReceive(r.replies, resp, 1) &&
                parse_migrate_json(resp, gen, t->client, through)) {
                matched = true;
                break;
            }
        }
        esp_mqtt_client_destroy(client);
        if (r.replies)
            vQueueDelete(r.replies);
        return e ? e : matched ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
    }
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t report_command(const char *cmd, cJSON *p, cJSON *out) {
    if (IS("report")) {
        uint32_t id;
        if (!opt_u32(p, "target", UINT32_MAX, 0, 3, &id))
            return ESP_ERR_INVALID_ARG;
        return report_execute(id == UINT32_MAX ? -1 : (int)id, out);
    }
    if (IS("targets.migrate")) {
        if (!io_owner() || updating || pending_verification() || upgrade_selected())
            return ESP_ERR_INVALID_STATE;
        if (prepared)
            return prepared;
        uint32_t id = 0;
        const char *mode = NULL, *confirm = NULL;
        if (!ITEM(p, "id") || !opt_u32(p, "id", 0, 0, MAX_TARGETS - 1, &id) ||
            !opt_str(p, "mode", "", &mode) || !opt_str(p, "confirm", "", &confirm) ||
            strcmp(confirm, "MIGRATE"))
            return ESP_ERR_INVALID_ARG;
        const target_cfg_t *t = &targets[id];
        if (!t->used || t->source != 2 || !t->ack_mode || !t->url[0])
            return ESP_ERR_INVALID_STATE;
        history_status_t h = {0};
        CHECK_RPC(history_status(&h));
        if (h.index_state != H_INDEX_COMPLETE)
            return ESP_ERR_INVALID_STATE;
        if (!strcmp(mode, "verify")) {
            if (!h.ack[t->client])
                return ESP_ERR_INVALID_STATE;
            if (t->types || t->protocol || t->band || t->channel ||
                (strncmp(t->url, "https://", 8) && strncmp(t->url, "mqtts://", 8)) ||
                (!strncmp(t->url, "mqtts:", 6) && (!*t->ack_topic || strpbrk(t->ack_topic, "#+"))))
                return ESP_ERR_NOT_SUPPORTED;
            for (unsigned i = 0; i < MAX_TARGETS; i++)
                if (i != id && targets[i].used && targets[i].source == 2 && targets[i].ack_mode &&
                    targets[i].client == t->client && targets[i].url[0])
                    return ESP_ERR_INVALID_STATE;
            CHECK_RPC(verify_archive_prefix(t, h.generation, h.ack[t->client]));
            uint8_t hash[32];
            if (!compute_dest_hash(t, h.generation, hash))
                return ESP_FAIL;
            nvs_handle_t handle;
            CHECK_RPC(nvs_open(PLAN_NS, NVS_READWRITE, &handle));
            char key[12];
            snprintf(key, sizeof key, "dest%u", t->client);
            esp_err_t e = nvs_set_blob(handle, key, hash, sizeof hash);
            if (!e)
                e = nvs_commit(handle);
            nvs_close(handle);
            if (!e) {
                work[id].generation = h.generation;
                work[id].acked_through = h.ack[t->client];
                work[id].ack_error = 0;
                NUM(out, "migrated", 1);
                BIG(out, "ackedThrough", h.ack[t->client]);
            }
            return e;
        }
        if (!strcmp(mode, "new_client")) {
            uint32_t nc = 0;
            if (id == 0)
                return ESP_ERR_NOT_SUPPORTED;
            if (!ITEM(p, "newClient") || !opt_u32(p, "newClient", 0, 0, 3, &nc) || nc == t->client)
                return ESP_ERR_INVALID_ARG;
            if (h.ack[nc] != 0)
                return ESP_ERR_INVALID_STATE;
            for (unsigned i = 0; i < MAX_TARGETS; i++)
                if (i != id && targets[i].used && targets[i].source == 2 && targets[i].ack_mode &&
                    targets[i].client == nc && targets[i].url[0])
                    return ESP_ERR_INVALID_STATE;
            target_cfg_t next = *t;
            next.client = (uint8_t)nc;
            esp_err_t e = publish_target(id, &next);
            if (!e) {
                memset(&work[id], 0, sizeof work[id]);
                NUM(out, "migrated", 1);
                NUM(out, "client", nc);
            }
            return e;
        }
        return ESP_ERR_INVALID_ARG;
    }
    if (!io_busy()) {
        CHECK_RPC(targets_load());
        sync_primary_target();
    } else if (targets_state != PLAN_LOADED)
        return ESP_ERR_INVALID_STATE;
    if (IS("targets.list")) {
        cJSON *arr = cJSON_AddArrayToObject(out, "targets");
        if (!arr)
            return ESP_ERR_NO_MEM;
        history_status_t h = {0};
        bool h_ok = !history_status(&h) && h.index_state == H_INDEX_COMPLETE;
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
            NUM(r, "primaryManaged", i == 0 ? 1 : 0);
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
            BIG(r, "generation", rt->generation);
            BIG(r, "confirmedThrough", rt->confirmed);
            BIG(r, "gap", rt->gap);
            BIG(r, "nextAt", rt->next_at);
            NUM(r, "ackError", rt->ack_error);
            NUM(r, "retries", rt->retries);
            BIG(r, "sentThrough", rt->sent_through);
            BIG(r, "ackedThrough", rt->acked_through);
            NUM(r, "delivered", rt->delivered);
            NUM(r, "failures", rt->failures);
            NUM(r, "reachable", rt->reachable);
            NUM(r, "lastError", rt->last_error);
            if (h_ok && t->source == 2 && t->ack_mode && t->client < 4) {
                bool bound = false, match = false;
                query_dest_bind(t, h.generation, &bound, &match);
                NUM(r, "bound", bound);
                NUM(r, "bindMatch", match);
                NUM(r, "bindConflict", bound && !match && h.ack[t->client] > 0);
            }
        }
        return ESP_OK;
    }
    if (updating || pending_verification() || upgrade_selected())
        return ESP_ERR_INVALID_STATE;
    if (IS("targets.delete")) {
        uint32_t id = 0;
        if (!ITEM(p, "id") || !opt_u32(p, "id", 0, 1, MAX_TARGETS - 1, &id))
            return ESP_ERR_INVALID_ARG;
        return publish_target(id, &(target_cfg_t){0});
    }
    if (IS("targets.set")) {
        uint32_t id = 0;
        if (!ITEM(p, "id") || !opt_u32(p, "id", 0, 0, MAX_TARGETS - 1, &id))
            return ESP_ERR_INVALID_ARG;
        if (id == 0) {
            // Slot 0 base delivery settings are owned by global config target.* and reporting.*;
            // reject writes to those fields here so accepted edits are never silently overwritten.
            static const char *const global_keys[] = {
                "enabled", "url",   "topic",  "port",   "timeoutMs", "periodS",
                "retryS",  "batch", "format", "source", "client",    "ackMode"};
            for (size_t k = 0; k < sizeof(global_keys) / sizeof(global_keys[0]); k++)
                if (ITEM(p, global_keys[k]))
                    return ESP_ERR_NOT_SUPPORTED;
        }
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
                                  .ack_mode = 0};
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
            !opt_u32(p, "batch", batch, 1, 32, &batch) || !opt_u32(p, "format", fmt, 0, 3, &fmt) ||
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
        if ((id > 0 || *url) && (!valid_target_url(url) || (source == 2 && !strncmp(url, "udp://", 6))))
            return ESP_ERR_INVALID_ARG;
        if (strlen(name) >= sizeof next.name || strlen(url) >= sizeof next.url ||
            strlen(topic) >= sizeof next.topic || strlen(ack_topic) >= sizeof next.ack_topic)
            return ESP_ERR_INVALID_SIZE;
        next.used = true;
        next.enabled = en;
        if (next.name != name)
            strcpy(next.name, name);
        if (next.url != url)
            strcpy(next.url, url);
        if (next.topic != topic)
            strcpy(next.topic, topic);
        if (next.ack_topic != ack_topic)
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
        if (source == 2 && ack_mode && *url &&
            (types || proto || band || ch ||
             (strncmp(url, "https://", 8) && strncmp(url, "mqtts://", 8)) ||
             (!strncmp(url, "mqtts:", 6) && (!*ack_topic || strpbrk(ack_topic, "+#")))))
            return ESP_ERR_NOT_SUPPORTED;
        if (strpbrk(next.token, "\r\n") || strpbrk(url, "\r\n"))
            return ESP_ERR_INVALID_ARG;
        return publish_target(id, &next);
    }
    return ESP_ERR_NOT_SUPPORTED;
}
