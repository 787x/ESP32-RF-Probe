#include "probe_config.h"
#include <assert.h>
#include <string.h>
#include <stdio.h>
int main(void)
{
    size_t bound = 1;
    for (size_t i = 0; i < probe_schema_count(); i++) {
        probe_field_t f;
        assert(!probe_schema_field(i, &f));
        unsigned n = f.max;
        if (f.type != FIELD_STRING) {
            n = 1;
            while (f.max >= 10) {
                n++;
                f.max /= 10;
            }
        }
        bound += strlen(f.name) + n + 2;
    }
    printf("schema maximum %zu bytes cfg=%zu\n", bound, sizeof(probe_config_t));
    fflush(stdout);
    assert(bound <= PROBE_TEXT_MAX);
    probe_config_t c, d;
    char text[PROBE_TEXT_MAX];
    for (int v = 1; v <= 5; v++) {
        sprintf(text, "version=%d\nbeacon_test.rf_gate=0", v);
        assert(!probe_decode(text, &c) && !c.storage.enabled && !c.beacon_test.rf_gate &&
               c.version == 6);
    }
    for (int i = 0; i <= STORAGE_OFF; i++) {
        assert(!probe_preset(i, &c));
        assert(!probe_encode(&c, text, sizeof(text)));
        assert(!probe_decode(text, &d));
        assert(!memcmp(&c, &d, sizeof(c)));
    }
    assert(!probe_decode("version=5\nstorage.enabled=1", &c) && c.storage.enabled);
    c.storage.high = c.storage.low;
    assert(probe_validate(&c));
    c.storage.high = 90;
    strcpy(c.storage.rule[0], "9,0,0,0,0,0,0");
    assert(probe_validate(&c));
    assert(probe_decode("version=5\nstorage.cache_kib=64", &c) == ESP_ERR_INVALID_VERSION);
    assert(probe_decode("version=6\nstorage.order=44", &c) == ESP_ERR_INVALID_ARG);
    assert(probe_decode("version=6\nstorage.retention_days=0", &c) == ESP_OK);
    assert(probe_decode("version=6\nstorage.age_s=30", &c) == ESP_ERR_INVALID_ARG);
    assert(probe_decode("version=6\nstorage.query_budget=0", &c) == ESP_ERR_INVALID_ARG);
    assert(probe_decode("version=6\nstorage.free_kib=5\nstorage.quota_bytes=4096", &c) ==
           ESP_ERR_INVALID_ARG);
    assert(probe_decode("version=6\nstorage.soft_mask=1", &c) == ESP_ERR_INVALID_ARG);
    assert(probe_decode("version=6\nstorage.rule[3]=2,1,9,0,0,2,3", &c) == ESP_ERR_INVALID_ARG);
    assert(probe_decode("version=6\nstorage.ack_mask=0", &c) == ESP_ERR_INVALID_ARG);
    assert(!probe_preset(LONG_TERM, &c));
    c.reporting.period_s = 90;
    assert(!probe_encode(&c, text, sizeof(text)) && !probe_decode(text, &d) &&
           d.reporting.period_s == 90);
    c.reporting.push = 1;
    assert(probe_validate(&c) == ESP_ERR_NOT_SUPPORTED);
    c.reporting.push = 0;
    c.storage.quota_bytes = 4096;
    strcpy(c.storage.rule[0], "1,1,1,1,0,0,4");
    strcpy(c.storage.rule[1], "2,1,1,1,0,0,4");
    assert(!probe_validate(&c));
    c.storage.mode = 2;
    assert(probe_validate(&c) == ESP_ERR_INVALID_ARG);
    puts("configuration PASS");
}
