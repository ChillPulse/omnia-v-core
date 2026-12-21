#!/usr/bin/env python3
"""Проверка линковки ESP32-S3 по map-файлу приложения (idf.py build).

Зачем: хотфикс внутренней SRAM после расширения плейлиста 512 → 2048
станций. Контракт памяти, который держит CI:

1) Крупные буферы плейлиста/радио живут строго в Octal PSRAM
   (.ext_ram.bss), а не во внутреннем .dram0.bss — включая обе копии
   omnia_radio_favorites_t (s_favorites, s_radio_favorites_work),
   512-КиБ тело импорта и workspace httpd.
2) Внутренний .dram0.bss не превышает уровень PR #56 (бюджет задан
   DRAM0_BSS_BUDGET и фиксирует, что резерв INTERNAL >= 75 КБ /
   DMA >= 68 КБ на старте не съеден статикой).

Использование:
    python3 scripts/check_esp32_map.py [путь ...]   # файл .map или каталог

Без сторонних зависимостей (парсинг текста GNU ld map). Размеры дублируются
в ::notice::-аннотацию CI и в GITHUB_STEP_SUMMARY.
"""
import argparse
import os
import re
import sys

# Уровень PR #56: крупная статика приложения уезжала в PSRAM ещё до #57,
# текущий бюджет даёт небольшой запас и ловит регрессию класса
# «2 МиБ избранного снова в .dram0.bss» (ссылка такой же величины
# не пройдёт и линковкой — region overflow).
DRAM0_BSS_BUDGET = 320 * 1024
# Обе копии omnia_radio_favorites_t (2 × ~2.19 МиБ) + 512 КиБ тела импорта
# уже дают > 5 МиБ .ext_ram.bss; 4 МиБ — нижняя граница «крупные буферы
# действительно в ext_ram», с запасом на будущие правки размеров.
EXT_RAM_BSS_MIN = 4 * 1024 * 1024

# Символы, которые ОБЯЗАНЫ жить в .ext_ram.bss (проверка локации).
# Имя берётся с префиксом: LTO может суффиксировать статику (foo.lto_priv.N).
REQUIRED_IN_EXT_RAM = (
    "s_favorites",                    # omnia_radio_favorites_store.c
    "s_radio_favorites_work",         # omnia_web.c: рабочая копия списка
    "s_radio_favorites_post_body",    # 512 КиБ: тело POST /favorites/import
    "s_radio_get_workspace",          # workspace обработчиков радио
    "s_worker",                       # radio_worker_buffers_t
    "s_parser",                       # omnia_radio_parser_t
    "s_decode_window",                # окно декодера MP3
    "s_plugin_window",                # окно FLAC 64 КиБ
    "s_plugin_out",                   # выход плагинов
    "s_resample_out",                 # выход ресамплера
    "s_lufs_meter",                   # метер BS.1770
)

SYMBOL_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_$.]*$")
HEX_RE = re.compile(r"^[0-9a-fA-F]+$")

MAP_HEADER = "Linker script and memory map"


def _parse_size(token):
    """Размер секции в map печатается шестнадцатеричным (с 0x или без)."""
    if token.startswith("0x"):
        token = token[2:]
    return int(token, 16) if token and HEX_RE.match(token) else None


def parse_map(text):
    """Возвращает (sizes, symbols): имена выходных секций → размер,
    имена символов → имя выходной секции, в которой они лежат."""
    idx = text.find(MAP_HEADER)
    if idx < 0:
        raise ValueError(f"в map-файле нет секции «{MAP_HEADER}»")
    body = text[idx + len(MAP_HEADER):]

    sizes = {}
    symbols = {}
    current = None
    for raw in body.splitlines():
        line = raw.rstrip("\n")
        if not line:
            continue
        # Выходная секция: колонка 0, имя, адрес, размер (hex).
        if not line.startswith((" ", "\t", "*")):
            tokens = line.split()
            if len(tokens) >= 2 and tokens[1].startswith("0x") and \
                    tokens[0] != "LOAD":
                size = _parse_size(tokens[2]) if len(tokens) >= 3 else 0
                if size is not None:
                    current = tokens[0]
                    sizes[current] = size
            continue
        # Определение символа: 0xADDR NAME [= .] (опц. 0xSIZE между ними).
        stripped = line.strip()
        if not stripped.startswith("0x"):
            continue
        tokens = stripped.split()
        name = None
        if len(tokens) == 2 and SYMBOL_RE.match(tokens[1]):
            name = tokens[1]
        elif len(tokens) == 3 and tokens[1].startswith("0x") and \
                SYMBOL_RE.match(tokens[2]):
            name = tokens[2]
        elif len(tokens) == 4 and tokens[2] == "=" and \
                SYMBOL_RE.match(tokens[1]) and tokens[1] != ".":
            name = tokens[1]
        if name and current:
            symbols.setdefault(name, current)
    return sizes, symbols


