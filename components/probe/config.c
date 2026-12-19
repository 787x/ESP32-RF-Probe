#include "probe_config.h"
#include "posix_tz.h"
#include "history_policy.h"
#include "filters.h"
#include "esp_heap_caps.h"
#include <stdio.h>
#include <string.h>

typedef struct {
    const char *key;
    size_t offset, width;
    uint32_t min, max;
    bool reserved;
    probe_field_type_t type;
    const char *unit, *choices;
    unsigned since;
} field_t;

#define FIELD_VERSION 1
#define INTRODUCED(k) (offsetof(probe_config_t,k)==offsetof(probe_config_t,system.health_s) ? 2 : FIELD_VERSION)
#define NUMBER(k,a,b,r,t,u) {#k, offsetof(probe_config_t,k), 0, a, b, r, t, u, NULL, INTRODUCED(k)}
#define NUM(k,a,b,r) NUMBER(k,a,b,r,FIELD_UINT,NULL)
#define STR(k,minlen,list) {#k, offsetof(probe_config_t,k), sizeof(((probe_config_t *)0)->k), \
                            minlen, sizeof(((probe_config_t *)0)->k)-1, false, FIELD_STRING, "bytes", list, FIELD_VERSION}
#define FUTURE(k,a,b) NUM(k,a,b,true)
#define FLAG(k) NUMBER(k,0,1,true,FIELD_BOOL,NULL)
#define ENUM(k,b,r) NUMBER(k,0,b,r,FIELD_ENUM,NULL)
#define MEASURE(k,a,b,u) NUMBER(k,a,b,true,FIELD_UINT,u)
#define OPT(k) NUMBER(k,0,1,false,FIELD_BOOL,NULL)
#define MS(k,a,b) NUMBER(k,a,b,false,FIELD_UINT,"ms")
#define SEC(k,a,b) NUMBER(k,a,b,false,FIELD_UINT,"s")
#define FLOOR_DB(k) NUMBER(k,0,127,false,FIELD_UINT,"-dBm")
#define LIST(k) STR(k,0,NULL)
// ISO 3166-1 alpha-2, sorted. Source: https://github.com/datasets/country-list
static const char countries[] = "00|"
    "AD|AE|AF|AG|AI|AL|AM|AO|AQ|AR|AS|AT|AU|AW|AX|AZ|BA|BB|BD|BE|BF|BG|BH|BI|"
    "BJ|BL|BM|BN|BO|BQ|BR|BS|BT|BV|BW|BY|BZ|CA|CC|CD|CF|CG|CH|CI|CK|CL|CM|CN|"
    "CO|CR|CU|CV|CW|CX|CY|CZ|DE|DJ|DK|DM|DO|DZ|EC|EE|EG|EH|ER|ES|ET|FI|FJ|FK|"
    "FM|FO|FR|GA|GB|GD|GE|GF|GG|GH|GI|GL|GM|GN|GP|GQ|GR|GS|GT|GU|GW|GY|HK|HM|"
    "HN|HR|HT|HU|ID|IE|IL|IM|IN|IO|IQ|IR|IS|IT|JE|JM|JO|JP|KE|KG|KH|KI|KM|KN|"
    "KP|KR|KW|KY|KZ|LA|LB|LC|LI|LK|LR|LS|LT|LU|LV|LY|MA|MC|MD|ME|MF|MG|MH|MK|"
    "ML|MM|MN|MO|MP|MQ|MR|MS|MT|MU|MV|MW|MX|MY|MZ|NA|NC|NE|NF|NG|NI|NL|NO|NP|"
    "NR|NU|NZ|OM|PA|PE|PF|PG|PH|PK|PL|PM|PN|PR|PS|PT|PW|PY|QA|RE|RO|RS|RU|RW|"
    "SA|SB|SC|SD|SE|SG|SH|SI|SJ|SK|SL|SM|SN|SO|SR|SS|ST|SV|SX|SY|SZ|TC|TD|TF|"
    "TG|TH|TJ|TK|TL|TM|TN|TO|TR|TT|TV|TW|TZ|UA|UG|UM|US|UY|UZ|VA|VC|VE|VG|VI|"
    "VN|VU|WF|WS|YE|YT|ZA|ZM|ZW";
