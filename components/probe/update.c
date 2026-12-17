#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "esp_rom_crc.h"
#include "management.h"
#include "mbedtls/base64.h"
#include "mbedtls/sha256.h"

atomic_bool updating;
static atomic_bool downloading, verify_failed;
enum { CLOSED, WRITING, CANCEL_REQUESTED, COMMITTING };
static atomic_int stage;

static const esp_partition_t *target;
static esp_ota_handle_t handle;
static atomic_uint expected, offset, ota_session;
static size_t last_chunk_offset, last_chunk_len;
static uint8_t last_digest[32];
static int64_t deadline;
static atomic_int result;
static atomic_bool selected, verified, last_cancelled;

bool upgrade_selected(void) { return selected; }
bool pending_verification(void) {
    if (verified)
        return false;
    esp_ota_img_states_t state;
    return !esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) &&
           state == ESP_OTA_IMG_PENDING_VERIFY;
}
ota_phase_t ota_current_phase(void) {
    if (updating)
        return OTA_PHASE_UPLOADING;
    if (selected)
        return OTA_PHASE_SELECTED;
    if (pending_verification())
        return OTA_PHASE_PENDING_VERIFY;
    if (last_cancelled)
        return OTA_PHASE_CANCELLED;
    if (result)
        return OTA_PHASE_FAILED;
    return verified ? OTA_PHASE_CONFIRMED : OTA_PHASE_NORMAL;
}
bool ota_mutating_blocked(void) { return updating || selected || pending_verification(); }

static char expected_hash[65];
static mbedtls_sha256_context sha;
#define OTA_HDR_NEED                                                                               \
    (sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t))
static uint8_t hdr_buf[OTA_HDR_NEED];
static size_t hdr_len;
static bool hdr_verified;

static esp_err_t abort_write(esp_err_t e) {
    if (handle)
        esp_ota_abort(handle);
    handle = 0;
    last_cancelled = atomic_exchange(&stage, CLOSED) == CANCEL_REQUESTED;
    downloading = false;
    updating = false;
    hdr_len = 0;
    hdr_verified = false;

    last_chunk_len = 0;
    radio_grant(RF_MANAGEMENT);
    mbedtls_sha256_free(&sha);
    result = e;
    return e;
}

static esp_err_t begin(cJSON *p, cJSON *o) {
    if (updating || selected || pending_verification())
        return ESP_ERR_INVALID_STATE;
    const char *confirm = NULL, *sha_str = NULL;
    uint32_t n = 0;
    if (!opt_str(p, "confirm", "", &confirm) || strcmp(confirm, "INSTALL") ||
        !opt_str(p, "sha256", "", &sha_str) || strlen(sha_str) != 64 ||
        strspn(sha_str, "0123456789abcdef") != 64 || !opt_u32(p, "size", 0, 1024, UINT32_MAX, &n))
        return ESP_ERR_INVALID_ARG;
    target = esp_ota_get_next_update_partition(NULL);
    if (!target || target == esp_ota_get_running_partition() || n > target->size)
        return ESP_ERR_INVALID_SIZE;
    monitor_status_t m;
    monitor_status(&m);
    if (m.phase != MON_IDLE)
        return ESP_ERR_INVALID_STATE;
    if (!memory_available(8192))
        return ESP_ERR_NO_MEM;
    CHECK_RPC(radio_grant(RF_UPGRADE));
    esp_err_t e = history_flush();
    if (!e)
        e = esp_ota_begin(target, OTA_WITH_SEQUENTIAL_WRITES, &handle);
    if (e) {
        radio_grant(RF_MANAGEMENT);
        result = e;
        return e;
    }
    expected = n;
    offset = 0;
    hdr_len = 0;
    hdr_verified = false;
    last_chunk_offset = 0;
    last_chunk_len = 0;
    result = 0;
    ota_session = esp_random() ?: 1;

    last_cancelled = false;
    downloading = io_owner();
    stage = WRITING;
    updating = true;
    deadline = NOW + 90000;
    strcpy(expected_hash, sha_str);
    mbedtls_sha256_init(&sha);
    if (mbedtls_sha256_starts(&sha, 0))
        return abort_write(ESP_FAIL);
    if (o)
        NUM(o, "otaSession", ota_session);
    return ESP_OK;
}

