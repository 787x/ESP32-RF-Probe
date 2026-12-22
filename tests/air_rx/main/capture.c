// Passive fixture on an independent S3. Retain only the specified lab transmitter.
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include <stdio.h>
#include <string.h>

typedef struct {
    uint8_t bytes[160];
    unsigned len;
    int rssi, channel;
    uint32_t stamp;
} sample_t;
static uint8_t addr[6];
static QueueHandle_t samples;
static volatile unsigned mgmt_seen, bssid_seen, drop_state, drop_len;

static void receive(void *ptr, wifi_promiscuous_pkt_type_t type)
{
    const wifi_promiscuous_pkt_t *pkt = ptr;
    const uint8_t *b = pkt->payload;
    unsigned n = pkt->rx_ctrl.sig_len;
    if (type != WIFI_PKT_MGMT) return;
    mgmt_seen++;
    if (pkt->rx_ctrl.rx_state) { drop_state++; return; }
    if (n < 40 || n > sizeof(((sample_t *)0)->bytes)) { drop_len++; return; }
    bool exact = !memcmp(b + 10, addr, 6) && !memcmp(b + 16, addr, 6);
    bool derived = (b[10] == ((addr[0] | 0x02u) & 0xFEu)) &&
                   !memcmp(b + 11, addr + 1, 4) && !memcmp(b + 10, b + 16, 6);
    if (b[0] != 0x80 || (!exact && !derived)) return;
    bssid_seen++;
    sample_t s = {.len=n,.rssi=pkt->rx_ctrl.rssi,.channel=pkt->rx_ctrl.channel,
                  .stamp=pkt->rx_ctrl.timestamp};
    memcpy(s.bytes,b,n);
    xQueueSend(samples,&s,0);
}

void app_main(void)
{
    unsigned bytes[6];
    if (sscanf(LAB_BSSID,"%2x:%2x:%2x:%2x:%2x:%2x",bytes,bytes+1,bytes+2,bytes+3,bytes+4,bytes+5)!=6)
        return;
    for (int i=0;i<6;i++) addr[i]=bytes[i];
    samples=xQueueCreate(32,sizeof(sample_t));
    if (!samples) return;
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    wifi_init_config_t init=WIFI_INIT_CONFIG_DEFAULT();
    init.nvs_enable=0;
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_NULL));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_country_code("US",false));
    wifi_promiscuous_filter_t filter={.filter_mask=WIFI_PROMIS_FILTER_MASK_MGMT};
    ESP_ERROR_CHECK(esp_wifi_set_promiscuous_filter(&filter));
    ESP_ERROR_CHECK(esp_wifi_set_promiscuous_rx_cb(receive));
    ESP_ERROR_CHECK(esp_wifi_set_promiscuous(true));
    ESP_ERROR_CHECK(esp_wifi_set_channel(6,WIFI_SECOND_CHAN_NONE));
    for (;;) {
        sample_t s;
        if (!xQueueReceive(samples,&s,pdMS_TO_TICKS(1000))) {
            uint8_t ch = 0; wifi_second_chan_t sec = 0;
            esp_wifi_get_channel(&ch, &sec);
            printf("LAB READY %u mgmt=%u bssid=%u state=%u len=%u\n", ch, mgmt_seen, bssid_seen, drop_state, drop_len);
        } else {
            printf("LAB RX %lu %d %d ",(unsigned long)s.stamp,s.channel,s.rssi);
            for (unsigned i=0;i<s.len;i++) printf("%02x",s.bytes[i]);
            putchar('\n');
        }
        fflush(stdout);
    }
}
