#include "esp_log.h"
#include "nvs_flash.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"

static void advertise(void)
{
    // A distinct name exists only in the scan response. Both packets carry the same test ID.
    const uint8_t ad[] = {2,1,6, 3,3,0xf0,0xff, 6,0xff,0xff,0xff,'P','R','2'};
    const uint8_t rsp[] = {8,9,'S','3','-','R','S','P','2', 3,3,0xf0,0xff, 6,0xff,0xff,0xff,'P','R','2'};
    uint8_t own;
    ESP_ERROR_CHECK(ble_hs_id_infer_auto(0,&own));
    ESP_ERROR_CHECK(ble_gap_adv_set_data(ad,sizeof(ad)));
    ESP_ERROR_CHECK(ble_gap_adv_rsp_set_data(rsp,sizeof(rsp)));
    struct ble_gap_adv_params params = {
        .conn_mode=BLE_GAP_CONN_MODE_NON, .disc_mode=BLE_GAP_DISC_MODE_GEN,
        .itvl_min=160,.itvl_max=160
    };
    ESP_ERROR_CHECK(ble_gap_adv_start(own,NULL,BLE_HS_FOREVER,&params,NULL,NULL));
    ESP_LOGI("fixture","scannable BLE test running");
}
static void host(void *ctx)
{
    nimble_port_run();
    nimble_port_freertos_deinit();
}
void app_main(void)
{
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(nimble_port_init());
    ble_hs_cfg.sync_cb=advertise;
    nimble_port_freertos_init(host);
}
