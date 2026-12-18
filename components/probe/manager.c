#include "history_internal.h"
#include "probe.h"
#include "esp_heap_caps.h"
#include "monitor_internal.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs_flash.h"
#include "esp_rom_crc.h"
#include <stdatomic.h>
#include <string.h>

#ifdef PROBE_MANAGEMENT_TEST
#define CONFIG_NS "pr4_test"
#elif defined(PROBE_HISTORY_TEST)
#define CONFIG_NS "pr3_test"
#elif defined(PROBE_TEST)
#define CONFIG_NS "probe_test"
#else
#define CONFIG_NS "probe"
#endif

static SemaphoreHandle_t lock;
static nvs_handle_t handle;
static probe_config_t *current;
static char *buffer;
static probe_config_t *scratch;
static bool slot_b, blob_selected;
static bool loaded;
// Only initialization runs before the mutex exists. All later updates hold it.
static probe_config_state_t status = CONFIG_UNINITIALIZED;
static esp_err_t load_error = ESP_ERR_INVALID_STATE;
static probe_persistence_t persistence;

probe_persistence_t probe_persistence_status(void)
{
    SemaphoreHandle_t mutex = lock;
    if (mutex) xSemaphoreTake(mutex,portMAX_DELAY);
    probe_persistence_t result = persistence;
    if (mutex) xSemaphoreGive(mutex);
    return result;
}

probe_config_state_t probe_config_status(esp_err_t *error)
{
    SemaphoreHandle_t mutex = lock;
    if (mutex) xSemaphoreTake(mutex,portMAX_DELAY);
    probe_config_state_t result = status;
    if (error) *error = load_error;
    if (mutex) xSemaphoreGive(mutex);
    return result;
}

probe_config_state_t probe_config_state(void)
{
    return probe_config_status(NULL);
}

static esp_err_t set_status(probe_config_state_t state, esp_err_t error)
{
    status = state;
    load_error = error;
    return error;
}

static atomic_bool confirmed;
static atomic_int progress;
static bool pending, pending_save;
static uint32_t ticket;

uint32_t probe_apply_ticket(void)
{
    if (!lock) return 0;
    xSemaphoreTake(lock,portMAX_DELAY);
    uint32_t id = ticket;
    xSemaphoreGive(lock);
    return id;
}
probe_save_phase_t probe_save_phase(void) { return atomic_load(&progress); }

static void adopt_locked(const probe_config_t *cfg)
{
    history_finish(cfg);
    *current = *cfg;
    loaded = true;
    set_status(CONFIG_READY,ESP_OK);
    persistence = (probe_persistence_t){.synchronized = true};
}

// The scheduler drops its view mutex before waiting for this lock. The
// caller holds lock through ticket publication, including the timeout race.
bool probe_finish_pending(uint32_t id, esp_err_t result)
{
    xSemaphoreTake(lock,portMAX_DELAY);
    if (!pending || !id || id != ticket) {
        xSemaphoreGive(lock);
        return false;
    }
    bool notify = pending_save && !result;
    if (!result) {
        adopt_locked(scratch);
        progress = SAVE_EFFECTIVE;
    } else {
        history_finish(NULL);
        persistence.synchronized = false;
        persistence.save_error = result;
        progress = SAVE_DIVERGED;
    }
    pending = false;
    xSemaphoreGive(lock);
    if (notify) probe_publish(CONFIG_SAVED);
    return true;
}

static esp_err_t apply_locked(const probe_config_t *cfg, bool save)
{
    progress = SAVE_APPLYING;
    esp_err_t err = save ? ESP_OK : history_stage(cfg);
    if (err) return err;
    if (loaded && !memcmp(&current->region,&cfg->region,
        offsetof(probe_config_t,reporting)-offsetof(probe_config_t,region))) return ESP_OK;
    err = monitor_apply_locked(cfg, &ticket);
    if (err && !ticket) history_finish(NULL);
    if (ticket) {
        if (cfg != scratch) *scratch = *cfg;
        pending_save = save;
        pending = true;
        persistence.synchronized = false;
        progress = SAVE_COMMITTED;
    }
    return err;
}

static esp_err_t store_encoded_locked(void)
{
    // The selector is the only publication point. NVS verifies blob chunk CRCs.
    const char *key = slot_b ? "cfgA1" : "cfgB1";
    size_t bytes = strlen(buffer)+1;
    uint32_t crc=esp_rom_crc32_le(0,(const uint8_t *)buffer,bytes);
    for(unsigned i=0;i<4;i++) buffer[bytes+i]=(char)(crc>>(8*i));
    esp_err_t err = nvs_set_blob(handle,key,buffer,bytes+4);
    if (err) return err;
    err = nvs_set_str(handle,"snapshot",key);
    if (!err) { slot_b = !slot_b; blob_selected=true; }
    return err == ESP_OK ? nvs_commit(handle) : err;
}

