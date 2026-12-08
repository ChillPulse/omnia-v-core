# ============================================================================
#  Компонент верхнего уровня "src" для ESP-IDF (и для PlatformIO ESP-IDF).
#
#  Структура (общая для двух МК, но каждый компонент собирает только свой МК):
#    src/esp32/*.c  — прошивка ESP32-S3 (этот компонент);
#    src/at32/*.c   — прошивка AT32F403 (собирается PlatformIO-окружением
#                     at32f403_dsp через build_src_filter, здесь не участвует).
#
#  src/esp32/CMakeLists.txt намеренно НЕ содержит idf_component_register():
#  это не отдельный компонент, а include-файл со списком исходников/зависимостей
#  ESP32-части. Так в сборке ровно один компонент OMNIA для ESP32 (имя "src"),
#  а не два конкурирующих компонента с app_main() и общими объектными файлами.
# ============================================================================

include(${CMAKE_CURRENT_LIST_DIR}/esp32/CMakeLists.txt)

idf_component_register(
    SRCS ${OMNIA_ESP32_SOURCES}
    INCLUDE_DIRS ${OMNIA_ESP32_INCLUDE_DIRS}
    REQUIRES ${OMNIA_ESP32_REQUIRES}
    # Web-UI: HTML встраивается в прошивку на этапе сборки (IDF сам генерирует
    # .S-файл и символы _binary_omnia_ui_html_start/_end, см. omnia_web.c).
    EMBED_FILES "esp32/web/omnia_ui.html"
)

# Оптимизация приложения; LTO задаётся в корневом CMakeLists.txt для всего образа.
target_compile_options(${COMPONENT_LIB} PRIVATE -O3)
