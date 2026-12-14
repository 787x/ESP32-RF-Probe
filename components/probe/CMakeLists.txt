idf_component_register(SRCS "config.c" "posix_tz.c" "platform.c" "manager.c"
    INCLUDE_DIRS "include" REQUIRES nvs_flash esp_psram spi_flash esp_timer esp_app_format esp_partition PRIV_REQUIRES efuse)
if(PROBE_TEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PROBE_TEST)
endif()
