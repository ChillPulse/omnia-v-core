#!/usr/bin/env python3
"""Синхронизация сгенерированных ESP-IDF sdkconfig / sdkconfig.<PIOENV>
с sdkconfig.defaults.

Зачем: в ESP-IDF v5.x (kconfgen --config <sdkconfig> --defaults sdkconfig.defaults)
уже существующий сгенерированный sdkconfig (idf.py) или sdkconfig.esp32s3_omnia
(PlatformIO) имеет приоритет над sdkconfig.defaults. Поэтому при обновлении
репозитория без удаления старого sdkconfig новое значение
CONFIG_LWIP_TCP_WND_DEFAULT (закреплено 32768, WND_SCALE выключен,
CONFIG_LWIP_TCP_RCV_SCALE=0, CONFIG_LWIP_TCPIP_RECVMBOX_SIZE=64) молча
игнорировалось, и в собранной прошивке оставалось tcp rx win: 32768.

Скрипт вызывается из корневого CMakeLists.txt до project(omnia-v-core) (вне
сборки bootloader) и перед kconfgen синхронизирует все параметры из
sdkconfig.defaults в существующие файлы sdkconfig*.

Использование:
    python3 scripts/sync_esp32_sdkconfig.py [--defaults sdkconfig.defaults] [--check] [file ...]
"""
import argparse
import os
import re
import sys

DEFAULT_ASSIGN_RE = re.compile(r"^\s*(CONFIG_[A-Za-z0-9_]+)=(.*)\s*$")
UNSET_RE = re.compile(r"^\s*#\s*(CONFIG_[A-Za-z0-9_]+)\s+is\s+not\s+set\s*$")

# Закреплённое TCP-окно lwIP: эти значения фиксирует скрипт, а не только
# sdkconfig.defaults. Расхождение в defaults — ошибка сборки (rc=2), а не тихая
# подмена. CONFIG_LWIP_WND_SCALE должен быть выключен («is not set»).
PINNED_VALUES = {
    "CONFIG_LWIP_TCP_WND_DEFAULT": "32768",
    "CONFIG_LWIP_TCP_RCV_SCALE": "0",
}
PINNED_UNSET = ("CONFIG_LWIP_WND_SCALE",)


def parse_defaults(path):
    """Возвращает список (key, value) из sdkconfig.defaults в порядке объявления."""
    items = []
    seen = set()
    with open(path, "r", encoding="utf-8", errors="replace") as fh:
        for raw in fh:
            line = raw.strip()
            if not line or line.startswith("#"):
                continue
            m = DEFAULT_ASSIGN_RE.match(line)
            if not m:
                continue
            key, val = m.group(1), m.group(2).strip()
            if key not in seen:
                seen.add(key)
                items.append((key, val))
    return items


