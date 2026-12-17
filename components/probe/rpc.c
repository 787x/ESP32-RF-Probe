#include "esp_app_desc.h"
#include "esp_random.h"
#include "lwip/inet.h"
#include "management.h"
#include <sys/time.h>

void live_reset(void);
uint32_t submitted_ticket(void);
esp_err_t finish_command(esp_err_t err, bool apply) {
    if (err != ESP_ERR_NOT_FINISHED)
        return err;
    uint32_t ticket = apply ? probe_apply_ticket() : submitted_ticket();
    if (!ticket)
        return ESP_ERR_INVALID_STATE;
    for (;;) {
        monitor_command_t c;
        CHECK_RPC(monitor_command(ticket, &c));
        if (c.state == CMD_FINISHED || c.state == CMD_CANCELLED)
            return c.result;
        vTaskDelay(1);
    }
}
static esp_err_t status(cJSON *o) {
    probe_info_t i;
    CHECK_RPC(probe_info(&i));
    NUM(o, "reset", i.reset);
    STR(o, "firmware", i.firmware);
    STR(o, "idf", i.idf);
    NUM(o, "schema", i.schema);
    NUM(o, "bootMode", i.mode);
    NUM(o, "state", i.state);
    BIG(o, "uptime", i.uptime_us);
    NUM(o, "internal", i.internal_free);
    NUM(o, "minInternal", i.internal_min);
    NUM(o, "psram", i.external_free);
    NUM(o, "minPsram", i.external_min);
    NUM(o, "rpcStack", uxTaskGetStackHighWaterMark(NULL));
    NUM(o, "radioStack", i.monitor.radio_stack);
    NUM(o, "parserStack", i.monitor.parser_stack);
    NUM(o, "phase", i.monitor.phase);
    NUM(o, "owner", i.monitor.owner);
    NUM(o, "channel", i.monitor.channel);
    NUM(o, "session", i.monitor.session);
    NUM(o, "plan", i.monitor.revision);
    NUM(o, "mask", i.monitor.mask);
    NUM(o, "csi", i.monitor.csi_valid);
    NUM(o, "csiInvalid", i.monitor.csi_invalid);
    NUM(o, "drops", i.monitor.subscriber_drops);
    NUM(o, "ticket", i.monitor.command.id);
    NUM(o, "commandState", i.monitor.command.state);
    NUM(o, "savePhase", probe_save_phase());
    probe_persistence_t persistence = probe_persistence_status();
    NUM(o, "persistent", persistence.synchronized);
    NUM(o, "saveError", persistence.save_error);
    NUM(o, "rollbackError", persistence.rollback_error);
    cJSON *a = cJSON_AddArrayToObject(o, "radio");
    for (int k = 1; k < RF_COUNT; k++) {
        cJSON *r = cJSON_CreateObject();
        cJSON_AddItemToArray(a, r);
        NUM(r, "rounds", i.monitor.radio[k].rounds);
        NUM(r, "protocol", k);
        BIG(r, "listen", i.monitor.radio[k].actual_us);
        BIG(r, "wait", i.monitor.radio[k].wait_us);
        NUM(r, "rx", i.monitor.counts[k].received);
        NUM(r, "lost", i.monitor.counts[k].dropped);
        NUM(r, "error", i.monitor.radio[k].error);
    }
    history_status_t h;
    esp_err_t e = history_status(&h);
    NUM(o, "historyError", e);
    if (!e) {
        NUM(o, "storageState", h.state);
        NUM(o, "index", h.index_state);
        NUM(o, "recording", i.running.recording);
        NUM(o, "readonly", h.readonly);
        NUM(o, "total", h.total);
        NUM(o, "used", h.occupied);
        NUM(o, "writable", h.writable);
        NUM(o, "reclaimable", h.reclaimable);
        NUM(o, "protected", h.protected_bytes);
        NUM(o, "pending", h.pending);
        NUM(o, "records", h.records);
        NUM(o, "cache", h.cache);
        NUM(o, "writeErrors", h.write_errors);
        NUM(o, "historyStack", h.stack);
        NUM(o, "stopState", h.stop_state);
        BIG(o, "written", h.written);
        BIG(o, "erased", h.erased);
        BIG(o, "forecast", h.forecast_s);
        if (h.index_state == H_INDEX_COMPLETE) {
            BIG(o, "generation", h.generation);
            BIG(o, "oldest", h.oldest);
            BIG(o, "newest", h.newest);
            BIG(o, "high", h.high_id);
            for (int j = 0; j < 4; j++) {
                char k[] = "ack0";
                k[3] += j;
                BIG(o, k, h.ack[j]);
            }
        }
    }
    BIG(o, "utc", time(NULL));
    link_info(o);
    network_info(o);
    extern void delivery_info(cJSON *);
    delivery_info(o);
    jobs_info(o);
    ota_info(o);
    return ESP_OK;
}
static esp_err_t schema(cJSON *p, cJSON *o) {
    unsigned start = number(p, "offset", 0);
    if (start >= probe_schema_count())
        return ESP_ERR_INVALID_ARG;
    cJSON *a = cJSON_AddArrayToObject(o, "fields");
    NUM(o, "count", probe_schema_count());
    for (int i = start; i < start + 24 && i < probe_schema_count(); i++) {
        probe_field_t f;
        CHECK_RPC(probe_schema_field(i, &f));
        cJSON *r = cJSON_CreateObject();
        cJSON_AddItemToArray(a, r);
        STR(r, "key", f.name);
        NUM(r, "type", f.type);
        NUM(r, "min", f.min);
        NUM(r, "max", f.max);
        NUM(r, "step", f.step);
        STR(r, "unit", f.unit ?: "");
        STR(r, "choices", f.choices ?: "");
        STR(r, "format", f.format ?: "");
        STR(r, "apply", f.apply);
        STR(r, "dependency", f.dependency ?: "");
        NUM(r, "implemented", f.implemented);
        NUM(r, "write", f.writable);
        if (f.type == FIELD_STRING)
            STR(r, "initial", f.initial.text);
        else
            NUM(r, "initial", f.initial.number);
    }
    return ESP_OK;
}
static esp_err_t config(const char *cmd, cJSON *p, cJSON *o, probe_config_t *c, char *buf) {
    *c = *effective;
    if (IS("config")) {
        CHECK_RPC(probe_export(buf, PROBE_TEXT_MAX));
        STR(o, "text", buf);
        return ESP_OK;
    }
    if (IS("preset")) {
        CHECK_RPC(probe_preset(number(p, "preset", 99), c));
        CHECK_RPC(probe_encode(c, buf, PROBE_TEXT_MAX));
        STR(o, "text", buf);
        return ESP_OK;
    }
    if (IS("plan")) {
        monitor_estimate_t m;
        CHECK_RPC(monitor_estimate(c, &m));
        BIG(o, "cycle", m.total_us);
        NUM(o, "pool", m.pool_bytes);
        NUM(o, "risk", m.cycle_risk);
        return ESP_OK;
    }
    if (number(p, "rev", 0) != revision)
        return ESP_ERR_INVALID_VERSION;
    if (updating || pending_verification() || upgrade_selected())
        return ESP_ERR_INVALID_STATE;
    bool reload = IS("reload");
    if (IS("defaults")) {
        *c = probe_defaults();
        c->beacon_test = effective->beacon_test;
    } else if (IS("import") || IS("validateImport"))
        CHECK_RPC(probe_decode(str(p, "text"), c));
    else if (!reload) {
        if (!*str(p, "text"))
            return ESP_ERR_INVALID_ARG;
        CHECK_RPC(probe_patch(str(p, "text"), c));
    }
    if (*c->net.ip &&
        (inet_addr(c->net.ip) == INADDR_NONE || inet_addr(c->net.mask) == INADDR_NONE ||
         inet_addr(c->net.gateway) == INADDR_NONE || inet_addr(c->net.dns) == INADDR_NONE))
        return ESP_ERR_INVALID_ARG;
    if (IS("validate") || IS("validateImport"))
        return probe_validate(c);
    monitor_status_t m;
    monitor_status(&m);
    if (m.phase == MON_PAUSED && (online || advertising || connected) &&
        (reload || memcmp(&c->region, &effective->region,
                          offsetof(probe_config_t, reporting) - offsetof(probe_config_t, region))))
        return ESP_ERR_INVALID_STATE;
    CHECK_RPC(finish_command(reload ? probe_load() : probe_save(c), true));
    CHECK_RPC(probe_get(c));
    if (memcmp(&c->privacy, &effective->privacy, sizeof c->privacy)) {
        live_reset();
        link_purge();
    }
    if (memcmp(&c->job, &effective->job, sizeof c->job))
        jobs_changed();
    *effective = *c;
    revision++;
    if (!revision)
        revision++;
    NUM(o, "phase", probe_save_phase());
    NUM(o, "ticket", probe_apply_ticket());
    NUM(o, "restart",
        memcmp(&c->net, &startup->net, sizeof c->net) != 0 ||
            memcmp(&c->transport, &startup->transport, sizeof c->transport) != 0 ||
            memcmp(&c->limits, &startup->limits, sizeof c->limits) != 0 ||
            c->reporting.summary != startup->reporting.summary ||
            memcmp(&c->clock, &startup->clock, sizeof c->clock) != 0 ||
            memcmp(&c->system, &startup->system, sizeof c->system) != 0);
    return ESP_OK;
}
static esp_err_t dispatch(const char *cmd, cJSON *p, cJSON *o, bool usb) {
    if (IS("key.rotate") && usb) {
        if (strcmp(str(p, "confirm"), "ROTATE"))
            return ESP_ERR_INVALID_ARG;
        extern esp_err_t rotate_key(void);
        CHECK_RPC(rotate_key());
        restart_at = NOW + 2500;
        return ESP_OK;
    }
    if (IS("bonds.clear") && usb)
        return clear_bonds();
    if (IS("table"))
        return table_read(p, o);
    if (IS("status"))
        return status(o);
    if (IS("key") && usb) {
        STR(o, "key", access_key);
        return ESP_OK;
    }
    if (IS("cap")) {
        STR(o, "commands",
            "status cap schema config patch import validate validateImport reload "
            "defaults preset plan start pause resume stop cancel survey table live "
            "history flush format ack protect unprotect preview clear time report "
            "ota.begin ota.write ota.end ota.cancel ota.url reboot");
        NUM(o, "input", INPUT);
        NUM(o, "output", OUTPUT);
        NUM(o, "https", 0);
        NUM(o, "beacon", 0);
        for (int k = 0; k <= FEATURE_RAW_FRAMES; k++) {
            char name[12];
            snprintf(name, sizeof name, "cap%d", k);
            NUM(o, name, probe_capability(k));
        }
        return ESP_OK;
    }
    if (IS("schema"))
        return schema(p, o);
    if (IS("config") || IS("preset") || IS("plan") || IS("patch") || IS("import") ||
        IS("validate") || IS("validateImport") || IS("reload") || IS("defaults")) {
        probe_config_t *c = EXT(sizeof(*c));
        char *buf = EXT(PROBE_TEXT_MAX);
        esp_err_t e = c && buf ? config(cmd, p, o, c, buf) : ESP_ERR_NO_MEM;
        free(c);
        free(buf);
        return e;
    }
    if (IS("time")) {
        uint64_t t;
        if (!decimal(str(p, "utc"), &t) || t < 1704067200 || t > 4102444800ULL)
            return ESP_ERR_INVALID_ARG;
        if (settimeofday(&(struct timeval){.tv_sec = t}, NULL))
            return ESP_FAIL;
        clock_mark(false);
        return ESP_OK;
    }
    if (IS("live"))
        return live_read(p, o);
    if (IS("survey"))
        return survey_scan(p, o);
    if (!strncmp(cmd, "ota.", 4))
        return ota_command(cmd, p, o);
    if (updating && !IS("history"))
        return ESP_ERR_INVALID_STATE;
    if (IS("reboot")) {
        monitor_status_t m;
        monitor_status(&m);
        if (m.phase != MON_IDLE)
            CHECK_RPC(finish_command(monitor_stop(), false));
        CHECK_RPC(history_flush());
        restart_at = NOW + 2500;
        return ESP_OK;
    }
    if (IS("start") || IS("stop") || IS("pause") || IS("resume") || IS("report") || IS("cancel"))
        return jobs_command(cmd, p, o);
    return history_rpc(cmd, p, o);
}
void rpc_run(char *input, char *out, bool usb) {
    cJSON *o = cJSON_CreateObject(), *p = NULL;
    int depth = 0;
    bool quoted = false;
    for (char *s = input; *s; s++) {
        if (*s == '\\' && s[1]) {
            if (!strncmp(s, "\\u0000", 6))
                goto invalid;
            s++;
            continue;
        }
        if (*s == '"')
            quoted = !quoted;
        if (quoted)
            continue;
        if (*s == '{' || *s == '[') {
            if (++depth > 4)
                goto invalid;
        }
        if (*s == '}' || *s == ']')
            depth--;
    }
    p = cJSON_ParseWithOpts(input, NULL, true);
    if (!cJSON_IsObject(p) || !o)
        goto invalid;
    cJSON *v;
    cJSON_ArrayForEach(v, p) {
        if (ITEM(p, v->string) != v)
            goto invalid;
    }
    if (!*str(p, "cmd"))
        goto invalid;
    esp_err_t e = restart_at ? ESP_ERR_INVALID_STATE : dispatch(str(p, "cmd"), p, o, usb);
    NUM(o, "error", e);
    STR(o, "message", esp_err_to_name(e));
    NUM(o, "rev", revision);
    if (cJSON_PrintPreallocated(o, out, OUTPUT - 128, false))
        goto end;
invalid:
    strcpy(out, "{\"error\":258,\"message\":\"invalid request or response capacity\"}");
end:
    cJSON_Delete(p);
    cJSON_Delete(o);
}
