#!/usr/bin/env bash
# Комплексный прогон хост-тестов OMNIA (Linux/macOS, gcc).
# Используется локально и в CI: один вход, одинаковый набор для всех.
set -euo pipefail
cd "$(dirname "$0")/.."

echo "== Host: DSP + ASRC + protocol suite (-O2) =="
gcc -O2 -Wall -Wextra -Werror -Ishared -Isrc/at32/include \
  tests/test_dsp_and_proto.c src/at32/dsp_engine.c src/at32/asrc_farrow.c -lm -o /tmp/omnia-test-dsp
/tmp/omnia-test-dsp

echo "== Host: DSP suite (-O3 -ffast-math, как в AT32) =="
gcc -O3 -ffast-math -Wall -Wextra -Werror -Ishared -Isrc/at32/include \
  tests/test_dsp_and_proto.c src/at32/dsp_engine.c src/at32/asrc_farrow.c -lm -o /tmp/omnia-test-dsp-fast
/tmp/omnia-test-dsp-fast

echo "== Host: protocol stream stress =="
gcc -O2 -Wall -Wextra -Werror -Ishared tests/test_protocol_stream.c -o /tmp/omnia-test-stream
/tmp/omnia-test-stream

echo "== Host: protocol stream (ASan/UBSan) =="
gcc -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -Ishared \
  tests/test_protocol_stream.c -o /tmp/omnia-test-stream-san
/tmp/omnia-test-stream-san

echo "== Host: DSP quality suite (VBB/AETHER/limiter/bit-perfect) =="
gcc -O2 -Wall -Wextra -Werror -Ishared -Isrc/at32/include \
  tests/test_dsp_quality.c src/at32/dsp_engine.c src/at32/dsp_validation.c -lm -o /tmp/omnia-test-quality
/tmp/omnia-test-quality

echo "== Host: DSP quality suite (-O3 -ffast-math) =="
gcc -O3 -ffast-math -Wall -Wextra -Werror -Ishared -Isrc/at32/include \
  tests/test_dsp_quality.c src/at32/dsp_engine.c src/at32/dsp_validation.c -lm -o /tmp/omnia-test-quality-fast
/tmp/omnia-test-quality-fast

echo "== Host: encoder anti-skip =="
gcc -O2 -Wall -Wextra -Werror -Ishared tests/test_encoder.c -o /tmp/omnia-test-encoder
/tmp/omnia-test-encoder

echo "== Host: control policy =="
gcc -O3 -ffast-math -Wall -Wextra -Werror -Ishared -Isrc/at32/include \
  tests/test_control_policy.c -o /tmp/omnia-test-policy
/tmp/omnia-test-policy

echo "== Host: DSP validation =="
gcc -O3 -ffast-math -Wall -Wextra -Werror -Ishared -Isrc/at32/include \
  tests/test_dsp_validation.c src/at32/dsp_validation.c -o /tmp/omnia-test-validation
/tmp/omnia-test-validation
gcc -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -Ishared -Isrc/at32/include \
  tests/test_dsp_validation.c src/at32/dsp_validation.c -o /tmp/omnia-test-validation-san
/tmp/omnia-test-validation-san

echo "== Host: bridge protocol =="
gcc -O2 -Wall -Wextra -Werror -Ishared -Isrc/esp32/include \
  tests/test_bridge_protocol.c -o /tmp/omnia-test-bridge
/tmp/omnia-test-bridge
gcc -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -Ishared -Isrc/esp32/include \
  tests/test_bridge_protocol.c -o /tmp/omnia-test-bridge-san
/tmp/omnia-test-bridge-san

echo "== Host: bench command =="
gcc -O2 -Wall -Wextra -Werror -Isrc/esp32/include \
  tests/test_bench_command.c src/esp32/bench_command.c -o /tmp/omnia-test-bench-cmd
/tmp/omnia-test-bench-cmd

echo "== Host: IR NEC =="
gcc -O2 -Wall -Wextra -Werror -Isrc/esp32/include \
  tests/test_ir_nec.c src/esp32/ir_nec.c -o /tmp/omnia-test-ir
/tmp/omnia-test-ir

