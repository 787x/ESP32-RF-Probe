idf_component_register(
    SRCS "history.c" "history_cache.c" "history_policy.c" "history_store.c"
         "history_codec.c" "history_merge.c" "history_export.c"
         "config.c" "posix_tz.c" "platform.c" "manager.c"
         "filters.c" "parse.c" "pipeline.c" "readers.c" "survey.c" "radio.c" "scheduler.c" "drivers.c" "ble.c"
    LDFRAGMENTS "release.lf"
    INCLUDE_DIRS "include"
    REQUIRES nvs_flash esp_psram spi_flash esp_timer esp_app_format esp_partition
    PRIV_REQUIRES efuse mbedtls esp_wifi esp_event esp_netif bt ieee802154)
if(PROBE_TEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PROBE_TEST)
endif()

if(PROBE_HISTORY_TEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PROBE_HISTORY_TEST)
endif()
