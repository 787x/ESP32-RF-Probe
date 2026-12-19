#include "esp_app_desc.h"
#include "esp_random.h"
#include "lwip/inet.h"
#include "management.h"
#include "soc/soc_caps.h"
#include "history_store.h"
#include <sys/time.h>

void live_reset(void);
#ifdef PROBE_MANAGEMENT_TEST
atomic_uint fail_plan;
#endif
static atomic_uint pending;
static bool applying;

void bump_revision(void) {
    if (!++revision)
        ++revision;
}
uint32_t pending_command(void) { return pending; }
esp_err_t finish_command(esp_err_t err, bool apply, uint32_t *out_ticket) {
    if (err != ESP_ERR_NOT_FINISHED)
        return err;
    pending = apply ? probe_apply_ticket() : management_ticket();
    if (!pending)
        return ESP_ERR_INVALID_STATE;
    applying = apply;
    if (out_ticket)
        *out_ticket = pending;
    return err;
}

static bool needs_restart(const probe_config_t *c) {
    if (!c || !startup)
        return false;
    return memcmp(&c->net, &startup->net, sizeof c->net) != 0 ||
           memcmp(&c->transport, &startup->transport, sizeof c->transport) != 0 ||
           memcmp(&c->limits, &startup->limits, sizeof c->limits) != 0 ||
           c->reporting.summary != startup->reporting.summary ||
           memcmp(&c->clock, &startup->clock, sizeof c->clock) != 0 ||
           memcmp(&c->system, &startup->system, sizeof c->system) != 0 ||
           network_region_mismatch();
}

static esp_err_t adopt(esp_err_t result) {
    if (probe_config_state() != CONFIG_READY || probe_save_phase() == SAVE_DIVERGED) {
        degraded_config = true;
        live_reset();
        link_purge();
        return result ?: ESP_ERR_INVALID_STATE;
    }
    if (result)
        return result;
    probe_config_t *cur = EXT(sizeof(*cur));
    esp_err_t e = cur ? probe_get(cur) : ESP_ERR_NO_MEM;
    if (!e) {
        bool region_changed = strcmp(cur->region.country, effective->region.country) != 0;
        if (memcmp(&cur->privacy, &effective->privacy, sizeof cur->privacy)) {
            live_reset();
            link_purge();
        }
        if (memcmp(&cur->job, &effective->job, sizeof cur->job))
            jobs_changed();
        *effective = *cur;
        bump_revision();
        if (region_changed)
            network_region_changed();
    }
    degraded_config = e != ESP_OK;
    free(cur);
    return e;
}

esp_err_t command_tick(void) {
    monitor_command_t c = {0};
    if (!pending)
        return ESP_OK;
    esp_err_t e = monitor_command(pending, &c);
    if (!e && c.state != CMD_FINISHED && c.state != CMD_CANCELLED)
        return ESP_ERR_NOT_FINISHED;
    pending = 0;
    if (!e)
        e = c.result;
    if (applying)
        return adopt(e);
    jobs_complete(e, c.finished_us / 1000);
    return jobs_result(e);
}

