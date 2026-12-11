#!/usr/bin/env bash
# Сборка ESP32-прошивки в CI с переносом ошибок в аннотации GitHub.
#
# Зачем: полный лог job'а GitHub отдаёт через отдельное файловое хранилище,
# которое не всегда доступно (и не читается из песочниц/агентов). Аннотации же
# приходят обычным API, поэтому текст первой ошибки компиляции виден сразу.
#
# Использование:
#   bash scripts/ci_build_esp32.sh pio      # PlatformIO
#   bash scripts/ci_build_esp32.sh idf      # чистый ESP-IDF (idf.py)
set -o pipefail

mode="${1:-idf}"
log="/tmp/omnia_esp32_build.log"

case "$mode" in
    pio) cmd=(pio run -e esp32s3_omnia) ;;
    idf) cmd=(idf.py build) ;;
    *)
        echo "::error title=esp32-build::неизвестный режим сборки '$mode' (ожидается pio или idf)"
        exit 2
        ;;
esac

"${cmd[@]}" 2>&1 | tee "$log"
code=$?

if [ "$code" -ne 0 ]; then
    # Отбираем именно диагностику: строки компилятора и линкера.
    grep -aE "error:|fatal error|undefined reference|overflowed|FAILED:|CMake Error" "$log" \
        | tail -n 30 \
        | while IFS= read -r line; do
            echo "::error title=esp32-build::$line"
        done
    # Хвост лога — в сводку job'а, чтобы не открывать архив.
    {
        echo "### Сборка ESP32 упала ($mode)"
        echo '```'
        tail -n 60 "$log"
        echo '```'
    } >> "${GITHUB_STEP_SUMMARY:-/dev/null}"
fi

exit "$code"
