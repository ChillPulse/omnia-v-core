# ============================================================================
#  esp_driver_tsens — встроенный датчик температуры для Live OSD-монитора.
#
#  В ESP-IDF v5.3+ это самостоятельный компонент; в более старой ветке
#  (её приносит PlatformIO espressif32 6.10) он входит в driver. Поэтому
#  подключаем его только если он действительно есть — при наличии файла
#  include/driver/temperature_sensor.h в дереве IDF.
#
#  Результат: в списке REQUIRES компонента src появляется esp_driver_tsens
#  ровно тогда, когда он существует. Код OSD-метрик не зависит от этого:
#  driver/temperature_sensor.h даёт одинаковый API в обеих ветках.
# ============================================================================
if(NOT DEFINED OMNIA_ESP32_REQUIRES)
    return()
endif()

set(_omnia_tsens_header "$ENV{IDF_PATH}/components/esp_driver_tsens/include/driver/temperature_sensor.h")
if(NOT EXISTS "${_omnia_tsens_header}")
    set(_omnia_tsens_header "$ENV{IDF_PATH}/components/driver/include/driver/temperature_sensor.h")
endif()

if(EXISTS "${_omnia_tsens_header}")
    list(APPEND OMNIA_ESP32_REQUIRES esp_driver_tsens)
    list(REMOVE_DUPLICATES OMNIA_ESP32_REQUIRES)
endif()

set(OMNIA_ESP32_REQUIRES ${OMNIA_ESP32_REQUIRES} CACHE INTERNAL "OMNIA ESP32 component deps" FORCE)
