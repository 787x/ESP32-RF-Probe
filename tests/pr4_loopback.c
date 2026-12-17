// Only linked into the explicitly selected isolated test build.
// Exercise the real lwIP sockets and HTTPD without switching the host WLAN.
#include "esp_random.h"
#include "esp_http_client.h"
#include "lwip/sockets.h"
#include "management.h"
#include <stdlib.h>
static atomic_uint checks;
static atomic_int failed;
#define REQUIRE(x)                                                                                 \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            failed = __LINE__;                                                                     \
            goto end;                                                                              \
        }                                                                                          \
    } while (0)

static int tcp(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    struct timeval tv = {.tv_sec = 3};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    struct sockaddr_in dst = {.sin_family = AF_INET,
                              .sin_port = htons(startup->transport.wifi_port),
                              .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    if (connect(fd, (struct sockaddr *)&dst, sizeof dst)) {
        close(fd);
        return -1;
    }
    return fd;
}
static bool headers(int fd, char *buf) {
    for (int n = 0; n < 1023; n++) {
        if (recv(fd, buf + n, 1, 0) != 1)
            return false;
        buf[n + 1] = 0;
        if (n >= 3 && !memcmp(buf + n - 3, "\r\n\r\n", 4))
            return true;
    }
    return false;
}
static bool read_all(int fd, char *data, int n) {
    while (n > 0) {
        int r = recv(fd, data, n, 0);
        if (r <= 0)
            return false;
        n -= r;
        data += r;
    }
    *data = 0;
    return true;
}
static bool post(char *buf, const char *body) {
    int fd = tcp();
    if (fd < 0)
        return false;
    int n = snprintf(
        buf, 1024,
        "POST /rpc HTTP/1.1\r\nHost: 127.0.0.1\r\nOrigin: http://127.0.0.1\r\nContent-Type: "
        "application/octet-stream\r\nContent-Length: %u\r\nConnection: close\r\n\r\n%s",
        (unsigned)strlen(body), body);
    bool ok = send(fd, buf, n, 0) == n && headers(fd, buf);
    char *p = ok ? strstr(buf, "Content-Length: ") : NULL;
    int len = p ? atoi(p + 16) : 0;
    ok = len > 0 && len < OUTPUT && read_all(fd, buf, len);
    close(fd);
    return ok;
}
static bool ws(int fd, char *buf, const char *s) {
    uint8_t tmp[132];
    unsigned n = strlen(s);
    if (n > 125)
        return false;
    tmp[0] = 0x81;
    tmp[1] = 0x80 | n;
    esp_fill_random(tmp + 2, 4);
    for (int j = 0; j < n; j++)
        tmp[6 + j] = s[j] ^ tmp[2 + (j % 4)];
    if (send(fd, tmp, n + 6, 0) != n + 6 || !read_all(fd, (char *)tmp, 2) || tmp[0] != 0x81)
        return false;
    n = tmp[1];
    if (n == 126) {
        if (!read_all(fd, (char *)tmp, 2))
            return false;
        n = tmp[0] * 256 + tmp[1];
    }
    return n && n < OUTPUT && read_all(fd, buf, n);
}
static bool tls_post(char *buf,const char *body,const char *name) {
    const uint8_t *cert,*private_key;
    if (identity_get(&cert,&private_key)) return false;
    esp_http_client_config_t cfg={
        .url="https://127.0.0.1/rpc",
        .port=startup->transport.wifi_port==80 ? 443 : startup->transport.wifi_port,
        .common_name=name, .cert_pem=(const char *)cert,
        .method=HTTP_METHOD_POST,.timeout_ms=5000,.disable_auto_redirect=true
    };
    esp_http_client_handle_t client=esp_http_client_init(&cfg);
    if (!client) return false;
    int n=strlen(body);
    esp_err_t err=esp_http_client_set_header(client,"Content-Type","application/octet-stream");
    if (!err) err=esp_http_client_open(client,n);
    if (!err && esp_http_client_write(client,body,n)!=n) err=ESP_FAIL;
    int len=err ? -1 : esp_http_client_fetch_headers(client);
    bool ok=len>0 && len<OUTPUT && esp_http_client_get_status_code(client)==200 &&
            esp_http_client_read_response(client,buf,len)==len;
    if (ok) buf[len]=0;
    esp_http_client_cleanup(client);
    return ok;
}
static void run(void *arg) {
    char body[192];
    int fd = -1;
    char *buf = EXT(OUTPUT);
    REQUIRE(buf);
    for (unsigned k = 0; k < 7500 && !online; k++)
        vTaskDelay(1);
    REQUIRE(online);
    if (startup->net.https) {
        for (unsigned k=0;k<12000 && !clock_trusted();k++) vTaskDelay(1);
        REQUIRE(clock_trusted());
        REQUIRE(!tls_post(buf,"RP1 neg wrong {}","wrong.invalid"));
        checks |= 16;
        snprintf(body,sizeof body,"RP1 tls1 %s {\"cmd\":\"status\"}", access_key);
        REQUIRE(tls_post(buf,body,"probe.test") && strstr(buf,"accepted"));
        checks |= 32;
        snprintf(body,sizeof body,"RP1 tls1 %s ?",access_key);
        for (int i=0;i<10;i++) {
            REQUIRE(tls_post(buf,body,"probe.test"));
            if (strstr(buf,"\"done\"")) break;
            vTaskDelay(1);
        }
        REQUIRE(strstr(buf,"\"firmware\"") && strstr(buf,"\"error\":0"));
        checks |= 64;
        goto end;
    }
    REQUIRE(post(buf, "RP1 reject wrong {\"cmd\":\"status\"}") && strstr(buf, "unauthorized"));
    checks |= 1;
    snprintf(body, sizeof body, "RP1 h%lu %s {\"cmd\":\"schema\"}", (unsigned long)revision,
             access_key);
    REQUIRE(post(buf, body) && strstr(buf, "accepted"));
    snprintf(body, sizeof body, "RP1 h%lu %s ?", (unsigned long)revision, access_key);
    for (int i = 0; i < 20; i++) {
        vTaskDelay(5);
        REQUIRE(post(buf, body));
        if (strstr(buf, "\"done\""))
            break;
    }
    REQUIRE(strstr(buf, "system.name") && strstr(buf, "\"error\":0"));
    checks |= 2;
    fd = tcp();
    REQUIRE(fd >= 0);
    const char *upgrade =
        "GET /ws HTTP/1.1\r\nHost: 127.0.0.1\r\nOrigin: http://127.0.0.1\r\nUpgrade: "
        "websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: "
        "dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n";
    REQUIRE(send(fd, upgrade, strlen(upgrade), 0) == strlen(upgrade) && headers(fd, buf) &&
            strstr(buf, "101"));
    checks |= 4;
    snprintf(body, sizeof body, "RP1 w%lu %s {\"cmd\":\"status\"}", (unsigned long)revision,
             access_key);
    REQUIRE(ws(fd, buf, body) && strstr(buf, "accepted"));
    snprintf(body, sizeof body, "RP1 w%lu %s ?", (unsigned long)revision, access_key);
    for (int i = 0; i < 20; i++) {
        vTaskDelay(5);
        REQUIRE(ws(fd, buf, body));
        if (strstr(buf, "\"done\""))
            break;
    }
    REQUIRE(strstr(buf, "\"firmware\"") && strstr(buf, "\"error\":0"));
    checks |= 8;
end:
    if (fd >= 0)
        close(fd);
    free(buf);
    vTaskDelete(NULL);
}
void loopback_start(void) {
    if (xTaskCreate(run, "local-test", 7168, NULL, 2, NULL) != pdPASS)
        failed = __LINE__;
}
void loopback_status(cJSON *o) {
    NUM(o, "loopback", checks);
    NUM(o, "loopFailure", failed);
}
