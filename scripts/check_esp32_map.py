#!/usr/bin/env python3
"""Проверка линковки ESP32-S3 по map-файлу и ELF приложения (idf.py build).

Зачем: хотфикс переполнения Octal PSRAM — статика плейлиста 2048 × 1122 Б
(две копии + 512 КиБ тело импорта) раздувала .ext_ram.bss до 5.77 МБ, PSRAM
(8 МиБ) не хватало под динамические аудиоколцы, и аллокатор откатывался во
внутреннюю SRAM (INTERNAL=0 КБ, wifi:mem fail). Контракт памяти, который
держит CI:

1) Крупные буферы плейлиста/радио живут строго в Octal PSRAM
   (.ext_ram.bss), а не во внутреннем .dram0.bss — единственная копия
   omnia_radio_favorites_t (s_favorites), 128-КиБ тело импорта и workspace
   httpd (проверяется по .symtab ELF — GNU ld map не печатает
   локальные/статические символы).
2) Общий .ext_ram.bss ≤ 2.2 МБ: статика плейлиста сжата до ~0.5 МиБ,
   ~2.5–3.0 МиБ PSRAM остаётся под будущий USB/SD-плейлист (дерево папок,
   очередь треков) и динамические буферы.
3) Внутренний .dram0.bss не превышает уровень PR #56: измерено на main
   после #57 — 8800 Б; бюджет 32 КиБ фиксирует, что резерв
   INTERNAL >= 75 КБ / DMA >= 68 КБ на старте не съеден статикой.

Использование:
    python3 scripts/check_esp32_map.py [путь ...]   # .map/.elf или каталог

Без сторонних зависимостей (парсинг текста GNU ld map + ELF-секций
вручную). Результат дублируется в ::notice::-аннотацию CI и в
GITHUB_STEP_SUMMARY.
"""
import argparse
import os
import re
import struct
import sys

# Уровень PR #56 (измерено CI на main: .dram0.bss = 8800 Б). 32 КиБ —
# запас на мелкие правки; любая крупная статика (класс «избранного в
# .bss») бюджет провалит, а ссылка такой величины не пройдёт и линковкой.
DRAM0_BSS_BUDGET = 32 * 1024
# Бюджет .ext_ram.bss после хотфикса сжатия плейлиста: статика радио
# ~0.5 МиБ (1024 × 482 Б) + 128 КиБ тело импорта + ~0.65 МиБ прочих буферов
# ≈ 1.28 МиБ;2.2 МБ (2_200_000 — «МБ» десятичные, как 5.77 МБ в отчёте
# стенда) — жёсткий потолок с запасом: превышение = статика снова раздулась
# и динамическим аудиоколцам USB/SD-плеера PSRAM не хватит.
EXT_RAM_BSS_MAX = 2_200_000

# Символы, которые ОБЯЗАНЫ жить в .ext_ram.bss (проверка по .symtab ELF).
REQUIRED_IN_EXT_RAM = (
    "s_favorites",                    # omnia_radio_favorites_store.c
    "s_order",                        # индекс порядка показа, 2 КиБ
    "s_order_file",                   # образ radio-order-N.bin
    "s_chunk",                        # буфер компакции 32 КиБ записи слота
    "s_delta_record",                 # запись radio-delta.log, 512 Б
    "s_radio_favorites_post_body",    # 128 КиБ: тело POST /favorites/import
    "s_radio_get_workspace",          # workspace обработчиков радио
    "s_worker",                       # radio_worker_buffers_t
    "s_parser",                       # omnia_radio_parser_t
    "s_decode_window",                # окно декодера MP3
    "s_plugin_window",                # окно FLAC 64 КиБ
    "s_plugin_out",                   # выход плагинов
    "s_resample_out",                 # выход ресамплера
    "s_lufs_meter",                   # метер BS.1770
    "s_mp4_prog",                     # прогрессивный ISO BMFF демуксер (.m4a/.mp4)
    # DLNA DMR (раздел 5.4a): буферы > 256 Б — только во внешней RAM.
    "s_dlna_mailbox",                 # очередь команд (мьютекс, ~1.4 КиБ)
    "s_dlna_status",                  # кэш статуса для SOAP (~1.4 КиБ)
    "s_dlna_mbox_local",              # копия очереди в задаче DLNA
    "s_dlna_work",                    # рабочая копия статуса задачи
    "s_dlna_radio",                   # omnia_radio_status_t задачи DLNA
    "s_dlna_snap",                    # снимок радио задачи DLNA
    "s_dlna_playing_uri",             # URL DLNA-трека, 512 Б
    "s_dlna_req_url",                 # URL радио для сверки сессии
    "s_dlna_ssdp_rx",                 # приём SSDP M-SEARCH
    "s_dlna_ssdp_tx",                 # ответы и NOTIFY SSDP
    "s_dlna_soap_in",                 # тело SOAP-запроса, 4 КиБ
    "s_dlna_soap_out",                # ответ SOAP, 2 КиБ
    "s_dlna_desc",                    # description.xml, 2 КиБ
    "s_dlna_req",                     # разобранный SOAP-запрос (~1.6 КиБ)
    "s_dlna_st",                      # снимок статуса для ответа SOAP
)