static esp_err_t status(cJSON *o) {

    // These two snapshots overlap while serializing diagnostics. Keep both off the RPC stack.
    struct { probe_info_t system; history_status_t history; } *snapshot = EXT(sizeof(*snapshot));
    if (!snapshot) return ESP_ERR_NO_MEM;
    probe_info_t *info = &snapshot->system;
    esp_err_t result = probe_info(info);
    if (result) { free(snapshot); return result; }
    NUM(o,"beaconBusy",beacon_busy());
    NUM(o, "reset", info->reset);
    STR(o, "firmware", info->firmware);
    STR(o, "idf", info->idf);
    NUM(o, "schema", info->schema);
    NUM(o, "bootMode", info->mode);
    NUM(o, "state", info->state);
    NUM(o, "configState", info->config_state);
    NUM(o, "configError", info->config_error);
    NUM(o, "pendingTicket", pending_command());
    NUM(o, "degradedConfig", degraded_config);
    NUM(o, "credentialReady", credential_ready);
    NUM(o, "pendingRestart", needs_restart(effective));
    BIG(o, "uptime", info->uptime_us);
    NUM(o, "internal", info->internal_free);
    NUM(o, "minInternal", info->internal_min);
    NUM(o, "internalLargest", info->internal_largest);
    NUM(o, "psram", info->external_free);
    NUM(o, "minPsram", info->external_min);
    NUM(o, "psramLargest", info->external_largest);
    NUM(o, "rpcStack", uxTaskGetStackHighWaterMark(NULL));
    NUM(o, "radioStack", info->monitor.radio_stack);
    NUM(o, "parserStack", info->monitor.parser_stack);
    NUM(o, "phase", info->monitor.phase);
    NUM(o, "owner", info->monitor.owner);
    NUM(o, "channel", info->monitor.channel);
    NUM(o, "session", info->monitor.session);
    NUM(o, "plan", info->monitor.revision);
    NUM(o, "mask", info->monitor.mask);
    NUM(o, "csi", info->monitor.csi_valid);
    NUM(o, "csiInvalid", info->monitor.csi_invalid);
    NUM(o, "drops", info->monitor.subscriber_drops);
    NUM(o, "framePeak", info->monitor.queue_peak[0]);
    NUM(o, "shortPeak", info->monitor.queue_peak[1]);
    NUM(o, "csiPeak", info->monitor.queue_peak[2]);
    NUM(o, "driverAllocFailures", info->monitor.driver_alloc_failures);
    NUM(o, "releaseErrors", info->monitor.release_errors);
    NUM(o, "ticket", info->monitor.command.id);
    NUM(o, "commandState", info->monitor.command.state);
    NUM(o, "savePhase", probe_save_phase());
    probe_persistence_t persistence = probe_persistence_status();
    NUM(o, "persistent", persistence.synchronized);
    NUM(o, "saveError", persistence.save_error);
    NUM(o, "rollbackError", persistence.rollback_error);
    cJSON *a = cJSON_AddArrayToObject(o, "radio");
    if (!a) { free(snapshot); return ESP_ERR_NO_MEM; }
    for (int k = 1; k < RF_COUNT; k++) {
        cJSON *r = cJSON_CreateObject();
        if (!r || !cJSON_AddItemToArray(a, r)) {
            free(snapshot);
            cJSON_Delete(r);
            return ESP_ERR_NO_MEM;
        }
        NUM(r, "rounds", info->monitor.radio[k].rounds);
        NUM(r, "protocol", k);
        BIG(r, "listen", info->monitor.radio[k].actual_us);
        BIG(r, "wait", info->monitor.radio[k].wait_us);
        NUM(r, "rx", info->monitor.counts[k].received);
        NUM(r, "lost", info->monitor.counts[k].dropped);
        NUM(r, "error", info->monitor.radio[k].error);
    }
    history_status_t *h = &snapshot->history;
    esp_err_t e = history_status(h);
    NUM(o, "historyError", e);
    if (!e) {
        NUM(o, "storageState", h->state);
        NUM(o, "index", h->index_state);
        NUM(o, "recording", info->running.recording);
        NUM(o, "readonly", h->readonly);
        NUM(o, "total", h->total);
        NUM(o, "used", h->occupied);
        NUM(o, "writable", h->writable);
        NUM(o, "reclaimable", h->reclaimable);
        NUM(o, "protected", h->protected_bytes);
        NUM(o, "pending", h->pending);
        NUM(o, "records", h->records);
        NUM(o, "cache", h->cache);
        NUM(o, "writeErrors", h->write_errors);
        NUM(o, "eraseErrors", h->erase_errors);
        NUM(o, "recoveryErrors", h->recovery_errors);
        NUM(o, "cachePeak", h->peak);
        NUM(o, "statsPeak", h->subscription_peak[0]);
        NUM(o, "detailPeak", h->subscription_peak[1]);
        NUM(o, "missingBatches", h->missing_batches);
        NUM(o, "partialBatches", h->partial_batches);
        NUM(o, "historyStack", h->stack);
        NUM(o, "stopState", h->stop_state);
        BIG(o, "written", h->written);
        BIG(o, "erased", h->erased);
        BIG(o, "forecast", h->forecast_s);
        cJSON *types = cJSON_AddArrayToObject(o, "compTypes");
        for (int j = 0; types && j < STORAGE_TYPES; j++) {
            cJSON *row = cJSON_CreateObject();
            if (!row || !cJSON_AddItemToArray(types, row)) {
                cJSON_Delete(row);
                free(snapshot);
                return ESP_ERR_NO_MEM;
            }
            BIG(row, "raw", h->comp_type_raw[j]);
            BIG(row, "enc", h->comp_type_enc[j]);
            BIG(row, "span", h->comp_type_span[j]);
        }
        NUM(o, "blockTarget", h->block_target);
        NUM(o, "blocks", h->block_count);
        NUM(o, "blockRows", h->block_rows);
        NUM(o, "blockSpan", h->block_span);
        NUM(o, "blockHits", h->block_cache_hits);
        NUM(o, "dataSectors", h->data_sectors);
        NUM(o, "indexBytes", h->index_bytes);
        NUM(o, "blockCache", h->block_cache_bytes);
        BIG(o, "migrationProgram", h->migration_program);
        BIG(o, "deleteProgram", h->delete_program);
        BIG(o, "controlProgram", h->control_program);
        BIG(o, "dataProgram", h->data_program);
        NUM(o, "controlErases", h->control_erases);
        NUM(o, "dataErases", h->data_erases);
        NUM(o, "compMode", h->comp_mode_active);
        NUM(o, "compLegacyLocked", h->comp_legacy_locked);
        BIG(o, "compRaw", h->comp_raw_bytes);
        BIG(o, "compEnc", h->comp_enc_bytes);
        BIG(o, "compSpan", h->comp_span_bytes);
        BIG(o, "compSaved", h->saved_bytes);
        NUM(o, "compCompressed", h->compressed);
        NUM(o, "compFallbacks", h->comp_fallbacks);
        NUM(o, "compPressureFallbacks", h->comp_pressure_fallbacks);
        NUM(o, "compBudgetFallbacks", h->comp_budget_fallbacks);
        NUM(o, "compMemoryFallbacks", h->comp_memory_fallbacks);
        NUM(o, "compErrors", h->comp_errors);
        BIG(o, "compEncodeUs", h->comp_encode_us);
        BIG(o, "compDecodeUs", h->comp_decode_us);
        cJSON *cc = cJSON_AddArrayToObject(o, "compCodecs");
        if (cc)
            for (int j = 0; j < 6; j++)
                cJSON_AddItemToArray(cc, cJSON_CreateNumber(h->comp_codec_count[j]));
        if (h->index_state == H_INDEX_COMPLETE) {
            BIG(o, "generation", h->generation);
            BIG(o, "oldest", h->oldest);
            BIG(o, "newest", h->newest);
            BIG(o, "high", h->high_id);
            for (int j = 0; j < 4; j++) {
                char k[] = "ack0";
                k[3] += j;
                BIG(o, k, h->ack[j]);
            }
        }
    }
    free(snapshot);
    BIG(o, "utc", time(NULL));
    link_info(o);
    network_info(o);
    delivery_info(o);
    jobs_info(o);
    ota_info(o);
    return ESP_OK;
}