echo "== Host: Web-UI ассеты (C-массив = HTML байт в байт) =="
python3 scripts/gen_web_assets.py --check
gcc -O2 -Wall -Wextra -Werror -Isrc/esp32/web \
  tests/test_web_assets.c src/esp32/web/omnia_ui_html.c -o /tmp/omnia-test-web-assets
/tmp/omnia-test-web-assets

echo "== Host: Wi-Fi скан — слияние повторителей =="
gcc -O2 -Wall -Wextra -Werror -std=gnu17 -Isrc/esp32/include \
  tests/test_wifi_merge.c src/esp32/omnia_wifi_merge.c -o /tmp/omnia-test-wifi-merge
/tmp/omnia-test-wifi-merge

echo "== Host: mDNS (вопрос/ответ, реальные байты пакета) =="
gcc -O2 -Wall -Wextra -Werror -std=gnu17 -Isrc/esp32/include \
  tests/test_mdns.c src/esp32/omnia_mdns_parse.c -o /tmp/omnia-test-mdns
/tmp/omnia-test-mdns

echo "== Host: Web Wi-Fi — синтаксис с IDF-заглушками =="
# Ловит опечатки в полях событий ESP-IDF (например, ssid_len/rssi в
# wifi_event_sta_disconnected_t) без сборки под xtensa. Заглушки в .arena/.
if [ -d .arena/idfstub ]; then
  # -O2 обязателен: -Wformat-truncation включается только с оптимизацией,
  # а IDF собирает именно так и с -Werror=all. Без -O2 усечение snprintf
  # (например "OMNIA %s" в буфер под короткое имя) проходит незамеченным.
  gcc -fsyntax-only -O2 -Wall -Wextra -Werror -Wformat=2 -Wformat-truncation=2 \
    -Wstringop-truncation -Wmaybe-uninitialized -std=gnu17 \
    -I.arena/idfstub -Ishared -Isrc/esp32/include -Isrc/esp32/web \
    -DCONFIG_HTTPD_WS_SUPPORT=1 \
    src/esp32/web/omnia_wifi.c src/esp32/web/omnia_web.c src/esp32/web/omnia_ws.c \
    src/esp32/omnia_mdns.c src/esp32/omnia_wifi_merge.c src/esp32/at32_bridge.c
  echo "[OK] omnia_wifi.c / omnia_web.c / omnia_ws.c / omnia_mdns.c компилируются"
else
  echo "[SKIP] .arena/idfstub отсутствует (локальные заглушки, не в git)"
fi

echo "== Host: Web-API (JSON/валидация/коды ошибок) =="
gcc -O2 -Wall -Wextra -Werror -std=c11 -Isrc/esp32/web -Ishared \
  tests/test_web_api.c src/esp32/web/omnia_web_api.c -lm -o /tmp/omnia-test-web-api
/tmp/omnia-test-web-api
gcc -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -std=c11 \
  -Isrc/esp32/web -Ishared tests/test_web_api.c src/esp32/web/omnia_web_api.c -lm \
  -o /tmp/omnia-test-web-api-san
/tmp/omnia-test-web-api-san

echo "== Host: Internet radio parser (HTTP/ICY/M3U/PLS) =="
gcc -O2 -Wall -Wextra -Werror -std=c11 -Isrc/esp32/web \
  tests/test_radio_parser.c src/esp32/web/omnia_radio_parser.c -o /tmp/omnia-test-radio-parser
/tmp/omnia-test-radio-parser
gcc -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -std=c11 \
  -Isrc/esp32/web tests/test_radio_parser.c src/esp32/web/omnia_radio_parser.c \
  -o /tmp/omnia-test-radio-parser-san
/tmp/omnia-test-radio-parser-san

echo "== Host: persistent radio favorites model and JSON import =="
gcc -O2 -Wall -Wextra -Werror -std=c11 -Isrc/esp32/web \
  tests/test_radio_favorites.c src/esp32/web/omnia_radio_favorites.c \
  src/esp32/web/omnia_radio_parser.c -o /tmp/omnia-test-radio-favorites
/tmp/omnia-test-radio-favorites
gcc -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -std=c11 \
  -Isrc/esp32/web tests/test_radio_favorites.c src/esp32/web/omnia_radio_favorites.c \
  src/esp32/web/omnia_radio_parser.c -o /tmp/omnia-test-radio-favorites-san