static esp_err_t validate_header(const uint8_t *buf) {
    esp_image_header_t header;
    esp_app_desc_t desc;
    unsigned pos = sizeof(header) + sizeof(esp_image_segment_header_t);
    memcpy(&header, buf, sizeof header);
    memcpy(&desc, buf + pos, sizeof desc);
    if (header.magic != ESP_IMAGE_HEADER_MAGIC ||
        header.chip_id != CONFIG_IDF_FIRMWARE_CHIP_ID ||
        desc.magic_word != ESP_APP_DESC_MAGIC_WORD ||
        strncmp(desc.project_name, esp_app_get_description()->project_name,
                sizeof desc.project_name))
        return ESP_ERR_INVALID_VERSION;
    return ESP_OK;
}

static esp_err_t append(const uint8_t *data, size_t n) {
    if (!n || n > expected - offset)
        return abort_write(ESP_ERR_INVALID_SIZE);
    if (!hdr_verified) {
        size_t need = OTA_HDR_NEED - hdr_len;
        size_t take = n < need ? n : need;
        memcpy(hdr_buf + hdr_len, data, take);
        hdr_len += take;
        if (hdr_len == OTA_HDR_NEED) {
            esp_err_t ve = validate_header(hdr_buf);
            if (ve)
                return abort_write(ve);
            esp_err_t we = esp_ota_write(handle, hdr_buf, OTA_HDR_NEED);
            if (we)
                return abort_write(we);
            hdr_verified = true;
            if (n > take) {
                we = esp_ota_write(handle, data + take, n - take);
                if (we)
                    return abort_write(we);
            }
        }
    } else {
        esp_err_t e = esp_ota_write(handle, data, n);
        if (e)
            return abort_write(e);
    }
    if (mbedtls_sha256_update(&sha, data, n))
        return abort_write(ESP_FAIL);
    last_chunk_offset = offset;
    last_chunk_len = n;
    if (mbedtls_sha256(data, n, last_digest, 0))
        return abort_write(ESP_FAIL);
    offset += n;
    deadline = NOW + 90000;
    return ESP_OK;
}

static esp_err_t finish(void) {
    uint8_t hash[32];
    char actual[65];
    if (!hdr_verified || offset != expected)
        return abort_write(ESP_ERR_INVALID_SIZE);
    int writing = WRITING;
    if (!atomic_compare_exchange_strong(&stage, &writing, COMMITTING))
        return abort_write(ESP_ERR_INVALID_STATE);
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

static esp_err_t fetch(cJSON *p, cJSON *o) {
    const char *url = NULL;
    if (!opt_str(p, "url", "", &url) ||
        (strncmp(url, "https://", 8) && strncmp(url, "http://", 7)) || strpbrk(url, "@?# "))
        return ESP_ERR_INVALID_ARG;
    if (!online || !io_owner())
        return ESP_ERR_INVALID_STATE;
    CHECK_RPC(begin(p, o));
    esp_http_client_config_t cfg = {.url = url,
                                    .crt_bundle_attach = esp_crt_bundle_attach,
                                    .timeout_ms = 10000,
                                    .disable_auto_redirect = true};
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client)
        return abort_write(ESP_ERR_NO_MEM);
    esp_err_t e = esp_http_client_open(client, 0);
    if (!e && (esp_http_client_fetch_headers(client) != (int64_t)expected ||
               esp_http_client_get_status_code(client) != 200))
        e = ESP_ERR_INVALID_RESPONSE;
    char *buf = EXT(4096);
    if (!buf)
        e = ESP_ERR_NO_MEM;
    while (!e && offset < expected) {
        if (stage == CANCEL_REQUESTED) {
            e = ESP_ERR_INVALID_STATE;
            break;
        }
        int n = esp_http_client_read(client, buf, 4096);
        if (stage == CANCEL_REQUESTED || NOW > deadline) {
            e = ESP_ERR_TIMEOUT;
            break;
        }
        e = n > 0 ? append((uint8_t *)buf, (size_t)n) : ESP_ERR_INVALID_SIZE;
    }
    free(buf);
    esp_http_client_cleanup(client);
    return e ? (updating ? abort_write(e) : e) : finish();
}

