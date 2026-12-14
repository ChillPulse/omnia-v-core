#!/usr/bin/env python3
"""Генератор C-массива из Web-UI страницы.

Зачем не EMBED_FILES: у ESP-IDF и PlatformIO разные механизмы встраивания
файлов в образ. В PlatformIO на Windows сборка падала с

    Source '.pio\\build\\...\\omnia_ui.html.S' not found

то есть .S-файл, который IDF генерирует для EMBED_FILES, до компилятора
не доезжал. Обычный C-массив собирается везде одинаково: никаких .S,
никаких путей к ассетам — только сгенерированный .c в дереве исходников.

Рабочий процесс:
    python3 scripts/gen_web_assets.py            # обновить после правки HTML
    python3 scripts/gen_web_assets.py --check    # проверка (CI/тесты)

Если HTML изменён, а массив не пересобран, --check падает: страница в
прошивке не должна молча разъехаться с исходником.
"""

from __future__ import annotations

import argparse
import hashlib
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
HTML = ROOT / "src" / "esp32" / "web" / "omnia_ui.html"
OUT = ROOT / "src" / "esp32" / "web" / "omnia_ui_html.c"

BANNER = """/* АВТОГЕНЕРАЦИЯ — НЕ РЕДАКТИРОВАТЬ РУКАМИ.
 *
 * Источник: src/esp32/web/omnia_ui.html
 * Генератор: scripts/gen_web_assets.py
 *
 * Почему массив, а не EMBED_FILES: PlatformIO не доставляет .S-файл,
 * который IDF генерирует для EMBED_FILES (сборка падает на Windows).
 * C-массив собирается одинаково в idf.py и PlatformIO.
 */
"""


def render(html: bytes) -> str:
    # Reject corrupt source early rather than embedding a truncated/invalid UI.
    html.decode("utf-8", errors="strict")
    if not html or b"\0" in html:
        raise ValueError("Web UI must be non-empty UTF-8 without embedded NUL")
    lines = [
        BANNER,
        f'/* Source SHA-256: {hashlib.sha256(html).hexdigest()} */',
        '#include <stdint.h>',
        '',
        '/* Страница Web-UI. Длина без завершающего нуля: httpd_resp_send()',
        ' * получает точный размер, а \\0 в конце нужен только для отладки. */',
        'const uint8_t omnia_ui_html[] = {',
    ]

    row: list[str] = []
    for i, byte in enumerate(html):
        row.append(f"0x{byte:02X}")
        if len(row) == 16:
            lines.append("    " + ", ".join(row) + ",")
            row = []
        elif i == len(html) - 1:
            lines.append("    " + ", ".join(row) + ",")
    lines.append("    0x00,   /* завершающий ноль (не входит в omnia_ui_html_len) */")
    lines.append("};")
    lines.append("")
    lines.append(f"const uint32_t omnia_ui_html_len = {len(html)}U;")
    lines.append("")
    return "\n".join(lines)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--check",
        action="store_true",
        help="не писать файл, а только проверить, что он соответствует HTML",
    )
    args = parser.parse_args()

    if not HTML.is_file():
        print(f"нет исходника: {HTML}", file=sys.stderr)
        return 2

    html = HTML.read_bytes()
    expected = render(html)

    if args.check:
        if not OUT.is_file():
            print(f"нет сгенерированного файла: {OUT}", file=sys.stderr)
            return 1
        if OUT.read_text(encoding="utf-8") != expected:
            print(
                "omnia_ui_html.c устарел: HTML менялся без перегенерации.\n"
                "Выполните: python3 scripts/gen_web_assets.py",
                file=sys.stderr,
            )
            return 1
        print(f"Web-UI в порядке: {len(html)} байт, массив актуален")
        return 0

    OUT.write_text(expected, encoding="utf-8")
    print(f"{OUT.relative_to(ROOT)}: {len(html)} байт HTML -> {len(expected)} байт C")
    return 0


if __name__ == "__main__":
    sys.exit(main())
