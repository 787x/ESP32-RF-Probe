#include "driver/usb_serial_jtag.h"
#include "esp_http_server.h"
#ifdef CONFIG_ESP_HTTPS_SERVER_ENABLE
#include "esp_https_server.h"

#endif
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "esp_rom_crc.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"
#include "management.h"
#include "mbedtls/sha256.h"
#include "nvs.h"

#define SLOTS 12
typedef struct {
    char id[33], cmd[24], request[INPUT + 1], reply[OUTPUT - 128];
    unsigned char digest[32];
    enum { EMPTY, QUEUED, RUNNING, DONE } state;
    bool usb;
    int64_t accepted, started, completed;
} slot_t;

typedef struct {
    enum { IO_SLOT, IO_REPORT } kind;
    slot_t *slot;
    int target_index;
} io_item_t;

static slot_t *slots;
static QueueHandle_t reports, queue, io_queue;
static atomic_uint usb_drops, usb_rx_errors, usb_tx_errors;
static atomic_uint usb_bytes_rx, usb_bytes_tx;
static atomic_bool io_running;
static TaskHandle_t serial_handle, rpc_handle, io_handle;
static bool usb_driver_installed;

typedef struct {
    char data[512];
} notice_t;
static StaticQueue_t report_control;
static uint8_t *report_storage;

bool memory_available(unsigned extra) {
    if (!startup)
        return false;
    size_t free_int = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    size_t largest_int = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    size_t free_ext = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    // Total headroom is not a single allocation. The largest radio task
    // stack is 8192 bytes. Keep separate margin for its TCB and allocator.
    size_t min_largest = extra >= 18000 ? 9216 : 8192;
    return free_int > (size_t)startup->limits.internal_kib * 1024 + extra &&
           largest_int >= min_largest && free_ext > (size_t)startup->limits.external_kib * 1024;
}

// One outstanding lease, including queue transit and completion delivery.
// Only executor grants/releases it. While leased configuration and RF mode are pinned.
static bool surveying;
static atomic_bool io_done, io_cancel_flag;
static io_item_t completed;
static esp_err_t io_result;
bool io_busy(void) { return io_running; }
bool io_owner(void) { return xTaskGetCurrentTaskHandle() == io_handle; }
bool io_survey(void) { return surveying; }
void io_request_cancel(void) {
    if (io_running)
        io_cancel_flag = true;
}
bool io_cancel_pending(void) { return io_cancel_flag; }
static bool enqueue(io_item_t item) {
    if (beacon_busy() || io_busy() || pending_command() || !config_operational() || ota_mutating_blocked() ||
        restart_at || !io_queue)
        return false;
    surveying = item.slot && !strcmp(item.slot->cmd, "survey");
    io_cancel_flag = false;
    report_prepare();
    io_running = true;
    if (xQueueSend(io_queue, &item, 0))
        return true;
    io_running = surveying = false;
    return false;
}
bool io_post_report(int target_index) {
    return enqueue((io_item_t){.kind = IO_REPORT, .target_index = target_index});
}

void report_local(const char *data, bool usb, bool ble) {
    if (usb && reports) {
        notice_t item = {0};
        if (strlcpy(item.data, data, sizeof item.data) >= sizeof item.data ||
            !xQueueSend(reports, &item, 0))
            usb_drops++;
    }
    if (ble)
        gatt_report(data);
}

static SemaphoreHandle_t mutex;
static httpd_handle_t server;
static bool server_https;
bool web_is_running(void) { return server != NULL; }
bool web_is_https(void) { return server != NULL && server_https; }
static char *http_in, *http_out, *serial_in, *serial_out;
static notice_t *serial_notice;
char access_key[33];
atomic_bool management_ready;
bool credential_ready, degraded_config;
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

