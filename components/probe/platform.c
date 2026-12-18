#include "history_internal.h"
#include "probe.h"
probe_cap_t management_capability(probe_feature_t);
void management_info(probe_info_t *);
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

static probe_cap_t capability(probe_feature_t feature, const probe_config_t *c)
{
    if (boot.state == INITIALIZING) return CAP_UNAVAILABLE;
    switch (feature) {
    case FEATURE_CONFIG: return probe_config_state() == CONFIG_READY ? CAP_ON : CAP_UNAVAILABLE;
    case FEATURE_HEALTH: return events && !boot.listener_error ? CAP_ON : CAP_UNAVAILABLE;
    case FEATURE_HEALTH_LOG: return !events || boot.listener_error ? CAP_UNAVAILABLE :
        (esp_log_level_get(PROBE_TAG) < ESP_LOG_INFO ? CAP_OFF : CAP_ON);
    case FEATURE_PSRAM: return psram_cap;
    case FEATURE_BEACON:
#if defined(PROBE_TEST) || defined(PROBE_HISTORY_TEST)
        return CAP_NO_BUILD;
#else
        if (boot.hardware_error) return CAP_UNAVAILABLE;
        if (!(boot.chip.features & CHIP_FEATURE_WIFI_BGN)) return CAP_NO_HW;
        return management_capability(feature);
#endif
    case FEATURE_ACTIVE_AP:case FEATURE_PASSIVE_AP:case FEATURE_TRANSPORT:
#if defined(PROBE_TEST) || defined(PROBE_HISTORY_TEST)
        return CAP_NO_BUILD;
#else
        return management_capability(feature);
#endif
    case FEATURE_RAW_FRAMES: return CAP_NO_BUILD;
    case FEATURE_HISTORY_READ: case FEATURE_HISTORY_SYNC: case FEATURE_HISTORY_EXPORT:
    case FEATURE_STORAGE: return history_capability(feature);
    case FEATURE_DFS:case FEATURE_PROMISCUOUS:case FEATURE_MANAGEMENT:case FEATURE_CONTROL:case FEATURE_DATA:case FEATURE_AIRTIME:case FEATURE_BLE_ACTIVE:case FEATURE_BLE_PASSIVE:
    case FEATURE_WIFI_5: case FEATURE_WIFI: case FEATURE_BLE: case FEATURE_154:
    case FEATURE_CSI: case FEATURE_ED: case FEATURE_EXT_SCAN: case FEATURE_SCHEDULER: {
        if (!c || boot.hardware_error) return CAP_UNAVAILABLE;
        if (feature==FEATURE_SCHEDULER) return CAP_ON;
        bool on;
        rf_id_t id;
        if (feature==FEATURE_BLE || feature==FEATURE_EXT_SCAN||feature==FEATURE_BLE_ACTIVE||feature==FEATURE_BLE_PASSIVE) {
            if (!(boot.chip.features & CHIP_FEATURE_BLE)) return CAP_NO_HW;
            id=RF_BLE;
            on=c->ble_monitor.enabled && (feature==FEATURE_BLE_ACTIVE?c->ble_monitor.active_scan:feature==FEATURE_BLE_PASSIVE?!c->ble_monitor.active_scan:feature==FEATURE_BLE || c->ble_monitor.extended_scan);
        } else if (feature==FEATURE_154 || feature==FEATURE_ED) {
            if (!(boot.chip.features & CHIP_FEATURE_IEEE802154)) return CAP_NO_HW;
            id=feature==FEATURE_ED ? RF_ED : RF_154;
            on=c->ieee802154.enabled && (feature==FEATURE_154 ? c->ieee802154.receive_enabled:c->ieee802154.energy);
        } else {
            if (!(boot.chip.features & CHIP_FEATURE_WIFI_BGN) ||
                (feature==FEATURE_WIFI_5 && !SOC_WIFI_SUPPORT_5G)) return CAP_NO_HW;
#ifndef CONFIG_ESP_WIFI_CSI_ENABLED
            if (feature==FEATURE_CSI) return CAP_NO_BUILD;
#endif
            id=RF_WIFI;
            on=c->wifi_monitor.enabled && (feature==FEATURE_DFS?c->wifi_monitor.dfs&&c->wifi_monitor.band5:
                feature==FEATURE_PROMISCUOUS?1:feature==FEATURE_MANAGEMENT?c->wifi_monitor.management:
                feature==FEATURE_CONTROL?c->wifi_monitor.control:feature==FEATURE_DATA?c->wifi_monitor.data:
                feature==FEATURE_AIRTIME?c->wifi_monitor.airtime:feature==FEATURE_CSI ? c->wifi_monitor.csi :
                feature==FEATURE_WIFI_5 ? c->wifi_monitor.band5 : c->wifi_monitor.band24);
        }
        monitor_status_t s;
        monitor_status(&s);
        if (!on) return CAP_OFF;
        if(feature==FEATURE_ED&&s.ed_quarantined)return CAP_UNAVAILABLE;
        if(feature==FEATURE_DFS){
            bool tuned=false;
            for(unsigned ch=52;ch<=144;ch+=4){
                monitor_plan_entry_t entry;
                if(!monitor_channel(ch,&entry)&&entry.state==CH_TUNED){tuned=true;break;}
            }
            if(!tuned)return CAP_UNAVAILABLE;
        }
        bool failed = s.failed_driver==id || (id==RF_ED && s.failed_driver==RF_154);
        if (s.radio[id].error || s.phase==MON_FAULT || (s.plan_error && !s.mask && failed))
            return CAP_UNAVAILABLE;
        return CAP_ON;
    }
    default: return CAP_UNAVAILABLE;
    }
}