static esp_err_t write_locked(const probe_config_t *cfg)
{
    if (pending) return ESP_ERR_INVALID_STATE;
    esp_err_t err = probe_encode(cfg,buffer,PROBE_TEXT_MAX);
    if (err != ESP_OK) return err;
    ticket = 0;
    progress = SAVE_VALIDATED;
    bool old_slot = slot_b, had_blob=blob_selected;
    // Reserve subscribers and PSRAM before publishing a candidate selector.
    err = history_stage(cfg);
    if (err) {
        persistence.save_error=err;
        progress=SAVE_FAILED;
        return err;
    }
    progress = SAVE_WRITING;
    err = store_encoded_locked();
    if (err) history_finish(NULL);
    // Keep clients on the previous snapshot until both the SDK and NVS agree.
    // A detached worker completes adoption only after the caller releases lock.
    if (!err) {
        err = apply_locked(cfg, true);
        if (pending) return err;
    }
    if (err == ESP_OK) {
        adopt_locked(cfg);
        progress = SAVE_EFFECTIVE;
        return ESP_OK;
    }

    // IDF writes in set_str. Only roll back a known prior snapshot. Preserve
    // the original fault pair across failed attempts to recover unknown data.
    if (loaded && persistence.synchronized) {
        progress = SAVE_ROLLBACK;
        // Roll back the selector, never rewrite the selected candidate in place.
        esp_err_t rollback = had_blob ? ESP_OK : probe_encode(current,buffer,PROBE_TEXT_MAX);
        if (!rollback) rollback=nvs_set_str(handle,"snapshot",
            had_blob ? (old_slot?"cfgB1":"cfgA1") : buffer);
        if (!rollback) {
            slot_b=old_slot;
            blob_selected=had_blob;
            rollback=nvs_commit(handle);
        }
        persistence = (probe_persistence_t){
            .synchronized = rollback == ESP_OK, .save_error = err, .rollback_error = rollback
        };
        if (rollback != ESP_OK)
            ESP_LOGE(PROBE_TAG,"snapshot rollback failed: %s",esp_err_to_name(rollback));
    } else if (persistence.save_error == ESP_OK) {
        persistence.save_error = err;
    }
    progress = persistence.rollback_error ? SAVE_DIVERGED : SAVE_FAILED;
    return err;
}

static esp_err_t load_snapshot(bool initialize)
{
    if (!lock || !handle) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(lock,portMAX_DELAY);
    if (pending) { xSemaphoreGive(lock); return ESP_ERR_INVALID_STATE; }
    ticket = 0;
    blob_selected=false;
    size_t len = 3950;
    esp_err_t err = nvs_get_str(handle,"snapshot",buffer,&len);
    if (!err && len==6 && (!strcmp(buffer,"cfgA1") || !strcmp(buffer,"cfgB1"))) {
        blob_selected=true;
        slot_b = buffer[3]=='B';
        len = PROBE_TEXT_MAX+4;
        err = nvs_get_blob(handle,slot_b?"cfgB1":"cfgA1",buffer,&len);
        if (err==ESP_ERR_NVS_NOT_FOUND || (!err && len<6)) err=ESP_ERR_NVS_INVALID_LENGTH;
        if (!err) {
            len-=4;
            uint32_t crc=esp_rom_crc32_le(0,(const uint8_t *)buffer,len);
            for(unsigned i=0;i<4;i++)
                if((uint8_t)buffer[len+i]!=(uint8_t)(crc>>(8*i))) err=ESP_ERR_INVALID_CRC;
        }
    }
    // IDF 5.5 Storage::findItem can hide a page-level type mismatch.
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        nvs_type_t type;
        esp_err_t lookup = nvs_find_key(handle,"snapshot",&type);
        if (lookup == ESP_OK && type != NVS_TYPE_STR) err = ESP_ERR_NVS_TYPE_MISMATCH;
        else if (lookup != ESP_OK) err = lookup;
    }
    if (initialize && err == ESP_ERR_NVS_NOT_FOUND) {
        probe_defaults_into(scratch);
        err = write_locked(scratch);
        if (err != ESP_OK) set_status(CONFIG_IO_FAILED,err);
    } else if (err == ESP_ERR_NVS_NOT_FOUND) {
        set_status(CONFIG_MISSING,err);
    } else if (err == ESP_OK) {
        err = !len || strnlen(buffer,len) != len-1 ? ESP_ERR_INVALID_SIZE :
              probe_decode(buffer,scratch);
        if (!err) {
            err = apply_locked(scratch, false);
            if (!err) {
                adopt_locked(scratch);
                progress = SAVE_EFFECTIVE;
            } else if (!pending) {
                persistence.synchronized = false;
                persistence.save_error = err;
                progress = SAVE_DIVERGED;
                if (!loaded) set_status(CONFIG_IO_FAILED,err);
            }
            xSemaphoreGive(lock);
            return err;
        }
        if (err == ESP_ERR_INVALID_VERSION) {
            set_status(CONFIG_SCHEMA_MISMATCH,err);
        } else if (err == ESP_ERR_NOT_SUPPORTED) {
            set_status(CONFIG_UNSUPPORTED,err);
        } else {
            set_status(CONFIG_INVALID,err);
        }
    } else {
        bool malformed = err==ESP_ERR_INVALID_CRC || err == ESP_ERR_NVS_TYPE_MISMATCH || err == ESP_ERR_NVS_INVALID_LENGTH;
        set_status(malformed ? CONFIG_INVALID : CONFIG_IO_FAILED,err);
    }
    if (err && !pending) {
        loaded = false;
        persistence.synchronized = false;
        progress = SAVE_FAILED;
    }
    if (err && !initialize) {
        history_suspend();
        esp_err_t stop = monitor_shutdown_locked();
        if (stop) ESP_LOGE(PROBE_TAG,"monitor shutdown failed: %s",esp_err_to_name(stop));
    }
    xSemaphoreGive(lock);
    return err;
}