/tmp/omnia-test-radio-favorites-san

echo "== Host: favorites binary storage migration and integrity =="
gcc -O2 -Wall -Wextra -Werror -std=c11 -Itests/stubs/radio_store -Isrc/esp32/web \
  tests/test_radio_favorites_store.c src/esp32/web/omnia_radio_favorites.c \
  src/esp32/web/omnia_radio_parser.c -o /tmp/omnia-test-radio-store
/tmp/omnia-test-radio-store
gcc -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -std=c11 \
  -Itests/stubs/radio_store -Isrc/esp32/web \
  tests/test_radio_favorites_store.c src/esp32/web/omnia_radio_favorites.c \
  src/esp32/web/omnia_radio_parser.c -o /tmp/omnia-test-radio-store-san
/tmp/omnia-test-radio-store-san

echo "== Host: LUFS auto-level meter, median trim and ReplayGain =="
gcc -O2 -Wall -Wextra -Werror -std=c11 -Isrc/esp32/web -Ishared \
  tests/test_lufs_trim.c src/esp32/web/omnia_web_api.c -o /tmp/omnia-test-lufs-trim -lm
/tmp/omnia-test-lufs-trim
gcc -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -std=c11 \
  -Isrc/esp32/web -Ishared tests/test_lufs_trim.c src/esp32/web/omnia_web_api.c -o /tmp/omnia-test-lufs-trim-san -lm
/tmp/omnia-test-lufs-trim-san

echo "== Host: compressed audio byte ring =="
gcc -O2 -Wall -Wextra -Werror -std=c11 -Isrc/esp32/web \
  tests/test_byte_ring.c src/esp32/web/omnia_byte_ring.c -o /tmp/omnia-test-byte-ring
/tmp/omnia-test-byte-ring
gcc -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -std=c11 \
  -Isrc/esp32/web tests/test_byte_ring.c src/esp32/web/omnia_byte_ring.c \
  -o /tmp/omnia-test-byte-ring-san
/tmp/omnia-test-byte-ring-san

echo "== Host: HLS mp4-боксы (size==0/1, raw pass-through, ADTS, moof>8K) =="
gcc -O2 -Wall -Wextra -Werror -std=c11 -Isrc/esp32/web \
  tests/test_hls_seg.c src/esp32/web/omnia_hls_seg.c -o /tmp/omnia-test-hls-seg
/tmp/omnia-test-hls-seg
gcc -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -std=c11 \
  -Isrc/esp32/web tests/test_hls_seg.c src/esp32/web/omnia_hls_seg.c \
  -o /tmp/omnia-test-hls-seg-san
/tmp/omnia-test-hls-seg-san

echo "== Host: adaptive PCM prebuffer/underrun gate =="
gcc -O2 -Wall -Wextra -Werror -std=c11 -Isrc/esp32/include \
  tests/test_pcm_prebuffer.c src/esp32/omnia_pcm_prebuffer.c -o /tmp/omnia-test-pcm-prebuffer
/tmp/omnia-test-pcm-prebuffer
gcc -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -std=c11 \
  -Isrc/esp32/include tests/test_pcm_prebuffer.c src/esp32/omnia_pcm_prebuffer.c \
  -o /tmp/omnia-test-pcm-prebuffer-san
/tmp/omnia-test-pcm-prebuffer-san

echo "== Host: PCM backpressure and chunked MP3 regression =="
for test in pcm_ring mp3_stream; do
  extra=()
  if [ "$test" = mp3_stream ]; then extra+=(src/esp32/web/omnia_byte_ring.c); fi
  gcc -O2 -Wall -Wextra -Werror -std=c11 -Isrc/esp32/include -Isrc/esp32/web \
    tests/test_${test}.c "${extra[@]}" -lm -o /tmp/omnia-test-${test}
  /tmp/omnia-test-${test}
  gcc -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -std=c11 \
    -Isrc/esp32/include -Isrc/esp32/web tests/test_${test}.c "${extra[@]}" -lm -o /tmp/omnia-test-${test}-san
  /tmp/omnia-test-${test}-san
done

