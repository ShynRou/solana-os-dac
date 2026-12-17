idf_component_register(
    SRCS "bsp_sd.c" "bsp_display.c" "bsp_buttons.c" "bsp_rgb.c" "bsp_battery.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_driver_spi esp_driver_i2c esp_lcd lvgl__lvgl
    PRIV_REQUIRES esp_driver_gpio esp_driver_ledc esp_driver_sdspi esp_adc esp_mm esp_timer fatfs sdmmc vfs)
