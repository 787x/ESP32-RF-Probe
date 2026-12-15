#include "probe.h"
#include "monitor_internal.h"
#include "nvs_flash.h"
#include <string.h>

static monitor_event_t e;
static uint32_t reader;

static void window(bool active, const char *uuid, const char *manufacturer, bool expect)
{
    probe_config_t c=probe_defaults();
    c.ble_monitor.enabled=1;
    c.ble_monitor.active_scan=active;
    c.ble_monitor.deduplicate=0;
    c.ble_monitor.window_ms=c.ble_monitor.interval_ms=80;
    c.ble_monitor.scan_duration_ms=4000;
    c.privacy.address=2;
    strcpy(c.ble_monitor.uuids,uuid);
    strcpy(c.ble_monitor.manufacturers,manufacturer);
    monitor_status_t before,after;
    ESP_ERROR_CHECK(monitor_status(&before));
    // STOP drains ingress into the subscriber after its timed read loop ends.
    // Account for that tail before starting the next (possibly negative) case.
    unsigned tail=0;
    esp_err_t rc;
    while((rc=monitor_read(reader,&e))==ESP_OK){
        if(e.meta.type!=OBS_BLE) continue;
        ESP_ERROR_CHECK(e.meta.session==before.session?ESP_OK:ESP_FAIL);
        tail++;
    }
    ESP_ERROR_CHECK(rc==ESP_ERR_TIMEOUT?ESP_OK:rc);
    ESP_LOGI("peer","previous session=%lu tail=%u",before.session,tail);
    // Single test task, no configuration manager or persistent test settings.
    ESP_ERROR_CHECK(monitor_start_locked(&c,MON_BLE));
    ESP_ERROR_CHECK(monitor_status(&after));
    ESP_ERROR_CHECK(after.session!=before.session?ESP_OK:ESP_FAIL);
    unsigned adv=0,rsp=0,bad=0;
    int64_t end=esp_timer_get_time()+3800000;
    while(esp_timer_get_time()<end){
        while(monitor_read(reader,&e)==ESP_OK){
            if(e.meta.type!=OBS_BLE) continue;
            ESP_ERROR_CHECK(e.meta.session==after.session && e.meta.revision==after.revision?ESP_OK:ESP_FAIL);
            if(e.ble.manufacturer_len!=3||memcmp(e.ble.manufacturer,"PR2",3))continue;
            if(!e.ble.response)adv++;
            else if(e.ble.complete_name&&e.ble.name_len==7&&!memcmp(e.ble.name,"S3-RSP2",7))rsp++;
            else bad++;
        }
        vTaskDelay(1);
    }
    ESP_ERROR_CHECK(monitor_stop());
    ESP_ERROR_CHECK(monitor_status(&after));
    unsigned filtered=after.counts[RF_BLE].filtered-before.counts[RF_BLE].filtered;
    ESP_LOGI("peer","active=%d uuid=%s manufacturer=%s adv=%u rsp=%u bad=%u filtered=%u",
             active,uuid,manufacturer,adv,rsp,bad,filtered);
    if(bad || (expect ? adv<2 || (active?rsp<2:rsp!=0) : adv||rsp||!filtered))
        ESP_ERROR_CHECK(ESP_FAIL);
}
void app_main(void)
{
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(monitor_init());
    ESP_ERROR_CHECK(monitor_subscribe(&reader));
    window(false,"FFF0","FFFF",true);
    window(true,"FFF0","FFFF",true);
    window(true,"FFF1","FFFF",false);
    window(true,"FFF0","FFFE",false);
    window(false,"FFF0","FFFF",true);
#ifdef PEER_EXTENDED
    probe_config_t c=probe_defaults();
    c.ble_monitor.enabled=c.ble_monitor.extended_scan=1;
    c.ble_monitor.deduplicate=0;
    c.ble_monitor.window_ms=c.ble_monitor.interval_ms=80;
    c.ble_monitor.scan_duration_ms=c.scheduler.slice_ms=5000;
    c.privacy.address=2;
    strcpy(c.ble_monitor.uuids,"FFF1");
    ESP_ERROR_CHECK(monitor_start_locked(&c,MON_BLE));
    unsigned complete=0;
    int64_t end=esp_timer_get_time()+4500000;
    while(esp_timer_get_time()<end){
        while(!monitor_read(reader,&e)){
            if(e.meta.type==OBS_BLE&&e.ble.extended&&e.ble.sid==3&&e.length==268&&e.ble.complete_name&&
                e.ble.name_len==7&&!memcmp(e.ble.name,"S3-EXT4",7))complete++;
        }
        vTaskDelay(1);
    }
    ESP_ERROR_CHECK(monitor_stop());
    monitor_status_t s;
    ESP_ERROR_CHECK(monitor_status(&s));
    ESP_LOGI("peer","ext complete=%u fragments=%lu losses=%lu",complete,s.counts[RF_BLE].fragments,s.fragment_losses);
    ESP_ERROR_CHECK(complete>=2?ESP_OK:ESP_FAIL);
#endif
    ESP_ERROR_CHECK(monitor_unsubscribe(reader));
    ESP_LOGI("peer","PASS passive / active / UUID / manufacturer / passive");
}
