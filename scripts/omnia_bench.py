#!/usr/bin/env python3
"""Стендовый UART-инструмент AT32. Только с отключённым усилителем и ESP32 UART.
Требуется pyserial; физический переходник UART только 3,3 В.
"""
import argparse
import binascii
from collections import deque
import struct
import sys
import time

SYNC = b'\x55\xaa'
MAX_PAYLOAD = 544


def frame(seq, command, payload=b''):
    body = struct.pack('<HBBB', len(payload), 0x21, seq, command) + payload
    return SYNC + body + struct.pack('<H', binascii.crc_hqx(body, 0xffff))


class Parser:
    def __init__(self):
        self.buffer = bytearray()

    def feed(self, data):
        self.buffer.extend(data)
        result = []
        while True:
            pos = self.buffer.find(SYNC)
            if pos < 0:
                self.buffer[:] = self.buffer[-1:] if self.buffer.endswith(SYNC[:1]) else b''
                break
            del self.buffer[:pos]
            if len(self.buffer) < 7:
                break
            size = int.from_bytes(self.buffer[2:4], 'little')
            if size > MAX_PAYLOAD or (self.buffer[4] >> 4) != 2:
                del self.buffer[0]
                continue
            total = 9 + size
            if len(self.buffer) < total:
                break
            candidate = self.buffer[:total]
            expected = int.from_bytes(candidate[-2:], 'little')
            if binascii.crc_hqx(candidate[2:-2], 0xffff) != expected:
                del self.buffer[0]
                continue
            result.append((candidate[5], candidate[6], candidate[4] & 0x0f, bytes(candidate[7:-2])))
            del self.buffer[:total]
        return result


class Link:
    def __init__(self, serial):
        self.serial, self.parser, self.seq = serial, Parser(), 0
        self.pending = deque(maxlen=64)

    def send(self, command, payload=b''):
        self.seq = (self.seq + 1) & 255
        self.serial.write(frame(self.seq, command, payload))
        return self.seq

    def wait(self, predicate, timeout=2.0):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            while self.pending:
                msg = self.pending.popleft()
                if predicate(*msg):
                    return msg
            self.pending.extend(self.parser.feed(self.serial.read(256)))
        raise TimeoutError('Нет ожидаемого ответа AT32. Проверьте питание, SRAM, TX/RX и скорость.')

    def command(self, cmd, payload=b''):
        seq = self.send(cmd, payload)
        _, _, flags, data = self.wait(
            lambda s, c, f, p: s == seq and c == 0x82 and len(p) == 2 and p[0] == cmd
            and f in (0x02, 0x04))
        if flags != 0x02 or data[1] != 0:
            raise RuntimeError('AT32 отклонил команду 0x%02X: флаги 0x%02X, статус %u' % (cmd, flags, data[1]))

    def status(self):
        return self.wait(lambda s, c, f, p: c == 0x80 and f == 0 and len(p) == 25, 4.0)[3]

    def info(self):
        seq = self.send(0x33)
        return self.wait(lambda s, c, f, p: s == seq and c == 0x85 and f == 0x02 and len(p) == 18)[3]


def stop_tone(link):
    """Best-effort MUTE and silence, attempting both even when one fails."""
    errors = []
    for cmd, payload in ((0x01, struct.pack('<HB', 25, 1)),
                         (0x05, struct.pack('<Bff', 0, 1000.0, -24.0))):
        try:
            link.command(cmd, payload)
        except Exception as exc:
            errors.append(str(exc))
    if errors:
        raise RuntimeError('Не удалось подтвердить MUTE/тишину: отключите питание! ' + '; '.join(errors))
    print('AT32 подтвердил MUTE и выбор тишины; физический XSMT проверьте прибором.')


