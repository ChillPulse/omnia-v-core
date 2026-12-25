cmake_minimum_required(VERSION 3.16.0)

# Совместимость одновременно с VS Code PlatformIO и чистым ESP-IDF v5.x (idf.py build)
if(NOT "${CMAKE_CURRENT_SOURCE_DIR}/src" IN_LIST EXTRA_COMPONENT_DIRS AND NOT "src" IN_LIST EXTRA_COMPONENT_DIRS)
    list(APPEND EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/src")
endif()

# Синхронизация уже сгенерированного sdkconfig / sdkconfig.esp32s3_omnia с
# sdkconfig.defaults ДО project(): kconfgen в ESP-IDF отдаёт приоритет старому
# sdkconfig, из-за чего CONFIG_LWIP_TCP_WND_DEFAULT=32768 (закреплено) и LWIP_WND_SCALE выключен
# из sdkconfig.defaults могли молча игнорироваться (оставалось tcp rx win 32768).
# Сборка bootloader (-DBOOTLOADER_BUILD=1) сюда не заходит.
if(NOT BOOTLOADER_BUILD)
    set(_omnia_sdk_defaults "${CMAKE_CURRENT_SOURCE_DIR}/sdkconfig.defaults")
    set(_omnia_sdk_sync "${CMAKE_CURRENT_SOURCE_DIR}/scripts/sync_esp32_sdkconfig.py")
    if(EXISTS "${_omnia_sdk_defaults}" AND EXISTS "${_omnia_sdk_sync}")
        if(DEFINED PYTHON AND NOT "${PYTHON}" STREQUAL "" AND EXISTS "${PYTHON}")
            set(_omnia_python "${PYTHON}")
        elseif(DEFINED ENV{IDF_PYTHON_ENV_PATH} AND EXISTS "$ENV{IDF_PYTHON_ENV_PATH}/bin/python")
            set(_omnia_python "$ENV{IDF_PYTHON_ENV_PATH}/bin/python")
        else()
            find_program(_omnia_python NAMES python3 python)
        endif()
        if(_omnia_python)
            set(_omnia_sdk_targets)
            if(DEFINED SDKCONFIG AND NOT "${SDKCONFIG}" STREQUAL "")
                if(IS_ABSOLUTE "${SDKCONFIG}")
                    list(APPEND _omnia_sdk_targets "${SDKCONFIG}")
                else()
                    list(APPEND _omnia_sdk_targets "${CMAKE_CURRENT_SOURCE_DIR}/${SDKCONFIG}")
                endif()
            endif()
            list(APPEND _omnia_sdk_targets "${CMAKE_CURRENT_SOURCE_DIR}/sdkconfig")
            if(DEFINED ENV{PIOENV} AND NOT "$ENV{PIOENV}" STREQUAL "")
                list(APPEND _omnia_sdk_targets "${CMAKE_CURRENT_SOURCE_DIR}/sdkconfig.$ENV{PIOENV}")
            endif()
            list(APPEND _omnia_sdk_targets "${CMAKE_CURRENT_SOURCE_DIR}/sdkconfig.esp32s3_omnia")
            list(REMOVE_DUPLICATES _omnia_sdk_targets)
            execute_process(
                COMMAND "${_omnia_python}" "${_omnia_sdk_sync}"
                        --defaults "${_omnia_sdk_defaults}"
                        ${_omnia_sdk_targets}
                WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
                RESULT_VARIABLE _omnia_sync_rc
                OUTPUT_VARIABLE _omnia_sync_out
                ERROR_VARIABLE _omnia_sync_err
            )
            string(STRIP "${_omnia_sync_out}" _omnia_sync_out)
            if(_omnia_sync_out)
                message(STATUS "${_omnia_sync_out}")
            endif()
            if(_omnia_sync_rc EQUAL 0)
                string(STRIP "${_omnia_sync_err}" _omnia_sync_err)
                if(_omnia_sync_err)
                    message(STATUS "${_omnia_sync_err}")
                endif()
            else()
                message(WARNING "sync_esp32_sdkconfig.py failed (rc=${_omnia_sync_rc}): ${_omnia_sync_err}")
            endif()
        endif()
    endif()
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(omnia-v-core)
# LTO приложения; bootloader намеренно собирается со штатными флагами ESP-IDF.
target_link_options(${CMAKE_PROJECT_NAME}.elf PRIVATE -flto)