_Static_assert(sizeof(countries) == 250*3, "check ISO code list");
static const field_t fields[] = {
    NUM(version,PROBE_SCHEMA,PROBE_SCHEMA,false), STR(system.name,1,NULL), STR(system.timezone,4,NULL),
    ENUM(system.mode,BEACON_AUTO,false), ENUM(system.log_level,4,false),
    NUMBER(system.health_s,5,3600,false,FIELD_UINT,"s"), STR(region.country,2,countries),
    OPT(wifi_monitor.enabled), OPT(wifi_monitor.band24), OPT(wifi_monitor.band5),
    MS(wifi_monitor.dwell_ms,10,1000), OPT(wifi_monitor.management),
    OPT(ble_monitor.enabled), MS(ble_monitor.interval_ms,3,10240),
    MS(ble_monitor.window_ms,3,10240), OPT(ble_monitor.deduplicate),
    OPT(ieee802154.enabled), NUM(ieee802154.channel,11,26,false), OPT(ieee802154.energy),
    ENUM(scheduler.policy,1,false), SEC(scheduler.stats_s,1,3600),
    SEC(scheduler.scan_s,1,86400), FUTURE(scheduler.task_count,0,16),
#undef FIELD_VERSION
#define FIELD_VERSION 3
    OPT(wifi_monitor.control), OPT(wifi_monitor.data), NUM(wifi_monitor.subtypes,1,65535,false),
    FLOOR_DB(wifi_monitor.rssi_floor), OPT(wifi_monitor.csi), NUMBER(wifi_monitor.csi_hz,1,1000,false,FIELD_UINT,"Hz"),
    OPT(wifi_monitor.deduplicate), SEC(wifi_monitor.scan_s,0,86400),
    LIST(wifi_monitor.channels), LIST(wifi_monitor.ssids), LIST(wifi_monitor.bssids),
    OPT(ble_monitor.controller_dedup), MS(ble_monitor.scan_duration_ms,10,60000),
    OPT(ble_monitor.active_scan), OPT(ble_monitor.extended_scan), FLOOR_DB(ble_monitor.rssi_floor),
    NUM(ble_monitor.records,1,256,false), SEC(ble_monitor.scan_s,0,86400),
    LIST(ble_monitor.addresses), LIST(ble_monitor.uuids), LIST(ble_monitor.manufacturers),
    OPT(ieee802154.receive_enabled), NUMBER(ieee802154.ed_us,16,64000,false,FIELD_UINT,"us"),
    MS(ieee802154.dwell_ms,10,1000), FLOOR_DB(ieee802154.rssi_floor),
    NUM(ieee802154.frame_types,1,255,false), SEC(ieee802154.scan_s,0,86400), SEC(ieee802154.ed_s,0,86400),
    LIST(ieee802154.channels), LIST(ieee802154.ed_channels), LIST(ieee802154.pans), LIST(ieee802154.addresses),
    MS(scheduler.slice_ms,10,60000), MS(scheduler.max_wait_ms,10,120000),
    NUM(scheduler.wifi_weight,1,8,false), NUM(scheduler.ble_weight,1,8,false),
    NUM(scheduler.ieee_weight,1,8,false), ENUM(privacy.address,2,false),
#undef FIELD_VERSION
#define FIELD_VERSION 4
    OPT(wifi_monitor.dfs), ENUM(wifi_monitor.order,2,false), LIST(wifi_monitor.exclude), LIST(wifi_monitor.dwell),
    MS(wifi_monitor.dwell24_ms,0,1000), MS(wifi_monitor.dwell5_ms,0,1000), OPT(wifi_monitor.airtime),
    FLOOR_DB(wifi_monitor.csi_floor), NUM(wifi_monitor.csi_phy,1,65535,false),
    LIST(wifi_monitor.csi_channels), LIST(wifi_monitor.csi_sources), OPT(wifi_monitor.csi_raw),
    OPT(wifi_monitor.csi_summary), NUM(wifi_monitor.csi_depth,1,16,false),
    NUMBER(wifi_monitor.csi_channel_hz,0,1000,false,FIELD_UINT,"Hz"),
    SEC(ble_monitor.retain_s,0,86400), MS(ble_monitor.duplicate_ms,0,86400000),
    MS(ble_monitor.fragment_ms,10,10000), OPT(ble_monitor.coded),
    NUM(scheduler.retries,0,8,false), OPT(scheduler.empty), NUMBER(scheduler.histogram_db,1,32,false,FIELD_UINT,"dB"),
    NUM(scheduler.batch,1,128,false), NUM(scheduler.backlog,1,24,false), MS(scheduler.recovery_ms,10,5000),
    OPT(scheduler.summary_only), OPT(privacy.ssid), OPT(privacy.name), OPT(privacy.manufacturer), OPT(privacy.service),
#undef FIELD_VERSION
#define FIELD_VERSION 5
    MS(scheduler.command_ms,100,30000), MS(scheduler.ed_grace_ms,10,2000),
    NUM(scheduler.ap_slots,0,256,false), SEC(scheduler.ap_ttl_s,1,86400),
    NUM(scheduler.fragment_slots,1,8,false), NUMBER(scheduler.fragment_bytes,31,1650,false,FIELD_UINT,"bytes"),
#undef FIELD_VERSION
#define FIELD_VERSION 1
    OPT(storage.enabled), ENUM(storage.mode,2,false), SEC(storage.batch_s,1,3600),
    NUMBER(storage.quota_bytes,4096,PROBE_HISTORY_BYTES,false,FIELD_UINT,"bytes"),
    NUMBER(storage.retention_days,0,3650,false,FIELD_UINT,"days"), ENUM(storage.overflow,3,false), ENUM(storage.compression,4,false),
#undef FIELD_VERSION
#define FIELD_VERSION 6
#define KIB(k,a,b) NUMBER(storage.k,a,b,false,FIELD_UINT,"KiB")
    KIB(cache_kib,16,3072), NUM(storage.records,8,2048,false), KIB(batch_kib,1,3072),
    NUMBER(storage.high,2,100,false,FIELD_UINT,"%"), NUMBER(storage.low,0,99,false,FIELD_UINT,"%"),
    ENUM(storage.ram_full,4,false), KIB(internal_kib,8,128), KIB(reserve_kib,256,6144),
    NUM(storage.writes,1,64,false), NUM(storage.maintenance,1,16,false), KIB(free_kib,0,7900),
    SEC(storage.stats_s,0,86400), NUM(storage.protocols,0,15,false), NUM(storage.bands,0,3,false),
    NUM(storage.channel,0,177,false), SEC(storage.snapshot_s,0,86400), NUM(storage.ack_mask,1,15,false),
    KIB(warn_kib,0,10000000), KIB(limit_kib,0,10000000), SEC(storage.age_s,0,315360000),
    SEC(storage.rollup_s,0,86400), OPT(storage.cleanup), OPT(storage.changes), MS(storage.stall_ms,1,60000),
    NUM(storage.soft_mask,0,4095,false), NUM(storage.query_budget,1,128,false),
    NUMBER(storage.export_chunk,1,4096,false,FIELD_UINT,"bytes"), LIST(storage.order),
    STR(storage.rule[0],13,NULL),
    STR(storage.rule[1],13,NULL),
    STR(storage.rule[2],13,NULL),
    STR(storage.rule[3],13,NULL),
    STR(storage.rule[4],13,NULL),
    STR(storage.rule[5],13,NULL),
    STR(storage.rule[6],13,NULL),
    STR(storage.rule[7],13,NULL),
    STR(storage.rule[8],13,NULL),
    STR(storage.rule[9],13,NULL),
    STR(storage.rule[10],13,NULL),
    STR(storage.rule[11],13,NULL),
#undef FIELD_VERSION
#define FIELD_VERSION 7
    OPT(storage.compensate), SEC(storage.retry_s,1,3600), SEC(storage.retry_ttl_s,1,86400),
#undef FIELD_VERSION
#define FIELD_VERSION 1
    OPT(reporting.push), OPT(reporting.pull), SEC(reporting.period_s,1,86400),
    ENUM(reporting.format,3,false), FLAG(transport.usb), OPT(transport.ble), OPT(transport.wifi),
    NUMBER(transport.usb_chunk,64,4096,false,FIELD_UINT,"bytes"), NUMBER(transport.ble_chunk,20,512,false,FIELD_UINT,"bytes"),
    NUM(transport.wifi_port,1,65535,false), OPT(beacon_test.enabled),
    NUMBER(beacon_test.auto_start,0,1,false,FIELD_BOOL,NULL), NUMBER(beacon_test.rf_gate,0,1,false,FIELD_BOOL,NULL),
    NUM(beacon_test.count,0,PROBE_PROFILES,false),
    STR(beacon_test.profiles[0].ssid,0,NULL), STR(beacon_test.profiles[0].country_ie,0,NULL),
    STR(beacon_test.profiles[1].ssid,0,NULL), STR(beacon_test.profiles[1].country_ie,0,NULL),
#undef FIELD_VERSION
#define FIELD_VERSION 8
    ENUM(net.mode,3,false), NUM(net.channel,1,11,false), ENUM(net.policy,4,false),
    SEC(net.retry_s,1,3600), NUM(net.attempts,1,100,false), OPT(net.active), MS(net.scan_ms,20,500),
    SEC(net.window_s,5,3600), SEC(net.offline_s,5,86400), MS(net.adv_ms,30,10000),
    LIST(net.ssid), LIST(net.backup), STR(net.ap,1,NULL), STR(net.host,1,NULL),
    LIST(net.key), LIST(net.key2), LIST(net.apkey), LIST(net.ip), LIST(net.gateway), LIST(net.mask), LIST(net.dns),
    LIST(clock.server), SEC(clock.sync_s,15,86400),
    NUM(job.mask,1,7,false), SEC(job.duration_s,0,604800), SEC(job.period_s,0,604800),
    NUM(job.minute,0,1439,false), NUM(job.days,0,127,false), ENUM(job.trigger,4,false),
    NUM(job.threshold,1,10000000,false), SEC(job.hold_s,1,86400),
    LIST(target.url), LIST(target.topic), MS(target.timeout_ms,500,30000),
    NUM(target.port,1,65535,false), SEC(target.retry_s,1,3600),
    SEC(reporting.usb_s,0,86400), SEC(reporting.ble_s,0,86400), OPT(reporting.summary),
    OPT(reporting.history),NUM(reporting.client,0,3,false),NUM(reporting.batch,1,32,false),
    NUM(job.rounds,0,100000,false),ENUM(job.action,1,false),
    NUM(limits.clients,1,5,false),SEC(limits.idle_s,1,10),
    NUMBER(limits.internal_kib,8,128,false,FIELD_UINT,"KiB"),NUMBER(limits.external_kib,64,4096,false,FIELD_UINT,"KiB"),
    NUM(limits.live,16,256,false), NUM(limits.queue,1,8,false),
    NUMBER(limits.mtu,20,512,false,FIELD_UINT,"bytes"),
#undef FIELD_VERSION
#define FIELD_VERSION 9
    ENUM(net.recovery,2,false), OPT(net.https), SEC(net.connect_s,5,120),
    ENUM(reporting.usb_mode,2,false), ENUM(reporting.ble_mode,2,false), ENUM(reporting.ack_mode,1,false),
    NUM(limits.survey,8,128,false),
#undef FIELD_VERSION
#define FIELD_VERSION 10
    NUM(storage.comp_level,1,9,false), ENUM(storage.comp_algo,3,false),
    NUMBER(storage.comp_budget_us,0,50000,false,FIELD_UINT,"us"), LIST(storage.comp_types),
#undef FIELD_VERSION
#define FIELD_VERSION 11
    NUMBER(storage.block_bytes,0,16384,false,FIELD_UINT,"B")
};
#define COUNT (sizeof(fields)/sizeof(fields[0]))