// Scan top-level "cmd" string without heap allocation or deep stack recursion.
static bool extract_json_cmd(const char *body, char *out, size_t out_sz) {
    out[0] = 0;
    int depth = 0;
    bool quoted = false, found = false;
    for (const char *s = body; *s; s++) {
        if (*s == '\\' && s[1]) {
            s++;
            continue;
        }
        if (*s == '"') {
            if (!quoted && depth == 1 && !found && !strncmp(s, "\"cmd\"", 5)) {
                const char *p = s + 5;
                while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
                    p++;
                if (*p == ':') {
                    p++;
                    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
                        p++;
                    if (*p == '"') {
                        p++;
                        size_t n = 0;
                        while (*p && *p != '"' && *p != '\\' && n + 1 < out_sz)
                            out[n++] = *p++;
                        if (*p == '"' && n > 0) {
                            out[n] = 0;
                            found = true;
                        } else {
                            out[0] = 0;
                        }
                    }
                }
            }
            quoted = !quoted;
            continue;
        }
        if (quoted)
            continue;
        if (*s == '{' || *s == '[') {
            if (++depth > 4)
                return false;
        } else if (*s == '}' || *s == ']') {
            if (--depth < 0)
                return false;
        }
    }
    return !quoted && depth == 0 && found;
}

