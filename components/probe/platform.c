#include "probe.h"
#include "esp_app_desc.h"
#include "esp_flash.h"
#include "esp_efuse.h"
#include "esp_efuse_table.h"
#include "soc/soc_caps.h"
#include "esp_heap_caps.h"
#include "esp_partition.h"
#include "esp_psram.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include <stdlib.h>
#include <stdatomic.h>
#include <time.h>

static QueueHandle_t events;
static probe_cap_t psram_cap = CAP_UNAVAILABLE;
static probe_listener_t listeners[6];
static unsigned used;
static atomic_uint dropped;
static probe_info_t boot = {.config_error = ESP_ERR_INVALID_STATE,
                            .hardware_error = ESP_ERR_INVALID_STATE};

esp_err_t probe_subscribe(probe_listener_t fn)
{
    if (!fn) return ESP_ERR_INVALID_ARG;
    if (used == sizeof(listeners)/sizeof(*listeners)) return ESP_ERR_NO_MEM;
    listeners[used++] = fn;
    return ESP_OK;
}

esp_err_t probe_publish(probe_event_t event)
{
    if ((unsigned)event > HEALTH_TICK) return ESP_ERR_INVALID_ARG;
    if (!events) return ESP_ERR_INVALID_STATE;
    if (xQueueSend(events,&event,0) == pdTRUE) return ESP_OK;
    atomic_fetch_add(&dropped,1);
    return ESP_ERR_TIMEOUT;
}

bool probe_dispatch(uint32_t wait_ms)
{
    probe_event_t event;
    if (!events) {
        vTaskDelay(pdMS_TO_TICKS(wait_ms));
        return false;
    }
    if (!xQueueReceive(events,&event,pdMS_TO_TICKS(wait_ms))) return false;
    for (unsigned i = 0; i < used; i++) listeners[i](event);
    return true;
}

probe_cap_t probe_capability(probe_feature_t feature)
{
    if (boot.state == INITIALIZING) return CAP_UNAVAILABLE;
    switch (feature) {
    case FEATURE_CONFIG: return probe_config_state() == CONFIG_READY ? CAP_ON : CAP_UNAVAILABLE;
    case FEATURE_HEALTH: return events && !boot.listener_error ? CAP_ON : CAP_UNAVAILABLE;
    case FEATURE_HEALTH_LOG: return !events || boot.listener_error ? CAP_UNAVAILABLE :
        (esp_log_level_get(PROBE_TAG) < ESP_LOG_INFO ? CAP_OFF : CAP_ON);
    case FEATURE_PSRAM: return psram_cap;
    case FEATURE_WIFI_5:
        return SOC_WIFI_SUPPORT_5G ? CAP_NO_BUILD : CAP_NO_HW;
    case FEATURE_WIFI: case FEATURE_BEACON:
        return boot.chip.features & CHIP_FEATURE_WIFI_BGN ? CAP_NO_BUILD : CAP_NO_HW;
    case FEATURE_BLE:
        return boot.chip.features & CHIP_FEATURE_BLE ? CAP_NO_BUILD : CAP_NO_HW;
    case FEATURE_154:
        return boot.chip.features & CHIP_FEATURE_IEEE802154 ? CAP_NO_BUILD : CAP_NO_HW;
    case FEATURE_STORAGE: case FEATURE_TRANSPORT: case FEATURE_SCHEDULER: return CAP_NO_BUILD;
    default: return CAP_UNAVAILABLE;
    }
}

probe_state_t probe_select(uint32_t mode)
{
    if (mode == NETWORK_STANDBY) return STANDBY;
    if (mode == MANUAL) return MANUAL_IDLE;
    return MODE_UNAVAILABLE;
}

static esp_err_t check_board(void)
{
    esp_chip_info(&boot.chip);
    boot.reset = esp_reset_reason();
    boot.firmware = esp_app_get_description()->version;
    boot.idf = esp_get_idf_version();
    boot.schema = PROBE_SCHEMA;
    boot.psram = esp_psram_is_initialized() ? esp_psram_get_size() : 0;
    if (boot.psram) {
        psram_cap = CAP_ON;
    } else {
        // C5 N16R8 uses in-package RAM. Unknown/read failure is not proof of absence.
        uint8_t capacity = 0;
        if (esp_efuse_read_field_blob(ESP_EFUSE_PSRAM_CAP,&capacity,3) == ESP_OK && !capacity)
            psram_cap = CAP_NO_HW;
    }
    esp_err_t err = esp_flash_get_physical_size(NULL,&boot.flash);
    if (err != ESP_OK) return err;
    const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,0x40,"history");
    if (boot.chip.model != CHIP_ESP32C5 || boot.flash != 16*1024*1024 ||
        boot.psram != 8*1024*1024 || !p || p->size != PROBE_HISTORY_BYTES ||
        p->address + p->size > boot.flash) return ESP_ERR_INVALID_SIZE;
    return ESP_OK;
}