def sync_file(target_path, defaults_items, check_only=False):
    """Синхронизирует один существующий sdkconfig со списком (key, value).

    Возвращает список строк изменений (пустой список = файл уже синхронизирован
    либо не существует). В режиме check_only файл на диск не перезаписывается.
    """
    if not target_path or not os.path.isfile(target_path):
        return []

    with open(target_path, "r", encoding="utf-8", errors="replace", newline="") as fh:
        raw_text = fh.read()

    newline = "\r\n" if "\r\n" in raw_text else "\n"
    lines = raw_text.splitlines()
    defaults_map = dict(defaults_items)
    seen_keys = set()
    # PINNED_UNSET: сгенерированный sdkconfig не должен включать масштабирование окна.
    changes = []
    out_lines = []

    for line in lines:
        stripped = line.strip()
        m_assign = DEFAULT_ASSIGN_RE.match(stripped)
        if m_assign:
            key, old_val = m_assign.group(1), m_assign.group(2).strip()
            if key in PINNED_UNSET and old_val != "n":
                changes.append(f"{key}: {old_val} -> unset (pinned)")
                out_lines.append(f"# {key} is not set")
                continue
            if key in defaults_map:
                want_val = defaults_map[key]
                seen_keys.add(key)
                if old_val != want_val:
                    changes.append(f"{key}: {old_val} -> {want_val}")
                    out_lines.append(f"{key}={want_val}")
                    continue
            out_lines.append(line)
            continue

        m_unset = UNSET_RE.match(stripped)
        if m_unset:
            key = m_unset.group(1)
            if key in defaults_map:
                want_val = defaults_map[key]
                seen_keys.add(key)
                changes.append(f"{key}: unset -> {want_val}")
                out_lines.append(f"{key}={want_val}")
                continue
            out_lines.append(line)
            continue

        out_lines.append(line)

    missing = [(k, v) for k, v in defaults_items if k not in seen_keys]
    if missing:
        out_lines.append("# Synchronized from sdkconfig.defaults by sync_esp32_sdkconfig.py")
        for key, val in missing:
            changes.append(f"{key}: missing -> {val}")
            out_lines.append(f"{key}={val}")

    if changes and not check_only:
        new_text = newline.join(out_lines) + newline
        with open(target_path, "w", encoding="utf-8", newline="") as fh:
            fh.write(new_text)

    return changes


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--defaults",
        default="sdkconfig.defaults",
        help="путь к sdkconfig.defaults (по умолчанию: sdkconfig.defaults)",
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help="проверить расхождения без перезаписи (exit 1 при расхождении)",
    )
    parser.add_argument(
        "targets",
        nargs="*",
        default=["sdkconfig", "sdkconfig.esp32s3_omnia"],
        help="сгенерированные файлы sdkconfig для синхронизации",
    )
    args = parser.parse_args(argv)

    if not os.path.isfile(args.defaults):
        print(f"sync_esp32_sdkconfig: файл {args.defaults} не найден", file=sys.stderr)
        return 2

    defaults_items = parse_defaults(args.defaults)
    if not defaults_items:
        print(f"sync_esp32_sdkconfig: в {args.defaults} нет CONFIG_*-параметров", file=sys.stderr)
        return 2
    defaults_map = dict(defaults_items)
    for key, want in PINNED_VALUES.items():
        if defaults_map.get(key) != want:
            print(f"sync_esp32_sdkconfig: {key} в {args.defaults} должен быть {want}, "
                  f"сейчас {defaults_map.get(key)!r}", file=sys.stderr)
            return 2
    for key in PINNED_UNSET:
        if key in defaults_map:
            print(f"sync_esp32_sdkconfig: {key} закреплён как выключенный и не может быть "
                  f"задан в {args.defaults}", file=sys.stderr)
            return 2

    dirty_files = 0
    for target in args.targets:
        if not os.path.isfile(target):
            continue
        changes = sync_file(target, defaults_items, check_only=args.check)
        if changes:
            dirty_files += 1
            mode = "расхождения" if args.check else "синхронизирован"
            summary = ", ".join(changes[:6])
            if len(changes) > 6:
                summary += f" (+{len(changes) - 6})"
            print(f"sync_esp32_sdkconfig: {target} ({mode}): {summary}")

    if args.check and dirty_files > 0:
        return 1
    return 0


def _run_pio_pre(env):
    """Хук PlatformIO (pre:scripts/sync_esp32_sdkconfig.py): синхронизирует
    sdkconfig и sdkconfig.<PIOENV> с sdkconfig.defaults до запуска CMake/kconfgen."""
    project_dir = env.subst("$PROJECT_DIR")
    pioenv = env.subst("$PIOENV") or "esp32s3_omnia"
    defaults = os.path.join(project_dir, "sdkconfig.defaults")
    targets = [
        os.path.join(project_dir, "sdkconfig"),
        os.path.join(project_dir, f"sdkconfig.{pioenv}"),
    ]
    rc = main(["--defaults", defaults, *targets])
    if rc != 0:
        raise RuntimeError(f"sync_esp32_sdkconfig failed with code {rc}")


if "Import" in globals():
    try:
        Import("env")  # noqa: F821 - SCons injects Import/env in PlatformIO pre-scripts
    except Exception:
        pass
if "env" in globals():
    _run_pio_pre(env)  # noqa: F821
elif __name__ == "__main__":
    sys.exit(main())