#if defined(CONFIG_PROBE_QUICKSTART_AP) && !defined(PROBE_TEST) && !defined(PROBE_MANAGEMENT_TEST) && !defined(PROBE_HISTORY_TEST)
#define PROBE_QS_ENABLED 1
#else
#define PROBE_QS_ENABLED 0
#endif

static const probe_config_t defaults = {
    .version = PROBE_SCHEMA,
#if PROBE_QS_ENABLED
    .net={.mode=2,.channel=6,.policy=2,.retry_s=10,.attempts=4,.scan_ms=120,.window_s=60,.offline_s=120,
          .adv_ms=250,.recovery=0,.https=0,.connect_s=15,.ap=CONFIG_PROBE_DEFAULT_AP_SSID,.apkey=CONFIG_PROBE_DEFAULT_AP_PASS,.host="rf-probe"},
#else
    .net={.channel=6,.policy=1,.retry_s=10,.attempts=4,.scan_ms=120,.window_s=60,.offline_s=120,
          .adv_ms=250,.recovery=0,.https=0,.connect_s=15,.ap="RF-Probe",.host="rf-probe"},
#endif
    .clock={.sync_s=3600}, .job={.mask=7,.threshold=1,.hold_s=5},
    .target={.timeout_ms=3000,.port=9010,.retry_s=30,.topic="probe/status"},
#if PROBE_QS_ENABLED
    .system = {"C5-Probe", CONFIG_PROBE_DEFAULT_TZ, NETWORK_STANDBY, 3, 60},
    .region = {CONFIG_PROBE_DEFAULT_COUNTRY},
#else
    .system = {"C5-Probe", "UTC0", NETWORK_STANDBY, 3, 60},
    .region = {"00"},
#endif
    .wifi_monitor = {.dfs=0,.airtime=1,.csi_floor=127,.csi_phy=65535,.csi_summary=1,.csi_depth=4,.dwell_ms = 100, .subtypes=65535, .rssi_floor=127, .csi_hz=10},
    .ble_monitor = {.coded=1,.fragment_ms=500,.interval_ms=100, .window_ms=50, .deduplicate=1,
                    .scan_duration_ms=1000, .rssi_floor=127, .records=128},
    .ieee802154 = {.channel = 11, .dwell_ms=100, .ed_us=1024, .frame_types=255, .rssi_floor=127},
    .scheduler = {.command_ms=4000,.ed_grace_ms=100,.ap_slots=128,.ap_ttl_s=600,.fragment_slots=8,.fragment_bytes=1650,.stats_s = 30,.batch=64,.backlog=18,.retries=1,.histogram_db=8,.recovery_ms=100, .scan_s = 60, .slice_ms=1000, .max_wait_ms=3000, .wifi_weight=1, .ble_weight=1, .ieee_weight=1},
    .privacy={.ssid=1,.name=1,.manufacturer=1,.service=1},
    .storage = {.batch_s = 30, .quota_bytes = PROBE_HISTORY_BYTES, .retention_days = 30, .compression=3,
        .comp_level=6, .comp_algo=0, .comp_budget_us=0,
        .cache_kib=768,.records=512,.batch_kib=64,.high=80,.low=40,.ram_full=2,.internal_kib=24,
        .reserve_kib=2048,.writes=8,.maintenance=2,.ack_mask=1,.changes=1,.compensate=1,.retry_s=5,.retry_ttl_s=60,.stall_ms=1500,
        .query_budget=16,.export_chunk=512,.order="1235",.cleanup=1,.rule={
        "0,1,1,0,0,0,0","2,1,3,5,0,0,0","0,1,1,0,0,0,0","2,1,2,5,0,0,0",
        "0,1,1,0,0,0,0","0,1,2,0,0,0,0","2,1,8,0,0,0,0","2,1,8,1,0,0,0",
        "2,1,7,0,0,0,0","2,1,9,0,0,0,0","2,1,9,0,0,0,0","2,1,8,0,0,0,0"}},
    .limits={.clients=3,.idle_s=2,.internal_kib=14,.external_kib=256,.live=256,.queue=4,.mtu=244,.survey=64},
    .reporting = {.pull=1,.period_s = 60,.format=2,.batch=4,.usb_mode=0,.ble_mode=0,.ack_mode=1},
#if PROBE_QS_ENABLED
    .transport = {.wifi = 1, .usb_chunk = 512, .ble_chunk = 20, .wifi_port = 80},
#else
    .transport = {.usb_chunk = 512, .ble_chunk = 20, .wifi_port = 80},
#endif
    .beacon_test = {.rf_gate = 1}
};

