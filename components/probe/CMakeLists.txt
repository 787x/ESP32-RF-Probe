idf_component_register(
    SRCS "history.c" "history_summary.c" "summary_rpc.c" "history_cache.c" "history_policy.c" "history_store.c" "history_block.c"
         "history_codec.c" "history_compress.c" "history_merge.c" "history_export.c"
         "config.c" "posix_tz.c" "platform.c" "manager.c"
         "filters.c" "parse.c" "pipeline.c" "readers.c" "survey.c" "radio.c" "scheduler.c" "drivers.c" "ble.c"
         "identity.c" "report.c" "streams.c" "rpc.c" "beacon.c" "beacon_frame.c" "links.c" "network.c" "update.c" "gatt.c" "jobs.c"
    EMBED_TXTFILES "index.html"
    LDFRAGMENTS "release.lf"
    INCLUDE_DIRS "include"
    REQUIRES nvs_flash esp_psram spi_flash esp_timer esp_app_format esp_partition
    PRIV_REQUIRES efuse mbedtls esp_wifi esp_event esp_netif bt ieee802154 json esp_driver_usb_serial_jtag esp_http_server esp_https_server app_update esp_http_client mqtt esp_https_ota)
if(PROBE_FORCE_ROLLBACK AND PROBE_MANAGEMENT_TEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PROBE_FORCE_ROLLBACK)
endif()
if(PROBE_MANAGEMENT_TEST AND PROBE_LINK_TEST)
    target_sources(${COMPONENT_LIB} PRIVATE ../../tests/pr4_loopback.c)
    target_include_directories(${COMPONENT_LIB} PRIVATE .)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PROBE_LINK_TEST)
endif()
if(PROBE_MANAGEMENT_TEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PROBE_MANAGEMENT_TEST)
endif()
if(PROBE_TEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PROBE_TEST)
endif()

if(PROBE_HISTORY_TEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PROBE_HISTORY_TEST)
endif()

# Keep assertions and validation, optimize the hot codec and traversal loops even in -Og builds.
set_source_files_properties(history_codec.c history_store.c history_block.c history_summary.c
                            PROPERTIES COMPILE_OPTIONS "-O2")