echo "== Host: PCM ring stress (10M фреймов, все границы wrap) =="
gcc -O2 -Wall -Wextra -Werror -std=c11 -Isrc/esp32/include \
  tests/test_pcm_ring_stress.c -o /tmp/omnia-test-pcm-ring-stress
/tmp/omnia-test-pcm-ring-stress
gcc -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -std=c11 \
  -Isrc/esp32/include tests/test_pcm_ring_stress.c -o /tmp/omnia-test-pcm-ring-stress-san
/tmp/omnia-test-pcm-ring-stress-san

echo "== Host: station_id (FNV-1a 64, общие векторы с UI-зеркалом) =="
gcc -O2 -Wall -Wextra -Werror -std=c11 -Isrc/esp32/web \
  tests/test_station_id.c -o /tmp/omnia-test-station-id
/tmp/omnia-test-station-id

echo "== Host: decoder plugin ABI v1 (подготовка AAC/FLAC) =="
gcc -O2 -Wall -Wextra -Werror -std=c11 -Isrc/esp32/web \
  tests/test_decoder_abi.c -o /tmp/omnia-test-decoder-abi
/tmp/omnia-test-decoder-abi

echo "== Host: ресамплер выходного PCM (Stage-2: 22.05/24/32 кГц и др.) =="
gcc -O2 -Wall -Wextra -Werror -std=c11 -Isrc/esp32/web \
  tests/test_resample.c -o /tmp/omnia-test-resample
/tmp/omnia-test-resample
gcc -O1 -g -fsanitize=address,undefined -std=c11 -Isrc/esp32/web \
  tests/test_resample.c -o /tmp/omnia-test-resample-san
/tmp/omnia-test-resample-san

echo "== Host: стартовый watchdog эфира (Stage-2: кап 12–20 с от цели / окно 6 с) =="
gcc -O2 -Wall -Wextra -Werror -std=c11 -Isrc/esp32/web \
  tests/test_start_watchdog.c -o /tmp/omnia-test-start-wd
/tmp/omnia-test-start-wd
gcc -O1 -g -fsanitize=address,undefined -std=c11 -Isrc/esp32/web \
  tests/test_start_watchdog.c -o /tmp/omnia-test-start-wd-san
/tmp/omnia-test-start-wd-san

echo "== Host: pacing сокета радио и подтверждение кадров Auto-Heal =="
gcc -O2 -Wall -Wextra -Werror -std=c11 -Isrc/esp32/web \
  tests/test_radio_pacing.c -o /tmp/omnia-test-radio-pacing
/tmp/omnia-test-radio-pacing
gcc -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -std=c11 -Isrc/esp32/web \
  tests/test_radio_pacing.c -o /tmp/omnia-test-radio-pacing-san
/tmp/omnia-test-radio-pacing-san

echo "== Host: микро-фейд 45 мс S-кривой (fade-in/out PCM, анти-поп на УНЧ) =="
gcc -O2 -Wall -Wextra -Werror -std=c11 -Isrc/esp32/include \
  tests/test_fade.c -o /tmp/omnia-test-fade -lm
/tmp/omnia-test-fade
gcc -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -std=c11 \
  -Isrc/esp32/include tests/test_fade.c -o /tmp/omnia-test-fade-san -lm
/tmp/omnia-test-fade-san

echo "== Host: формат строки [DIAG] (телеметрия тракта 250 мс) =="
gcc -O2 -Wall -Wextra -Werror -std=c11 -Isrc/esp32/include \
  tests/test_diag_format.c -o /tmp/omnia-test-diag
/tmp/omnia-test-diag

echo "== Host: стабильный битрейт (CBR MP3 / icy-br AAC / 5-с окно VBR и FLAC) =="
gcc -O2 -Wall -Wextra -Werror -std=c11 -Isrc/esp32/web \
  tests/test_bitrate.c -o /tmp/omnia-test-bitrate
/tmp/omnia-test-bitrate
gcc -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -std=c11 \
  -Isrc/esp32/web tests/test_bitrate.c -o /tmp/omnia-test-bitrate-san
/tmp/omnia-test-bitrate-san

