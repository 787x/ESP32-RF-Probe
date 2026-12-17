#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "monitor.h"
#include "history.h"
#include "cJSON.h"

#define NOW 0
#define EXT(n) calloc(1,(n))
#define ESP_ERR_INVALID_RESPONSE 200
#define ESP_ERR_NVS_NOT_FOUND 201
#define ESP_ERR_NVS_TYPE_MISMATCH 202
#define NVS_READONLY 0
#define NVS_READWRITE 1
typedef int nvs_handle_t, nvs_type_t, atomic_int, esp_event_base_t;
typedef void *QueueHandle_t;
typedef struct {
    int msg_id, topic_len, data_len, total_data_len, current_data_offset, retain;
    const char *topic, *data;
} mqtt_event_record, *esp_mqtt_event_handle_t;
enum { MQTT_EVENT_CONNECTED, MQTT_EVENT_ERROR, MQTT_EVENT_DISCONNECTED,
       MQTT_EVENT_SUBSCRIBED, MQTT_EVENT_PUBLISHED, MQTT_EVENT_DATA };

static int revision, write_fault, commit_fault, read_fault, cancel_io, host_io_busy;
static unsigned char blob[4096];
static size_t size;
static const char *device="001122334455", *transaction="abcd";
static void bump_revision(void) {revision++;}
static bool io_cancel_pending(void) {return cancel_io != 0;}
static bool io_busy(void) {return host_io_busy != 0;}
static void sync_primary_target(void) {}
static probe_config_t *effective;
static void xQueueSend(void *queue,const void *data,int wait) {memcpy(queue,data,384);}
static int nvs_open(const char *space,int mode,int *h) {*h=1;return 0;}
static int nvs_find_key(int h,const char *k,int *t) {return ESP_ERR_NVS_NOT_FOUND;}
static int nvs_commit(int h) {return commit_fault;}
static void nvs_close(int h) {}
static int nvs_get_blob(int h,const char *k,void *dest,size_t *len) {
    if (read_fault) return read_fault;
    if (!size) return ESP_ERR_NVS_NOT_FOUND;
    assert(size<=*len);
    memcpy(dest,blob,size); *len=size; return 0;
}
static int nvs_set_blob(int h,const char *k,const void *src,size_t len) {
    if (write_fault) return write_fault;
    assert(len<=sizeof blob);
    memcpy(blob,src,len); size=len; return 0;
}
// Deterministic fingerprints only for exercising equality and corruption paths.
static unsigned esp_rom_crc32_le(unsigned v,const unsigned char *p,size_t n) {
    while(n--) v=v*31+*p++;
    return v;
}
static int mbedtls_sha256(const unsigned char *p,size_t n,unsigned char *out,int mode) {
    unsigned hash=esp_rom_crc32_le(0,p,n);
    memset(out,0,32); memcpy(out,&hash,4);return 0;
}
typedef struct { uint8_t magic; uint8_t pad[11]; uint16_t chip_id; uint8_t pad2[10]; } esp_image_header_t;
typedef struct { uint32_t load_addr, data_len; } esp_image_segment_header_t;
typedef struct { uint32_t magic_word; uint8_t pad[44]; char project_name[32]; uint8_t pad2[176]; } esp_app_desc_t;
#define ESP_IMAGE_HEADER_MAGIC 0xE9
#define CONFIG_IDF_FIRMWARE_CHIP_ID 23
#define ESP_APP_DESC_MAGIC_WORD 0xABCD5432u
#define ESP_ERR_INVALID_VERSION 0x10a
typedef int esp_ota_handle_t;
typedef int mbedtls_sha256_context;
static esp_ota_handle_t handle=1;
static mbedtls_sha256_context sha;
static unsigned expected, offset;
static size_t last_chunk_offset, last_chunk_len;
static uint8_t last_digest[32];
static int64_t deadline;
static unsigned char ota_written[1024];
static size_t ota_written_len, ota_aborts;
static esp_err_t ota_last_abort;
static const esp_app_desc_t host_desc = {.magic_word=ESP_APP_DESC_MAGIC_WORD,.project_name="rf_probe"};
static const esp_app_desc_t *esp_app_get_description(void){return &host_desc;}
static esp_err_t esp_ota_write(esp_ota_handle_t h,const void *d,size_t n){
    assert(ota_written_len+n<=sizeof ota_written);
    memcpy(ota_written+ota_written_len,d,n); ota_written_len+=n; return 0;
}
static int mbedtls_sha256_update(mbedtls_sha256_context *c,const unsigned char *d,size_t n){return 0;}
static esp_err_t abort_write(esp_err_t e){ota_aborts++;ota_last_abort=e;return e;}
static int deliver_target(const void *,const char *,int,int,uint64_t,uint64_t,char *,size_t);
#include "firmware.inc"

