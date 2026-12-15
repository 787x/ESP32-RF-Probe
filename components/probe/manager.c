#include "probe.h"
#include "monitor_internal.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs_flash.h"
#include <stdatomic.h>
#include <string.h>

#ifdef PROBE_TEST
#define CONFIG_NS "probe_test"
#else
#define CONFIG_NS "probe"
#endif

static SemaphoreHandle_t lock;
static nvs_handle_t handle;
static probe_config_t current;
static char buffer[PROBE_TEXT_MAX];
static bool loaded;
// Only initialization runs before the mutex exists. All later updates hold it.
static probe_config_state_t status = CONFIG_UNINITIALIZED;
static esp_err_t load_error = ESP_ERR_INVALID_STATE;
static probe_persistence_t persistence;

probe_persistence_t probe_persistence_status(void)
{
    SemaphoreHandle_t mutex = lock;
    if (mutex) xSemaphoreTake(mutex,portMAX_DELAY);
    probe_persistence_t result = persistence;
    if (mutex) xSemaphoreGive(mutex);
    return result;
}

probe_config_state_t probe_config_status(esp_err_t *error)
{
    SemaphoreHandle_t mutex = lock;
    if (mutex) xSemaphoreTake(mutex,portMAX_DELAY);
    probe_config_state_t result = status;
    if (error) *error = load_error;
    if (mutex) xSemaphoreGive(mutex);
    return result;
}

probe_config_state_t probe_config_state(void)
{
    return probe_config_status(NULL);
}

static esp_err_t set_status(probe_config_state_t state, esp_err_t error)
{
    status = state;
    load_error = error;
    return error;
}

static atomic_bool confirmed;

static void adopt_locked(const probe_config_t *cfg)
{
    current = *cfg;
    loaded = true;
    set_status(CONFIG_READY,ESP_OK);
    persistence = (probe_persistence_t){.synchronized = true};
}

static esp_err_t store_encoded_locked(void)
{
    esp_err_t err = nvs_set_str(handle,"snapshot",buffer);
    return err == ESP_OK ? nvs_commit(handle) : err;
}

static esp_err_t write_locked(const probe_config_t *cfg)
{
    esp_err_t err = probe_encode(cfg,buffer,sizeof(buffer));
    if (err != ESP_OK) return err;
    err = store_encoded_locked();
    // Keep clients on the previous snapshot until both the SDK and NVS agree.
    // The radio worker never enters the configuration manager.
    if (!err) err = monitor_commit_locked(cfg);
    if (err == ESP_OK) {
        adopt_locked(cfg);
        return ESP_OK;
    }

    // IDF writes in set_str. Only roll back a known prior snapshot. Preserve
    // the original fault pair across failed attempts to recover unknown data.
    if (loaded && persistence.synchronized) {
        esp_err_t rollback = probe_encode(&current,buffer,sizeof(buffer));
        if (rollback == ESP_OK) rollback = store_encoded_locked();
        persistence = (probe_persistence_t){
            .synchronized = rollback == ESP_OK, .save_error = err, .rollback_error = rollback
        };
        if (rollback != ESP_OK)
            ESP_LOGE(PROBE_TAG,"snapshot rollback failed: %s",esp_err_to_name(rollback));
    } else if (persistence.save_error == ESP_OK) {
        persistence.save_error = err;
    }
    return err;
}