echo "== Host: FLAC плагин (native 16/24-bit + Ogg-FLAC + HLS fMP4, ASan/UBSan, PSRAM) =="
gcc -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -std=c11 -Wall -Wextra -Werror \
  -Isrc/esp32/web -c src/esp32/web/omnia_hls_seg.c -o /tmp/omnia-hls-seg-san.o
g++ -std=gnu++17 -O2 -g -fno-exceptions -fno-rtti -fsanitize=address,undefined -fno-sanitize-recover=all \
  -Wall -Wextra -Werror -Isrc/esp32/web -Isrc/esp32/include -Isrc/esp32/third_party \
  tests/test_flac_decoder.cpp src/esp32/web/omnia_flac_decoder.cpp \
  src/esp32/third_party/flac_decoder/flac_decoder.cpp \
  src/esp32/third_party/micro_flac/micro_ogg/ogg_demuxer.cpp \
  /tmp/omnia-hls-seg-san.o -o /tmp/omnia-test-flac
/tmp/omnia-test-flac

echo "== Host: Ogg-FLAC EOS / cross-codec BOS / PSRAM-hook (0 утечек, 192/24 LPC) =="
g++ -std=gnu++17 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
  -fno-exceptions -fno-rtti -DOMNIA_PSRAM_TEST_HOOK \
  -Wall -Wextra -Werror -Isrc/esp32/web -Isrc/esp32/include -Isrc/esp32/third_party \
  tests/test_flac_ogg_eos_unit.cpp src/esp32/web/omnia_flac_decoder.cpp \
  src/esp32/third_party/flac_decoder/flac_decoder.cpp \
  src/esp32/third_party/micro_flac/micro_ogg/ogg_demuxer.cpp \
  -o /tmp/omnia-test-flac-eos-unit
/tmp/omnia-test-flac-eos-unit

echo "== Host: Ogg Opus и Ogg Vorbis плагины (ASan/UBSan, строго PSRAM, 0 утечек) =="
OV_FLAGS="-std=gnu++17 -O1 -g -fno-exceptions -fno-rtti -fsanitize=address,undefined -fno-sanitize-recover=all -DOMNIA_PSRAM_TEST_HOOK -Isrc/esp32/web -Isrc/esp32/include -Isrc/esp32/third_party"
g++ $OV_FLAGS -Wall -Wextra -Werror \
  -Wno-unused-parameter -Wno-unused-function -Wno-sign-compare -Wno-type-limits \
  -Wno-missing-field-initializers -Wno-implicit-fallthrough -Wno-narrowing \
  -Wno-unused-but-set-variable -Wno-unused-variable -Wno-maybe-uninitialized \
  -Wno-array-bounds -Wno-shift-negative-value -Wno-parentheses -Wno-strict-aliasing \
  -c src/esp32/third_party/opus_decoder/opus_decoder.cpp -o /tmp/omnia-opus-core.o
g++ $OV_FLAGS -Wall -Wextra -Werror \
  -Wno-unused-parameter -Wno-unused-function -Wno-sign-compare -Wno-type-limits \
  -Wno-missing-field-initializers -Wno-implicit-fallthrough -Wno-narrowing \
  -Wno-unused-but-set-variable -Wno-unused-variable -Wno-maybe-uninitialized \
  -Wno-array-bounds -Wno-shift-negative-value -Wno-parentheses -Wno-strict-aliasing \
  -c src/esp32/third_party/opus_decoder/celt.cpp -o /tmp/omnia-opus-celt.o
g++ $OV_FLAGS -Wall -Wextra -Werror \
  -Wno-unused-parameter -Wno-unused-function -Wno-sign-compare -Wno-type-limits \
  -Wno-missing-field-initializers -Wno-implicit-fallthrough -Wno-narrowing \
  -Wno-unused-but-set-variable -Wno-unused-variable -Wno-maybe-uninitialized \
  -Wno-array-bounds -Wno-shift-negative-value -Wno-parentheses -Wno-strict-aliasing \
  -c src/esp32/third_party/opus_decoder/silk.cpp -o /tmp/omnia-opus-silk.o