static bool is_control_exempt_cmd(const char *cmd) {
    return !strcmp(cmd, "beacon.status") || !strcmp(cmd, "beacon.stop") ||
           !strcmp(cmd, "status") || !strcmp(cmd, "cap") || !strcmp(cmd, "task") ||
           !strcmp(cmd, "stop") || !strcmp(cmd, "cancel") || !strcmp(cmd, "ota.cancel") ||
           !strcmp(cmd, "reboot");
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
    if (!usb) {
        if (!credential_ready || strlen(key) != 32) {
            strcpy(out, "{\"error\":\"unauthorized\"}");
            return;
        }
        for (int i = 0; i < 32; i++)
            mismatch |= (unsigned)(key[i] ^ access_key[i]);
        if (mismatch) {
            strcpy(out, "{\"error\":\"unauthorized\"}");
            return;
        }
    }
    bool poll = !strcmp(body, "?");
    char parsed_cmd[24] = {0};
    if (!poll)
        extract_json_cmd(body, parsed_cmd, sizeof parsed_cmd);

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
        bool admitted = memory_available(0) || usb || is_control_exempt_cmd(parsed_cmd);
        if (old && uxQueueSpacesAvailable(queue) && admitted) {
            strcpy(old->request, body);
            strcpy(old->id, id);
            strlcpy(old->cmd, parsed_cmd, sizeof old->cmd);
            old->usb = usb;
            memcpy(old->digest, digest, 32);
            old->accepted = NOW;
            old->started = 0;
            old->completed = 0;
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

void link_tasks_info(cJSON *o) {
    cJSON *arr = cJSON_AddArrayToObject(o, "tasks");
    if (!arr)
        return;
    static const char *const names[] = {"empty", "accepted", "running", "done"};
    xSemaphoreTake(mutex, portMAX_DELAY);
    for (int i = 0; i < SLOTS; i++) {
        slot_t *t = slots + i;
        if (t->state == EMPTY)
            continue;
        cJSON *r = cJSON_CreateObject();
        if (!r || !cJSON_AddItemToArray(arr, r)) {
            cJSON_Delete(r);
            break;
        }
        STR(r, "id", t->id);
        STR(r, "cmd", t->cmd);
        STR(r, "state", names[t->state]);
        NUM(r, "usb", t->usb);
        BIG(r, "accepted", t->accepted);
        BIG(r, "started", t->started);
        BIG(r, "completed", t->completed);
    }
    xSemaphoreGive(mutex);
    NUM(o, "ioBusy", io_busy());
}

#if defined(CONFIG_PROBE_QUICKSTART_AP) && !defined(PROBE_TEST) && !defined(PROBE_MANAGEMENT_TEST) && !defined(PROBE_HISTORY_TEST)
#define PROBE_BOOTSTRAP_SUPPORTED 1
#else
#define PROBE_BOOTSTRAP_SUPPORTED 0
#endif

static uint8_t bootstrap_cached = 1;
static bool bootstrap_loaded;

bool ap_bootstrap_supported(void) { return PROBE_BOOTSTRAP_SUPPORTED; }

uint8_t ap_bootstrap_mode(void) {
    if (!PROBE_BOOTSTRAP_SUPPORTED)
        return 0;
    if (!bootstrap_loaded) {
        nvs_handle_t h;
        uint8_t v = 1;
        if (nvs_open("pr4", NVS_READONLY, &h) == ESP_OK) {
            if (nvs_get_u8(h, "ap_boot", &v) != ESP_OK || v > 2)
                v = 1;
            nvs_close(h);
        }
        bootstrap_cached = v;
        bootstrap_loaded = true;
    }
    return bootstrap_cached;
}

esp_err_t ap_bootstrap_set(uint8_t mode) {
    if (!PROBE_BOOTSTRAP_SUPPORTED)
        return ESP_ERR_NOT_SUPPORTED;
    if (mode > 2)
        return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    CHECK_RPC(nvs_open("pr4", NVS_READWRITE, &h));
    esp_err_t e = nvs_set_u8(h, "ap_boot", mode);
    if (!e)
        e = nvs_commit(h);
    nvs_close(h);
    if (!e) {
        bootstrap_cached = mode;
        bootstrap_loaded = true;
    }
    return e;
}

void link_info(cJSON *o) {
    extern unsigned gatt_lost(void);
    extern void gatt_info(cJSON *);
    gatt_info(o);
    identity_info(o);
    NUM(o, "gattDrops", gatt_lost());
    NUM(o, "usbDrops", usb_drops);
    NUM(o, "usbRxErrors", usb_rx_errors);
    NUM(o, "usbTxErrors", usb_tx_errors);
    NUM(o, "usbBytesRx", usb_bytes_rx);
    NUM(o, "usbBytesTx", usb_bytes_tx);
    NUM(o, "queued", queue ? uxQueueMessagesWaiting(queue) : 0);
    NUM(o, "ioBusy", io_busy());
    NUM(o, "usbStack", serial_handle ? uxTaskGetStackHighWaterMark(serial_handle) : 0);
    NUM(o, "ioStack", io_handle ? uxTaskGetStackHighWaterMark(io_handle) : 0);
    NUM(o, "admission", memory_available(0));
    NUM(o, "apBootstrapSupported", ap_bootstrap_supported());
    NUM(o, "apBootstrap", ap_bootstrap_mode());
#ifdef PROBE_LINK_TEST
    extern void loopback_status(cJSON *);
    loopback_status(o);
#endif
}

void link_purge(void) {
    if (!mutex)
        return;
    xSemaphoreTake(mutex, portMAX_DELAY);
    for (unsigned i = 0; i < SLOTS; i++)
        if (slots[i].state == DONE) {
            memset(slots[i].reply, 0, sizeof slots[i].reply);
            slots[i].state = EMPTY;
        }
    xSemaphoreGive(mutex);
}

static void publish(slot_t *s) {
    memset(s->request, 0, sizeof s->request);
    xSemaphoreTake(mutex, portMAX_DELAY);
    s->completed = NOW;
    s->state = DONE;
    xSemaphoreGive(mutex);
}

static void io_worker(void *arg) {
    io_item_t item;
    for (;;) {
        if (!xQueueReceive(io_queue, &item, portMAX_DELAY))
            continue;
        if (item.kind == IO_SLOT)
            rpc_run(item.slot->request, item.slot->reply, item.slot->usb);
        else
            io_result = config_operational() && !ota_mutating_blocked()
                            ? report_execute(item.target_index, NULL)
                            : ESP_ERR_INVALID_STATE;
        completed = item;
        io_done = true;
    }
}

static atomic_uint heartbeat;
bool control_alive(void) {
    return management_ready && heartbeat && (uint32_t)NOW - heartbeat < 3000;
}

static void executor(void *arg) {
    monitor_bind_control();
    identity_init();
    jobs_boot();
    slot_t *s, *waiting = NULL, *delivery = NULL;
    for (;;) {
        heartbeat = NOW;
        if (io_done) {
            io_done = false;
            io_cancel_flag = false;
            report_complete();
            surveying = false;
            io_running = false;
            if (completed.slot)
                publish(completed.slot);
            else {
                job_delivery_done(io_result);
                if (delivery) {
                    snprintf(delivery->reply, sizeof delivery->reply,
                             "{\"error\":%d,\"message\":\"%s\",\"rev\":%u}", io_result,
                             esp_err_to_name(io_result), revision);
                    publish(delivery);
                    delivery = NULL;
                }
            }
        }
        uint32_t ticket = pending_command();
        if (ticket) {
            esp_err_t e = command_tick();
            if (!pending_command() && waiting) {
                if (!e && !strcmp(waiting->cmd, "reboot")) {
                    e = history_flush();
                    if (!e)
                        restart_at = NOW + 2500;
                }
                snprintf(waiting->reply, sizeof waiting->reply,
                         "{\"ticket\":%lu,\"error\":%d,\"message\":\"%s\",\"rev\":%u,\"phase\":%u}",
                         (unsigned long)ticket, e, esp_err_to_name(e), revision,
                         probe_save_phase());
                publish(waiting);
                waiting = NULL;
            }
        }
        if (xQueueReceive(queue, &s, pdMS_TO_TICKS(15))) {
            xSemaphoreTake(mutex, portMAX_DELAY);
            s->started = NOW;
            s->state = RUNNING;
            xSemaphoreGive(mutex);
            if (rpc_is_io_cmd(s->cmd)) {
                if (!enqueue((io_item_t){.kind = IO_SLOT, .slot = s}))
                    strcpy(s->reply, "{\"error\":259,\"message\":\"ESP_ERR_INVALID_STATE\"}");
                else
                    goto tick;
            } else {
                bool leased = io_busy();
                ticket = pending_command();
                rpc_run(s->request, s->reply, s->usb);
                if (!leased && io_busy()) {
                    delivery = s;
                    goto tick;
                }
                if (!ticket && pending_command()) {
                    waiting = s;
                    goto tick;
                }
            }
            publish(s);
        }
    tick:
        if (restart_at && NOW >= restart_at)
            esp_restart();
        summary_tick();
        ota_tick();
        beacon_tick();
        if (beacon_busy()) continue;
        if (!pending_command() && !restart_at && config_operational() && !ota_mutating_blocked()) {
            jobs_urgent_tick();
            if (!pending_command() && !io_busy()) {
                network_tick();
                jobs_tick();
                if (!pending_command() && !io_busy())
                    report_tick();
            }
        }
        if (!pending_command() && config_operational())
            live_tick();
        if (!surveying)
            gatt_tick();
    }
}

static void serial_task(void *arg) {
    unsigned n = 0;
    char buf[256];
    for (;;) {
        if (xQueueReceive(reports, serial_notice, 0)) {
            unsigned size = strlen(serial_notice->data);
            int out_len =
                snprintf(serial_out, OUTPUT, "!%08x:%08x:%s\n", size,
                         (unsigned)esp_rom_crc32_le(0, (uint8_t *)serial_notice->data, size),
                         serial_notice->data);
            if (out_len > 0 &&
                usb_serial_jtag_write_bytes(serial_out, out_len, pdMS_TO_TICKS(50)) == out_len)
                usb_bytes_tx += (unsigned)out_len;
            else
                usb_drops++;
        }
        int len = usb_serial_jtag_read_bytes(buf, sizeof buf, pdMS_TO_TICKS(10));
        if (len > 0)
            usb_bytes_rx += (unsigned)len;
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
                    unsigned chunk_max = startup ? startup->transport.usb_chunk : 512;
                    if (chunk_max < 64 || chunk_max > 4096)
                        chunk_max = 512;
                    int64_t tx_deadline = NOW + 1000;
                    for (unsigned pos = 0; pos < size + 20;) {
                        unsigned chunk = size + 20 - pos;
                        if (chunk > chunk_max)
                            chunk = chunk_max;
                        if (NOW >= tx_deadline) {
                            usb_tx_errors++;
                            break;
                        }
                        int w =
                            usb_serial_jtag_write_bytes(serial_out + pos, chunk, pdMS_TO_TICKS(50));
                        if (w < 0 || w > (int)chunk) {
                            usb_tx_errors++;
                            break;
                        }
                        // A full TX ring returns zero. Retry without losing the frame boundary.
                        if (!w) {
                            vTaskDelay(1);
                            continue;
                        }
                        usb_bytes_tx += (unsigned)w;
                        pos += chunk;
                    }
                } else if (n > 0) {
                    usb_rx_errors++;
                }
                n = 0;
            } else if (n < INPUT + 20)
                serial_in[n++] = buf[i];
            else {
                usb_rx_errors++;
                n = 0;
            }
        }
    }
}

