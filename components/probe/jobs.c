#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "lwip/sockets.h"
#include "management.h"
#include "mqtt_client.h"
#include "nvs.h"
#include <time.h>

esp_err_t shared_wifi_resume(void);
static int64_t stop_at, slice_at, paused_at, paused_ms, job_at, threshold_at,
    report_at, last_sent;
static uint32_t session, paused_session;
static esp_err_t job_result, report_result;
static int last_day;
static bool scheduled, window;
static esp_err_t start(unsigned mask, unsigned duration) {
  monitor_status_t m;
  monitor_status(&m);
  if (m.phase != MON_IDLE || !mask || mask > 7 || duration > 604800)
    return ESP_ERR_INVALID_ARG;
  if ((startup->net.policy == 0 && online) ||
      (startup->net.policy == 3 &&
       (mask != 1 || effective->wifi_monitor.order != 2)))
    return ESP_ERR_NOT_SUPPORTED;
  CHECK_RPC(net_enable(false));
  esp_err_t e = finish_command(monitor_start(mask), false);
  if (!e) {
    monitor_status(&m);
    session = m.session;
    stop_at = duration ? NOW + duration * 1000LL : 0;
    slice_at = NOW + startup->net.offline_s * 1000LL;
    window = false;
  }
  return e;
}
static esp_err_t pause_job(bool automatic) {
  CHECK_RPC(finish_command(monitor_pause(), false));
  monitor_status_t m;
  monitor_status(&m);
  paused_session = m.session;
  paused_at = NOW;
  window = automatic;
  slice_at = NOW + startup->net.window_s * 1000LL;
  return ESP_OK;
}
static esp_err_t resume_job(void) {
  monitor_status_t m;
  monitor_status(&m);
  if (m.phase != MON_PAUSED || m.session != paused_session)
    return ESP_ERR_INVALID_STATE;
  CHECK_RPC(net_enable(false));
  if (m.mask & MON_WIFI)
    CHECK_RPC(shared_wifi_resume());
  CHECK_RPC(finish_command(monitor_resume(), false));
  paused_ms += NOW - paused_at;
  paused_at = 0;
  window = false;
  slice_at = NOW + startup->net.offline_s * 1000LL;
  return ESP_OK;
}
static esp_err_t stop_job(void) {
  window = false;
  stop_at = 0;
  if (paused_at) {
    paused_ms += NOW - paused_at;
    paused_at = 0;
  }
  return finish_command(monitor_stop(), false);
}
static atomic_int mqtt_state;
static void mqtt_event(void *arg, esp_event_base_t base, int32_t id,
                       void *data) {
  if (id == MQTT_EVENT_CONNECTED)
    mqtt_state = 1;
  if (id == MQTT_EVENT_PUBLISHED)
    mqtt_state = 2;
  if (id == MQTT_EVENT_ERROR)
    mqtt_state = -1;
}
static esp_err_t send_status(void) {
  const typeof(effective->target) *t = &effective->target;
  if (!online || updating)
    return ESP_ERR_INVALID_STATE;
  monitor_status_t m;
  monitor_status(&m);
  history_status_t h;
  CHECK_RPC(history_status(&h));
  char data[384];
  int n = snprintf(
      data, sizeof data,
      "{\"v\":1,\"us\":\"%lld\",\"session\":%lu,\"phase\":%u,\"rx\":[%lu,%lu,%"
      "lu],\"pending\":%lu,\"index\":%u,\"lost\":%lu}",
      esp_timer_get_time(), (unsigned long)m.session, m.phase,
      (unsigned long)m.counts[1].received, (unsigned long)m.counts[2].received,
      (unsigned long)m.counts[3].received, (unsigned long)h.pending,
      h.index_state, (unsigned long)m.subscriber_drops);
  if (!strncmp(t->url, "udp://", 6)) {
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(t->port)};
    if (!inet_aton(t->url + 6, &to.sin_addr))
      return ESP_ERR_INVALID_ARG;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
      return ESP_FAIL;
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &yes, sizeof yes);
    int sent =
        sendto(fd, data, n, MSG_DONTWAIT, (struct sockaddr *)&to, sizeof to);
    close(fd);
    return sent == n ? ESP_OK : ESP_FAIL;
  }
  if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < 42000)
    return ESP_ERR_NO_MEM;
  if (!strncmp(t->url, "http://", 7) || !strncmp(t->url, "https://", 8)) {
    esp_http_client_config_t cfg = {.url = t->url,
                                    .method = HTTP_METHOD_POST,
                                    .timeout_ms = t->timeout_ms,
                                    .disable_auto_redirect = true,
                                    .crt_bundle_attach = esp_crt_bundle_attach};
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client)
      return ESP_ERR_NO_MEM;
    esp_err_t e =
        esp_http_client_set_header(client, "Content-Type", "application/json");
    if (!e)
      e = esp_http_client_set_post_field(client, data, n);
    if (!e)
      e = esp_http_client_perform(client);
    if (!e && esp_http_client_get_status_code(client) / 100 != 2)
      e = ESP_FAIL;
    esp_http_client_cleanup(client);
    return e;
  }
  if (strncmp(t->url, "mqtt://", 7) && strncmp(t->url, "mqtts://", 8))
    return ESP_ERR_NOT_SUPPORTED;
  esp_mqtt_client_config_t cfg = {.broker.address.uri = t->url,
                                  .broker.verification.crt_bundle_attach =
                                      esp_crt_bundle_attach,
                                  .network.timeout_ms = t->timeout_ms,
                                  .network.disable_auto_reconnect = true};
  esp_mqtt_client_handle_t client = esp_mqtt_client_init(&cfg);
  if (!client)
    return ESP_ERR_NO_MEM;
  mqtt_state = 0;
  esp_err_t e = esp_mqtt_client_register_event(client, ESP_EVENT_ANY_ID,
                                               mqtt_event, NULL);
  if (!e)
    e = esp_mqtt_client_start(client);
  int64_t deadline = NOW + t->timeout_ms;
  while (!e && !mqtt_state && NOW < deadline)
    vTaskDelay(1);
  if (!e && (mqtt_state != 1 ||
             esp_mqtt_client_publish(client, t->topic, data, n, 1, 0) < 0))
    e = ESP_FAIL;
  while (!e && mqtt_state == 1 && NOW < deadline)
    vTaskDelay(1);
  if (!e && mqtt_state != 2)
    e = ESP_ERR_TIMEOUT;
  esp_mqtt_client_destroy(client);
  return e;
}
static esp_err_t report(void) {
  report_result = send_status();
  if (!report_result)
    last_sent = NOW;
  report_at = NOW + 1000LL * (report_result ? effective->target.retry_s
                                            : effective->reporting.period_s);
  return report_result;
}
esp_err_t jobs_command(const char *cmd, cJSON *p, cJSON *out) {
  if (IS("report"))
    return report();
  if (IS("cancel"))
    return monitor_cancel(number(p, "ticket", 0));
  if (IS("start"))
    return start(number(p, "mask", effective->job.mask),
                 number(p, "duration", effective->job.duration_s));
  if (IS("stop"))
    return stop_job();
  if (IS("pause"))
    return pause_job(false);
  if (IS("resume"))
    return resume_job();
  return ESP_ERR_NOT_SUPPORTED;
}
static bool calendar(void) {
  time_t now = time(NULL);
  if (now < 1704067200)
    return false;
  struct tm tm;
  localtime_r(&now, &tm);
  int day = tm.tm_year * 400 + tm.tm_yday;
  if (day <= last_day || !(effective->job.days & (1 << tm.tm_wday)) ||
      tm.tm_hour * 60 + tm.tm_min != effective->job.minute)
    return false;
  nvs_handle_t h;
  if (nvs_open("pr4", NVS_READWRITE, &h))
    return false;
  int32_t prev = 0;
  esp_err_t e = nvs_get_i32(h, "day", &prev);
  if (e == ESP_ERR_NVS_NOT_FOUND)
    e = ESP_OK;
  if (!e && day > prev) {
    e = nvs_set_i32(h, "day", day);
    if (!e)
      e = nvs_commit(h);
  }
  nvs_close(h);
  if (e)
    return false;
  last_day = day;
  return day > prev;
}
void jobs_tick(void) {
  if (updating || restart_at)
    return;
  monitor_status_t m;
  monitor_status(&m);
  if (m.phase == MON_IDLE) {
    window = false;
    stop_at = 0;
  }
  if (stop_at && NOW >= stop_at && session == m.session) {
    job_result = stop_job();
    return;
  }
  if (startup->net.policy == 2 && NOW >= slice_at) {
    if (window && m.phase == MON_PAUSED) {
      job_result = resume_job();
      if (job_result)
        slice_at = NOW + 5000;
    } else if (m.phase == MON_ACTIVE || m.phase == MON_READY)
      job_result = pause_job(true);
  }
  if (effective->reporting.push && NOW >= report_at && online)
    report();
  const typeof(effective->job) *j = &effective->job;
  if (startup->system.mode != SCHEDULED || !j->trigger || NOW < job_at)
    return;
  bool due = j->trigger == 1 || (j->trigger == 2 && calendar());
  if (j->trigger >= 3) {
    history_status_t h;
    if (history_status(&h) || h.index_state != H_INDEX_COMPLETE ||
        !(j->trigger == 3 ? h.writable < j->threshold
                          : h.write_errors >= j->threshold)) {
      threshold_at = 0;
      return;
    }
    if (!threshold_at)
      threshold_at = NOW;
    due = NOW - threshold_at >= j->hold_s * 1000LL;
  }
  if (due) {
    threshold_at = 0;
    job_at = NOW + (j->period_s ?: 60) * 1000LL;
    job_result = start(j->mask, j->duration_s);
    scheduled = !job_result;
  }
}
void jobs_info(cJSON *o) {
  NUM(o, "scheduled", scheduled);
  NUM(o, "jobError", job_result);
  BIG(o, "jobAt", job_at);
  BIG(o, "stopAt", stop_at);
  NUM(o, "managementWindow", window);
  BIG(o, "sliceAt", slice_at);
  BIG(o, "pausedMs", paused_ms + (paused_at ? NOW - paused_at : 0));
  BIG(o, "lastSent", last_sent);
  BIG(o, "reportAt", report_at);
  NUM(o, "reportError", report_result);
}
