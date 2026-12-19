#include "probe_config.h"
#include <assert.h>
#include <string.h>
#include <stdio.h>
int main(void)
{
    size_t bound = 1;
    unsigned policy_fields = 0;
    for (size_t i = 0; i < probe_schema_count(); i++) {
        probe_field_t f;
        assert(!probe_schema_field(i, &f));
        if (!strcmp(f.name, "storage.compensate") || !strcmp(f.name, "storage.retry_s") ||
            !strcmp(f.name, "storage.retry_ttl_s")) {
            assert(f.dependency && strstr(f.dependency, "changes") &&
                   !strcmp(f.apply, "storage-commit"));
            if (f.type == FIELD_BOOL)
                assert(f.initial.number == 1 && f.max == 1 && !f.min);
            else
                assert(!strcmp(f.unit, "s") && f.min == 1 &&
                       ((f.initial.number == 5 && f.max == 3600) ||
                        (f.initial.number == 60 && f.max == 86400)));
            policy_fields++;
        }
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
    assert(bound <= PROBE_TEXT_MAX && policy_fields == 3);
    probe_config_t c, d;
    char text[PROBE_TEXT_MAX];
    for (int v = 1; v <= PROBE_SCHEMA; v++) {
        sprintf(text, "version=%d\nbeacon_test.rf_gate=0", v);
        assert(!probe_decode(text, &c) && !c.storage.enabled && !c.beacon_test.rf_gate &&
               c.version == PROBE_SCHEMA && c.storage.compensate && c.storage.retry_s == 5 &&
               c.storage.retry_ttl_s == 60);
    }
    for (int v = 1; v <= PROBE_SCHEMA; v++) {
        sprintf(text, "version=%d\nbeacon_test.rf_gate=0\nbeacon_test.auto_start=1\n"
                      "beacon_test.count=2\nbeacon_test.profiles[0].ssid=one\n"
                      "beacon_test.profiles[0].country_ie=DEI\nbeacon_test.profiles[1].ssid=two\n"
                      "beacon_test.profiles[1].country_ie=US ",v);
        assert(!probe_decode(text,&c) && !c.beacon_test.enabled && !c.beacon_test.rf_gate &&
               c.beacon_test.auto_start && c.beacon_test.count==2 &&
               !strcmp(c.beacon_test.profiles[0].country_ie,"DEI") &&
               !strcmp(c.beacon_test.profiles[1].country_ie,"US "));
        assert(!probe_encode(&c,text,sizeof text) && !probe_decode(text,&d));
        assert(!memcmp(&c,&d,sizeof c));
    }
    for (int i = 0; i <= STATS_ONLY; i++) {
        assert(!probe_preset(i, &c));
        assert(!probe_encode(&c, text, sizeof(text)));
        assert(!probe_decode(text, &d));
        assert(!memcmp(&c, &d, sizeof(c)));
    }
    assert(!probe_decode("version=10\nstorage.compression=4", &c) &&
           c.version == PROBE_SCHEMA && c.storage.compression == 4 && !c.storage.block_bytes);
    assert(probe_decode("version=10\nstorage.block_bytes=4096", &c) == ESP_ERR_INVALID_VERSION);
    assert(probe_decode("version=11\nstorage.block_bytes=511", &c) == ESP_ERR_INVALID_ARG);
    assert(!probe_decode("version=11\nstorage.block_bytes=16384", &c));
    assert(!probe_decode("version=6\nstorage.enabled=1\nstorage.snapshot_s=73\nstorage.changes=0", &c));
    assert(c.version == PROBE_SCHEMA && c.storage.enabled && c.storage.snapshot_s == 73 &&
           !c.storage.changes && c.storage.compensate && c.storage.retry_s == 5);
    assert(!probe_decode("version=5\nstorage.enabled=1", &c) && c.storage.enabled);
    assert(probe_decode("version=6\nstorage.compensate=1", &c) == ESP_ERR_INVALID_VERSION);
    assert(probe_decode("version=7\nstorage.retry_s=0", &c) == ESP_ERR_INVALID_ARG);
    assert(probe_decode("version=7\nstorage.retry_s=10\nstorage.retry_ttl_s=9", &c) == ESP_ERR_INVALID_ARG);
    assert(probe_decode("version=7\nstorage.retry_ttl_s=86401", &c) == ESP_ERR_INVALID_ARG);
    assert(!probe_decode("version=7\nstorage.compensate=0\nstorage.retry_s=3600\nstorage.retry_ttl_s=86400", &c));
    assert(!probe_encode(&c, text, sizeof(text)) && !probe_decode(text, &d));
    assert(!memcmp(&c,&d,sizeof(c)));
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
    assert(probe_validate(&c) == ESP_ERR_INVALID_ARG);
    strcpy(c.target.url,"udp://127.0.0.1");
    assert(!probe_validate(&c));
    assert(!probe_patch("job.duration_s=90",&c) && c.job.duration_s==90 && c.reporting.push);
    assert(probe_patch("version=7",&c)==ESP_ERR_INVALID_ARG);
    c.reporting.push = 0;
    c.storage.quota_bytes = 4096;
    strcpy(c.storage.rule[0], "1,1,1,1,0,0,4");
    strcpy(c.storage.rule[1], "2,1,1,1,0,0,4");
    assert(!probe_validate(&c));
    c.storage.mode = 2;
    assert(probe_validate(&c) == ESP_ERR_INVALID_ARG);
    puts("configuration PASS");
}