probe_cap_t probe_capability(probe_feature_t feature)
{
    probe_config_t *c = heap_caps_malloc(sizeof(*c),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    probe_cap_t value = capability(feature, c && !probe_get(c) ? c : NULL);
    free(c);
    return value;
}

void probe_capabilities(probe_cap_t *out, const probe_config_t *snapshot)
{
    for (unsigned i=0;i<=FEATURE_RAW_FRAMES;i++) out[i]=capability(i,snapshot);
}

probe_state_t probe_select(uint32_t mode)
{
    if (mode == NETWORK_STANDBY) return STANDBY;
    if (mode == MONITOR_AUTO) return MONITOR_READY;
#if !defined(PROBE_TEST) && !defined(PROBE_HISTORY_TEST)
    if (mode == BEACON_AUTO) return STANDBY;
#endif
    if (mode == SCHEDULED) return STANDBY;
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
    history_start(boot.mode_valid ? &cfg : NULL);
    if (!err && boot.mode==MANUAL) err=monitor_init();
#if defined(PROBE_TEST) || defined(PROBE_HISTORY_TEST)
    if (!err && boot.mode==MONITOR_AUTO) err=monitor_start(MON_ALL);
#endif
    if (err) boot.state=DEGRADED;
    ESP_LOGI(PROBE_TAG,"mode=%u state=%u",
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
    monitor_status(&out->monitor);
#if !defined(PROBE_TEST) && !defined(PROBE_HISTORY_TEST)
    management_info(out);
#endif
    out->running.recording=history_capability(FEATURE_STORAGE)==CAP_ON;
    out->running.scanning=out->monitor.phase==MON_ACTIVE;
    out->running.wifi=out->running.scanning && out->monitor.owner==RF_WIFI;
    out->running.ble=out->running.scanning && out->monitor.owner==RF_BLE;
    out->running.ieee802154=out->running.scanning && out->monitor.owner>=RF_154;
    out->config_state = probe_config_status(&out->config_error);
    const uint32_t internal = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    out->internal_largest=heap_caps_get_largest_free_block(internal);
    out->external_largest=heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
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
    ESP_LOGI(PROBE_TAG,"phase=%d owner=%d channel=%u backlog=%lu reader_lost=%lu",
        s.monitor.phase,s.monitor.owner,s.monitor.channel,s.monitor.backlog,s.monitor.subscriber_drops);
    ESP_LOGI(PROBE_TAG,"free/min internal=%zu/%zu external=%zu/%zu tasks=%u stack_min=%u queue=%u lost=%u",
        s.internal_free,s.internal_min,s.external_free,s.external_min,s.tasks,s.stack_free,s.queued,s.dropped);
}
