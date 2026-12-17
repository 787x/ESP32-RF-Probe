#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_ota_ops.h"
#include "management.h"
#include "mbedtls/base64.h"
#include "mbedtls/sha256.h"

bool updating;
static const esp_partition_t *target;
static esp_ota_handle_t handle;
static size_t expected, offset;
static int64_t deadline;
static esp_err_t result;
static bool selected, verified;
bool upgrade_selected(void) { return selected; }
bool pending_verification(void) {
    if (verified)
        return false;
    esp_ota_img_states_t state;
    return !esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) &&
           state == ESP_OTA_IMG_PENDING_VERIFY;
}
static char expected_hash[65];
static mbedtls_sha256_context sha;
static esp_err_t abort_write(esp_err_t e) {
    if (handle)
        esp_ota_abort(handle);
    handle = 0;
    updating = false;
    radio_grant(RF_MANAGEMENT);
    mbedtls_sha256_free(&sha);
    result = e;
    return e;
}
static esp_err_t begin(cJSON *p) {
    if (updating || selected || pending_verification())
        return ESP_ERR_INVALID_STATE;
    if (strcmp(str(p, "confirm"), "INSTALL") || strlen(str(p, "sha256")) != 64 ||
        strspn(str(p, "sha256"), "0123456789abcdef") != 64)
        return ESP_ERR_INVALID_ARG;
    target = esp_ota_get_next_update_partition(NULL);
    size_t n = number(p, "size", 0);
    if (!target || target == esp_ota_get_running_partition() || n < 1024 || n > target->size)
        return ESP_ERR_INVALID_SIZE;
    monitor_status_t m;
    monitor_status(&m);
    if (m.phase != MON_IDLE)
        return ESP_ERR_INVALID_STATE;
    CHECK_RPC(history_flush());
    if (!memory_available(8192))
        return ESP_ERR_NO_MEM;
    CHECK_RPC(esp_ota_begin(target, OTA_WITH_SEQUENTIAL_WRITES, &handle));
    expected = n;
    offset = 0;
    updating = true;
    if (radio_grant(RF_UPGRADE))
        return abort_write(ESP_ERR_INVALID_STATE);
    deadline = NOW + 90000;
    strcpy(expected_hash, str(p, "sha256"));
    mbedtls_sha256_init(&sha);
    if (mbedtls_sha256_starts(&sha, 0))
        return abort_write(ESP_FAIL);
    return ESP_OK;
}
static esp_err_t append(const uint8_t *data, size_t n) {
    if (!n || n > expected - offset)
        return abort_write(ESP_ERR_INVALID_SIZE);
    if (!offset) {
        esp_image_header_t header;
        esp_app_desc_t desc;
        unsigned pos = sizeof(header) + sizeof(esp_image_segment_header_t);
        if (n < pos + sizeof desc)
            return abort_write(ESP_ERR_INVALID_SIZE);
        memcpy(&header, data, sizeof header);
        memcpy(&desc, data + pos, sizeof desc);
        if (header.magic != ESP_IMAGE_HEADER_MAGIC ||
            header.chip_id != CONFIG_IDF_FIRMWARE_CHIP_ID ||
            desc.magic_word != ESP_APP_DESC_MAGIC_WORD ||
            strncmp(desc.project_name, esp_app_get_description()->project_name,
                    sizeof desc.project_name))
            return abort_write(ESP_ERR_INVALID_VERSION);
    }
    esp_err_t e = esp_ota_write(handle, data, n);
    if (e)
        return abort_write(e);
    if (mbedtls_sha256_update(&sha, data, n))
        return abort_write(ESP_FAIL);
    offset += n;
    deadline = NOW + 90000;
    return ESP_OK;
}
static esp_err_t finish(void) {
    uint8_t hash[32];
    char actual[65];
    if (offset != expected)
        return ESP_ERR_INVALID_SIZE;
    if (mbedtls_sha256_finish(&sha, hash))
        return abort_write(ESP_FAIL);
    for (int i = 0; i < 32; i++)
        sprintf(actual + i * 2, "%02x", hash[i]);
    if (strcmp(actual, expected_hash))
        return abort_write(ESP_ERR_INVALID_CRC);
    esp_err_t e = esp_ota_end(handle);
    handle = 0;
    if (!e)
        e = history_flush();
    if (!e)
        e = esp_ota_set_boot_partition(target);
    selected = !e;
    return abort_write(e);
}
static esp_err_t fetch(cJSON *p) {
    const char *url = str(p, "url");
    if ((strncmp(url, "https://", 8) && strncmp(url, "http://", 7)) || strpbrk(url, "@?#"))
        return ESP_ERR_INVALID_ARG;
    CHECK_RPC(begin(p));
    esp_http_client_config_t cfg = {.url = url,
                                    .crt_bundle_attach = esp_crt_bundle_attach,
                                    .timeout_ms = 10000,
                                    .disable_auto_redirect = true};
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client)
        return abort_write(ESP_ERR_NO_MEM);
    esp_err_t e = esp_http_client_open(client, 0);
    if (!e && (esp_http_client_fetch_headers(client) != expected ||
               esp_http_client_get_status_code(client) != 200))
        e = ESP_ERR_INVALID_RESPONSE;
    char *buf = EXT(4096);
    if (!buf)
        e = ESP_ERR_NO_MEM;
    while (!e && offset < expected) {
        int n = esp_http_client_read(client, buf, 4096);
        e = n > 0 ? append((uint8_t *)buf, n) : ESP_ERR_INVALID_SIZE;
    }
    free(buf);
    esp_http_client_cleanup(client);
    return e ? abort_write(e) : finish();
}
esp_err_t ota_command(const char *cmd, cJSON *p, cJSON *o) {
    if (IS("ota.begin"))
        return begin(p);
    if (IS("ota.url"))
        return fetch(p);
    if (!updating)
        return ESP_ERR_INVALID_STATE;
    if (IS("ota.cancel"))
        return abort_write(ESP_OK);
    if (IS("ota.end"))
        return finish();
    if (!IS("ota.write") || number(p, "offset", UINT32_MAX) != offset)
        return ESP_ERR_INVALID_ARG;
    uint8_t *data = EXT(6144);
    if (!data)
        return ESP_ERR_NO_MEM;
    size_t n;
    const char *src = str(p, "data");
    esp_err_t e = mbedtls_base64_decode(data, 6144, &n, (const uint8_t *)src, strlen(src))
                      ? ESP_ERR_INVALID_ARG
                      : append(data, n);
    free(data);
    NUM(o, "offset", offset);
    return e;
}
void ota_tick(void) {
    if (updating && NOW > deadline)
        abort_write(ESP_ERR_TIMEOUT);
    if (!verified && management_ready && NOW > 10000) {
        esp_ota_img_states_t state;
        history_status_t h;
        if (!esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) &&
            state == ESP_OTA_IMG_PENDING_VERIFY) {
            if (probe_config_state() != CONFIG_READY || history_status(&h) ||
                h.index_state == H_INDEX_SCANNING ||
                heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < 16384)
                return;
#ifdef PROBE_FORCE_ROLLBACK
            result = esp_ota_mark_app_invalid_rollback_and_reboot();
            return;
#endif
            result = esp_ota_mark_app_valid_cancel_rollback();
            if (result)
                return;
        }
        verified = true;
    }
}
void ota_info(cJSON *o) {
    const esp_partition_t *part = esp_ota_get_running_partition();
    STR(o, "slot", part->label);
    NUM(o, "size", part->size);
    NUM(o, "uploading", updating);
    NUM(o, "offset", offset);
    NUM(o, "expected", expected);
    NUM(o, "selected", selected);
    NUM(o, "otaError", result);
    esp_ota_img_states_t state;
    if (!esp_ota_get_state_partition(part, &state))
        NUM(o, "otaState", state);
    // The SDK verifies the other image. Avoid rescanning a multi-MiB slot on every poll.
    static int candidate = -1;
    if (!updating && candidate < 0)
        candidate = esp_ota_check_rollback_is_possible();
    if (!updating && !selected)
        NUM(o, "rollbackCandidate", candidate);
}