probe_config_t probe_defaults(void)
{
    return defaults;
}

void probe_defaults_into(probe_config_t *out)
{
    if (out) *out = defaults;
}

esp_err_t probe_preset(probe_preset_t preset, probe_config_t *out)
{
    if(!out || (unsigned)preset>STATS_ONLY) return ESP_ERR_INVALID_ARG;
    *out=defaults;
    out->wifi_monitor.enabled=out->wifi_monitor.management=out->wifi_monitor.band24=out->wifi_monitor.band5=1;
    out->ble_monitor.enabled=out->ieee802154.enabled=out->ieee802154.receive_enabled=out->ieee802154.energy=1;
    out->scheduler.scan_s=5;
    out->scheduler.slice_ms=250;
    out->scheduler.policy=1;
    strcpy(out->ieee802154.channels,"11,15,20,25");
    if(preset>=LONG_TERM) {
        out->storage.enabled=preset!=STORAGE_OFF;
        if(preset==LONG_TERM || preset==STATS_ONLY) out->storage.compression=4;
        if(preset==LONG_TERM || preset==STATS_ONLY) out->storage.block_bytes=8192;
        if(preset==STORAGE_BALANCED) out->storage.block_bytes=4096;
        if(preset==RAM_ONLY) out->storage.mode=1;
        if(preset==STATS_ONLY) {
            out->storage.rule[1][0]=out->storage.rule[3][0]='0';
            out->storage.stats_s=120;
            out->storage.age_s=3600;
            out->storage.rollup_s=900;
            strcpy(out->storage.order,"12345");
        }
        if(preset==DETAIL) {
            for(unsigned i=0;i<6;i++) strcpy(out->storage.rule[i],"2,1,2,50,0,0,0");
            out->storage.changes=0;
        }
        if(preset==STORAGE_BALANCED) {
            out->storage.snapshot_s=300;
            out->storage.rule[5][0]='2';
        }
    }
    switch(preset){
    case WIFI_5GHZ: out->wifi_monitor.band24=0; out->scheduler.wifi_weight=4; break;
    case WIFI_DEEP: strcpy(out->wifi_monitor.channels,"6"); out->wifi_monitor.order=2; out->scheduler.wifi_weight=5; break;
    case BLE_FOCUS: out->scheduler.ble_weight=4; out->ble_monitor.scan_duration_ms=4000; break;
    case IEEE_FOCUS: out->scheduler.ieee_weight=4; out->ieee802154.scan_s=1; out->ieee802154.ed_s=1;break;
    case LOW_DATA: out->scheduler.summary_only=1; out->privacy.address=2;break;
    default:break;
    }
    return probe_validate(out);
}

