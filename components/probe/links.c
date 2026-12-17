#include "driver/usb_serial_jtag.h"
#include "esp_http_server.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "esp_rom_crc.h"
#include "freertos/semphr.h"
#include "management.h"
#include "mbedtls/sha256.h"
#include "nvs.h"

#define SLOTS 12
typedef struct {
    char id[33], request[INPUT + 1], reply[OUTPUT - 128];
    unsigned char digest[32];
    enum { EMPTY, QUEUED, RUNNING, DONE } state;
    bool usb;
    int64_t completed;
} slot_t;
static slot_t *slots;
static QueueHandle_t reports;
static atomic_uint usb_drops;
static TaskHandle_t serial_handle;
typedef struct {
    char data[512];
} notice_t;
bool memory_available(unsigned extra) {
    return startup &&
           heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) >
               startup->limits.internal_kib * 1024 + extra &&
           heap_caps_get_free_size(MALLOC_CAP_SPIRAM) > startup->limits.external_kib * 1024;
}
void report_local(const char *data, bool usb, bool ble) {
    if (usb) {
        notice_t item = {0};
        if (strlcpy(item.data, data, sizeof item.data) >= sizeof item.data ||
            !xQueueSend(reports, &item, 0))
            usb_drops++;
    }
    if (ble)
        gatt_report(data);
}
static SemaphoreHandle_t mutex;
static QueueHandle_t queue;
static httpd_handle_t server;
static char *http_in, *http_out, *serial_in, *serial_out;
char access_key[33];
atomic_bool management_ready;
probe_config_t *effective, *startup;
unsigned revision;
int64_t restart_at;
esp_err_t rotate_key(void) {
    if (updating)
        return ESP_ERR_INVALID_STATE;
    monitor_status_t m;
    monitor_status(&m);
    if (m.phase != MON_IDLE)
        return ESP_ERR_INVALID_STATE;
    CHECK_RPC(history_flush());
    nvs_handle_t h;
    CHECK_RPC(nvs_open("pr4", NVS_READWRITE, &h));
    esp_err_t e = nvs_erase_key(h, "admin");
    if (!e)
        e = nvs_commit(h);
    nvs_close(h);
    return e;
}
static esp_err_t credential(void) {
    nvs_handle_t h;
    CHECK_RPC(nvs_open("pr4", NVS_READWRITE, &h));
    size_t n = sizeof access_key;
    esp_err_t e = nvs_get_str(h, "admin", access_key, &n);
    if (e == ESP_ERR_NVS_NOT_FOUND) {
        uint8_t data[16];
        esp_fill_random(data, sizeof data);
        for (int i = 0; i < 16; i++)
            sprintf(access_key + 2 * i, "%02x", data[i]);
        e = nvs_set_str(h, "admin", access_key);
        if (!e)
            e = nvs_commit(h);
    }
    nvs_close(h);
    return e ? e : strlen(access_key) == 32 ? ESP_OK : ESP_ERR_INVALID_SIZE;
}
// RP1 <id> <key or -> <compact JSON or ?>. Only a local cable can bootstrap.
void link_request(char *input, char *out, bool usb) {
    strcpy(out, "{\"error\":\"invalid\"}");
    if (strncmp(input, "RP1 ", 4))
        return;
    char *id = input + 4, *key = strchr(id, ' ');
    if (!key)
        return;
    *key++ = 0;
    char *body = strchr(key, ' ');
    if (!body)
        return;
    *body++ = 0;
    if (!*id || strlen(id) > 32 ||
        strspn(id, "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_-") !=
            strlen(id))
        return;
    unsigned mismatch = 0;
    if (!usb && strlen(key) == 32)
        for (int i = 0; i < 32; i++)
            mismatch |= key[i] ^ access_key[i];
    if (!usb && (strlen(key) != 32 || mismatch)) {
        strcpy(out, "{\"error\":\"unauthorized\"}");
        return;
    }
    bool poll = !strcmp(body, "?");
    unsigned char digest[32];
    if (mbedtls_sha256((uint8_t *)body, strlen(body), digest, 0))
        return;
    xSemaphoreTake(mutex, portMAX_DELAY);
    slot_t *s = NULL, *old = NULL;
    for (int i = 0; i < SLOTS; i++) {
        slot_t *t = slots + i;
        if (t->state && t->usb == usb && !strcmp(t->id, id)) {
            s = t;
            break;
        }
        if (!t->state || (t->state == DONE && (!old || old->completed > t->completed)))
            old = t;
    }
    const char *state = "unknown";
    if (s) {
        if (!poll && memcmp(s->digest, digest, 32))
            state = "conflict";
        else if (s->state == DONE) {
            snprintf(out, OUTPUT, "{\"v\":1,\"id\":\"%s\",\"state\":\"done\",\"result\":%s}", id,
                     s->reply);
            state = NULL;
        } else
            state = s->state == RUNNING ? "running" : "accepted";
    } else if (!poll) {
        state = "busy";
        if (old && uxQueueSpacesAvailable(queue) &&
            (memory_available(0) || usb || strstr(body, "\"status\""))) {
            strcpy(old->request, body);
            strcpy(old->id, id);
            old->usb = usb;
            memcpy(old->digest, digest, 32);
            old->state = QUEUED;
            if (xQueueSend(queue, &old, 0))
                state = "accepted";
            else
                old->state = EMPTY;
        }
    }
    if (state)
        snprintf(out, OUTPUT, "{\"v\":1,\"id\":\"%s\",\"state\":\"%s\"}", id, state);
    xSemaphoreGive(mutex);
}
void link_info(cJSON *o) {
    extern unsigned gatt_lost(void);
    extern void gatt_info(cJSON *);gatt_info(o);NUM(o, "gattDrops", gatt_lost());
    NUM(o, "usbDrops", usb_drops);
    NUM(o, "queued", uxQueueMessagesWaiting(queue));
    NUM(o, "usbStack", uxTaskGetStackHighWaterMark(serial_handle));
    NUM(o, "admission", memory_available(0));
#ifdef PROBE_LINK_TEST
    extern void loopback_status(cJSON *);
    loopback_status(o);
#endif
}
void link_purge(void) {
    xSemaphoreTake(mutex, portMAX_DELAY);
    for (unsigned i = 0; i < SLOTS; i++)
        if (slots[i].state == DONE) {
            memset(slots[i].reply, 0, sizeof slots[i].reply);
            slots[i].state = EMPTY;
        }
    xSemaphoreGive(mutex);
}
static void executor(void *arg) {
    jobs_boot();
    slot_t *s;
    for (;;) {
        if (xQueueReceive(queue, &s, pdMS_TO_TICKS(30))) {
            xSemaphoreTake(mutex, portMAX_DELAY);
            s->state = RUNNING;
            xSemaphoreGive(mutex);
            rpc_run(s->request, s->reply, s->usb);
            memset(s->request, 0, sizeof s->request);
            xSemaphoreTake(mutex, portMAX_DELAY);
            s->completed = NOW;
            s->state = DONE;
            xSemaphoreGive(mutex);
        }
        if (restart_at && NOW >= restart_at)
            esp_restart();
        ota_tick();
        network_tick();
        jobs_tick();
        live_tick();
    }
}
static void serial_task(void *arg) {
    unsigned n = 0;
    char buf[256];
    notice_t notice;
    for (;;) {
        if (xQueueReceive(reports, &notice, 0)) {
            unsigned size = strlen(notice.data);
            int n =
                snprintf(serial_out, OUTPUT, "!%08x:%08x:%s\n", size,
                         (unsigned)esp_rom_crc32_le(0, (uint8_t *)notice.data, size), notice.data);
            if (usb_serial_jtag_write_bytes(serial_out, n, pdMS_TO_TICKS(50)) != n)
                usb_drops++;
        }
        int len = usb_serial_jtag_read_bytes(buf, sizeof buf, pdMS_TO_TICKS(10));
        for (int i = 0; i < len; i++) {
            if (buf[i] == '\n') {
                serial_in[n] = 0;
                unsigned size, crc;
                if (n >= 19 && serial_in[0] == '!' && serial_in[9] == ':' && serial_in[18] == ':' &&
                    sscanf(serial_in, "!%8x:%8x:", &size, &crc) == 2 && size == n - 19 &&
                    strlen(serial_in + 19) == size &&
                    esp_rom_crc32_le(0, (uint8_t *)serial_in + 19, size) == crc) {
                    link_request(serial_in + 19, serial_out + 19, true);
                    size = strlen(serial_out + 19);
                    snprintf(serial_out, 20, "!%08x:%08x:", size,
                             (unsigned)esp_rom_crc32_le(0, (uint8_t *)serial_out + 19, size));
                    serial_out[19] = '{';
                    serial_out[19 + size] = '\n';
                    for (unsigned pos = 0; pos < size + 20;) {
                        unsigned chunk = size + 20 - pos;
                        if (chunk > 512)
                            chunk = 512;
                        if (usb_serial_jtag_write_bytes(serial_out + pos, chunk,
                                                        pdMS_TO_TICKS(150)) != chunk)
                            break;
                        pos += chunk;
                    }
                }
                n = 0;
            } else if (n < INPUT + 20)
                serial_in[n++] = buf[i];
            else
                n = 0;
        }
        gatt_tick();
    }
}
extern const char page[] asm("_binary_index_html_start");
static esp_err_t home(httpd_req_t *r) {
    httpd_resp_set_hdr(r, "Content-Security-Policy",
                       "default-src 'self'; script-src 'unsafe-inline'; "
                       "style-src 'unsafe-inline'; connect-src 'self' ws:; "
                       "frame-ancestors 'none'; base-uri 'none'");
    return httpd_resp_sendstr(r, page);
}
static bool local_origin(httpd_req_t *r) {
    if (!httpd_req_get_hdr_value_len(r, "Origin"))
        return true;
    char origin[160], host[140];
    if (httpd_req_get_hdr_value_str(r, "Origin", origin, sizeof origin) ||
        httpd_req_get_hdr_value_str(r, "Host", host, sizeof host))
        return false;
    return !strncmp(origin, "http://", 7) && !strcasecmp(origin + 7, host);
}
static esp_err_t post(httpd_req_t *r) {
    if (!local_origin(r))
        return ESP_FAIL;
    char type[32];
    if (!r->content_len || r->content_len > INPUT ||
        httpd_req_get_hdr_value_str(r, "Content-Type", type, sizeof type) ||
        strcmp(type, "application/octet-stream"))
        return ESP_FAIL;
    unsigned n = 0;
    while (n < r->content_len) {
        int k = httpd_req_recv(r, http_in + n, r->content_len - n);
        if (k <= 0)
            return ESP_FAIL;
        n += k;
    }
    http_in[n] = 0;
    if (strlen(http_in) != n)
        return ESP_FAIL;
    link_request(http_in, http_out, false);
    httpd_resp_set_type(r, "application/json");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    return httpd_resp_sendstr(r, http_out);
}
static esp_err_t websocket(httpd_req_t *r) {
    if (r->method == HTTP_GET)
        return local_origin(r) ? ESP_OK : ESP_FAIL;
    httpd_ws_frame_t f = {0};
    CHECK_RPC(httpd_ws_recv_frame(r, &f, 0));
    if (f.type != HTTPD_WS_TYPE_TEXT || !f.len || f.len > INPUT || !f.final)
        return ESP_FAIL;
    f.payload = (uint8_t *)http_in;
    CHECK_RPC(httpd_ws_recv_frame(r, &f, INPUT));
    http_in[f.len] = 0;
    if (strlen(http_in) != f.len)
        return ESP_FAIL;
    link_request(http_in, http_out, false);
    f.payload = (uint8_t *)http_out;
    f.len = strlen(http_out);
    return httpd_ws_send_frame(r, &f);
}
esp_err_t web_enable(bool enable) {
    if (!enable) {
        if (!server)
            return ESP_OK;
        CHECK_RPC(httpd_stop(server));
        server = NULL;
        return ESP_OK;
    }
    if (server)
        return ESP_OK;
    httpd_config_t c = HTTPD_DEFAULT_CONFIG();
    c.stack_size = 5120;
    c.server_port = startup->transport.wifi_port;
    c.max_open_sockets = startup->limits.clients;
    c.lru_purge_enable = true;
    c.recv_wait_timeout = c.send_wait_timeout = startup->limits.idle_s;
    CHECK_RPC(httpd_start(&server, &c));
    httpd_uri_t routes[] = {
        {.uri = "/", .method = HTTP_GET, .handler = home},
        {.uri = "/rpc", .method = HTTP_POST, .handler = post},
        {.uri = "/ws", .method = HTTP_GET, .handler = websocket, .is_websocket = true}};
    for (int i = 0; i < 3; i++) {
        esp_err_t e = httpd_register_uri_handler(server, routes + i);
        if (e) {
            web_enable(false);
            return e;
        }
    }
    return ESP_OK;
}
static void *json_alloc(size_t bytes) { return EXT(bytes); }
esp_err_t management_start(void) {
    cJSON_InitHooks(&(cJSON_Hooks){.malloc_fn = json_alloc, .free_fn = free});
    slots = EXT(sizeof(*slots) * SLOTS);
    reports = xQueueCreate(2, sizeof(notice_t));
    mutex = xSemaphoreCreateMutex();
    effective = EXT(sizeof(*effective));
    startup = EXT(sizeof(*startup));
    revision = esp_random() ?: 1;
    http_in = EXT(INPUT + 1);
    http_out = EXT(OUTPUT);
    serial_in = EXT(INPUT + 22);
    serial_out = EXT(OUTPUT + 22);
    if (!slots || !reports || !mutex || !startup || !effective || !http_in || !http_out ||
        !serial_in || !serial_out)
        return ESP_ERR_NO_MEM;
    CHECK_RPC(probe_get(startup));
    queue = xQueueCreate(startup->limits.queue, sizeof(slot_t *));
    if (!queue)
        return ESP_ERR_NO_MEM;
    *effective = *startup;
    CHECK_RPC(credential());
    usb_serial_jtag_driver_config_t cfg = {.rx_buffer_size = 1024, .tx_buffer_size = 2048};
    CHECK_RPC(usb_serial_jtag_driver_install(&cfg));
    if (xTaskCreate(serial_task, "usb-rpc", 4608, NULL, 4, &serial_handle) != pdPASS)
        return ESP_ERR_NO_MEM;
    if (xTaskCreate(executor, "rpc", 14336, NULL, 3, NULL) != pdPASS)
        return ESP_ERR_NO_MEM;
    management_ready = true;
#ifdef PROBE_LINK_TEST
    extern void loopback_start(void);
    loopback_start();
#endif
    return ESP_OK;
}