static esp_err_t schema(cJSON *p, cJSON *o) {
    uint32_t start = 0;
    if (!opt_u32(p, "offset", 0, 0, probe_schema_count() ? probe_schema_count() - 1 : 0, &start))
        return ESP_ERR_INVALID_ARG;
    cJSON *a = cJSON_AddArrayToObject(o, "fields");
    if (!a)
        return ESP_ERR_NO_MEM;
    NUM(o, "count", probe_schema_count());
    for (size_t i = start; i < start + 24 && i < probe_schema_count(); i++) {
        probe_field_t f;
        CHECK_RPC(probe_schema_field(i, &f));
        cJSON *r = cJSON_CreateObject();
        if (!r || !cJSON_AddItemToArray(a, r)) {
            cJSON_Delete(r);
            return ESP_ERR_NO_MEM;
        }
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
        if (probe_config_state() == CONFIG_READY) {
            CHECK_RPC(probe_export(buf, PROBE_TEXT_MAX));
        } else {
            c->net.key[0] = c->net.key2[0] = c->net.apkey[0] = 0;
            CHECK_RPC(probe_encode(c, buf, PROBE_TEXT_MAX));
        }
        if (!STR(o, "text", buf))
            return ESP_ERR_NO_MEM;
        NUM(o, "pendingRestart", needs_restart(effective));
        NUM(o, "startupMode", startup ? startup->system.mode : 0);
        NUM(o, "startupNetMode", startup ? startup->net.mode : 0);
        NUM(o, "startupPolicy", startup ? startup->net.policy : 0);
        NUM(o, "startupWifiPort", startup ? startup->transport.wifi_port : 80);
        STR(o, "startupCountry", startup ? startup->region.country : "");
        return ESP_OK;
    }
    if (IS("preset")) {
        uint32_t preset_id = 99;
        if (!opt_u32(p, "preset", 99, 0, STATS_ONLY, &preset_id))
            return ESP_ERR_INVALID_ARG;
        CHECK_RPC(probe_preset((probe_preset_t)preset_id, c));
        CHECK_RPC(probe_encode(c, buf, PROBE_TEXT_MAX));
        if (!STR(o, "text", buf))
            return ESP_ERR_NO_MEM;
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
    uint32_t rev = 0;
    if (!opt_u32(p, "rev", 0, 1, UINT32_MAX, &rev) || rev != revision)
        return ESP_ERR_INVALID_VERSION;
    if (updating || pending_verification() || upgrade_selected())
        return ESP_ERR_INVALID_STATE;
    bool reload = IS("reload");
    bool keep_secrets = false;
    if (!opt_bool(p, "keepSecrets", false, &keep_secrets))
        return ESP_ERR_INVALID_ARG;
    const char *text = NULL;
    if (IS("defaults")) {
        probe_defaults_into(c);
        // Preserve persisted RF Gate preference; never keep Beacon enabled or auto_start on defaults.
        c->beacon_test.rf_gate = effective->beacon_test.rf_gate;
    } else if (IS("import") || IS("validateImport")) {
        if (!opt_str(p, "text", "", &text) || !*text)
            return ESP_ERR_INVALID_ARG;
        CHECK_RPC(probe_decode(text, c));
        if (keep_secrets) {
            if (!c->net.key[0])
                strcpy(c->net.key, effective->net.key);
            if (!c->net.key2[0])
                strcpy(c->net.key2, effective->net.key2);
            if (!c->net.apkey[0])
                strcpy(c->net.apkey, effective->net.apkey);
        }
    } else if (!reload) {
        if (!opt_str(p, "text", "", &text) || !*text)
            return ESP_ERR_INVALID_ARG;
        CHECK_RPC(probe_patch(text, c));
    }
    if (*c->net.ip &&
        (inet_addr(c->net.ip) == INADDR_NONE || inet_addr(c->net.mask) == INADDR_NONE ||
         inet_addr(c->net.gateway) == INADDR_NONE || inet_addr(c->net.dns) == INADDR_NONE))
        return ESP_ERR_INVALID_ARG;
    if (!reload) {
        CHECK_RPC(report_validate_primary(c));
        // If preflight reloaded a quarantined targets blob and bumped Revision, reject stale rev.
        if (rev != revision)
            return ESP_ERR_INVALID_VERSION;
    }
    if (IS("validate") || IS("validateImport"))
        return probe_validate(c);
    monitor_status_t m;
    monitor_status(&m);
    if (m.phase == MON_PAUSED && (online || advertising || connected) &&
        (reload || memcmp(&c->region, &effective->region,
                          offsetof(probe_config_t, reporting) - offsetof(probe_config_t, region))))
        return ESP_ERR_INVALID_STATE;

    uint32_t ticket = 0;
    esp_err_t save_err = finish_command(reload ? probe_load() : probe_save(c), true, &ticket);
    NUM(o, "phase", probe_save_phase());
    NUM(o, "ticket", ticket ? ticket : probe_apply_ticket());
    if (save_err == ESP_ERR_NOT_FINISHED)
        return ESP_ERR_NOT_FINISHED;
    CHECK_RPC(adopt(save_err));
#if defined(CONFIG_PROBE_QUICKSTART_AP) && !defined(PROBE_TEST) && !defined(PROBE_MANAGEMENT_TEST) && !defined(PROBE_HISTORY_TEST)
    if (m.phase == MON_IDLE && !beacon_busy() && startup &&
        !memcmp(&c->system, &startup->system, sizeof c->system) &&
        c->beacon_test.enabled == startup->beacon_test.enabled &&
        c->beacon_test.auto_start == startup->beacon_test.auto_start &&
        needs_restart(c)) {
        if (network_hot_reload() == ESP_OK)
            NUM(o, "hotReloaded", 1);
    }
#endif
    NUM(o, "restart", needs_restart(c));
    return ESP_OK;
}

bool rpc_is_io_cmd(const char *cmd) {
    return !strcmp(cmd, "ota.url") || !strcmp(cmd, "report") || !strcmp(cmd, "survey") ||
           !strcmp(cmd, "net.test") || !strcmp(cmd, "targets.migrate");
}

static esp_err_t dispatch(const char *cmd, cJSON *p, cJSON *o, bool usb) {
    bool read = IS("beacon.status") || IS("beacon.list") || IS("beacon.preview") || IS("status") || IS("cap") || IS("task") || IS("schema") || IS("key") ||
                IS("config") || IS("jobs.list") || IS("targets.list") || IS("preset") || IS("channels");
    bool repair = IS("reload") || IS("defaults") || IS("import") || IS("patch") || IS("validate") ||
                  IS("validateImport");
    bool emergency = IS("cancel") || IS("stop") || IS("ota.cancel");
    if (beacon_busy() && !read && !IS("beacon.stop")) return ESP_ERR_INVALID_STATE;
    if (rpc_is_io_cmd(cmd) != io_owner())
        return ESP_ERR_INVALID_STATE;
    if (io_survey() && IS("stop"))
        return ESP_ERR_INVALID_STATE;
    if (!read && !IS("cancel") && pending_command())
        return ESP_ERR_INVALID_STATE;
    if (!read && io_busy() && !io_owner() && !emergency && !IS("history") && !IS("live"))
        return ESP_ERR_INVALID_STATE;
    if (!read && !emergency && !config_operational() && !(usb && repair) && !IS("reboot"))
        return ESP_ERR_INVALID_STATE;
    if (!read && ota_mutating_blocked() && !IS("ota.cancel") && !IS("ota.write") &&
        !IS("ota.end") && !IS("history") && !(IS("reboot") && upgrade_selected()))
        return ESP_ERR_INVALID_STATE;
    if (!strncmp(cmd,"beacon.",7)) return beacon_rpc(cmd,p,o);
    if (IS("jobs.set") || IS("jobs.delete"))
        CHECK_RPC(jobs_ensure_loaded());
    if (IS("targets.set") || IS("targets.delete") || IS("targets.migrate"))
        CHECK_RPC(targets_ensure_loaded());
    if ((IS("jobs.set") || IS("jobs.delete") || IS("targets.set") || IS("targets.delete") ||
         IS("targets.migrate")) &&
        (!ITEM(p, "rev") || number(p, "rev", 0) != revision))
        return ESP_ERR_INVALID_VERSION;
#ifdef PROBE_MANAGEMENT_TEST
    if (usb && IS("test.inject")) {
        extern atomic_uint test_commit_delay, fail_command;
        uint32_t delay = number(p, "delay", 0);
        if (delay > 5000)
            return ESP_ERR_INVALID_ARG;
        test_commit_delay = delay;
        fail_command = number(p, "command", 0);
        fail_plan = number(p, "plan", 0);
        return ESP_OK;
    }
#endif
    if (IS("tls.install") && usb)
        return identity_install(p, o);
    if (IS("key.rotate") && usb) {
        if (ota_mutating_blocked())
            return ESP_ERR_INVALID_STATE;
        const char *confirm = NULL;
        if (!opt_str(p, "confirm", "", &confirm) || strcmp(confirm, "ROTATE"))
            return ESP_ERR_INVALID_ARG;
        extern esp_err_t rotate_key(void);
        CHECK_RPC(rotate_key());
        restart_at = NOW + 2500;
        return ESP_OK;
    }
    if (IS("bonds.clear") && usb) {
        if (ota_mutating_blocked())
            return ESP_ERR_INVALID_STATE;
        return clear_bonds();
    }
    if (IS("table"))
        return (!usb && effective && !effective->reporting.pull) ? ESP_ERR_NOT_SUPPORTED
                                                                 : table_read(p, o);
    if (IS("status"))
        return status(o);
    if (IS("channels")) {
        static const uint8_t wifi_chs[] = {
            1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 36, 40, 44, 48, 52, 56, 60,
            64, 100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144, 149, 153,
            157, 161, 165, 169, 173, 177,
        };
        monitor_channel_snapshot_t *snaps = EXT(64 * sizeof(*snaps));
        if (!snaps)
            return ESP_ERR_NO_MEM;
        uint64_t win = 0;
        int64_t ts = 0;
        size_t n = monitor_channel_snapshots(snaps, 64, &win, &ts);
        BIG(o, "window", win);
        BIG(o, "ts", ts);
        cJSON *arr = cJSON_AddArrayToObject(o, "events");
        for (size_t i = 0; arr && i < n; i++) {
            const monitor_channel_snapshot_t *s = &snaps[i];
            cJSON *r = cJSON_CreateObject();
            if (!r)
                break;
            NUM(r, "type", OBS_CHANNEL);
            NUM(r, "ch", s->channel);
            BIG(r, "ts", s->ts_us);
            NUM(r, "quality", s->state);
            NUM(r, "protocol", s->protocol);
            NUM(r, "frames", s->frames);
            BIG(r, "listen", s->listen_us);
            BIG(r, "wait", s->wait_us);
            NUM(r, "coverage", s->coverage);
            NUM(r, "estimateCoverage", s->estimate_coverage);
            NUM(r, "estimated", s->estimated);
            NUM(r, "uniqueBssid", s->unique_bssid);
            if (s->bss_load >= 0)
                NUM(r, "bssLoad", s->bss_load);
            if (s->listen_us && s->estimated)
                NUM(r, "airtime", s->airtime_fraction);
            if (s->ed_samples) {
                NUM(r, "dbm", s->dbm);
                NUM(r, "edSamples", s->ed_samples);
            }
            cJSON_AddItemToArray(arr, r);
        }
        free(snaps);
        cJSON *plan = cJSON_AddObjectToObject(o, "plan");
        monitor_status_t m = {0};
        monitor_status(&m);
        for (size_t i = 0; plan && i < sizeof(wifi_chs); i++) {
            unsigned ch = wifi_chs[i];
            monitor_plan_entry_t pe = {0};
            esp_err_t er = (m.mask & MON_WIFI)
                               ? monitor_channel(ch, &pe)
                               : (effective ? monitor_preview(effective, ch, &pe)
                                            : ESP_ERR_INVALID_STATE);
            if (er == ESP_OK) {
                char key[8];
                snprintf(key, sizeof(key), "%u", ch);
                NUM(plan, key, pe.state);
            }
        }
        return ESP_OK;
    }
    if (IS("task")) {
        uint32_t ticket = 0;
        if (ITEM(p, "ticket")) {
            if (!opt_u32(p, "ticket", 0, 1, UINT32_MAX, &ticket))
                return ESP_ERR_INVALID_ARG;
            monitor_command_t c;
            CHECK_RPC(monitor_command(ticket, &c));
            NUM(o, "ticket", c.id);
            NUM(o, "commandState", c.state);
            NUM(o, "result", c.result);
            BIG(o, "submitted", c.submitted_us);
            BIG(o, "finished", c.finished_us);
            return ESP_OK;
        }
        link_tasks_info(o);
        return ESP_OK;
    }
    if (IS("key") && usb) {
        if (!credential_ready)
            return ESP_ERR_INVALID_STATE;
        STR(o, "key", access_key);
        return ESP_OK;
    }
    if (IS("ap.bootstrap")) {
        uint32_t mode = 99;
        if (!opt_u32(p, "mode", 99, 0, 2, &mode) || mode > 2)
            return ESP_ERR_INVALID_ARG;
        CHECK_RPC(ap_bootstrap_set((uint8_t)mode));
        NUM(o, "apBootstrap", ap_bootstrap_mode());
        return ESP_OK;
    }
    if (IS("cap")) {
        STR(o, "commands",
            "status cap schema task config patch import validate validateImport reload "
            "defaults preset plan start pause resume stop cancel survey net.test table live channels "
            "history history.summary flush format ack protect unprotect preview clear time report "
            "targets.list targets.set targets.delete targets.migrate jobs.list jobs.set "
            "jobs.delete jobs.run jobs.cancel ota.begin ota.write ota.end ota.cancel ota.url "
            "reboot tls.install ap.bootstrap beacon.list beacon.replace beacon.preview beacon.confirm beacon.start beacon.stop beacon.status");
        NUM(o, "input", INPUT);
        NUM(o, "output", OUTPUT);
#ifdef CONFIG_ESP_HTTPS_SERVER_ENABLE
        NUM(o, "https", 1);
#else
        NUM(o, "https", 0);
#endif
        NUM(o, "mdns", 0);
        NUM(o, "beacon", 1);
        NUM(o, "maxProfiles", 32);
        NUM(o, "beaconMaxConcurrent", 1);
        NUM(o, "beaconMaxSameChannel", 32);
#ifdef SOC_WIFI_SUPPORT_5G
        NUM(o, "beaconTx5Candidate", SOC_WIFI_SUPPORT_5G ? 1 : 0);
#else
        NUM(o, "beaconTx5Candidate", 0);
#endif
        NUM(o, "beaconAirVerified", 0);
        NUM(o, "beacon24AirVerified", 0);
        NUM(o, "beacon5AirVerified", 0);
        NUM(o, "summaryGroups", 1024);
        NUM(o, "summaryJobs", 1);
        STR(o, "summaryDimensions", "all type protocol band channel device ssid spectrum");
        NUM(o, "summaryBucketMax", 2592000);
        NUM(o, "summaryPage", 6);
        NUM(o, "historyFormatMax", 4);
        NUM(o, "historyBlockMax", H_INPUT);
        NUM(o, "historyBlockRows", H_ROWS);
        NUM(o, "maxTargets", 4);
        NUM(o, "maxJobs", 8);
        probe_cap_t caps[FEATURE_RAW_FRAMES+1];
        probe_capabilities(caps,config_operational()?effective:NULL);
        for (int k = 0; k <= FEATURE_RAW_FRAMES; k++) {
            char name[12];
            snprintf(name, sizeof name, "cap%d", k);
            NUM(o, name, caps[k]);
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
        uint64_t t = 0;
        if (!ITEM(p, "utc") || !opt_u64(p, "utc", 0, &t) || t < 1704067200 || t > 4102444800ULL)
            return ESP_ERR_INVALID_ARG;
        if (settimeofday(&(struct timeval){.tv_sec = (time_t)t}, NULL))
            return ESP_FAIL;
        clock_mark(false);
        return ESP_OK;
    }
    if (IS("live"))
        return (!usb && effective && !effective->reporting.pull) ? ESP_ERR_NOT_SUPPORTED
                                                                 : live_read(p, o);
    if (IS("survey"))
        return survey_scan(p, o);
    if (IS("net.test"))
        return net_test(p, o);
    if (!strncmp(cmd, "ota.", 4))
        return ota_command(cmd, p, o);
    if (!strncmp(cmd, "targets.", 8))
        return report_command(cmd, p, o);
    if (!strncmp(cmd, "jobs.", 5))
        return jobs_command(cmd, p, o);
    if (IS("reboot")) {
        monitor_status_t m;
        monitor_status(&m);
        if (m.phase != MON_IDLE) {
            uint32_t ticket = 0;
            CHECK_RPC(finish_command(monitor_stop(), false, &ticket));
        }
        CHECK_RPC(history_flush());
        restart_at = NOW + 2500;
        return ESP_OK;
    }
    if (IS("stop") || IS("cancel"))
        return jobs_command(cmd, p, o);
    if (ota_mutating_blocked() && !IS("history") && !IS("preview") && !IS("flush"))
        return ESP_ERR_INVALID_STATE;
    if (IS("start") || IS("pause") || IS("resume") || IS("report")) {
        if (!config_operational())
            return ESP_ERR_INVALID_STATE;
        return IS("report") ? report_command(cmd, p, o) : jobs_command(cmd, p, o);
    }
    if ((IS("history") || IS("history.summary")) && !usb && effective && !effective->reporting.pull)
        return ESP_ERR_NOT_SUPPORTED;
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
    if (quoted || depth != 0)
        goto invalid;
    p = cJSON_ParseWithOpts(input, NULL, true);
    if (!cJSON_IsObject(p) || !o)
        goto invalid;
    cJSON *v;
    cJSON_ArrayForEach(v, p) {
        if (ITEM(p, v->string) != v)
            goto invalid;
    }
    const char *cmd = NULL;
    if (!opt_str(p, "cmd", "", &cmd) || !*cmd)
        goto invalid;
    esp_err_t e = restart_at ? ESP_ERR_INVALID_STATE : dispatch(cmd, p, o, usb);
    if (!NUM(o, "error", e) || !STR(o, "message", esp_err_to_name(e)) || !NUM(o, "rev", revision))
        goto oom;
    if (cJSON_PrintPreallocated(o, out, OUTPUT - 128, false))
        goto end;
oom:
    strcpy(out, "{\"error\":257,\"message\":\"ESP_ERR_NO_MEM\"}");
    goto end;
invalid:
    strcpy(out, "{\"error\":258,\"message\":\"invalid request or response capacity\"}");
end:
    cJSON_Delete(p);
    cJSON_Delete(o);
}