size_t probe_schema_count(void)
{
    return COUNT;
}

esp_err_t probe_schema_field(size_t index, probe_field_t *out)
{
    if (!out || index >= COUNT) return ESP_ERR_INVALID_ARG;
    const field_t *f = &fields[index];
    const char *value = (const char *)&defaults + f->offset;
    *out = (probe_field_t){
        .name = f->key, .type = f->type, .unit = f->unit, .choices = f->choices,
        .min = f->min, .max = f->max,
        .step = f->offset == offsetof(probe_config_t,storage.quota_bytes) ? 4096 : 1,
        .writable = !f->reserved && (f->type == FIELD_STRING || f->min != f->max),
        .implemented = !f->reserved
    };
    out->apply = f->reserved ? "unavailable" : !strncmp(f->key,"system.",7) ? "boot" :
        !strncmp(f->key,"beacon_test.",12)?"config-only":"stop-drain-replan";
    if(!f->reserved && (f->since>=8 || !strncmp(f->key,"transport.",10))) out->apply="boot";
    if(!f->reserved && (!strncmp(f->key,"reporting.",10)||!strncmp(f->key,"job.",4)||!strncmp(f->key,"target.",7)||!strcmp(f->key,"limits.survey")||!strcmp(f->key,"transport.ble_chunk"))) out->apply="live";
    if(!strcmp(f->key,"net.mode")) out->choices="off|STA|AP|APSTA";
    if(!strcmp(f->key,"net.policy")) out->choices="network-first|scan-first|time-slice|fixed|offline";
    if(!strcmp(f->key,"net.recovery")) out->choices="retry|ap|offline";
    if(!strcmp(f->key,"reporting.format")) out->choices="binary|cbor|jsonl|csv";
    if(!strcmp(f->key,"reporting.usb_mode")||!strcmp(f->key,"reporting.ble_mode")) out->choices="status|summary|stats";
    if(!strcmp(f->key,"reporting.ack_mode")) out->choices="manual|auto";
    if(!strcmp(f->key,"job.action"))out->choices="monitor|report";
    if(!strcmp(f->key,"reporting.summary")){out->dependency="transport.ble";out->apply="boot";}
    if(!strcmp(f->key,"reporting.history"))out->dependency="HTTP(S) or MQTT(S), unfiltered prefix";
    if(!strcmp(f->key,"net.active")||!strcmp(f->key,"net.scan_ms"))out->apply="live";
#ifndef CONFIG_ESP_HTTPS_SERVER_ENABLE
    if(!strcmp(f->key,"net.https")) { out->implemented=out->writable=false; out->apply="unavailable"; }
#endif
    if(!strcmp(f->key,"job.trigger")) out->choices="off|period|calendar|low-storage|write-errors";
    if(!strcmp(f->key,"wifi_monitor.dfs"))out->dependency="band5 + country + driver confirmation";
    if(!strcmp(f->key,"wifi_monitor.order"))out->dependency="fixed: exactly one channel";
    if(!strcmp(f->key,"ble_monitor.coded"))out->dependency="extended_scan";
    if(!strcmp(f->key,"scheduler.max_wait_ms"))out->dependency="soft scheduling threshold";
    if (strstr(f->key,".csi_")) out->dependency="wifi_monitor.csi";
    if (strstr(f->key,".dwell") && strstr(f->key,"_ms") && !f->min) out->dependency="0 inherits, otherwise >=10";
    if (!strcmp(f->key,"wifi_monitor.order")) out->choices="listed|shuffle|fixed";
    if (!strcmp(f->key,"scheduler.policy")) out->choices = "round-robin|weighted";
    if (!strcmp(f->key,"privacy.address")) out->choices = "raw|boot-hash|hidden";
    if (!strcmp(f->key,"ieee802154.ed_us")) out->step = 16;
    if (f->since<8 && f->width && !f->min && !strstr(f->key,"beacon_test")) {
        if (!strcmp(f->key,"wifi_monitor.dwell")) out->format="channel:ms-csv";
        else if (strstr(f->key,"csi_sources")) out->format="hex12-csv";
        else if (strstr(f->key,"channels") || strstr(f->key,"exclude")) out->format = "channel-csv";
        else if (!strcmp(f->key,"wifi_monitor.ssids")) out->format = "ssid-csv";
        else if (strstr(f->key,"uuids")) out->format = "hex4-8-32-csv";
        else if (!strcmp(f->key,"ieee802154.addresses")) out->format = "hex4-16-csv";
        else if (strstr(f->key,"bssids") || strstr(f->key,"addresses")) out->format = "hex12-csv";
        else out->format = "hex4-csv";
    }
    if (!strcmp(f->key,"system.mode"))
        out->choices = "NETWORK_STANDBY|MONITOR_AUTO|MANUAL|SCHEDULED|BEACON_AUTO";
#ifndef CONFIG_ESP_WIFI_CSI_ENABLED
    if (strstr(f->key,"wifi_monitor.csi")) out->implemented=out->writable=false;
#endif
    if (f->offset == offsetof(probe_config_t,system.timezone)) out->format = "posix-tz";
    if (f->offset == offsetof(probe_config_t,region.country)) out->format = "iso-alpha2-or-00";
    if (strstr(f->key,".country_ie")) {
        // Empty is the unused-slot sentinel, not a selectable Country IE.
        out->format = "country-ie";
        out->min = out->max;
    }
    if(!strncmp(f->key,"storage.",8)) history_field(out);
    if (f->width) out->initial.text = value;
    else memcpy(&out->initial.number,value,sizeof(uint32_t));
    return ESP_OK;
}

