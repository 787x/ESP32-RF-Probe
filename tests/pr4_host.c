#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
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

static int revision, write_fault, commit_fault, read_fault;
static unsigned char blob[4096];
static size_t size;
static const char *device="001122334455", *transaction="abcd";
static void bump_revision(void) {revision++;}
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
static int mbedtls_sha256(unsigned char *p,int n,unsigned char *out,int mode) {
    unsigned hash=esp_rom_crc32_le(0,p,n);
    memset(out,0,32); memcpy(out,&hash,4);return 0;
}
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
    unsigned items[2]={0}, first=33, second=45;
    bool loaded=true;
    assert(!save_plan("jobs",1,items,sizeof items,1,&first,4,&loaded));
    assert(items[1]==first && loaded && revision==1);
    write_fault=91;
    assert(save_plan("jobs",1,items,sizeof items,1,&second,4,&loaded)==91);
    assert(loaded && items[1]==first);
    write_fault=0;commit_fault=92;
    assert(save_plan("jobs",1,items,sizeof items,1,&second,4,&loaded)==92);
    assert(!loaded && items[1]==first && revision==1);
    commit_fault=0;read_fault=93;
    assert(read_plan("jobs",1,items,sizeof items)==93 && items[1]==first);
    read_fault=0;
    assert(!read_plan("jobs",1,items,sizeof items) && items[1]==second);
    blob[9]^=1;
    assert(read_plan("jobs",1,items,sizeof items)==ESP_ERR_INVALID_CRC);
    size=0;
    puts("PASS plan write/commit ambiguity, quarantine, reload, read failure and corruption");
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
int main(void) {
    plans();fragments();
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
    puts("PASS ACK loss/replay, local ACK failure, generation reset, receiver and client binding, gap and partial index");
    return 0;
}