def find_symbol(symbols, required):
    """LTO может переименовать статику (suffix .lto_priv.N) — ищем по
    префиксу; возвращает (имя, секция) или (None, None)."""
    for name, section in symbols.items():
        if name == required or name.startswith(required + "."):
            return name, section
    return None, None


def emit(line):
    print(line)
    # Аннотация попадает в API check-run — так цифры видно без логов job'а.
    safe = line.replace("%", "%25").replace("\r", "").replace("\n", "%0A")
    print(f"::notice title=ESP32 memory map::{safe}")
    summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if summary:
        with open(summary, "a", encoding="utf-8") as fh:
            fh.write(line + "\n")


def check(path):
    with open(path, "r", encoding="utf-8", errors="replace") as fh:
        sizes, symbols = parse_map(fh.read())

    problems = []

    dram0_bss = sizes.get(".dram0.bss")
    if dram0_bss is None:
        problems.append("нет выходной секции .dram0.bss")
    elif dram0_bss > DRAM0_BSS_BUDGET:
        problems.append(
            f".dram0.bss = {dram0_bss} Б > бюджета {DRAM0_BSS_BUDGET} Б "
            f"(уровень PR #56); внутренняя SRAM переполнена статикой")

    ext_bss = sizes.get(".ext_ram.bss")
    if ext_bss is None:
        problems.append(
            "нет выходной секции .ext_ram.bss — EXT_RAM_BSS_ATTR не попал "
            "в линковку (проверьте CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY)")
    elif ext_bss < EXT_RAM_BSS_MIN:
        problems.append(
            f".ext_ram.bss = {ext_bss} Б < ожидаемых {EXT_RAM_BSS_MIN} Б — "
            "крупные буферы плейлиста не в Octal PSRAM")

    in_ext, not_found, wrong = [], [], []
    for required in REQUIRED_IN_EXT_RAM:
        name, section = find_symbol(symbols, required)
        if name is None:
            not_found.append(required)
        elif section == ".ext_ram.bss":
            in_ext.append(name)
        else:
            wrong.append(f"{name} → {section}")

    if wrong:
        problems.append(
            "символы вне .ext_ram.bss (внутренняя SRAM!): " + ", ".join(wrong))

    emit(f"map={os.path.basename(path)} .dram0.bss={dram0_bss} Б "
         f"(бюджет {DRAM0_BSS_BUDGET} Б, уровень PR #56) "
         f".ext_ram.bss={ext_bss} Б (минимум {EXT_RAM_BSS_MIN} Б) "
         f"ext_ram-символы: {len(in_ext)}/{len(REQUIRED_IN_EXT_RAM)}")
    if not_found:
        emit("не найдены в map (LTO мог переименовать — не фатально): "
             + ", ".join(not_found))

    if problems:
        for problem in problems:
            print(f"::error title=ESP32 map check::{problem}", file=sys.stderr)
        return 1
    print("ESP32 map check OK: крупные буферы в Octal PSRAM, "
          ".dram0.bss в бюджете PR #56")
    return 0


def collect(paths):
    maps = []
    for path in paths:
        if os.path.isdir(path):
            for name in sorted(os.listdir(path)):
                if name.endswith(".map") and "bootloader" not in name:
                    maps.append(os.path.join(path, name))
        elif path.endswith(".map"):
            maps.append(path)
        else:
            raise ValueError(f"ожидался файл .map или каталог: {path}")
    return maps


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("paths", nargs="*", default=["build"],
                        help="map-файлы или каталоги (по умолчанию: build)")
    args = parser.parse_args(argv)
    try:
        maps = collect(args.paths)
    except ValueError as exc:
        print(f"::error title=ESP32 map check::{exc}", file=sys.stderr)
        return 2
    if not maps:
        print("::error title=ESP32 map check::map-файлы не найдены "
              "(idf.py build не создал build/*.map?)", file=sys.stderr)
        return 2
    status = 0
    for path in maps:
        try:
            status = max(status, check(path))
        except (OSError, ValueError) as exc:
            print(f"::error title=ESP32 map check::{path}: {exc}",
                  file=sys.stderr)
            status = 1
    return status


if __name__ == "__main__":
    sys.exit(main())