extern const char page[] asm("_binary_index_html_start");
static esp_err_t home(httpd_req_t *r) {
    httpd_resp_set_hdr(r, "Content-Security-Policy",
                       "default-src 'self'; script-src 'unsafe-inline'; "
                       "style-src 'unsafe-inline'; connect-src 'self' ws: wss:; "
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
    return (!strncmp(origin, "http://", 7) && !strcasecmp(origin + 7, host)) ||
           (!strncmp(origin, "https://", 8) && !strcasecmp(origin + 8, host));
}
static bool peer_ipv4(httpd_req_t *r, uint32_t *out_host_ip) {
    int fd = httpd_req_to_sockfd(r);
    if (fd < 0)
        return false;
    struct sockaddr_storage ss = {0};
    socklen_t len = sizeof ss;
    if (getpeername(fd, (struct sockaddr *)&ss, &len) != 0)
        return false;
    if (ss.ss_family == AF_INET) {
        *out_host_ip = ntohl(((struct sockaddr_in *)&ss)->sin_addr.s_addr);
        return true;
    }
    if (ss.ss_family == AF_INET6) {
        const uint8_t *a = ((struct sockaddr_in6 *)&ss)->sin6_addr.s6_addr;
        static const uint8_t v4map[12] = {0,0,0,0,0,0,0,0,0,0,0xff,0xff};
        if (!memcmp(a, v4map, 12)) {
            *out_host_ip = ((uint32_t)a[12] << 24) | ((uint32_t)a[13] << 16) |
                           ((uint32_t)a[14] << 8) | (uint32_t)a[15];
            return true;
        }
    }
    return false;
}

static bool is_rfc1918(uint32_t ip) {
    return (ip & 0xFF000000u) == 0x0A000000u ||
           (ip & 0xFFF00000u) == 0xAC100000u ||
           (ip & 0xFFFF0000u) == 0xC0A80000u;
}

static esp_err_t bootstrap_handler(httpd_req_t *r) {
    uint8_t mode = ap_bootstrap_mode();
    uint32_t ip = 0;
    bool allowed = false;
    if (mode && credential_ready && startup && !startup->net.https && local_origin(r) && peer_ipv4(r, &ip)) {
        if (mode == 1)
            allowed = (startup->net.mode == 2) && ((ip & 0xFFFFFF00u) == 0xC0A80400u);
        else if (mode == 2)
            allowed = is_rfc1918(ip);
    }
    httpd_resp_set_type(r, "application/json");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    if (!allowed) {
        httpd_resp_set_status(r, "403 Forbidden");
        return httpd_resp_sendstr(r, "{\"error\":\"forbidden\"}");
    }
    char body[96];
    snprintf(body, sizeof body, "{\"key\":\"%s\",\"quickstart\":true,\"mode\":%u}", access_key, mode);
    return httpd_resp_sendstr(r, body);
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
#ifdef CONFIG_ESP_HTTPS_SERVER_ENABLE
        if (server_https) {
            CHECK_RPC(httpd_ssl_stop(server));
            server = NULL;
            server_https = false;
            return ESP_OK;
        }
#endif
        CHECK_RPC(httpd_stop(server));
        server = NULL;
        server_https = false;
        return ESP_OK;
    }
    if (server)
        return ESP_OK;
    if (startup->net.https) {
#ifdef CONFIG_ESP_HTTPS_SERVER_ENABLE
        // Never silently downgrade from HTTPS to HTTP.
        if (!memory_available(28000))
            return ESP_ERR_NO_MEM;
        httpd_ssl_config_t sc = HTTPD_SSL_CONFIG_DEFAULT();
        sc.httpd.stack_size = 7168;
        sc.port_secure = startup->transport.wifi_port == 80 ? 443 : startup->transport.wifi_port;
        sc.httpd.max_open_sockets = startup->limits.clients > 3 ? 3 : startup->limits.clients;
        sc.httpd.lru_purge_enable = true;
        sc.httpd.recv_wait_timeout = sc.httpd.send_wait_timeout = startup->limits.idle_s;
        CHECK_RPC(identity_get(&sc.servercert, &sc.prvtkey_pem));
        sc.servercert_len = strlen((const char *)sc.servercert) + 1;
        sc.prvtkey_len = strlen((const char *)sc.prvtkey_pem) + 1;
        CHECK_RPC(httpd_ssl_start(&server, &sc));
        server_https = true;
#else
        return ESP_ERR_NOT_SUPPORTED;
#endif
    } else {
        httpd_config_t c = HTTPD_DEFAULT_CONFIG();
        c.stack_size = 5120;
        c.server_port = startup->transport.wifi_port;
        c.max_open_sockets = startup->limits.clients;
        c.lru_purge_enable = true;
        c.recv_wait_timeout = c.send_wait_timeout = startup->limits.idle_s;
        CHECK_RPC(httpd_start(&server, &c));
        server_https = false;
    }
    httpd_uri_t routes[] = {
        {.uri = "/", .method = HTTP_GET, .handler = home},
        {.uri = "/bootstrap", .method = HTTP_GET, .handler = bootstrap_handler},
        {.uri = "/rpc", .method = HTTP_POST, .handler = post},
        {.uri = "/ws", .method = HTTP_GET, .handler = websocket, .is_websocket = true}};
    for (int i = 0; i < 4; i++) {
        esp_err_t e = httpd_register_uri_handler(server, routes + i);
        if (e) {
            web_enable(false);
            return e;
        }
    }
    return ESP_OK;
}