static esp_err_t load_snapshot(bool initialize)
{
    if (!lock || !handle) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(lock,portMAX_DELAY);
    loaded = false;
    persistence.synchronized = false;
    size_t len = sizeof(buffer);
    esp_err_t err = nvs_get_str(handle,"snapshot",buffer,&len);
    // IDF 5.5 Storage::findItem can hide a page-level type mismatch.
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        nvs_type_t type;
        esp_err_t lookup = nvs_find_key(handle,"snapshot",&type);
        if (lookup == ESP_OK && type != NVS_TYPE_STR) err = ESP_ERR_NVS_TYPE_MISMATCH;
        else if (lookup != ESP_OK) err = lookup;
    }
    if (initialize && err == ESP_ERR_NVS_NOT_FOUND) {
        probe_config_t defaults = probe_defaults();
        err = write_locked(&defaults);
        if (err != ESP_OK) set_status(CONFIG_IO_FAILED,err);
    } else if (err == ESP_ERR_NVS_NOT_FOUND) {
        set_status(CONFIG_MISSING,err);
    } else if (err == ESP_OK) {
        probe_config_t candidate;
        err = !len || strnlen(buffer,len) != len-1 ? ESP_ERR_INVALID_SIZE :
              probe_decode(buffer,&candidate);
        if (!err) err = monitor_commit_locked(&candidate);
        if (err == ESP_OK) {
            adopt_locked(&candidate);
        } else if (err == ESP_ERR_INVALID_VERSION) {
            set_status(CONFIG_SCHEMA_MISMATCH,err);
        } else if (err == ESP_ERR_NOT_SUPPORTED) {
            set_status(CONFIG_UNSUPPORTED,err);
        } else {
            set_status(CONFIG_INVALID,err);
        }
    } else {
        bool malformed = err == ESP_ERR_NVS_TYPE_MISMATCH || err == ESP_ERR_NVS_INVALID_LENGTH;
        set_status(malformed ? CONFIG_INVALID : CONFIG_IO_FAILED,err);
    }
    if (err && !initialize) {
        esp_err_t stop = monitor_commit_locked(NULL);
        if (stop) ESP_LOGE(PROBE_TAG,"monitor shutdown failed: %s",esp_err_to_name(stop));
    }
    xSemaphoreGive(lock);
    return err;
}

esp_err_t monitor_start(unsigned mask)
{
    if (!mask || (mask & ~MON_ALL)) return ESP_ERR_INVALID_ARG;
    if (!lock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(lock,portMAX_DELAY);
    esp_err_t err = loaded ? monitor_start_locked(&current,mask) : ESP_ERR_INVALID_STATE;
    xSemaphoreGive(lock);
    return err;
}

esp_err_t probe_config_init(void)
{
    if (lock) return ESP_ERR_INVALID_STATE;
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) {
        return set_status(err == ESP_ERR_NVS_NEW_VERSION_FOUND ?
                          CONFIG_NVS_INCOMPATIBLE : CONFIG_NVS_INIT_FAILED,err);
    }
    err = nvs_open(CONFIG_NS,NVS_READWRITE,&handle);
    if (err != ESP_OK) return set_status(CONFIG_IO_FAILED,err);
    lock = xSemaphoreCreateMutex();
    if (!lock) {
        nvs_close(handle);
        handle = 0;
        return set_status(CONFIG_IO_FAILED,ESP_ERR_NO_MEM);
    }
    return load_snapshot(true);
}

esp_err_t probe_load(void)
{
    return load_snapshot(false);
}

esp_err_t probe_get(probe_config_t *out)
{
    if (!out) return ESP_ERR_INVALID_ARG;
    if (!lock || !handle) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(lock,portMAX_DELAY);
    esp_err_t err = loaded && status == CONFIG_READY ? ESP_OK : ESP_ERR_INVALID_STATE;
    if (err == ESP_OK) *out = current;
    xSemaphoreGive(lock);
    return err;
}

esp_err_t probe_save(const probe_config_t *cfg)
{
    if (!lock || !handle) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(lock,portMAX_DELAY);
    esp_err_t err = write_locked(cfg);
    xSemaphoreGive(lock);
    if (err == ESP_OK) {
        esp_err_t notify = probe_publish(CONFIG_SAVED);
        if (notify != ESP_OK) ESP_LOGW(PROBE_TAG,"save event: %s",esp_err_to_name(notify));
    }
    return err;
}

esp_err_t probe_restore(void)
{
    probe_config_t cfg = probe_defaults();
    return probe_save(&cfg);
}

esp_err_t probe_import(const char *text)
{
    probe_config_t cfg;
    esp_err_t err = probe_decode(text,&cfg);
    return err == ESP_OK ? probe_save(&cfg) : err;
}

esp_err_t probe_export(char *out, size_t size)
{
    probe_config_t cfg;
    esp_err_t err = probe_get(&cfg);
    return err == ESP_OK ? probe_encode(&cfg,out,size) : err;
}

void probe_gate_confirm(void)
{
    atomic_store(&confirmed,true);
}

bool probe_gate_required(void)
{
    probe_config_t cfg;
    return probe_get(&cfg) != ESP_OK ||
        (cfg.beacon_test.rf_gate && !atomic_load(&confirmed));
}