esp_err_t ota_command(const char *cmd, cJSON *p, cJSON *o) {
    if (IS("ota.begin"))
        return begin(p, o);
    if (IS("ota.url"))
        return fetch(p, o);
    uint32_t req_sess = 0;
    if (!updating || !opt_u32(p, "otaSession", 0, 1, UINT32_MAX, &req_sess) || !req_sess ||
        req_sess != ota_session)
        return ESP_ERR_INVALID_STATE;
    if (IS("ota.cancel")) {
        bool url = downloading;
        int writing = WRITING;
        if (!atomic_compare_exchange_strong(&stage, &writing, CANCEL_REQUESTED))
            return ESP_ERR_INVALID_STATE;
        return url ? ESP_ERR_NOT_FINISHED : abort_write(ESP_OK);
    }
    if (downloading || stage != WRITING)
        return ESP_ERR_INVALID_STATE;
    if (IS("ota.end"))
        return finish();
    if (!IS("ota.write"))
        return ESP_ERR_NOT_SUPPORTED;
    uint32_t req_off = 0;
    const char *src = NULL;
    if (!ITEM(p, "offset") || !opt_u32(p, "offset", 0, 0, UINT32_MAX, &req_off) ||
        !opt_str(p, "data", "", &src) || !*src)
        return ESP_ERR_INVALID_ARG;
    uint8_t *data = EXT(6144);
    if (!data)
        return ESP_ERR_NO_MEM;
    size_t n = 0;
    if (mbedtls_base64_decode(data, 6144, &n, (const uint8_t *)src, strlen(src))) {
        free(data);
        return ESP_ERR_INVALID_ARG;
    }
    // Idempotent duplicate chunk handling: exact retry of previous chunk returns current offset.
    uint8_t digest[32];
    if (last_chunk_len && req_off == last_chunk_offset && n == last_chunk_len &&
        !mbedtls_sha256(data, n, digest, 0) && !memcmp(digest, last_digest, sizeof digest)) {
        free(data);
        NUM(o, "offset", offset);
        NUM(o, "duplicate", 1);
        return ESP_OK;
    }
    if (req_off != offset) {
        free(data);
        NUM(o, "offset", offset);
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t e = append(data, n);
    free(data);
    NUM(o, "offset", offset);
    return e;
}

void ota_tick(void) {
    if (!io_busy() && updating && !downloading && NOW > deadline)
        abort_write(ESP_ERR_TIMEOUT);
}

extern bool control_alive(void);
static atomic_bool core_ready;
void validation_ready(bool ok) { core_ready = ok; }
static void reject_image(void) {
    verify_failed = true;
    result = esp_ota_mark_app_invalid_rollback_and_reboot();
    ESP_LOGE(PROBE_TAG, "rollback unavailable: %s", esp_err_to_name(result));
}
static void supervise(void *unused) {
    while (NOW < 60000) {
        vTaskDelay(pdMS_TO_TICKS(500));
        if (NOW < 10000 || !core_ready || !control_alive())
            continue;
        history_status_t h;
        if (probe_config_state() != CONFIG_READY || !probe_persistence_status().synchronized ||
            history_status(&h) || h.index_state == H_INDEX_SCANNING ||
            heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < 16384 ||
            heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < 8192)
            continue;
#ifdef PROBE_FORCE_ROLLBACK
        break;
#else
        result = esp_ota_mark_app_valid_cancel_rollback();
        if (!result)
            verified = true;
        break;
#endif
    }
    if (!verified)
        reject_image();
    vTaskDelete(NULL);
}
void validation_start(void) {
    if (pending_verification()) {
        if (xTaskCreate(supervise, "ota-verify", 4096, NULL, 4, NULL) != pdPASS)
            reject_image();
    } else {
        esp_ota_img_states_t s;
        verified = !esp_ota_get_state_partition(esp_ota_get_running_partition(), &s) &&
                   s == ESP_OTA_IMG_VALID;
    }
}

void ota_info(cJSON *o) {
    const esp_partition_t *part = esp_ota_get_running_partition();
    STR(o, "slot", part->label);
    NUM(o, "size", part->size);
    NUM(o, "otaUrl", downloading);
    NUM(o, "otaStage", stage);
    NUM(o, "verifyFailed", verify_failed);
    NUM(o, "uploading", updating);
    NUM(o, "otaSession", ota_session);
    NUM(o, "offset", offset);
    NUM(o, "expected", expected);
    NUM(o, "selected", selected);
    NUM(o, "verified", verified);
    NUM(o, "otaPhase", ota_current_phase());
    NUM(o, "otaError", result);
    esp_ota_img_states_t state;
    if (!esp_ota_get_state_partition(part, &state))
        NUM(o, "otaState", state);
    // The SDK verifies the other image. Avoid rescanning a multi-MiB slot on every poll.
    static int candidate = -1;
    if (!io_busy() && !updating && candidate < 0)
        candidate = esp_ota_check_rollback_is_possible();
    if (!updating && !selected)
        NUM(o, "rollbackCandidate", candidate);
}