def main():
    parser = argparse.ArgumentParser(description='Статус и тестовый тон AT32 без усилителя')
    parser.add_argument('--port', required=True, help='COM3 / /dev/ttyUSB0 — UART-адаптер 3,3 В')
    parser.add_argument('--tone', type=int, default=0, metavar='СЕК', help='Тон 1 кГц, от 1 до 30 секунд')
    parser.add_argument('--set-fs', type=int, default=0, choices=[44100, 48000], metavar='ЧАСТОТА',
                        help='Переключить Fs AT32 на 44100 или 48000 Гц (только при MUTE, без усилителя)')
    parser.add_argument('--tone-db', type=float, default=-24.0, metavar='dBFS',
                        help='Уровень внутреннего тона AT32, -96..-1 dBFS (по умолчанию -24)')
    parser.add_argument('--vol-db', type=float, default=-24.0, metavar='dB',
                        help='Громкость DSP на время тона, -96..0 dB (по умолчанию -24)')
    parser.add_argument('--no-amp', action='store_true', help='Подтверждаю: K2, усилитель и динамики физически отключены')
    args = parser.parse_args()
    if (args.tone or args.set_fs) and not args.no_amp:
        parser.error('--tone/--set-fs требует --no-amp и физически отключённый усилитель')
    if args.tone < 0 or args.tone > 30:
        parser.error('--tone должен быть в пределах 1..30 секунд')
    if not (-96.0 <= args.tone_db <= -1.0):
        parser.error('--tone-db должен быть в пределах -96..-1 dBFS (согласно policy AT32)')
    if not (-96.0 <= args.vol_db <= 0.0):
        parser.error('--vol-db должен быть в пределах -96..0 dB (согласно policy AT32)')
    try:
        import serial
    except ImportError:
        parser.error('Установите зависимость: python -m pip install pyserial')
    try:
        with serial.Serial(args.port, baudrate=921600, timeout=0.1, write_timeout=1) as port:
            link = Link(port)
            major, minor, patch, ext, ram, hz, jedec, flash = struct.unpack('<BBBBHIII', link.info())
            print('AT32 FW %d.%d.%d; SRAM %d KiB; SYSCLK %d Hz; SPI id 0x%06x' %
                  (major, minor, patch, ram, hz, jedec))
            st = link.status()
            print('Fs %d Hz; mute=%d; источник=%d; DC=%d; K2=%d; PB4 mode=%d' %
                  (int.from_bytes(st[:4], 'little'), st[6], st[8], st[13], st[23], st[24]))
            if st[13] or st[23]:
                raise RuntimeError('Обнаружена DC-авария или включён K2; тест запрещён')

            # MUTE перед любыми изменениями тракта (SET_FS и SET_I2S_SOURCE требуют muted=1 по политике AT32)
            link.command(0x01, struct.pack('<HB', 25, 1))

            if args.set_fs:
                link.command(0x04, struct.pack('<IB', args.set_fs, 32))
                print('Частота переключена на %d Гц' % args.set_fs)

            if args.tone:
                current_fs = args.set_fs or int.from_bytes(st[:4], 'little')
                print('Включаем тестовый тон (%.1f dBFS @ 1 кГц, Fs=%d Гц, громкость DSP %.1f dB); не подключать усилитель или динамики!'
                      % (args.tone_db, current_fs, args.vol_db))
                link.command(0x03, struct.pack('<fffH', args.vol_db, 0.0, 0.0, 40))
                link.command(0x05, struct.pack('<Bff', 3, 1000.0, args.tone_db))

            link.command(0x02, struct.pack('<HB', 35, 0))

            if args.tone:
                # Keepalive: сбрасываем UART Watchdog в AT32 каждые 500 мс,
                # иначе воспроизведение прерывается по таймауту молчания шины.
                deadline = time.monotonic() + args.tone
                next_ping = time.monotonic() + 0.5
                while time.monotonic() < deadline:
                    remaining = deadline - time.monotonic()
                    if remaining <= 0:
                        break
                    if time.monotonic() >= next_ping:
                        try:
                            link.command(0x34, b'')  # OMNIA_CMD_PING
                        except Exception:
                            pass
                        next_ping = time.monotonic() + 0.5
                    time.sleep(min(0.05, remaining))

            stop_tone(link)
    except (OSError, TimeoutError, RuntimeError, serial.SerialException) as exc:
        print('Ошибка: ' + str(exc), file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
