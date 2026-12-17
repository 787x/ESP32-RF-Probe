// Isolated migration fixture only. PR3 has no application upload endpoint.
// Select ONLY the companion image identified by its generated digest.
#include "probe.h"
#include "history.h"
#include "esp_ota_ops.h"
#include "esp_timer.h"
#include "nvs.h"
#include "esp_rom_crc.h"
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "fixture.h"

static unsigned snapshot_crc(void) {
    static unsigned char data[8196];
    char key[12];
    size_t len=sizeof key;
    nvs_handle_t h;
    ESP_ERROR_CHECK(nvs_open(FIXTURE_NAMESPACE,NVS_READONLY,&h));
    ESP_ERROR_CHECK(nvs_get_str(h,"snapshot",key,&len));
    len=sizeof data;
    ESP_ERROR_CHECK(nvs_get_blob(h,key,data,&len));
    nvs_close(h);
    return esp_rom_crc32_le(0,data,len-4);
}

static bool marker(void) {
    static probe_config_t cfg;
    static history_record_t r;
    history_status_t h;
    const esp_partition_t *running=esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    ESP_ERROR_CHECK(esp_ota_get_state_partition(running,&state));
    if (probe_get(&cfg) || history_status(&h) || h.index_state!=H_INDEX_COMPLETE ||
        !h.newest) return false;
    history_cursor_t c={.generation=h.generation};
    history_range_t gap;
    history_filter_t f={.from=h.newest,.to=h.newest};
    if (history_next(&f,&c,&r,&gap)!=H_RECORD || r.event.meta.id!=h.newest) return false;
    printf("MIGRATION schema=%u slot=%s state=%u health=%lu crc=%08x generation=%llu high=%llu read=%llu ms=%lld\n",
           PROBE_SCHEMA,running->label,state,(unsigned long)cfg.system.health_s,snapshot_crc(),
           (unsigned long long)h.generation,(unsigned long long)h.high_id,
           (unsigned long long)r.event.meta.id,esp_timer_get_time()/1000);
    fflush(stdout);
    return cfg.system.health_s==77;
}

#if PROBE_SCHEMA == 7
void fixture_run(void) {
    const esp_partition_t *running=esp_ota_get_running_partition();
    const esp_partition_t *other=esp_ota_get_next_update_partition(NULL);
    esp_ota_img_states_t state;
    ESP_ERROR_CHECK(esp_ota_get_state_partition(running,&state));
    if (state==ESP_OTA_IMG_PENDING_VERIFY) {
        static probe_config_t cfg;
        ESP_ERROR_CHECK(probe_get(&cfg));
        cfg.system.health_s=77;
        ESP_ERROR_CHECK(probe_save(&cfg));
        if (!marker()) return;
        ESP_ERROR_CHECK(esp_ota_mark_app_valid_cancel_rollback());
    }
    uint8_t hash[32], expected[]=COMPANION_SHA256;
    bool match=other && !esp_partition_get_sha256(other,hash) && !memcmp(hash,expected,32);
    if (match && marker()) {
        nvs_handle_t h;
        ESP_ERROR_CHECK(nvs_open(FIXTURE_NAMESPACE,NVS_READWRITE,&h));
        uint8_t attempted=0;
        esp_err_t e=nvs_get_u8(h,"attempted",&attempted);
        if (e==ESP_ERR_NVS_NOT_FOUND) {
            ESP_ERROR_CHECK(nvs_set_u8(h,"attempted",1));
            ESP_ERROR_CHECK(nvs_commit(h));
            nvs_close(h);
            ESP_ERROR_CHECK(esp_ota_set_boot_partition(other));
            esp_restart();
        }
        nvs_close(h);
    }
    for (;;) {
        marker();
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}
#else
// Inject a management initialization failure. The real validation supervisor
// must independently decide the fate of the pending app.
esp_err_t __wrap_management_start(void) {
    marker();
    return ESP_ERR_NO_MEM;
}
void fixture_tick(void) {
    static int64_t next;
    if (esp_timer_get_time()>=next) {
        next=esp_timer_get_time()+2000000;
        marker();
    }
}
#endif
