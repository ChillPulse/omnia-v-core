# ============================================================================
#  OMNIA v-core — компонент ESP32-S3 (ESP-IDF v5.3 / v5.4)
#
#  ВАЖНО: этот файл лежит внутри src/esp32/, но это НЕ отдельный IDF-компонент.
#  Компонент — каталог src/ (см. src/CMakeLists.txt), он собирает все *.c из
#  src/esp32/. Если объявить здесь idf_component_register(), IDF получит два
#  компонента с одинаковым именем "esp32" и их цели/файлы будут конфликтовать.
#  Поэтому регистрация компонента выполняется только в src/CMakeLists.txt,
#  а этот файл подключается оттуда через include() и держит список виджетов
#  и зависимостей в одном месте.
#
#  Отдельная папка main/ не создаётся намеренно: PlatformIO ESP-IDF-скрипт
#  сам генерирует проектный main-компонент, и второй app_main() не нужен.
# ============================================================================

# Исходники компонента относительно src/
set(OMNIA_ESP32_SOURCES
    esp32/main.c
    esp32/audio_i2s_slave.c
    esp32/omnia_pcm_prebuffer.c
    esp32/at32_bridge.c
    esp32/bench_command.c
    esp32/bench_console.c
    esp32/ir_nec.c
    esp32/ir_receiver.c
    esp32/lcd_st7789.c
    esp32/omnia_mdns.c
    esp32/omnia_mdns_parse.c
    esp32/omnia_wifi_merge.c
    esp32/omnia_tone.c
    esp32/rgb_lubdub.c
    esp32/web/omnia_ui_html.c      # АВТОГЕНЕРАЦИЯ: scripts/gen_web_assets.py
    esp32/web/omnia_web.c
    esp32/web/omnia_web_api.c
    esp32/web/omnia_radio_parser.c
    esp32/web/omnia_radio_favorites.c
    esp32/web/omnia_radio_favorites_store.c
    esp32/web/omnia_byte_ring.c
    esp32/web/omnia_ws.c
    esp32/web/omnia_wifi.c
    esp32/web/omnia_radio.c
    # Stage-2 (§5.1a): push-ABI плагины FLAC/AAC/Opus/Vorbis + их вендоры.
    esp32/web/omnia_flac_decoder.cpp
    esp32/web/omnia_aac_decoder.cpp
    esp32/web/omnia_opus_decoder.cpp
    esp32/web/omnia_vorbis_decoder.cpp
    esp32/third_party/faad2/neaacdec.cpp
    esp32/third_party/opus_decoder/opus_decoder.cpp
    esp32/third_party/opus_decoder/celt.cpp
    esp32/third_party/opus_decoder/silk.cpp
    esp32/third_party/vorbis_decoder/vorbis_decoder.cpp
    esp32/third_party/micro_flac/flac_decoder.cpp
    esp32/third_party/micro_flac/frame_header.cpp
    esp32/third_party/micro_flac/decorrelation.cpp
    esp32/third_party/micro_flac/lpc.cpp
    esp32/third_party/micro_flac/pcm_packing.cpp
    esp32/third_party/micro_flac/crc.cpp
    esp32/third_party/micro_flac/micro_ogg/ogg_demuxer.cpp
    esp32/third_party/micro_flac/xtensa/lpc_32_xtensa.S
    esp32/third_party/micro_flac/xtensa/lpc_64_xtensa.S
)

# Публичные заголовки компонента
# Все заголовки ESP32-части лежат в esp32/include/ — этот каталог гарантированно
# виден из любого файла, включая web/ (иначе PlatformIO теряет lcd_st7789.h).
set(OMNIA_ESP32_INCLUDE_DIRS
    esp32/include
    esp32/web
    ../shared
)

# Зависимости: esp_lcd уже содержит драйвер ST7789 (esp_lcd_panel_vendor.h),
# отдельный компонент esp_lcd_st7789 не существует. LEDC/GPIO/I2C приходят
# транзитивно через esp_lcd и driver.
# esp_driver_tsens — встроенный датчик температуры для OSD-монитора. В ESP-IDF
# v5.3 он самостоятельный; в более старой ветке (её использует PlatformIO
# espressif32 6.10) встроен в driver, поэтому подключаем его только когда он есть.
set(OMNIA_ESP32_REQUIRES
    driver
    esp_timer
    nvs_flash
    esp_lcd
    esp_wifi
    esp_netif
    esp_http_server
    esp_http_client
    spiffs
    spi_flash
    mbedtls
)
include(${CMAKE_CURRENT_LIST_DIR}/../../cmake/omnia_optional_tsens.cmake OPTIONAL)
