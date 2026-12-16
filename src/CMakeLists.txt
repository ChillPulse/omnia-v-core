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
)

# Оптимизация приложения; LTO задаётся в корневом CMakeLists.txt для всего образа.
target_compile_options(${COMPONENT_LIB} PRIVATE -O3)

# Вендорные декодеры FLAC/Opus/Vorbis (schreibfaul1/Xiph.Org): глушим только
# безобидные предупреждения стороннего кода, сохраняя строгие флаги для OMNIA.
set_source_files_properties(
    esp32/third_party/flac_decoder/flac_decoder.cpp
    esp32/third_party/opus_decoder/opus_decoder.cpp
    esp32/third_party/opus_decoder/celt.cpp
    esp32/third_party/opus_decoder/silk.cpp
    esp32/third_party/vorbis_decoder/vorbis_decoder.cpp
    PROPERTIES COMPILE_OPTIONS
    "-Wno-unused-parameter;-Wno-sign-compare;-Wno-unused-variable;-Wno-unused-function;-Wno-unused-but-set-variable;-Wno-maybe-uninitialized;-Wno-narrowing;-Wno-implicit-fallthrough;-Wno-switch;-Wno-class-memaccess;-Wno-format;-Wno-shift-negative-value;-Wno-parentheses;-Wno-type-limits;-Wno-array-bounds;-Wno-missing-field-initializers"
)