SYMBOL_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_$.]*$")
HEX_RE = re.compile(r"^[0-9a-fA-F]+$")

MAP_HEADER = "Linker script and memory map"

# ELF32/ELF64 константы.
ELF_MAGIC = b"\x7fELF"
SHT_SYMTAB = 2
SHT_NOBITS = 8
SHF_ALLOC = 0x2
SHN_UNDEF = 0
STT_SECTION = 3


def _parse_size(token):
    """Размер секции в map печатается шестнадцатеричным (с 0x или без)."""
    if token.startswith("0x"):
        token = token[2:]
    return int(token, 16) if token and HEX_RE.match(token) else None


def parse_map(text):
    """Возвращает (sizes, symbols): имена выходных секций → размер,
    имена символов → имя выходной секции, в которой они лежат.

    Символы в map печатаются только для глобальных ссылок, поэтому
    основная проверка локации выполняется по ELF (.symtab) — см.
    parse_elf(); map даёт точные размеры секций."""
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


def parse_elf(path):
    """Читает .symtab ELF (xtensa — ELF32 LE) и возвращает
    {имя_символа: адрес} для определённых символов + список аллок-секций
    [(имя, addr, addr+size), ...]. Без сторонних зависимостей."""
    with open(path, "rb") as fh:
        data = fh.read()
    if data[:4] != ELF_MAGIC:
        raise ValueError(f"{path}: это не ELF-файл")
    elf_class = data[4]                    # 1=ELF32, 2=ELF64
    endian = "<" if data[5] == 1 else ">"
    if elf_class == 1:
        e_shoff, = struct.unpack_from(endian + "I", data, 0x20)
        e_shentsize, e_shnum, e_shstrndx = struct.unpack_from(
            endian + "HHH", data, 0x2E)
        sh_fmt = endian + "IIIIIIIIII"     # 10 полей × 4 Б
        sh_sizeof = 40
        sym_fmt = endian + "IIIBBH"        # st_name, st_value, st_size, ...
        sym_sizeof = 16
    elif elf_class == 2:
        e_shoff, = struct.unpack_from(endian + "Q", data, 0x28)
        e_shentsize, e_shnum, e_shstrndx = struct.unpack_from(
            endian + "HHH", data, 0x3A)
        sh_fmt = endian + "IIQQQQIIQQ"     # 64-бит: name,type,flags,addr,...
        sh_sizeof = 64
        sym_fmt = endian + "IBBHQQ"        # st_name, st_info, st_other, ...
        sym_sizeof = 24
    else:
        raise ValueError(f"{path}: неподдерживаемый класс ELF {elf_class}")

    sections = []
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        fields = struct.unpack_from(sh_fmt, data, off)
        if elf_class == 1:
            (name, typ, flags, addr, offset, size, link, info,
             align, entsize) = fields
        else:
            (name, typ, flags, addr, offset, size, link, info,
             align, entsize) = fields
        sections.append({
            "name_off": name, "type": typ, "flags": flags,
            "addr": addr, "offset": offset, "size": size, "link": link,
            "entsize": entsize,
        })

    shstr = sections[e_shstrndx]
    shstrtab = data[shstr["offset"]:shstr["offset"] + shstr["size"]]

    def section_name(sec):
        off = sec["name_off"]
        end = shstrtab.find(b"\x00", off)
        return shstrtab[off:end].decode("ascii", "replace")

    alloc_sections = []
    for sec in sections:
        if sec["flags"] & SHF_ALLOC and sec["size"]:
            alloc_sections.append(
                (section_name(sec), sec["addr"], sec["addr"] + sec["size"]))

    symbols = {}
    for sec in sections:
        if sec["type"] != SHT_SYMTAB:
            continue
        strtab = sections[sec["link"]]
        strings = data[strtab["offset"]:strtab["offset"] + strtab["size"]]
        count = sec["size"] // (sec["entsize"] or sym_sizeof)
        for i in range(count):
            off = sec["offset"] + i * (sec["entsize"] or sym_sizeof)
            if elf_class == 1:
                st_name, st_value, _st_size, _info, _other, st_shndx = \
                    struct.unpack_from(sym_fmt, data, off)
            else:
                st_name, _info, _other, st_shndx, st_value, _st_size = \
                    struct.unpack_from(sym_fmt, data, off)
            if st_name == 0 or st_shndx == SHN_UNDEF:
                continue
            end = strings.find(b"\x00", st_name)
            name = strings[st_name:end].decode("ascii", "replace")
            if name:
                symbols.setdefault(name, st_value)
    return symbols, alloc_sections


def find_symbol(symbols, required):
    """LTO может переименовать статику (suffix .lto_priv.N) — ищем по
    префиксу; возвращает (имя, адрес) или (None, None)."""
    for name, addr in symbols.items():
        if name == required or name.startswith(required + "."):
            return name, addr
    return None, None


def section_of(addr, alloc_sections):
    for name, start, end in alloc_sections:
        if start <= addr < end:
            return name
    return None


