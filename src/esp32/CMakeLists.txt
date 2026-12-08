# Компонент ESP32-S3 для OMNIA v-core
# Требует esp_lcd драйверы для работы с дисплеем ST7789 через 8080-шину.

idf_component_register(
    SRCS "main.c"
         "lcd_st7789.c"
         "bench_command.c"
         "bench_console.c"
         "ir_receiver.c"
         "ir_nec.c"
         "audio_i2s_slave.c"
         "at32_bridge.c"
         "rgb_lubdub.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_lcd esp_lcd_panel_io esp_lcd_st7789 driver
)