esp_err_t probe_start(void)
{
    if (boot.state != INITIALIZING) return ESP_ERR_INVALID_STATE;
    boot.hardware_error = check_board();
    boot.config_error = probe_config_init();
    probe_config_t cfg = probe_defaults();
    if (boot.config_error == ESP_OK) boot.config_error = probe_get(&cfg);
    boot.mode = cfg.system.mode;
    boot.boot_config_error = boot.config_error;
    boot.mode_valid = boot.config_error == ESP_OK;
    events = xQueueCreate(16,sizeof(probe_event_t));
    if (!events) boot.queue_error = ESP_ERR_NO_MEM;
    else boot.listener_error = probe_subscribe(probe_log_health);
    if (setenv("TZ",cfg.system.timezone,1) != 0) boot.timezone_error = ESP_ERR_NO_MEM;
    else tzset();
    if (events) boot.boot_event_error = probe_publish(BOOT_READY);
    const struct { const char *stage; esp_err_t code; } errors[] = {
        {"board",boot.hardware_error}, {"config",boot.config_error},
        {"queue",boot.queue_error}, {"listener",boot.listener_error},
        {"timezone",boot.timezone_error}, {"boot event",boot.boot_event_error}
    };
    esp_err_t err = ESP_OK;
    for (size_t i = 0; i < sizeof(errors)/sizeof(errors[0]); ++i) {
        if (errors[i].code) {
            ESP_LOGE(PROBE_TAG,"%s: %s",errors[i].stage,esp_err_to_name(errors[i].code));
            if (!err) err = errors[i].code;
        }
    }
    boot.state = err ? DEGRADED : probe_select(boot.mode);
    ESP_LOGI(PROBE_TAG,"mode=%u state=%u; network/management unavailable; scans=off beacon=off",
             (unsigned)boot.mode,(unsigned)boot.state);
    if (boot.state == MODE_UNAVAILABLE) ESP_LOGW(PROBE_TAG,"requested mode not implemented");
    esp_log_level_set("*",cfg.system.log_level);
    return err;
}

esp_err_t probe_info(probe_info_t *out)
{
    if (!out) return ESP_ERR_INVALID_ARG;
    if (boot.state == INITIALIZING) return ESP_ERR_INVALID_STATE;
    *out = boot;
    out->config_state = probe_config_status(&out->config_error);
    const uint32_t internal = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    out->internal_free = heap_caps_get_free_size(internal);
    out->internal_min = heap_caps_get_minimum_free_size(internal);
    out->external_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    out->external_min = heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM);
    out->tasks = uxTaskGetNumberOfTasks();
    out->stack_free = uxTaskGetStackHighWaterMark(NULL);
    out->queued = events ? uxQueueMessagesWaiting(events) : 0;
    out->dropped = atomic_load(&dropped);
    out->uptime_us = esp_timer_get_time();
    return ESP_OK;
}

void probe_log_health(probe_event_t event)
{
    probe_info_t s;
    if (event == CONFIG_SAVED || probe_info(&s) != ESP_OK) return;
    ESP_LOGI(PROBE_TAG,"fw=%s idf=%s chip=%u rev=%u reset=%u schema=%lu flash=%lu psram=%lu",
        s.firmware,s.idf,(unsigned)s.chip.model,s.chip.revision,(unsigned)s.reset,
        (unsigned long)s.schema,(unsigned long)s.flash,(unsigned long)s.psram);
    ESP_LOGI(PROBE_TAG,"free/min internal=%zu/%zu external=%zu/%zu tasks=%u stack_min=%u queue=%u lost=%u",
        s.internal_free,s.internal_min,s.external_free,s.external_min,s.tasks,s.stack_free,s.queued,s.dropped);
}