static void cleanup_management(void) {
    management_ready = false;
    if (rpc_handle) {
        vTaskDelete(rpc_handle);
        rpc_handle = NULL;
    }
    if (io_handle) {
        vTaskDelete(io_handle);
        io_handle = NULL;
    }
    if (serial_handle) {
        vTaskDelete(serial_handle);
        serial_handle = NULL;
    }
    if (usb_driver_installed) {
        usb_serial_jtag_driver_uninstall();
        usb_driver_installed = false;
    }
    if (io_queue) {
        vQueueDelete(io_queue);
        io_queue = NULL;
    }
    if (queue) {
        vQueueDelete(queue);
        queue = NULL;
    }
    if (reports) {
        vQueueDelete(reports);
        reports = NULL;
        free(report_storage);
        report_storage = NULL;
    }
    if (mutex) {
        vSemaphoreDelete(mutex);
        mutex = NULL;
    }
    free(slots);
    slots = NULL;
    free(effective);
    effective = NULL;
    free(startup);
    startup = NULL;
    free(http_in);
    http_in = NULL;
    free(http_out);
    http_out = NULL;
    free(serial_in);
    serial_in = NULL;
    free(serial_out);
    serial_out = NULL;
    free(serial_notice);
    serial_notice = NULL;
}

static void *json_alloc(size_t bytes) { return EXT(bytes); }

