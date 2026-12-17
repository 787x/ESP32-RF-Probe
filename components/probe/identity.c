#include "management.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/sha256.h"
#include "esp_random.h"
#include "nvs.h"

typedef struct {
    char cert[3072], key[2048];
} identity_t;
static identity_t *identity;
static char fingerprint[65];
static esp_err_t identity_error = ESP_ERR_NOT_FOUND;

static int random_bytes(void *arg, unsigned char *dst, size_t n) {
    esp_fill_random(dst, n);
    return 0;
}
static esp_err_t validate_pair(identity_t *v, char *digest) {
    if (!memchr(v->cert, 0, sizeof v->cert) || !memchr(v->key, 0, sizeof v->key))
        return ESP_ERR_INVALID_SIZE;
    mbedtls_x509_crt crt;
    mbedtls_pk_context pk;
    mbedtls_x509_crt_init(&crt);
    mbedtls_pk_init(&pk);
    uint8_t hash[32];
    bool bad = mbedtls_x509_crt_parse(&crt, (unsigned char *)v->cert, strlen(v->cert) + 1) ||
               mbedtls_pk_parse_key(&pk, (unsigned char *)v->key, strlen(v->key) + 1, NULL, 0,
                                    random_bytes, NULL) ||
               mbedtls_pk_check_pair(&crt.pk, &pk, random_bytes, NULL) ||
               mbedtls_sha256(crt.raw.p, crt.raw.len, hash, 0);
    if (!bad)
        for (int i = 0; i < 32; i++)
            sprintf(digest + 2 * i, "%02x", hash[i]);
    mbedtls_pk_free(&pk);
    mbedtls_x509_crt_free(&crt);
    return bad ? ESP_ERR_INVALID_ARG : ESP_OK;
}
static esp_err_t load(identity_t *v) {
    nvs_handle_t h;
    CHECK_RPC(nvs_open("pr4", NVS_READONLY, &h));
    size_t n = sizeof *v;
    esp_err_t e = nvs_get_blob(h, "tls1", v, &n);
    nvs_close(h);
    return e ?: (n == sizeof *v ? ESP_OK : ESP_ERR_INVALID_SIZE);
}
// Boot identity remains immutable for the lifetime of HTTPD, including reconnects.
void identity_init(void) {
    identity = EXT(sizeof *identity);
    identity_error = identity ? load(identity) : ESP_ERR_NO_MEM;
    if (!identity_error)
        identity_error = validate_pair(identity, fingerprint);
    if (identity_error) {
        free(identity);
        identity = NULL;
    }
}
esp_err_t identity_get(const uint8_t **cert, const uint8_t **key) {
    if (!identity)
        return identity_error;
    *cert = (uint8_t *)identity->cert;
    *key = (uint8_t *)identity->key;
    return ESP_OK;
}
void identity_info(cJSON *o) {
    STR(o, "tlsSHA256", fingerprint);
    NUM(o, "tlsIdentityError", identity_error);
}
esp_err_t identity_install(cJSON *p, cJSON *o) {
    const char *cert = str(p, "cert"), *key = str(p, "key");
    if (strcmp(str(p, "confirm"), "REPLACE TLS") || strlen(cert) >= sizeof identity->cert ||
        strlen(key) >= sizeof identity->key)
        return ESP_ERR_INVALID_ARG;
    identity_t *next = EXT(sizeof *next), *check = EXT(sizeof *check);
    esp_err_t e = ESP_ERR_NO_MEM;
    if (next && check) {
        strcpy(next->cert, cert);
        strcpy(next->key, key);
        char digest[65];
        e = validate_pair(next, digest);
        nvs_handle_t h;
        if (!e && !(e = nvs_open("pr4", NVS_READWRITE, &h))) {
            e = nvs_set_blob(h, "tls1", next, sizeof *next);
            if (!e)
                e = nvs_commit(h);
            nvs_close(h);
        }
        if (!e)
            e = load(check);
        if (!e && memcmp(next, check, sizeof *next))
            e = ESP_ERR_INVALID_RESPONSE;
        if (!e) {
            STR(o, "nextSHA256", digest);
            NUM(o, "restart", 1);
        }
    }
    free(check);
    free(next);
    return e;
}