def emit(line):
    print(line)
    # Аннотация попадает в API check-run — так цифры видно без логов job'а.
    safe = line.replace("%", "%25").replace("\r", "").replace("\n", "%0A")
    print(f"::notice title=ESP32 memory map::{safe}")
    summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if summary:
        with open(summary, "a", encoding="utf-8") as fh:
            fh.write(line + "\n")


def check(map_path, elf_path=None):
    with open(map_path, "r", encoding="utf-8", errors="replace") as fh:
        sizes, map_symbols = parse_map(fh.read())

    problems = []

    dram0_bss = sizes.get(".dram0.bss")
    if dram0_bss is None:
        problems.append("нет выходной секции .dram0.bss")
    elif dram0_bss > DRAM0_BSS_BUDGET:
        problems.append(
            f".dram0.bss = {dram0_bss} Б > бюджета {DRAM0_BSS_BUDGET} Б "
            f"(уровень PR #56, измерено 8800 Б); внутренняя SRAM переполнена "
            "статикой")

    ext_bss = sizes.get(".ext_ram.bss")
    if ext_bss is None:
        problems.append(
            "нет выходной секции .ext_ram.bss — EXT_RAM_BSS_ATTR не попал "
            "в линковку (проверьте CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY)")
    elif ext_bss > EXT_RAM_BSS_MAX:
        problems.append(
            f".ext_ram.bss = {ext_bss} Б > бюджета {EXT_RAM_BSS_MAX} Б "
            "(2.2 МБ) — статика плейлиста не освободила Octal PSRAM: "
            "динамическим аудиоколцам (и будущему USB/SD-плейлисту) "
            "места не хватит, аллокатор снова откатится во внутреннюю SRAM")

    in_ext, not_found, wrong = [], [], []
    if elf_path:
        elf_symbols, alloc_sections = parse_elf(elf_path)
        for required in REQUIRED_IN_EXT_RAM:
            name, addr = find_symbol(elf_symbols, required)
            if name is None:
                not_found.append(required)
                continue
            section = section_of(addr, alloc_sections)
            if section == ".ext_ram.bss":
                in_ext.append(name)
            else:
                wrong.append(f"{name} → {section or f'адрес {addr:#x}'}")
    else:
        # Fallback: только глобальные символы из map (локальных там нет).
        for required in REQUIRED_IN_EXT_RAM:
            name, section = find_symbol(map_symbols, required)
            if name is None:
                not_found.append(required)
            elif section == ".ext_ram.bss":
                in_ext.append(name)
            else:
                wrong.append(f"{name} → {section}")

    if wrong:
        problems.append(
            "символы вне .ext_ram.bss (внутренняя SRAM!): " + ", ".join(wrong))

    dram0_data = sizes.get(".dram0.data")
    emit(f"map={os.path.basename(map_path)} "
         f".dram0.bss={dram0_bss} Б (бюджет {DRAM0_BSS_BUDGET} Б, "
         f"уровень PR #56) .dram0.data={dram0_data} Б "
         f".ext_ram.bss={ext_bss} Б (максимум {EXT_RAM_BSS_MAX} Б) "
         f"ext_ram-символы: {len(in_ext)}/{len(REQUIRED_IN_EXT_RAM)}")
    if not_found:
        emit("не найдены в симтабле (имя могло быть переименовано — "
             "не фатально): " + ", ".join(not_found))

    if problems:
        for problem in problems:
            print(f"::error title=ESP32 map check::{problem}", file=sys.stderr)
        return 1
    print("ESP32 map check OK: крупные буферы в Octal PSRAM, "
          ".dram0.bss в бюджете PR #56")
    return 0


def collect(paths):
    maps, elfs = [], []
    for path in paths:
        if os.path.isdir(path):
            for name in sorted(os.listdir(path)):
                full = os.path.join(path, name)
                if not os.path.isfile(full):
                    continue
                if name.endswith(".map") and "bootloader" not in name:
                    maps.append(full)
                elif name.endswith(".elf") and "bootloader" not in name:
                    elfs.append(full)
        elif path.endswith(".map"):
            maps.append(path)
        elif path.endswith(".elf"):
            elfs.append(path)
        else:
            raise ValueError(f"ожидался файл .map/.elf или каталог: {path}")
    return maps, elfs


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("paths", nargs="*", default=["build"],
                        help="map/elf-файлы или каталоги (по умолчанию: build)")
    args = parser.parse_args(argv)
    try:
        maps, elfs = collect(args.paths)
    except ValueError as exc:
        print(f"::error title=ESP32 map check::{exc}", file=sys.stderr)
        return 2
    if not maps:
        print("::error title=ESP32 map check::map-файлы не найдены "
              "(idf.py build не создал build/*.map?)", file=sys.stderr)
        return 2
    elf_by_dir = {os.path.dirname(p): p for p in elfs}
    status = 0
    for path in maps:
        elf = elf_by_dir.get(os.path.dirname(path))
        try:
            status = max(status, check(path, elf))
        except (OSError, ValueError) as exc:
            print(f"::error title=ESP32 map check::{path}: {exc}",
                  file=sys.stderr)
            status = 1
    return status


if __name__ == "__main__":
    sys.exit(main())
