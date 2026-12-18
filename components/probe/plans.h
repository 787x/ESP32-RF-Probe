#pragma once
#include "nvs.h"
#include "esp_rom_crc.h"
#ifdef PROBE_MANAGEMENT_TEST
#define PLAN_NS "pr4_test"
#else
#define PLAN_NS "pr4"
#endif

typedef enum { PLAN_UNLOADED, PLAN_LOADED, PLAN_QUARANTINED } plan_state_t;

// Existing blob layout: magic, CRC32, fixed array. Absence alone means empty.
static esp_err_t read_plan(const char *key, uint32_t magic, void *items, size_t bytes) {
    nvs_handle_t h;
    esp_err_t e = nvs_open(PLAN_NS, NVS_READONLY, &h);
    if (e == ESP_ERR_NVS_NOT_FOUND) {
        memset(items, 0, bytes);
        return ESP_OK;
    }
    if (e)
        return e;
    uint32_t *buf = EXT(bytes + 8);
    size_t n = bytes + 8;
    e = buf ? nvs_get_blob(h, key, buf, &n) : ESP_ERR_NO_MEM;
    if (e == ESP_ERR_NVS_NOT_FOUND) {
        nvs_type_t type;
        e = nvs_find_key(h, key, &type);
        if (!e)
            e = ESP_ERR_NVS_TYPE_MISMATCH;
        else if (e == ESP_ERR_NVS_NOT_FOUND) {
            memset(items, 0, bytes);
            e = ESP_OK;
        }
    } else if (!e) {
        if (n < 8)
            e = ESP_ERR_INVALID_SIZE;
        else if (buf[0] != magic)
            e = ESP_ERR_INVALID_VERSION;
        else if (n != bytes + 8)
            e = ESP_ERR_INVALID_SIZE;
        else if (buf[1] != esp_rom_crc32_le(0, (uint8_t *)(buf + 2), bytes))
            e = ESP_ERR_INVALID_CRC;
        else
            memcpy(items, buf + 2, bytes);
    }
    free(buf);
    nvs_close(h);
    return e;
}

// Reload into a staging buffer before adopting. If recovering from a quarantined
// ambiguous commit and Flash actually changed, bump Revision exactly once.
static esp_err_t reload_plan(const char *key, uint32_t magic, void *items, size_t bytes,
                             plan_state_t *state, uint32_t *adopted_crc, bool *changed) {
    if (changed)
        *changed = false;
    if (*state == PLAN_LOADED)
        return ESP_OK;
    void *check = EXT(bytes);
    if (!check)
        return ESP_ERR_NO_MEM;
    esp_err_t e = read_plan(key, magic, check, bytes);
    if (e) {
        free(check);
        return e;
    }
    uint32_t crc = esp_rom_crc32_le(0, (const uint8_t *)check, bytes);
    bool was_quarantined = (*state == PLAN_QUARANTINED);
    bool diff = !was_quarantined || crc != *adopted_crc;
    memcpy(items, check, bytes);
    free(check);
    *adopted_crc = crc;
    *state = PLAN_LOADED;
    if (was_quarantined && diff)
        bump_revision();
    if (changed)
        *changed = diff;
    return ESP_OK;
}

// Reopen and verify even on a commit error. A confirmed write with an SDK
// error is quarantined until reload; never publish a speculative array.
static esp_err_t save_plan(const char *key, uint32_t magic, void *items, size_t bytes, unsigned id,
                           const void *next, size_t stride, plan_state_t *state,
                           uint32_t *adopted_crc) {
#ifdef PROBE_MANAGEMENT_TEST
    extern atomic_uint fail_plan;
    unsigned fault = atomic_exchange(&fail_plan, 0);
    if (fault == 1)
        return ESP_ERR_NO_MEM;
#endif
    uint32_t *buf = EXT(bytes + 8);
    void *check = EXT(bytes);
    if (!buf || !check) {
        free(buf);
        free(check);
        return ESP_ERR_NO_MEM;
    }
    uint8_t *data = (uint8_t *)(buf + 2);
    memcpy(data, items, bytes);
    memcpy(data + stride * id, next, stride);
    buf[0] = magic;
    buf[1] = esp_rom_crc32_le(0, data, bytes);
    nvs_handle_t h;
    esp_err_t e = nvs_open(PLAN_NS, NVS_READWRITE, &h);
    if (!e) {
#ifdef PROBE_MANAGEMENT_TEST
        if (fault == 2)
            e = ESP_ERR_NVS_NOT_ENOUGH_SPACE;
        else
#endif
            e = nvs_set_blob(h, key, buf, bytes + 8);
        if (!e)
            e = nvs_commit(h);
        nvs_close(h);
        esp_err_t r = read_plan(key, magic, check, bytes);
        if (r || memcmp(check, data, bytes))
            e = e ?: (r ?: ESP_ERR_INVALID_RESPONSE);
        if (e && (r || memcmp(check, items, bytes)))
            *state = PLAN_QUARANTINED;
    }
    if (!e) {
        memcpy(items, data, bytes);
        *adopted_crc = buf[1];
        *state = PLAN_LOADED;
        bump_revision();
    }
    free(check);
    free(buf);
    return e;
}