static bool listed(const char *value, const char *choices)
{
    size_t len = strlen(value);
    while (choices) {
        size_t n = strcspn(choices,"|");
        if (n == len && !memcmp(choices,value,len)) return true;
        choices = choices[n] ? choices+n+1 : NULL;
    }
    return false;
}

bool probe_country_ie(const char *ie)
{
    if (!ie || strlen(ie)!=3) return false;
    char cc[] = {ie[0],ie[1],0};
    return listed(cc,countries+3) && strchr(" IO",ie[2]);
}

esp_err_t probe_validate(const probe_config_t *c)
{
    if (!c) return ESP_ERR_INVALID_ARG;
    if (c->version != PROBE_SCHEMA) return ESP_ERR_INVALID_VERSION;
    bool unsupported = false;
    for (size_t i = 0; i < COUNT; ++i) {
        const field_t *f = &fields[i];
        const char *p = (const char *)c + f->offset;
        if (f->width) {
            if (!memchr(p, 0, f->width)) return ESP_ERR_INVALID_SIZE;
            if (strlen(p) < f->min || (f->choices && !listed(p,f->choices)))
                return ESP_ERR_INVALID_ARG;
            for (; *p; ++p) {
                if ((unsigned char)*p < 32 || *p == 127) return ESP_ERR_INVALID_ARG;
            }
        } else {
            uint32_t n;
            memcpy(&n, p, sizeof(n));
            if (n < f->min || n > f->max) return ESP_ERR_INVALID_ARG;
            if (f->reserved && memcmp(p, (const char *)&defaults + f->offset, sizeof(n)))
                unsupported = true;
        }
    }
    if (*c->target.url && strncmp(c->target.url,"udp://",6) && strncmp(c->target.url,"http://",7) &&
        strncmp(c->target.url,"https://",8) && strncmp(c->target.url,"mqtt://",7) &&
        strncmp(c->target.url,"mqtts://",8)) return ESP_ERR_NOT_SUPPORTED;
    if ((*c->target.url && (!strstr(c->target.url,"://")[3] || strchr(c->target.url,' '))) ||
        (c->reporting.history && !strncmp(c->target.url,"udp://",6)) ||
        (c->reporting.summary && !c->transport.ble) ||
        (c->net.policy==3 && c->wifi_monitor.enabled && c->wifi_monitor.order!=2) ||
        (c->transport.wifi && !c->net.mode) ||
        ((c->net.mode&1) && !*c->net.ssid) ||
        (*c->net.apkey && strlen(c->net.apkey)<8) ||
        (*c->net.key && strlen(c->net.key)<8) || (*c->net.key2 && strlen(c->net.key2)<8) ||
        (c->job.trigger==1 && !c->job.period_s) || (c->job.trigger==2 && !c->job.days) ||
        strpbrk(c->target.url,"@?#") || (c->reporting.push && !*c->target.url) ||
        strspn(c->net.host,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-")!=strlen(c->net.host))
        return ESP_ERR_INVALID_ARG;
    if (c->beacon_test.enabled || c->transport.wifi || c->wifi_monitor.enabled || *c->wifi_monitor.channels) {
        // esp_wifi_set_country_code list in the pinned v5.5.4 esp_wifi.h.
        static const char supported[]="00|AT|AU|BE|BG|BR|CA|CH|CN|CY|CZ|DE|DK|EE|ES|FI|FR|GB|GR|HK|HR|HU|IE|IN|IS|IT|JP|KR|LI|LT|LU|LV|MT|MX|NL|NO|NZ|PL|PT|RO|SE|SI|SK|TW|US";
        if (!listed(c->region.country,supported)) return ESP_ERR_NOT_SUPPORTED;
    }
    if (*c->wifi_monitor.channels) {
        uint8_t tmp[MAX_CHANNELS];
        unsigned n=channels(c->wifi_monitor.channels,tmp,true,true,true);
        for(unsigned i=0;i<n;i++) if(!listed_channel(c->wifi_monitor.exclude,tmp[i]) && !region_candidate(c->region.country,tmp[i]))return ESP_ERR_NOT_SUPPORTED;
    }
    if (!history_valid(&c->storage) || !filters_valid(c)) return ESP_ERR_INVALID_ARG;
    if(c->storage.enabled && c->wifi_monitor.csi) {
        history_rule_t rule;
        if(!history_rule(c->storage.rule[2],&rule)) return ESP_ERR_INVALID_ARG;
        if(rule.dest && ((rule.detail==2 && !c->wifi_monitor.csi_raw) ||
                         (rule.detail==1 && !c->wifi_monitor.csi_summary))) return ESP_ERR_INVALID_ARG;
    }
#ifndef CONFIG_ESP_WIFI_CSI_ENABLED
    for (size_t i=0;i<COUNT;i++) {
        const field_t *f=fields+i;
        if (strstr(f->key,"wifi_monitor.csi") && memcmp((const char*)c+f->offset,(const char*)&defaults+f->offset,f->width?f->width:4)) return ESP_ERR_NOT_SUPPORTED;
    }
#endif
#ifndef CONFIG_BT_NIMBLE_EXT_SCAN
    if (c->ble_monitor.extended_scan) return ESP_ERR_NOT_SUPPORTED;
#endif
#ifndef CONFIG_ESP_HTTPS_SERVER_ENABLE
    if (c->net.https) return ESP_ERR_NOT_SUPPORTED;
#endif
    if (!probe_valid_tz(c->system.timezone)) return ESP_ERR_INVALID_ARG;
    if (c->ble_monitor.window_ms > c->ble_monitor.interval_ms ||
        (c->wifi_monitor.enabled && !(c->wifi_monitor.band24 || c->wifi_monitor.band5)) ||
        c->storage.quota_bytes % 4096) return ESP_ERR_INVALID_ARG;

    for (size_t i = 0; i < PROBE_PROFILES; ++i) {
        const probe_profile_t *p = &c->beacon_test.profiles[i];
        if (i >= c->beacon_test.count) {
            if (*p->ssid || *p->country_ie) return ESP_ERR_INVALID_ARG;
            continue;
        }
        if (!*p->ssid || !probe_country_ie(p->country_ie)) return ESP_ERR_INVALID_ARG;
    }
    return unsupported ? ESP_ERR_NOT_SUPPORTED : ESP_OK;
}

esp_err_t probe_encode(const probe_config_t *c, char *out, size_t size)
{
    if (!out) return ESP_ERR_INVALID_ARG;
    esp_err_t err = probe_validate(c);
    if (err != ESP_OK) return err;
    for (size_t i = 0; i < COUNT; ++i) {
        const field_t *f = &fields[i];
        const char *p = (const char *)c + f->offset;
        char number[12];
        if (!f->width) {
            uint32_t n;
            memcpy(&n,p,sizeof(n));
            snprintf(number,sizeof(number),"%lu",(unsigned long)n);
            p = number;
        }
        int len = snprintf(out,size,"%s=%s\n",f->key,p);
        if (len < 0 || (size_t)len >= size) return ESP_ERR_INVALID_SIZE;
        out += len;
        size -= len;
    }
    return ESP_OK;
}

static esp_err_t decode_into(const char *text, probe_config_t *out, bool patch)
{
    if (!text || !out) return ESP_ERR_INVALID_ARG;
    if (strnlen(text,PROBE_TEXT_MAX) == PROBE_TEXT_MAX) return ESP_ERR_INVALID_SIZE;
    if (!patch) *out=defaults;

    bool seen[COUNT] = {0};
    unsigned required_version = 1;
    while (*text) {
        const char *end = text + strcspn(text,"\n");
        const char *eq = memchr(text,'=',end-text);
        if (!eq) return ESP_ERR_INVALID_ARG;
        size_t i = 0;
        for (; i < COUNT; ++i) {
            if (strlen(fields[i].key) == (size_t)(eq-text) &&
                !memcmp(text,fields[i].key,eq-text)) break;
        }
        if (i == COUNT || seen[i]) return ESP_ERR_INVALID_ARG;
        if(patch && !i)return ESP_ERR_INVALID_ARG;
        seen[i] = true;
        const field_t *f = &fields[i];
        if (f->since > required_version) required_version = f->since;
        char *dst = (char *)out + f->offset;
        const char *v = eq + 1;
        if (f->width) {
            if ((size_t)(end-v) >= f->width) return ESP_ERR_INVALID_SIZE;
            memcpy(dst,v,end-v);
            dst[end-v] = 0;
        } else {
            if (v == end) return ESP_ERR_INVALID_ARG;
            uint32_t n = 0;
            for (; v < end; ++v) {
                unsigned digit = *v - '0';
                if (digit > 9 || n > (UINT32_MAX-digit)/10) return ESP_ERR_INVALID_ARG;
                n = n*10 + digit;
            }
            memcpy(dst,&n,sizeof(n));
        }
        text = *end ? end+1 : end;
    }
    if (patch) return seen[0] ? ESP_ERR_INVALID_ARG : probe_validate(out);
    if (!seen[0] || out->version < required_version) return ESP_ERR_INVALID_VERSION;
    // v1 had no periodic health setting. Supply the v2 default.
    if (out->version == 1) {
        out->system.health_s = defaults.system.health_s;
        out->version = 2;
    }
    if(out->version<=3){
        for(unsigned i=0;i<COUNT;i++) if(!seen[i] && !strcmp(fields[i].key,"scheduler.stats_s")) out->scheduler.stats_s=10;
        #ifdef CONFIG_ESP_WIFI_CSI_ENABLED
        out->wifi_monitor.csi_raw=1;
#endif
    }
    if(out->version<=8){
        if(!out->reporting.pull) out->reporting.pull=defaults.reporting.pull;
        if(!out->reporting.format) out->reporting.format=defaults.reporting.format;
        if(out->limits.live>256) out->limits.live=256;
    }
    if(out->version>=2 && out->version<PROBE_SCHEMA) out->version=PROBE_SCHEMA;
    esp_err_t err = probe_validate(out);

    return err;
}

esp_err_t probe_decode(const char *text, probe_config_t *out)
{
    if(!text || !out) return ESP_ERR_INVALID_ARG;
    probe_config_t *tmp=heap_caps_malloc(sizeof(*tmp),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if(!tmp) return ESP_ERR_NO_MEM;
    esp_err_t err=decode_into(text,tmp,false);
    if(!err) *out=*tmp;
    free(tmp);
    return err;
}

esp_err_t probe_patch(const char *text, probe_config_t *out)
{
    // Caller supplies a disposable candidate, never the effective configuration.
    return decode_into(text,out,true);
}