esp_err_t management_start(void) {
    cJSON_InitHooks(&(cJSON_Hooks){.malloc_fn = json_alloc, .free_fn = free});
    slots = EXT(sizeof(*slots) * SLOTS);
    report_storage = EXT(2*sizeof(notice_t));
    if (report_storage)
        reports = xQueueCreateStatic(2,sizeof(notice_t),report_storage,&report_control);
    io_queue = xQueueCreate(4, sizeof(io_item_t));
    mutex = xSemaphoreCreateMutex();
    effective = EXT(sizeof(*effective));
    startup = EXT(sizeof(*startup));
    revision = esp_random() ?: 1;
    http_in = EXT(INPUT + 1);
    http_out = EXT(OUTPUT);
    serial_in = EXT(INPUT + 22);
    serial_out = EXT(OUTPUT + 22);
    serial_notice = EXT(sizeof(*serial_notice));
    if (!slots || !reports || !io_queue || !mutex || !startup || !effective || !http_in ||
        !http_out || !serial_in || !serial_out || !serial_notice) {
        cleanup_management();
        return ESP_ERR_NO_MEM;
    }
    if (probe_get(startup) != ESP_OK) {
        probe_defaults_into(startup);
        degraded_config = true;
    }
    queue = xQueueCreate(startup->limits.queue ? startup->limits.queue : 4, sizeof(slot_t *));
    if (!queue) {
        cleanup_management();
        return ESP_ERR_NO_MEM;
    }
    *effective = *startup;
    if (credential() == ESP_OK) {
        credential_ready = true;
    } else {
        memset(access_key, 0, sizeof access_key);
        credential_ready = false;
    }
    usb_serial_jtag_driver_config_t cfg = {.rx_buffer_size = 1024, .tx_buffer_size = 2048};
    esp_err_t e = usb_serial_jtag_driver_install(&cfg);
    if (e) {
        cleanup_management();
        return e;
    }
    usb_driver_installed = true;
    if (xTaskCreate(serial_task, "usb-rpc", 3584, NULL, 4, &serial_handle) != pdPASS ||
        xTaskCreate(io_worker, "io-rpc", 6144, NULL, 2, &io_handle) != pdPASS ||
        xTaskCreate(executor, "rpc", 9216, NULL, 3, &rpc_handle) != pdPASS) {
        cleanup_management();
        return ESP_ERR_NO_MEM;
    }
    management_ready = true;
#ifdef PROBE_LINK_TEST
    extern void loopback_start(void);
    loopback_start();
#endif
    return ESP_OK;
}
