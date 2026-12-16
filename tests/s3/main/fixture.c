#include "esp_log.h"
#include "nvs_flash.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"

#ifdef CONFIG_BT_NIMBLE_EXT_ADV
static struct os_mbuf *payload(const uint8_t *p,unsigned n){
    struct os_mbuf *m=os_msys_get_pkthdr(n,0);
    ESP_ERROR_CHECK(m ? os_mbuf_append(m,p,n) : ESP_ERR_NO_MEM);
    return m;
}
#endif
static void advertise(void)
{
    // A distinct name exists only in the scan response. Both packets carry the same test ID.
    const uint8_t ad[] = {2,1,6, 3,3,0xf0,0xff, 6,0xff,0xff,0xff,'P','R','2'};
    const uint8_t rsp[] = {8,9,'S','3','-','R','S','P','2', 3,3,0xf0,0xff, 6,0xff,0xff,0xff,'P','R','2'};
    uint8_t own;
    ESP_ERROR_CHECK(ble_hs_id_infer_auto(0,&own));
#ifdef CONFIG_BT_NIMBLE_EXT_ADV
    struct ble_gap_ext_adv_params p={.own_addr_type=own,.scannable=1,.legacy_pdu=1,
        .primary_phy=BLE_HCI_LE_PHY_1M,.secondary_phy=BLE_HCI_LE_PHY_1M,.itvl_min=160,.itvl_max=160};
    ESP_ERROR_CHECK(ble_gap_ext_adv_configure(0,&p,NULL,NULL,NULL));
    ESP_ERROR_CHECK(ble_gap_ext_adv_set_data(0,payload(ad,sizeof(ad))));
    ESP_ERROR_CHECK(ble_gap_ext_adv_rsp_set_data(0,payload(rsp,sizeof(rsp))));
    ESP_ERROR_CHECK(ble_gap_ext_adv_start(0,0,0));
    // Put the identifying name beyond the first HCI report.
    static const uint8_t ext[268]={3,3,0xf1,0xff,254,0x30,[259]=8,9,'S','3','-','E','X','T','4'};
    p.scannable=p.legacy_pdu=0;p.sid=3;p.itvl_min=p.itvl_max=320;
    ESP_ERROR_CHECK(ble_gap_ext_adv_configure(1,&p,NULL,NULL,NULL));
    ESP_ERROR_CHECK(ble_gap_ext_adv_set_data(1,payload(ext,sizeof(ext))));
    ESP_ERROR_CHECK(ble_gap_ext_adv_start(1,0,0));
    ESP_LOGI("fixture","extended advertising SID=3 length=%u",sizeof(ext));
#else
    ESP_ERROR_CHECK(ble_gap_adv_set_data(ad,sizeof(ad)));
    ESP_ERROR_CHECK(ble_gap_adv_rsp_set_data(rsp,sizeof(rsp)));
    struct ble_gap_adv_params params = {
        .conn_mode=BLE_GAP_CONN_MODE_NON, .disc_mode=BLE_GAP_DISC_MODE_GEN,
        .itvl_min=160,.itvl_max=160
    };
    ESP_ERROR_CHECK(ble_gap_adv_start(own,NULL,BLE_HS_FOREVER,&params,NULL,NULL));
#endif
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