g++ $OV_FLAGS -Wall -Wextra -Werror \
  -Wno-unused-parameter -Wno-unused-function -Wno-sign-compare -Wno-type-limits \
  -Wno-missing-field-initializers -Wno-implicit-fallthrough -Wno-narrowing \
  -Wno-unused-but-set-variable -Wno-unused-variable -Wno-maybe-uninitialized \
  -Wno-array-bounds -Wno-shift-negative-value -Wno-parentheses -Wno-strict-aliasing \
  -c src/esp32/third_party/vorbis_decoder/vorbis_decoder.cpp -o /tmp/omnia-vorbis-core.o
g++ $OV_FLAGS -Wall -Wextra -Werror \
  tests/test_opus_vorbis_decoders.cpp \
  src/esp32/web/omnia_opus_decoder.cpp \
  src/esp32/web/omnia_vorbis_decoder.cpp \
  src/esp32/third_party/micro_flac/micro_ogg/ogg_demuxer.cpp \
  /tmp/omnia-opus-core.o /tmp/omnia-opus-celt.o /tmp/omnia-opus-silk.o /tmp/omnia-vorbis-core.o \
  -lm -o /tmp/omnia-test-opus-vorbis
/tmp/omnia-test-opus-vorbis

echo "== Host: AAC/HE-AAC плагин (ADTS, SBR-частоты 22.05→44.1 / 24→48) =="
# libfaad2 (вендор) собирается отдельно с приглушёнными предупреждениями:
# это сторонний код, его -Wall/-Werror не является контрактом проекта.
g++ -O1 -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare \
  -Wno-unused-variable -Wno-unused-function -Wno-maybe-uninitialized \
  -DCONFIG_IDF_TARGET_ESP32S3 \
  -c src/esp32/third_party/faad2/neaacdec.cpp -o /tmp/omnia-faad-host.o
g++ -O1 -Wall -Wextra -Werror -DCONFIG_IDF_TARGET_ESP32S3 -Isrc/esp32/web \
  tests/test_aac_decoder.cpp src/esp32/web/omnia_aac_decoder.cpp \
  /tmp/omnia-faad-host.o -o /tmp/omnia-test-aac
/tmp/omnia-test-aac

echo "== Host: minimp3 frame scratch stays off the radio task stack =="
gcc -O2 -Wall -Wextra -Werror -fstack-usage -c tests/test_radio_decoder_stack.c \
  -o /tmp/omnia-radio-decoder-stack.o
python3 - <<'PY'
from pathlib import Path
usage_file = Path('/tmp/omnia-radio-decoder-stack.su')
rows = [line.split('\t') for line in usage_file.read_text().splitlines()
        if 'mp3dec_decode_frame' in line]
assert len(rows) == 1, f'mp3dec_decode_frame stack record missing/duplicated: {rows}'
usage = int(rows[0][1])
assert usage <= 4096, f'mp3dec_decode_frame stack usage is {usage} bytes (limit 4096)'
print(f'[OK] mp3dec_decode_frame stack usage: {usage} bytes (limit 4096)')
PY

echo "== Host: storage disabled =="
gcc -O2 -Wall -Wextra -Werror -Itests/stubs -Ishared \
  tests/test_storage_disabled.c src/at32/spi_flash_sfdp.c -o /tmp/omnia-test-storage
/tmp/omnia-test-storage

echo "== Host: DLNA DMR protocol core (SOAP/DIDL, флаги, очередь, SSDP) =="
gcc -O2 -Wall -Wextra -Werror -std=c11 -Isrc/esp32/web \
  tests/test_dlna_proto.c src/esp32/web/omnia_dlna_proto.c -lm -o /tmp/omnia-test-dlna-proto
/tmp/omnia-test-dlna-proto
gcc -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -std=c11 \
  -Isrc/esp32/web tests/test_dlna_proto.c src/esp32/web/omnia_dlna_proto.c -lm \
  -o /tmp/omnia-test-dlna-proto-san
/tmp/omnia-test-dlna-proto-san

echo "== Node: production radio UI interactions =="
node tests/test_radio_ui.cjs

echo "== Python: bench / project contract / SDK lock =="
python -m unittest discover -s tests -p test_bench.py -v
python -m unittest discover -s tests -p test_project_contract.py -v
python -m unittest discover -s tests -p test_at32_sdk_lock.py -v

echo ""
echo "ВСЕ ХОСТ-ТЕСТЫ OMNIA ПРОЙДЕНЫ"
