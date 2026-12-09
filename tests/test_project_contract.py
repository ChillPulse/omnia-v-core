"""Small consistency checks for the published configuration, not a board test."""
import pathlib
import hashlib
import re
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]


class ProjectContract(unittest.TestCase):
    def test_partitions_contiguous_and_spec_matches(self):
        entries = []
        for line in (ROOT / 'partitions.csv').read_text().splitlines():
            if not line.strip() or line.lstrip().startswith('#'):
                continue
            name, typ, subtype, offset, size, *_ = [x.strip() for x in line.split(',')]
            entries.append((name, typ, subtype, int(offset, 0), int(size, 0)))
        self.assertEqual(len(entries), 6)
        for a, b in zip(entries, entries[1:]):
            self.assertLessEqual(a[3] + a[4], b[3], f'{a[0]} overlaps {b[0]}')
        self.assertLessEqual(entries[-1][3] + entries[-1][4], 16 * 1024 * 1024)
        spec = (ROOT / 'docs/OMNIA_MASTER_SPEC_v2.0.md').read_text()
        for name, typ, subtype, offset, size in entries:
            row = next((line for line in spec.splitlines() if line.startswith(f'| {name} |')), None)
            self.assertIsNotNone(row, name)
            self.assertIn(f'{typ}/{subtype}', row)
            self.assertIn(f'0x{offset:06x}', row.lower())
            self.assertIn(f'0x{size:x}', row.lower())

    def test_declared_esp_pin_assignments_do_not_overlap(self):
        text = (ROOT / 'shared/omnia_pins.h').read_text()
        matches = re.findall(r'^#define\s+(OMNIA_ESP_\w+_GPIO)\s+(\d+)\b', text, re.M)
        pins = {}
        for name, raw in matches:
            pin = int(raw)
            self.assertNotIn(pin, pins, f'{name} conflicts with {pins.get(pin)}')
            self.assertFalse(26 <= pin <= 37, f'{name} conflicts with flash/PSRAM')
            # UART0 (43 TX / 44 RX) — заводской порт прошивки и логов, не занимать.
            self.assertNotIn(pin, (43, 44), f'{name} conflicts with UART0 console')
            pins[pin] = name
        # Обязательные функции, для которых пины должны быть назначены явно.
        for name in ('OMNIA_ESP_AT32_TX_GPIO', 'OMNIA_ESP_AT32_RX_GPIO',
                     'OMNIA_ESP_I2S_BCK_GPIO', 'OMNIA_ESP_I2S_DOUT_GPIO',
                     'OMNIA_ESP_I2S_WS_GPIO', 'OMNIA_ESP_IR_RX_GPIO',
                     'OMNIA_ESP_LCD_WR_GPIO', 'OMNIA_ESP_LCD_DC_GPIO',
                     'OMNIA_ESP_I2C_SDA_GPIO', 'OMNIA_ESP_I2C_SCL_GPIO'):
            self.assertIn(name, (n for n, _ in matches), name)
        # Шина данных LCD 8080-8P: непрерывный блок D0..D7.
        data = [pins[pin] for pin in range(9, 17)]
        self.assertEqual(data, [f'OMNIA_ESP_LCD_D{pin - 9}_GPIO' for pin in range(9, 17)])

    def test_lcd_driver_pin_macros_exist(self):
        """Драйвер LCD не должен использовать макросы, удалённые из omnia_pins.h."""
        pins = (ROOT / 'shared/omnia_pins.h').read_text()
        driver = (ROOT / 'src/esp32/lcd_st7789.c').read_text()
        defined = set(re.findall(r'^#define\s+(OMNIA_\w+)', pins, re.M))
        used = set(re.findall(r'\b(OMNIA_\w+)\b', driver))
        self.assertTrue(used, 'lcd_st7789.c не использует макросы пинов')
        missing = sorted(u for u in used if u not in defined)
        self.assertEqual(missing, [], f'в omnia_pins.h нет макросов: {missing}')

    def test_backlight_pwm_moved_off_pcf(self):
        """Подсветка на прямом GPIO17 через LEDC, SD_CS — на PCF8574T P4.

        Регресс, который этот тест ловит: вернуть BL на PCF (тогда яркость
        снова станет «вкл/выкл») или занять GPIO17 под SD_CS (тогда ШИМ
        потеряет пин и начнёт дёргать шину microSD).
        """
        pins = (ROOT / 'shared/omnia_pins.h').read_text()
        driver = (ROOT / 'src/esp32/lcd_st7789.c').read_text()

        self.assertIn('#define OMNIA_ESP_LCD_BL_PWM_GPIO       17', pins)
        self.assertIn('#define OMNIA_PCF8574T_PIN_SD_CS        4U', pins)
        # прямого SD_CS-пина больше нет — он на расширителе
        self.assertNotIn('OMNIA_ESP_SD_CS_GPIO', pins)

        # драйвер обязан использовать LEDC, а не PCF для яркости
        body = driver.split('esp_err_t omnia_lcd_set_backlight(uint8_t percent)', 1)[1].split('\n}', 1)[0]
        self.assertIn('ledc_set_duty', body)
        self.assertNotIn('pcf_set', body)
        # и отдавать текущее значение для Web-UI
        self.assertIn('omnia_lcd_get_backlight', driver)

    def test_web_exposes_backlight_api(self):
        """Ползунок яркости в Web-UI должен иметь рабочий эндпоинт."""
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        self.assertIn('"/api/backlight"', web)
        self.assertIn('omnia_lcd_set_backlight', web)
        self.assertIn('backlight', web)            # значение в /api/state (JSON-ключ)
        self.assertIn('api("/api/backlight"', ui)  # вызов из страницы

    def test_web_assets_are_plain_c_array(self):
        """Страница Web-UI — C-массив, а не EMBED_FILES.

        Регресс: EMBED_FILES генерирует .S-файл, который PlatformIO не доставляет
        до компилятора (сборка падала на Windows: "omnia_ui.html.S not found").
        """
        root_cmake = (ROOT / 'src/CMakeLists.txt').read_text()
        comp_cmake = (ROOT / 'src/esp32/CMakeLists.txt').read_text()
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()

        self.assertNotIn('EMBED_FILES', root_cmake)
        self.assertIn('esp32/web/omnia_ui_html.c', comp_cmake)
        # веб-слой берёт длину из константы, а не из символов _binary_*
        self.assertIn('omnia_ui_html_len', web)
        self.assertNotIn('_binary_omnia_ui', web)

    def test_only_existing_headers_in_esp32_include(self):
        """Все заголовки ESP32-части должны лежать в esp32/include/.

        Иначе PlatformIO теряет их при сборке из подкаталогов (web/):
        относительный путь «рядом с файлом» работает только для main.c.
        """
        sp = ROOT / 'src/esp32'
        stray = sorted(h.name for h in sp.glob('*.h'))
        self.assertEqual(stray, [], f'заголовки не в include/: {stray}')
        for name in ('lcd_st7789.h', 'omnia_tone.h', 'omnia_esp32.h'):
            self.assertTrue((sp / 'include' / name).is_file(), name)

    def test_wifi_disconnect_reason_logged_always(self):
        """reason из STA_DISCONNECTED пишется в лог при любой попытке.

        Регресс: лог был внутри if (state == STA_CONNECTED), поэтому провал
        первой попытки (неверный пароль/WPA3/канал) не оставлял следов.
        """
        src = (ROOT / 'src/esp32/web/omnia_wifi.c').read_text()
        self.assertIn('g_status.last_disconnect_reason = d->reason;', src)
        # лог не должен быть вложен в проверку «были подключены»
        block = src[src.index('case WIFI_EVENT_STA_DISCONNECTED'):]
        block = block[:block.index('case WIFI_EVENT_AP_START')]
        log_at = block.index('ESP_LOGW(TAG, "STA')
        guard_at = block.index('if (was_connected)')
        self.assertLess(log_at, guard_at, 'ESP_LOGW должен быть до любых условий')

    def test_wifi_ap_configured_after_fallback(self):
        """После перехода в APSTA обязательно вызывается configure_ap().

        Регресс: при старте в STA конфиг AP откладывался (ESP_ERR_WIFI_MODE),
        и после отката softAP поднимался без SSID — «OMNIA-SETUP» исчезала
        из списка сетей на телефоне.
        """
        src = (ROOT / 'src/esp32/web/omnia_wifi.c').read_text()
        for marker in ('case WIFI_EVENT_STA_DISCONNECTED', 'static void watchdog_cb'):
            start = src.index(marker)
            end = src.index('\n}\n', start)
            block = src[start:end]
            self.assertIn('WIFI_MODE_APSTA', block, marker)
            self.assertIn('configure_ap();', block,
                          f'{marker}: после set_mode(APSTA) нужен configure_ap()')

    def test_wifi_apply_defers_mode_switch(self):
        """Смена режима Wi-Fi откладывается, чтобы HTTP-ответ успел уйти.

        esp_wifi_set_mode() рвёт TCP-сокет запроса -> «httpd_sock_err:
        error in send : 113». Поэтому режим меняет таймер, а не сам apply().
        """
        src = (ROOT / 'src/esp32/web/omnia_wifi.c').read_text()
        self.assertIn('apply_timer_cb', src)
        self.assertIn('xTimerChangePeriod(g_apply_timer', src)
        self.assertIn('#define APPLY_DELAY_MS', src)
        # в теле omnia_wifi_apply не должно быть прямого set_mode
        start = src.index('esp_err_t omnia_wifi_apply')
        end = src.index('\n}\n', start)
        self.assertNotIn('esp_wifi_set_mode', src[start:end])

    def test_web_state_exposes_disconnect_reason(self):
        """В /api/state и /api/wifi есть last_disconnect_reason + текст."""
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        self.assertGreaterEqual(web.count('last_disconnect_reason'), 2)
        self.assertGreaterEqual(web.count('last_disconnect_text'), 2)
        # текст причины проходит через json_escape (кавычки/кириллица)
        self.assertIn('json_escape(reason_text, reason_json', web)

    def test_selected_stlink_upload_profile(self):
        text = (ROOT / 'platformio.ini').read_text()
        at32 = text.split('[env:at32f403_dsp]', 1)[1]
        self.assertRegex(at32, r'(?m)^upload_protocol\s*=\s*stlink\s*$')

    def test_unverified_automatic_sample_rate_switch_disabled(self):
        text = (ROOT / 'src/esp32/at32_bridge.c').read_text()
        body = text.split('esp_err_t omnia_at32_switch_sample_rate_atomic(', 1)[1].split('\n}', 1)[0]
        self.assertIn('return ESP_ERR_NOT_SUPPORTED;', body)
        self.assertNotIn('OMNIA_CMD_UNMUTE', body)
        self.assertNotIn('OMNIA_CMD_SET_FS', body)

    def test_original_spec_snapshot_and_nfs_target_retained(self):
        original = (ROOT / 'docs/reference/ORIGINAL_MASTER_6aa2707.md').read_bytes()
        self.assertEqual(hashlib.sha256(original).hexdigest(),
                         '1813ba41974c622afd6449bfce75778c46c58f3e1d3d486e2358f88445606538')
        current = (ROOT / 'docs/OMNIA_MASTER_SPEC_v2.0.md').read_text()
        self.assertIn('SMB / NFS', current)
        audit = (ROOT / 'docs/archive/REQUIREMENTS_AUDIT_RU.md').read_text()
        self.assertIn('AUD-002', audit)  # original 192 kHz remains explicitly unresolved

    def test_audit_preserves_source_specific_goals(self):
        spec = (ROOT / 'docs/OMNIA_MASTER_SPEC_v2.0.md').read_text()
        for requirement in ('FAT32 и exFAT', 'HE-AAC v1/v2', 'ALAC 16/44,1',
                            '15 пользовательских полос', '1.5 МиБ', 'NFS'):
            self.assertIn(requirement, spec)
        for part in (1, 2):
            matrix = (ROOT / f'docs/archive/REQUIREMENTS_MATRIX_PART{part}_RU.md').read_text()
            self.assertIn('Покрытие:', matrix)
            self.assertIn('не', matrix.lower())

    def test_project_github_board_reference_snapshots(self):
        snapshots = {
            'OMNIA_MASTER_GITHUB_MAIN_7ab8b0c.md': '32e430f226557dce731616d407bc5de58ab88d619bc9847948a15ae1a21e2661',
            'OMNIA_MASTER_GITHUB_WIP_ffc6859.md': '6226655b0381b24decb1e9110946de0ea73b3b4b090bdccbd30772c97bc1f2e1',
        }
        for name, expected in snapshots.items():
            data = (ROOT / 'docs/reference' / name).read_bytes()
            self.assertEqual(hashlib.sha256(data).hexdigest(), expected)
        boards = (ROOT / 'docs/BOARDS_FROM_GITHUB_RU.md').read_text()
        for name in snapshots:
            self.assertIn(name, boards)
        self.assertIn('не менять улучшенное ТЗ', boards)

    def test_legacy_and_deferred_default_off(self):
        text = (ROOT / 'src/at32/include/omnia_at32.h').read_text()
        for feature in ('BT', 'USB_DAC'):
            self.assertRegex(text, rf'#define\s+OMNIA_ENABLE_{feature}\s+0\b')
        storage = (ROOT / 'src/at32/spi_flash_sfdp.c').read_text()
        self.assertIn('#if 0', storage)
        self.assertIn('quarantined legacy implementation', storage)


if __name__ == '__main__':
    unittest.main()
