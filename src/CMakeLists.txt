idf_component_register(
    SRCS "main.c" "ble_hid.c" "esp_hid_gap.c" "diag.c"
    INCLUDE_DIRS "."
    REQUIRES esp_driver_gpio nvs_flash bt esp_hid esp_timer
)
