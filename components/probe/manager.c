#include "probe.h"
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
static atomic_bool confirmed;

static esp_err_t write_locked(const probe_config_t *cfg)
{
    esp_err_t err = probe_encode(cfg,buffer,sizeof(buffer));
    if (err == ESP_OK) err = nvs_set_str(handle,"snapshot",buffer);
    if (err == ESP_OK) err = nvs_commit(handle);
    if (err == ESP_OK) {
        current = *cfg;
        loaded = true;
    }
    return err;
}

esp_err_t probe_load(void)
{
    if (!lock || !handle) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(lock,portMAX_DELAY);
    size_t len = sizeof(buffer);
    esp_err_t err = nvs_get_str(handle,"snapshot",buffer,&len);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        probe_config_t defaults = probe_defaults();
        err = write_locked(&defaults);
    } else if (err == ESP_OK) {
        probe_config_t candidate;
        err = probe_decode(buffer,&candidate);
        if (err == ESP_OK) {
            current = candidate;
            loaded = true;
        }
    }
    xSemaphoreGive(lock);
    return err;
}

esp_err_t probe_config_init(void)
{
    if (lock) return ESP_ERR_INVALID_STATE;
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) return err;
    err = nvs_open(CONFIG_NS,NVS_READWRITE,&handle);
    if (err != ESP_OK) return err;
    lock = xSemaphoreCreateMutex();
    if (!lock) {
        nvs_close(handle);
        handle = 0;
        return ESP_ERR_NO_MEM;
    }
    return probe_load();
}

esp_err_t probe_get(probe_config_t *out)
{
    if (!out) return ESP_ERR_INVALID_ARG;
    if (!lock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(lock,portMAX_DELAY);
    esp_err_t err = loaded ? ESP_OK : ESP_ERR_INVALID_STATE;
    if (loaded) *out = current;
    xSemaphoreGive(lock);
    return err;
}

esp_err_t probe_save(const probe_config_t *cfg)
{
    if (!lock) return ESP_ERR_INVALID_STATE;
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
