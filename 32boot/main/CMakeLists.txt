idf_component_register(
    SRCS "main.c" "boot32.c"
    INCLUDE_DIRS "."
    REQUIRES driver esp_lcd esp_timer esp_partition app_update nvs_flash fatfs sdmmc vfs
)