esp_err_t monitor_start(unsigned mask)
{
    if (!mask || (mask & ~MON_ALL)) return ESP_ERR_INVALID_ARG;
    if (!lock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(lock,portMAX_DELAY);
    esp_err_t err = loaded && !pending ? monitor_start_locked(current,mask) : ESP_ERR_INVALID_STATE;
    xSemaphoreGive(lock);
    return err;
}

esp_err_t probe_config_init(void)
{
    if (lock) return ESP_ERR_INVALID_STATE;
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) {
        return set_status(err == ESP_ERR_NVS_NEW_VERSION_FOUND ?
                          CONFIG_NVS_INCOMPATIBLE : CONFIG_NVS_INIT_FAILED,err);
    }
    err = nvs_open(CONFIG_NS,NVS_READWRITE,&handle);
    if (err != ESP_OK) return set_status(CONFIG_IO_FAILED,err);
    buffer = heap_caps_malloc(PROBE_TEXT_MAX+4,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    scratch=heap_caps_malloc(2*sizeof(*scratch),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if (!buffer || !scratch) { free(buffer); free(scratch); nvs_close(handle); handle=0; return ESP_ERR_NO_MEM; }
    // The immutable active copy and staging copy are protected by lock, never used by ISRs.
    current = scratch + 1;
    lock = xSemaphoreCreateMutex();
    if (!lock) {
        free(buffer);
        free(scratch);
        current = scratch = NULL;
        buffer = NULL;
        nvs_close(handle);
        handle = 0;
        return set_status(CONFIG_IO_FAILED,ESP_ERR_NO_MEM);
    }
    return load_snapshot(true);
}

esp_err_t probe_load(void)
{
    return load_snapshot(false);
}

esp_err_t probe_get(probe_config_t *out)
{
    if (!out) return ESP_ERR_INVALID_ARG;
    if (!lock || !handle) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(lock,portMAX_DELAY);
    esp_err_t err = loaded && status == CONFIG_READY ? ESP_OK : ESP_ERR_INVALID_STATE;
    if (err == ESP_OK) *out = *current;
    xSemaphoreGive(lock);
    return err;
}

esp_err_t probe_save(const probe_config_t *cfg)
{
    if (!lock || !handle) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(lock,portMAX_DELAY);
    esp_err_t err = write_locked(cfg);
    xSemaphoreGive(lock);
    if (err == ESP_OK) {
        esp_err_t notify = probe_publish(CONFIG_SAVED);
        if (notify != ESP_OK) ESP_LOGW(PROBE_TAG,"save event: %s",esp_err_to_name(notify));
    }
    return err;
}

esp_err_t probe_restore(void)
{
    probe_config_t *cfg = heap_caps_malloc(sizeof(*cfg), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!cfg) return ESP_ERR_NO_MEM;
    probe_defaults_into(cfg);
    esp_err_t err = probe_save(cfg);
    free(cfg);
    return err;
}

esp_err_t probe_import(const char *text)
{
    probe_config_t *cfg=heap_caps_malloc(sizeof(*cfg),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if(!cfg) return ESP_ERR_NO_MEM;
    esp_err_t err = probe_decode(text,cfg);
    if(!err) err=probe_save(cfg);
    free(cfg);
    return err;
}

esp_err_t probe_export(char *out, size_t size)
{
    if(!lock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(lock,portMAX_DELAY);
    esp_err_t err=ESP_ERR_INVALID_STATE;
    if(loaded && status==CONFIG_READY && !pending){
        *scratch=*current;
        scratch->net.key[0]=scratch->net.key2[0]=scratch->net.apkey[0]=0;
        err=probe_encode(scratch,out,size);
    }
    xSemaphoreGive(lock);
    return err;
}

void probe_gate_confirm(void)
{
    atomic_store(&confirmed,true);
}

bool probe_gate_required(void)
{
    if(!lock) return true;
    xSemaphoreTake(lock,portMAX_DELAY);
    bool gate=!loaded || status!=CONFIG_READY || (current->beacon_test.rf_gate && !atomic_load(&confirmed));
    xSemaphoreGive(lock);
    return gate;
}
