#!/usr/bin/env python3
"""gen_audio_fixtures.py — генерирует audio-фикстуры для host-тестов Stage-2.

FLAC (lossless): эталонный PCM сравнивается БАЙТ-В-БАЙТ с декодером.
AAC (lossy): генерируется отдельно (см. tests/fixtures/README.md, fdk-aac).

Запуск:  python3 tests/gen_audio_fixtures.py   (нужен python-soundfile)
Выход:   tests/fixtures/*.flac|*.ogg + tests/fixtures/expected_pcm.h
"""
import pathlib
import struct
import sys

import numpy as np
import soundfile as sf

ROOT = pathlib.Path(__file__).resolve().parent.parent
FIX = ROOT / "tests" / "fixtures"

DUR = 0.4  # секунды — компактные фикстуры


def tone(sr: int, seconds: float = DUR):
    """Стерео-тон 440/660 Гц + тихий «шум» — непостоянная амплитуда."""
    t = np.arange(int(sr * seconds)) / sr
    left = 0.5 * np.sin(2 * np.pi * 440 * t)
    right = 0.35 * np.sin(2 * np.pi * 660 * t) + 0.05 * np.sin(2 * np.pi * 1320 * t)
    # Лёгкая огибающая, чтобы значения не повторялись паттернами.
    env = 0.8 + 0.2 * np.sin(2 * np.pi * 3 * t)
    return np.stack([left * env, right * env], axis=1)


def to_pcm32(data: np.ndarray, bits: int) -> np.ndarray:
    """Интерлив L/R int32 с выравниванием ABI: 16 бит <<16, 24 бит <<8."""
    if bits == 16:
        q = np.clip(np.round(data * 32767.0), -32768, 32767).astype(np.int32)
        return (q << 16).astype(np.int32)
    if bits == 24:
        q = np.clip(np.round(data * 8388607.0), -8388608, 8388607).astype(np.int32)
        return (q << 8).astype(np.int32)
    raise ValueError(bits)


# --- Ручной Ogg-FLAC муксер (RFC 9639): libsndfile в этой среде не умеет
# --- кодировать Ogg-FLAC, а контейнер собирается из готового native FLAC. ---

def ogg_crc32(data: bytes) -> int:
    """Ogg CRC32: полином 0x04c11db7, без отражения, init 0, без финального XOR."""
    crc = 0
    for byte in data:
        crc ^= byte << 24
        for _ in range(8):
            crc = ((crc << 1) ^ 0x04C11DB7) & 0xFFFFFFFF if crc & 0x80000000 \
                else (crc << 1) & 0xFFFFFFFF
    return crc


def ogg_page(payload: bytes, serial: int, seq: int, granule: int, bos: bool = False,
             eos: bool = False) -> bytes:
    header_type = (0x02 if bos else 0) | (0x04 if eos else 0)
    segs = []
    remaining = len(payload)
    while remaining >= 255:
        segs.append(255)
        remaining -= 255
    segs.append(remaining)  # последний lacing < 255 завершает пакет
    if len(segs) > 255:
        raise ValueError("пакет не влезает в одну Ogg-страницу")
    page = bytearray()
    page += b"OggS"
    page += b"\x00"                          # stream structure version
    page += bytes([header_type])
    page += granule.to_bytes(8, "little", signed=True)
    page += serial.to_bytes(4, "little")
    page += seq.to_bytes(4, "little")
    page += b"\x00\x00\x00\x00"              # CRC (заполняется ниже)
    page += bytes([len(segs)])
    page += bytes(segs)
    page += payload
    crc = ogg_crc32(bytes(page))
    page[22:26] = crc.to_bytes(4, "little")
    return bytes(page)


def native_flac_to_ogg(native: bytes, total_frames: int) -> bytes:
    """Собирает Ogg-FLAC из native-файла (RFC 9639):
      packet1 (BOS) = 0x7F'FLAC' ver num_headers + 'fLaC' + STREAMINFO;
      далее — по пакету на каждый оставшийся метаданный блок;
      аудио (целые кадры FLAC) — одним пакетом, granule = всего фреймов."""
    if native[:4] != b"fLaC":
        raise ValueError("не native FLAC")
    # Метаданные: заголовки блоков длинированы — парсим без аудио-парсера.
    pos = 4
    blocks = []
    while True:
        b0, b1, b2, b3 = native[pos:pos + 4]
        last = bool(b0 & 0x80)
        btype = b0 & 0x7F
        blen = (b1 << 16) | (b2 << 8) | b3
        body = native[pos + 4:pos + 4 + blen]
        if len(body) != blen:
            raise ValueError("обрезанный метаданный блок")
        blocks.append((btype, body))
        pos += 4 + blen
        if last:
            break
    if not blocks or blocks[0][0] != 0:
        raise ValueError("STREAMINFO не первый")
    audio = native[pos:]

    n_header_packets = len(blocks) - 1  # сколько пакетов ПОСЛЕ BOS-пакета
    si_type = 0x80 if n_header_packets == 0 else 0x00  # last-flag STREAMINFO
    si_block = bytes([si_type]) + len(blocks[0][1]).to_bytes(3, "big") + blocks[0][1]
    packet1 = (b"\x7fFLAC\x01\x00" + n_header_packets.to_bytes(2, "big") +
               b"fLaC" + si_block)

    serial = 0x4F4D4E49  # 'OMNI'
    pages = [ogg_page(packet1, serial=serial, seq=0, granule=0, bos=True)]
    seq = 1
    for btype, body in blocks[1:]:
        pkt = bytes([0x80 | btype]) + len(body).to_bytes(3, "big") + body
        pages.append(ogg_page(pkt, serial=serial, seq=seq, granule=0))
        seq += 1
    pages.append(ogg_page(audio, serial=serial, seq=seq, granule=total_frames, eos=True))
    return b"".join(pages)