static int sent, ack_calls, ack_fault, lose;
static uint64_t durable, latest, written;
static history_result_t rc=H_RECORD;
history_result_t history_export(const history_filter_t *f,history_cursor_t *cur,
                history_format_t fmt,unsigned chunk,history_sink_t sink,void *ctx) {
    if (rc==H_RECORD || rc==H_GAP) cur->after++;
    return rc;
}
esp_err_t history_ack(uint64_t g,unsigned client,uint64_t through) {
    assert(through<=durable);
    ack_calls++;
    if (ack_fault) return ack_fault;
    written=through;
    return 0;
}
static int deliver_target(const void *t,const char *p,int n,int fmt,uint64_t g,uint64_t id,
                          char *response,size_t cap) {
    latest=id; sent++;
    assert(id<=durable+1);
    if (id==durable+1) durable++;
    snprintf(response,cap,"{\"ack\":{\"device\":\"%s\",\"tx\":\"%s\",\"generation\":\"%llu\","
             "\"client\":1,\"through\":\"%llu\",\"confirm\":\"DURABLE PREFIX\"}}",
             device,lose?"expired":transaction,(unsigned long long)g,(unsigned long long)id);
    return ESP_OK;
}
static void plans(void) {
    unsigned items[2]={0}, first=33, second=45, third=99;
    plan_state_t state=PLAN_LOADED;
    uint32_t crc=esp_rom_crc32_le(0,(unsigned char *)items,sizeof items);
    bool changed=false;
    assert(!save_plan("jobs",1,items,sizeof items,1,&first,4,&state,&crc));
    assert(items[1]==first && state==PLAN_LOADED && revision==1);
    // Write fault: Flash still has 'first', remains PLAN_LOADED, revision unchanged.
    write_fault=91;
    assert(save_plan("jobs",1,items,sizeof items,1,&second,4,&state,&crc)==91);
    assert(state==PLAN_LOADED && items[1]==first && revision==1);
    // Commit fault: Flash actually has 'second', quarantined, revision still 1.
    write_fault=0;commit_fault=92;
    assert(save_plan("jobs",1,items,sizeof items,1,&second,4,&state,&crc)==92);
    assert(state==PLAN_QUARANTINED && items[1]==first && revision==1);
    // Temporary read fault: stays quarantined, items untouched, revision still 1.
    commit_fault=0;read_fault=93;
    assert(reload_plan("jobs",1,items,sizeof items,&state,&crc,&changed)==93);
    assert(state==PLAN_QUARANTINED && items[1]==first && revision==1);
    // Read recovers: adopts 'second' and bumps revision ONCE (1 -> 2).
    read_fault=0;
    assert(!reload_plan("jobs",1,items,sizeof items,&state,&crc,&changed));
    assert(state==PLAN_LOADED && changed && items[1]==second && revision==2);
    // Repeated reload when PLAN_LOADED is a no-op and does NOT bump revision.
    assert(!reload_plan("jobs",1,items,sizeof items,&state,&crc,&changed));
    assert(!changed && revision==2);
    // Quarantined reload when Flash actually still matches adopted_crc does NOT bump revision.
    state=PLAN_QUARANTINED;
    assert(!reload_plan("jobs",1,items,sizeof items,&state,&crc,&changed));
    assert(state==PLAN_LOADED && !changed && revision==2);
    // Corrupt CRC rejected.
    blob[9]^=1;
    assert(read_plan("jobs",1,items,sizeof items)==ESP_ERR_INVALID_CRC);
    // Initial boot load (PLAN_UNLOADED) does not bump revision.
    size=0;state=PLAN_UNLOADED;
    assert(!reload_plan("jobs",1,items,sizeof items,&state,&crc,&changed));
    assert(state==PLAN_LOADED && items[1]==0 && revision==2);
    (void)third;
    puts("PASS plan write/commit ambiguity, quarantine, reload Revision bump, read failure and corruption");
}
static void fragments(void) {
    char out[384]={0};
    mqtt_rx_t r={.topic="reply",.replies=out};
    mqtt_event_record e={.topic="wrong",.topic_len=5,.data="ab",.data_len=2,.total_data_len=4};
    mqtt_event(&r,0,MQTT_EVENT_DATA,&e);
    assert(!r.used && !*out);
    e.topic="reply";mqtt_event(&r,0,MQTT_EVENT_DATA,&e);
    assert(r.used==2 && !*out);
    e.current_data_offset=3;mqtt_event(&r,0,MQTT_EVENT_DATA,&e);
    assert(!*out);
    e.current_data_offset=0;mqtt_event(&r,0,MQTT_EVENT_DATA,&e);
    e.current_data_offset=2;e.data="cd";mqtt_event(&r,0,MQTT_EVENT_DATA,&e);
    assert(!strcmp(out,"abcd"));
    e.data_len=1;e.data="\x80";e.msg_id=9;mqtt_event(&r,0,MQTT_EVENT_SUBSCRIBED,&e);
    assert(r.sub<0);e.data="\x01";mqtt_event(&r,0,MQTT_EVENT_SUBSCRIBED,&e);
    assert(r.sub==9);
    puts("PASS SUBACK, wrong topic, incomplete, discontinuous and complete MQTT fragments");
}
static void ota_streaming(void) {
    unsigned char img[512];
    memset(img, 0x5A, sizeof img);
    esp_image_header_t h = {.magic=ESP_IMAGE_HEADER_MAGIC,.chip_id=CONFIG_IDF_FIRMWARE_CHIP_ID};
    esp_app_desc_t d = {.magic_word=ESP_APP_DESC_MAGIC_WORD,.project_name="rf_probe"};
    memcpy(img, &h, sizeof h);
    memcpy(img + sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t), &d, sizeof d);
    // 1. Valid image delivered in tiny split chunks (17 B, 31 B, 64 B, rest).
    expected=sizeof img; offset=0; hdr_len=0; hdr_verified=false; ota_written_len=0; ota_aborts=0;
    size_t cuts[] = {17, 31, 64, 190, sizeof img - 302};
    size_t pos = 0;
    for (unsigned i = 0; i < 5; i++) {
        assert(append(img + pos, cuts[i]) == ESP_OK);
        pos += cuts[i];
    }
    assert(hdr_verified && offset == sizeof img && ota_written_len == sizeof img);
    assert(!memcmp(ota_written, img, sizeof img) && ota_aborts == 0);
    // 2. Truncated header (< OTA_HDR_NEED bytes): nothing written to Flash, hdr_verified stays false.
    expected=sizeof img; offset=0; hdr_len=0; hdr_verified=false; ota_written_len=0; ota_aborts=0;
    assert(append(img, 40) == ESP_OK);
    assert(!hdr_verified && ota_written_len == 0 && offset == 40);
    // 3. Invalid chip_id split across chunks: rejected at header boundary with zero bytes written.
    h.chip_id = 99;
    memcpy(img, &h, sizeof h);
    expected=sizeof img; offset=0; hdr_len=0; hdr_verified=false; ota_written_len=0; ota_aborts=0;
    assert(append(img, 50) == ESP_OK);
    assert(append(img + 50, OTA_HDR_NEED - 50) == ESP_ERR_INVALID_VERSION);
    assert(!hdr_verified && ota_written_len == 0 && ota_aborts == 1);
    puts("PASS URL OTA streaming header across split chunks, truncation and wrong chip rejection");
}
static void primary_preflight(void) {
    probe_config_t cfg = {0};
    cfg.reporting.push = 1;
    cfg.reporting.history = 1;
    cfg.reporting.ack_mode = 1;
    strcpy(cfg.target.url, "mqtts://broker.example:8883");
    // 1. Corrupt/unreadable targets blob must propagate error, NOT return ESP_OK.
    targets_state = PLAN_UNLOADED;
    retry_load = 0;
    read_fault = 95;
    assert(report_validate_primary(&cfg) == 95);
    read_fault = 0;
    // 2. Quarantined targets blob with changed Flash bumps revision during preflight.
    memset(targets, 0, sizeof targets);
    targets[0].used = true;
    strcpy(targets[0].ack_topic, "probe/ack");
    targets_state = PLAN_LOADED;
    targets_crc = esp_rom_crc32_le(0, (const uint8_t *)targets, sizeof targets);
    target_cfg_t mod = targets[0];
    strcpy(mod.ack_topic, "probe/ack2");
    commit_fault = 96;
    assert(save_plan("targets", TARGETS_MAGIC, targets, sizeof targets, 0, &mod, sizeof mod,
                     &targets_state, &targets_crc) == 96);
    assert(targets_state == PLAN_QUARANTINED);
    commit_fault = 0;
    int rev_before = revision;
    assert(report_validate_primary(&cfg) == ESP_OK);
    assert(targets_state == PLAN_LOADED && revision == rev_before + 1);
    assert(!strcmp(targets[0].ack_topic, "probe/ack2"));
    // 3. Unrelated config (push=0) does NOT fail even if targets blob is unreadable.
    cfg.reporting.push = 0;
    targets_state = PLAN_QUARANTINED;
    read_fault = 97;
    assert(report_validate_primary(&cfg) == ESP_OK);
    read_fault = 0;
    // 4. Missing ack_topic on mqtts:// is rejected.
    cfg.reporting.push = 1;
    targets_state = PLAN_LOADED;
    targets[0].ack_topic[0] = 0;
    assert(report_validate_primary(&cfg) == ESP_ERR_NOT_SUPPORTED);
    // 5. Filtered reliable primary is rejected.
    strcpy(targets[0].ack_topic, "probe/ack");
    targets[0].types = 1;
    assert(report_validate_primary(&cfg) == ESP_ERR_NOT_SUPPORTED);
    targets[0].types = 0;
    size = 0;
    puts("PASS primary target preflight error propagation, quarantined Revision bump and validation");
}
int main(void) {
    plans();fragments();ota_streaming();primary_preflight();
    target_cfg_t *t=targets;
    *t=(target_cfg_t){.used=true,.client=1,.source=2,.ack_mode=1,.batch=1,.timeout_ms=500};
    strcpy(t->url,"https://first/");
    history_status_t h={.generation=UINT64_MAX,.index_state=H_INDEX_COMPLETE,.high_id=22};
    target_rt_t rt={0};
    lose=1;
    assert(sync_batch(t,&rt,&h) && sent==1 && latest==1 && !ack_calls);
    lose=0;ack_fault=94;
    assert(sync_batch(t,&rt,&h)==94 && latest==1 && rt.ack_error==94 && !written);
    ack_fault=0;
    assert(!sync_batch(t,&rt,&h) && latest==1 && written==1 && sent==3);
    h.ack[1]=written;
    assert(!sync_batch(t,&rt,&h) && latest==2 && written==2);
    strcpy(t->url,"https://other/");
    assert(sync_batch(t,&rt,&h) && sent==4);
    h.generation=7;h.ack[1]=durable=written=0;h.high_id=88;
    assert(!sync_batch(t,&rt,&h) && latest==1 && written==1);
    h.ack[1]=1;rc=H_GAP;
    assert(sync_batch(t,&rt,&h) && rt.gap==2 && written==1);
    rc=H_ERROR;assert(sync_batch(t,&rt,&h) && written==1);
    rc=H_STALE;assert(sync_batch(t,&rt,&h) && written==1);
    t->types=1;rc=H_RECORD;assert(sync_batch(t,&rt,&h) && sent==5);
    t->types=0;targets[2]=*t;assert(sync_batch(t,&rt,&h) && sent==5);
    targets[2].used=false;h.index_state=H_INDEX_PARTIAL;
    assert(sync_batch(t,&rt,&h) && sent==5);
    char answer[384];
    deliver_target(t,NULL,0,0,7,1,answer,sizeof answer);
    assert(parse_ack_json(answer,7,1,1));
    assert(!parse_ack_json(answer,8,1,1) && !parse_ack_json(answer,7,2,1));
    assert(!parse_ack_json(answer,7,1,2));
    device="other";assert(!parse_ack_json(answer,7,1,1));
    device="001122334455";answer[strlen(answer)-1]=0;assert(!parse_ack_json(answer,7,1,1));
    // Verify migration prefix JSON validation.
    char mig[384];
    snprintf(mig,sizeof mig,"{\"ack\":{\"device\":\"%s\",\"tx\":\"%s\",\"generation\":\"7\","
             "\"client\":1,\"through\":\"10\",\"confirm\":\"MIGRATE PREFIX\"}}",device,transaction);
    assert(parse_migrate_json(mig,7,1,10));
    assert(parse_migrate_json(mig,7,1,5));
    assert(!parse_migrate_json(mig,7,1,11));
    assert(!parse_migrate_json(mig,8,1,10));
    assert(!parse_migrate_json(mig,7,2,10));
    // Verify cooperative I/O cancel aborts sync_batch cleanly.
    h.index_state=H_INDEX_COMPLETE;t->types=0;h.ack[1]=1;durable=1;written=1;cancel_io=1;
    assert(sync_batch(t,&rt,&h)==ESP_ERR_TIMEOUT && written==1);
    cancel_io=0;
    puts("PASS ACK loss/replay, local ACK failure, generation reset, receiver/client binding, migration verify, cooperative cancel, gap and partial index");
    return 0;
}
