#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "host/ble_hs.h"
#include "management.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include <sys/param.h>

esp_err_t ble_prepare(void);
atomic_bool advertising, connected;
static SemaphoreHandle_t lock;
static uint16_t conn, handle;
static bool notify, configured;
static char *rx, *tx;
static unsigned used, offset, remain;
static int64_t deadline;
#define UUID(id)                                                               \
  BLE_UUID128_INIT(0xaa, 0x55, 0xe1, 0x80, 0x91, 0x76, 0x2b, 0x9f, 0x02, 0x40, \
                   0xe2, 0x42, id, 0x00, 0x52, 0x50)
static const ble_uuid128_t service = UUID(1), pipe_uuid = UUID(2);
static int access_cb(uint16_t c, uint16_t a, struct ble_gatt_access_ctxt *ctxt,
                     void *arg) {
  if (!lock || !xSemaphoreTake(lock, 0))
    return BLE_ATT_ERR_INSUFFICIENT_RES;
  int rc = 0;
  unsigned len = OS_MBUF_PKTLEN(ctxt->om);
  if (!notify || c != conn || remain || !len || used + len > INPUT + 1 ||
      (used && rx[used - 1] == '\n'))
    rc = BLE_ATT_ERR_UNLIKELY;
  else if (os_mbuf_copydata(ctxt->om, 0, len, rx + used))
    rc = BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
  else {
    if (NOW > deadline && used) {
      memmove(rx, rx + used, len);
      used = 0;
    }
    used += len;
    deadline = NOW + 10000;
    if (memchr(rx, 0, used) || memchr(rx, '\n', used - 1)) {
      rc = BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
      used = 0;
    }
  }
  xSemaphoreGive(lock);
  return rc;
}
static const struct ble_gatt_svc_def services[] = {
    {.type = BLE_GATT_SVC_TYPE_PRIMARY,
     .uuid = &service.u,
     .characteristics =
         (struct ble_gatt_chr_def[]){{.uuid = &pipe_uuid.u,
                                      .access_cb = access_cb,
                                      .flags = BLE_GATT_CHR_F_WRITE |
                                               BLE_GATT_CHR_F_NOTIFY |
                                               BLE_GATT_CHR_F_WRITE_ENC,
                                      .val_handle = &handle},
                                     {0}}},
    {0}};
esp_err_t gatt_register(void) {
  if (!startup || !startup->transport.ble)
    return ESP_OK;
  lock = xSemaphoreCreateMutex();
  rx = EXT(INPUT + 3);
  tx = EXT(OUTPUT + 2);
  if (!lock || !rx || !tx)
    return ESP_ERR_NO_MEM;
  ble_svc_gap_init();
  ble_svc_gatt_init();
  ble_hs_cfg.sm_sc = 1;
  ble_hs_cfg.sm_bonding = 1;
  ble_hs_cfg.sm_our_key_dist =
      BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
  ble_hs_cfg.sm_their_key_dist = ble_hs_cfg.sm_our_key_dist;
  if (ble_gatts_count_cfg(services) || ble_gatts_add_svcs(services))
    return ESP_FAIL;
  return ESP_OK;
}
static int gap(struct ble_gap_event *e, void *arg) {
  xSemaphoreTake(lock, portMAX_DELAY);
  switch (e->type) {
  case BLE_GAP_EVENT_CONNECT:
    advertising = false;
    if (!e->connect.status) {
      conn = e->connect.conn_handle;
      connected = true;
      notify = false;
      used = remain = 0;
    }
    break;
  case BLE_GAP_EVENT_DISCONNECT:
    connected = false;
    notify = false;
    used = remain = 0;
    break;
  case BLE_GAP_EVENT_ADV_COMPLETE:
    advertising = false;
    break;
  case BLE_GAP_EVENT_SUBSCRIBE:
    if (e->subscribe.attr_handle == handle) {
      notify = e->subscribe.cur_notify;
      if (!notify)
        used = remain = 0;
    }
    break;
  }
  xSemaphoreGive(lock);
  return 0;
}
esp_err_t gatt_enable(bool on) {
  if (!startup->transport.ble)
    return ESP_OK;
  if (!on) {
    if (connected)
      return ESP_ERR_INVALID_STATE;
    if (advertising && ble_gap_ext_adv_stop(0))
      return ESP_FAIL;
    advertising = false;
    return connected ? ESP_ERR_INVALID_STATE : ESP_OK;
  }
  CHECK_RPC(ble_prepare());
  if (!lock)
    return ESP_ERR_INVALID_STATE;
  if (!configured) {
    struct ble_gap_ext_adv_params p = {.connectable = 1,
                                       .scannable = 1,
                                       .legacy_pdu = 1,
                                       .own_addr_type = BLE_OWN_ADDR_PUBLIC,
                                       .primary_phy = 1,
                                       .secondary_phy = 1,
                                       .tx_power = 127,
                                       .itvl_min = startup->net.adv_ms * 8 / 5,
                                       .itvl_max = startup->net.adv_ms * 8 / 5};
    if (ble_gap_ext_adv_configure(0, &p, NULL, gap, NULL))
      return ESP_FAIL;
    uint8_t data[] = {2, 1, 6, 17, 7, 0, 0, 0, 0, 0,   0,   0,   0,   0,
                      0, 0, 0, 0,  0, 0, 0, 6, 9, 'P', 'r', 'o', 'b', 'e'};
    memcpy(data + 5, service.value, 16);
    struct os_mbuf *om = ble_hs_mbuf_from_flat(data, sizeof data);
    if (!om || ble_gap_ext_adv_set_data(0, om))
      return ESP_FAIL;
    configured = true;
  }
  if (ble_gap_ext_adv_start(0, 0, 0))
    return ESP_FAIL;
  advertising = true;
  return ESP_OK;
}
void gatt_tick(void) {
  if (!connected || !lock || !xSemaphoreTake(lock, 0))
    return;
  if (NOW > deadline)
    used = remain = 0;
  if (used && rx[used - 1] == '\n') {
    rx[used - 1] = 0;
    link_request(rx, tx, false);
    used = offset = 0;
    remain = strlen(tx);
    tx[remain++] = '\n';
  }
  if (remain && notify) {
    unsigned mtu = ble_att_mtu(conn);
    if (mtu >= 23) {
      unsigned n = MIN(remain, mtu - 3);
      struct os_mbuf *om = ble_hs_mbuf_from_flat(tx + offset, n);
      if (om && !ble_gatts_notify_custom(conn, handle, om)) {
        offset += n;
        remain -= n;
        deadline = NOW + 10000;
      }
    }
  }
  xSemaphoreGive(lock);
}