def write_lengths_header(path: pathlib.Path, entries: dict):
    lines = [
        "/* Автосгенерировано tests/gen_audio_fixtures.py — не править руками. */",
        "#ifndef OMNIA_EXPECTED_PCM_H",
        "#define OMNIA_EXPECTED_PCM_H",
        "#include <stdint.h>",
        "",
    ]
    for name, (length, meta) in entries.items():
        lines.append(f"/* {meta} */")
        lines.append(f"#define {name}_LEN {length}")
    lines.append("")
    lines.append("#endif")
    path.write_text("\n".join(lines))


def main() -> int:
    FIX.mkdir(parents=True, exist_ok=True)
    lengths = {}

    def dump_flac(fname, sr, bits, data, fmt="FLAC", ogg_src=None):
        p = FIX / fname
        if fmt == "OGG":
            native = (FIX / ogg_src).read_bytes()
            p.write_bytes(native_flac_to_ogg(native, int(data.shape[0])))
            # Эталон Ogg = эталон того же native-файла (одни и те же кадры).
            pcm = np.frombuffer((FIX / (ogg_src + ".pcm.bin")).read_bytes(),
                                dtype="<i4").copy()
        else:
            sf.write(str(p), data, sr, format="FLAC",
                     subtype="PCM_16" if bits == 16 else "PCM_24")
            # Эталон — обратное чтение тем же libsndfile: PCM int32 приходит
            # ровно в выравнивании ABI (16 → <<16, 24 → <<8), без расхождений
            # округления с кодеком.
            dec, _sr = sf.read(str(p), dtype="int32", always_2d=True)
            pcm = np.ascontiguousarray(dec, dtype="<i4")
        key = fname.replace(".", "_").replace("-", "_").upper()
        bin_name = fname + ".pcm.bin"
        (FIX / bin_name).write_bytes(pcm.tobytes())
        lengths[f"EXPECTED_{key}"] = (
            int(pcm.size),
            f"{fname} + {bin_name}: {sr} Гц, {bits} бит, "
            f"{pcm.size // 2} стерео-фреймов (int32 LE, выравнивание ABI)",
        )
        print(f"  {p.name}: {p.stat().st_size} Б, {pcm.size // 2} фреймов")

    print("FLAC-фикстуры:")
    d44 = tone(44100)
    dump_flac("tone_44k1_16.flac", 44100, 16, d44)
    dump_flac("tone_44k1_24.flac", 44100, 24, d44)
    dump_flac("tone_44k1_16.ogg", 44100, 16, d44, fmt="OGG",
              ogg_src="tone_44k1_16.flac")  # Ogg-FLAC (ручной муксер)
    d22 = tone(22050)
    dump_flac("tone_22k05_16.flac", 22050, 16, d22)

    # Мусорный префикс: детектор НЕ должен выбрать FLAC (контроллер ждёт).
    junk = bytes((i * 37 + 11) & 0xFF for i in range(64))
    (FIX / "tone_44k1_16_junk.flac").write_bytes(junk + (FIX / "tone_44k1_16.flac").read_bytes())
    print("  tone_44k1_16_junk.flac: 64 Б мусора + валидный FLAC")

    # Повреждение в середине: терпимый пропуск должен дать PCM до/после.
    raw = bytearray((FIX / "tone_44k1_16.flac").read_bytes())
    mid = len(raw) // 2
    for i in range(mid, mid + 24):
        raw[i] ^= 0xFF
    (FIX / "tone_44k1_16_badmid.flac").write_bytes(bytes(raw))
    print(f"  tone_44k1_16_badmid.flac: 24 Б инвертированы на смещении {mid}")

    write_lengths_header(FIX / "expected_pcm.h", lengths)
    print(f"  expected_pcm.h: {len(lengths)} длин")
    return 0


if __name__ == "__main__":
    sys.exit(main())
