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

    def test_httpd_handler_limit_covers_all_routes(self):
        """max_uri_handlers >= числа маршрутов; лимит задан явно.

        Регресс (реальный баг на железе): HTTPD_DEFAULT_CONFIG() даёт 8 слотов,
        а маршрутов было 13. httpd_register_uri_handler() на лишних возвращал
        ESP_ERR_HTTPD_HANDLERS_FULL — молча, только строкой в логе. В результате
        MUTE, Fs, тон, источник и MCLK отдавали 404.
        """
        import re
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()

        # Считаем маршруты ровно так, как их видит компилятор: .uri = "..."
        routes = re.findall(r'\{\s*\.uri\s*=\s*"([^"]+)"', web)
        self.assertGreaterEqual(len(routes), 13, f'маршрутов найдено: {routes}')

        # Лимит должен быть задан явно и с запасом
        m = re.search(r'config\.max_uri_handlers\s*=\s*(\d+)', web)
        self.assertIsNotNone(m, 'max_uri_handlers должен задаваться явно, '
                                'а не оставаться 8 из HTTPD_DEFAULT_CONFIG()')
        limit = int(m.group(1))
        self.assertGreaterEqual(limit, len(routes),
                                f'лимит {limit} < числа маршрутов {len(routes)}')
        # Дефолт IDF (8) — ловушка; проверяем, что мы её обошли
        self.assertGreater(limit, 8)
        # И что сама ловушка реальна: маршрутов физически больше дефолта.
        # Если когда-нибудь маршрутов станет <= 8, этот тест напомнит снять
        # явную настройку лимита (или оставить её как страховку).
        self.assertGreater(len(routes), 8,
                           f'маршрутов {len(routes)}: лимит по умолчанию (8) '
                           'перестал быть узким местом — проверьте комментарий')

        # Контракт включает корневую страницу и оба метода radio API.
        self.assertRegex(web, r'\{\s*\.uri\s*=\s*"/"\s*,\s*\.method\s*=\s*HTTP_GET')
        self.assertEqual(sum(uri == '/api/radio' for uri in routes), 2,
                         'оба radio-маршрута (GET и POST) должны занимать слоты')
        radio_methods = re.findall(
            r'\{\s*\.uri\s*=\s*"/api/radio"\s*,\s*\.method\s*=\s*(HTTP_\w+)', web)
        self.assertCountEqual(radio_methods, ['HTTP_GET', 'HTTP_POST'])
        favorite_methods = re.findall(
            r'\{\s*\.uri\s*=\s*"/api/radio/favorites"\s*,\s*\.method\s*=\s*(HTTP_\w+)', web)
        self.assertCountEqual(favorite_methods, ['HTTP_GET', 'HTTP_POST'])

        # HTTPD занимает ещё 3 внутренних lwIP sockets сверх клиентского лимита.
        open_sockets = re.search(r'config\.max_open_sockets\s*=\s*(\d+)', web)
        lwip_sockets = re.search(r'^CONFIG_LWIP_MAX_SOCKETS=(\d+)$',
                                 (ROOT / 'sdkconfig.defaults').read_text(), re.MULTILINE)
        self.assertIsNotNone(open_sockets, 'HTTPD max_open_sockets должен быть явным')
        self.assertIsNotNone(lwip_sockets, 'lwIP socket limit должен быть задан явно')
        self.assertLessEqual(int(open_sockets.group(1)) + 3, int(lwip_sockets.group(1)),
                             'HTTPD требует max_open_sockets + 3 lwIP sockets')

        # Ошибка регистрации не должна молча проглатываться
        self.assertIn('registered != route_count', web)

    def test_radio_command_queue_bounded_wait_and_socket_reserve(self):
        """Подготовка к DLNA: постановка команд радио не ждёт мьютекс вечно,
        httpd оставляет 2 сокета запаса под будущий SSDP/mDNS/TLS-редиректы."""
        radio = (ROOT / 'src/esp32/web/omnia_radio.c').read_text(encoding='utf-8')
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text(encoding='utf-8')
        spec = (ROOT / 'docs/OMNIA_MASTER_SPEC_v2.0.md').read_text(encoding='utf-8')

        start = radio.index('static esp_err_t queue_command_ex(')
        body = radio[start:radio.index('\n}\n', start)]
        self.assertIn('xSemaphoreTake(s_submit_lock, pdMS_TO_TICKS(50)) != pdTRUE', body)
        self.assertIn('return ESP_ERR_TIMEOUT;', body)
        self.assertNotIn('portMAX_DELAY', body, 'queue_command_ex must not wait forever')
        # Занятость проверяется до изменения состояния: иначе часть полей окажется без команды.
        self.assertLess(body.index('ESP_ERR_TIMEOUT'), body.index('++s_submit_generation'))
        # Перезапись слота и генерация сохранены (поведение не меняется).
        self.assertIn('xQueueOverwrite(s_queue, &s_submit_command)', body)

        # STOP при занятости не теряется молча.
        self.assertIn('ESP_LOGW(TAG, "STOP не поставлен: %s"', radio)
        self.assertIn('ESP_LOGW(TAG, "soft STOP не поставлен: %s"', radio)

        # Бюджет сокетов: httpd(3) + клиенты + радио(1) + mDNS(1) + SSDP(1) и запас 2.
        open_sockets = int(re.search(r'config\.max_open_sockets\s*=\s*(\d+)', web).group(1))
        lwip = int(re.search(r'^CONFIG_LWIP_MAX_SOCKETS=(\d+)$',
                             (ROOT / 'sdkconfig.defaults').read_text(), re.MULTILINE).group(1))
        self.assertEqual(open_sockets, 8)
        self.assertEqual(lwip, 16, 'LWIP_MAX_SOCKETS не меняется этим PR')
        self.assertLessEqual(open_sockets + 3 + 1 + 1 + 1, lwip - 2,
                             'бюджет сокетов должен оставлять 2 сокета запаса')

        # Спецификация фиксирует принятые решения и новое имя ключа.
        self.assertIn('`dlna_en`', spec)
        self.assertNotIn('`dmr_en`', spec)
        self.assertIn('3 + 8 + 1 + 1 + 1 = 14', spec)
        self.assertIn('#### 5.4a.9.', spec)

    def test_every_fetch_path_has_a_route(self):
        """Каждый путь из fetch() в UI имеет зарегистрированный маршрут.

        Проверяет и сами пути, и HTTP-метод: GET/POST для одного URI — это два
        разных слота в таблице httpd.
        """
        import re
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()

        routes = re.findall(r'\{\s*\.uri\s*=\s*"([^"]+)"\s*,\s*\.method\s*=\s*(HTTP_\w+)', web)
        self.assertTrue(routes, 'маршруты не найдены')
        route_uris = {u for u, _ in routes}

        # Пути, которые страница дёргает: api("...") и send("...")
        used = set(re.findall(r'(?:api|send)\(\s*"(/[^"?]*)', ui))
        self.assertTrue(used, 'в UI не найдено вызовов api()/send()')

        missing = sorted(u for u in used if u not in route_uris)
        self.assertEqual(missing, [], f'UI дёргает пути без маршрута: {missing}')

        # GET-пути (опрос состояния) должны быть зарегистрированы как HTTP_GET
        gets = {u for u, mm in routes if mm == 'HTTP_GET'}
        for u in ('/api/state', '/api/wifi', '/api/wifi/scan'):
            self.assertIn(u, gets, f'{u} должен быть HTTP_GET')


    def test_radio_tls_bundle_and_task_stack_budget(self):
        """HTTPS streams attach the built-in CA bundle and keep decode off-stack."""
        radio = (ROOT / 'src/esp32/web/omnia_radio.c').read_text()
        sdkconfig = (ROOT / 'sdkconfig.defaults').read_text()
        self.assertIn('.crt_bundle_attach = esp_crt_bundle_attach', radio)
        self.assertIn('CONFIG_MBEDTLS_CERTIFICATE_BUNDLE=y', sdkconfig)
        self.assertRegex(radio, r'#define RADIO_NETWORK_TASK_STACK_BYTES\s+24576U')
        self.assertRegex(radio, r'#define RADIO_DECODER_TASK_STACK_BYTES\s+16384U')
        self.assertIn('RADIO_NETWORK_TASK_STACK_BYTES', radio)
        self.assertIn('EXT_RAM_BSS_ATTR static int16_t s_decoded[MINIMP3_MAX_SAMPLES_PER_FRAME];', radio)
        self.assertIn('#define MINIMP3_STATIC_SCRATCH', radio)
        self.assertIn('#define MINIMP3_STATIC_SCRATCH_ATTR EXT_RAM_BSS_ATTR', radio)
        self.assertIn('uint32_t generation;', radio)
        self.assertIn('s_worker.command.generation != s_submit_generation', radio)
        self.assertNotRegex(radio, r'int16_t\s+decoded\[MINIMP3_MAX_SAMPLES_PER_FRAME\]')
        self.assertIn('CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y', sdkconfig)
        self.assertIn('CONFIG_SPIRAM_USE_MALLOC=y', sdkconfig)
        self.assertIn('CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y', sdkconfig)
        self.assertIn('CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y', sdkconfig)
        self.assertNotIn('CONFIG_SPIRAM_USE_CAPS_ALLOC=y', sdkconfig)
        minimp3 = (ROOT / 'src/esp32/third_party/minimp3.h').read_text()
        self.assertIn('static MINIMP3_STATIC_SCRATCH_ATTR mp3dec_scratch_t s_mp3dec_scratch;', minimp3)

    def test_radio_first_data_guards_and_i2s_prerequisites(self):
        """Reject null HTTP events/ring locks before touching stream buffers."""
        radio = (ROOT / 'src/esp32/web/omnia_radio.c').read_text()
        audio = (ROOT / 'src/esp32/audio_i2s_slave.c').read_text()
        main = (ROOT / 'src/esp32/main.c').read_text()
        event = radio[radio.index('static esp_err_t http_event('):
                      radio.index('static bool extract_playlist_url(')]
        self.assertIn('if (!evt)', event)
        self.assertIn('(evt->data_len < 0 || (evt->data_len > 0 && !evt->data))', event)
        self.assertIn('evt->event_id != HTTP_EVENT_ON_FINISH', event)
        self.assertIn('!stream_active(s_worker.generation)', event)
        self.assertIn('process_response_body(', event)
        self.assertIn('omnia_radio_playlist_append(', radio)
        self.assertNotIn('memcpy(s_playlist +', event)
        self.assertIn('!g_ring_lock', audio)
        self.assertIn('!g_pools->pcm_ring', audio)
        self.assertIn('if (g_ring_lock && g_pools)', audio)
        self.assertLess(main.index('omnia_audio_i2s_init('), main.index('omnia_radio_init('))
        self.assertLess(main.index('omnia_radio_init('), main.index('omnia_web_start('))

    def test_radio_mvp_has_stream_pipeline_and_browser_controls(self):
        """Network Radio uses PSRAM MP3 buffering, HTTP APIs and browser-side discovery."""
        radio = (ROOT / 'src/esp32/web/omnia_radio.c').read_text()
        parser = (ROOT / 'src/esp32/web/omnia_radio_parser.c').read_text()
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        cmake = (ROOT / 'src/esp32/CMakeLists.txt').read_text()
        # Non-blocking session: open -> fetch_headers -> read loop, no perform().
        for token in ('esp_http_client_open', 'esp_http_client_fetch_headers',
                      'esp_http_client_read', 'esp_http_client_set_timeout_ms',
                      'MP3', 'OMNIA_CMD_SET_FS',
                      'omnia_audio_pcm_write', 'pools->compressed_ring',
                      'extract_playlist_url'):
            self.assertIn(token, radio)
        self.assertNotIn('esp_http_client_perform', radio)
        self.assertIn('icy-metaint', parser)
        self.assertIn('StreamTitle', parser)
        self.assertIn('EXT_RAM_BSS_ATTR static omnia_radio_parser_t s_parser;', radio)
        self.assertIn('EXT_RAM_BSS_ATTR static radio_worker_buffers_t s_worker;', radio)
        self.assertIn('radio_decoder_task', radio)
        self.assertIn('compressed_ring_write', radio)
        self.assertIn('OMNIA_COMPRESSED_RING_BYTES', radio)
        self.assertIn('esp32/web/omnia_radio_parser.c', cmake)
        self.assertIn('esp32/web/omnia_byte_ring.c', cmake)
        self.assertIn('esp32/omnia_pcm_prebuffer.c', cmake)
        self.assertIn('"/api/radio"', web)
        self.assertIn('esp32/web/omnia_radio.c', cmake)
        self.assertIn('esp_http_client', cmake)
        # §HLS: mp4-боксы/ADTS вынесены в omnia_hls_seg.c и покрыты
        # хост-тестом (три формы размера, raw pass-through, ADTS).
        self.assertIn('esp32/web/omnia_hls_seg.c', cmake)
        hls_run = (ROOT / 'tests/run_host_tests.sh').read_text()
        self.assertIn('test_hls_seg.c', hls_run)
        self.assertIn('src/esp32/web/omnia_hls_seg.c', hls_run)
        # §Часть3.1: каталог грузит браузер напрямую, порциями по 60 станций
        # с ротацией зеркал all/de1/…/es1 (лимит 250 больше не используется).
        self.assertIn('.api.radio-browser.info', ui)
        self.assertIn('"/json/stations/search?"', ui)
        self.assertIn('limit=60&offset=', ui)
        self.assertIn('hidebroken=true', ui)
        self.assertNotIn('limit=250', ui)
        # Тестовые пресеты убраны с главного экрана (приёмка Stage 1, Б4):
        # на первом экране остаются вкладки [ Поиск эфира ] / [ Плейлист ].
        self.assertNotIn('Radio Paradise', ui)
        self.assertNotIn('RADIO_PRESETS', ui)
        self.assertNotIn('radioRenderPresets', ui)
        self.assertNotIn('id="radioPresets"', ui)
        self.assertNotIn('Станции и треки', ui)
        favorites = (ROOT / 'src/esp32/web/omnia_radio_favorites.c').read_text()
        favorites_h = (ROOT / 'src/esp32/web/omnia_radio_favorites.h').read_text()
        store = (ROOT / 'src/esp32/web/omnia_radio_favorites_store.c').read_text()
        # Компактный плейлист: 1024 станции × 482 Б ≈ 0.5 МиБ статики
        # в Octal PSRAM (запас ~2.5–3.0 МиБ под будущий USB/SD-плейлист),
        # тело импорта 128 КиБ; без роста внутренней SRAM/NVS.
        self.assertIn('OMNIA_RADIO_FAVORITES_MAX         1024U', favorites_h)
        self.assertNotIn('OMNIA_RADIO_FAVORITES_MAX         2048U', favorites_h)
        self.assertNotIn('OMNIA_RADIO_FAVORITES_MAX          50U', favorites_h)
        self.assertIn('OMNIA_RADIO_FAVORITES_JSON_MAX      131072U', favorites_h)
        self.assertIn('OMNIA_RADIO_FAV_NAME_CAP             96U', favorites_h)
        self.assertIn('OMNIA_RADIO_FAV_URL_CAP             384U', favorites_h)
        # Рабочие буферы активного HTTP-запроса/редиректа не тронуты.
        parser_h = (ROOT / 'src/esp32/web/omnia_radio_parser.h').read_text()
        self.assertIn('#define OMNIA_RADIO_URL_CAP            1024U', parser_h)
        # Пакетный импорт: весь плейлист одним запросом, одна запись на Flash.
        self.assertIn('omnia_radio_favorites_parse_playlist', favorites)
        self.assertIn('"/api/radio/favorites/import"', web)
        self.assertIn('h_radio_favorites_import', web)
        self.assertIn('"/api/radio/favorites/import"', ui)
        self.assertIn('radioExport("m3u")', ui)
        self.assertIn('radioExport("json")', ui)
        self.assertIn('esp_vfs_spiffs_register', store)
        self.assertIn('.format_if_mount_failed = false', store)
        self.assertIn('storage_partition_is_erased()', store)
        self.assertIn('s_partition_probe[i] != 0xffU', store)
        self.assertIn('config.format_if_mount_failed = true', store)
        self.assertIn('spi_flash', (ROOT / 'src/esp32/CMakeLists.txt').read_text())
        self.assertIn('radio-favorites-0.bin', store)
        self.assertIn('radio-favorites-1.bin', store)
        self.assertIn('omnia_radio_favorites_parse_request', favorites)
        self.assertIn('radioControl("pause")', ui)
        self.assertIn('radioControl("resume")', ui)
        self.assertIn('radioControl("stop")', ui)
        # Инлайн-станций с url:"https://…" в JS не осталось (пресеты убраны):
        # каталог приходит только из Radio Browser/плейлиста.
        self.assertEqual(ui.count('url:"https://'), 0)

    def test_flagship_lufs_drag_drop_and_service_toggles(self):
        """Флагманский UX-пакет: панель диагностики, колесо громкости,
        плейлист 1024, drag-and-drop, пальцевые скроллбары и
        LUFS-автоуровень (−18 LUFS, медиана 3×1.5 с, trim ±12 дБ)."""
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        radio = (ROOT / 'src/esp32/web/omnia_radio.c').read_text()
        favorites_h = (ROOT / 'src/esp32/web/omnia_radio_favorites.h').read_text()
        favorites = (ROOT / 'src/esp32/web/omnia_radio_favorites.c').read_text()
        store = (ROOT / 'src/esp32/web/omnia_radio_favorites_store.c').read_text()
        lufs_h = (ROOT / 'src/esp32/web/omnia_lufs.h').read_text()
        limits = (ROOT / 'shared/omnia_limits.h').read_text()
        policy = (ROOT / 'src/at32/include/omnia_control_policy.h').read_text()
        run_sh = (ROOT / 'tests/run_host_tests.sh').read_text()

        # 1) Панель «Диагностика»: тумблер, по умолчанию свёрнута, состояние
        #    в localStorage; renderDiag не пишет в DOM, пока панель выключена.
        self.assertIn('id="diagPanelSw"', ui)
        self.assertIn('id="diagPanel" hidden', ui)
        self.assertIn('localStorage.getItem("omnia.diagPanel")', ui)
        self.assertIn('localStorage.setItem("omnia.diagPanel"', ui)
        self.assertIn('if (!diagPanelOn) return;', ui)
        self.assertIn('panel.hidden = !diagPanelOn', ui)

        # 2) Колесо громкости: passive:false, ровно ±0.5 дБ, тот же
        #    NVS-путь (oninput), контейнер не удваивает шаг ползунка.
        self.assertIn('addEventListener("wheel", volumeWheelStep, {passive:false})', ui)
        self.assertIn('deltaY < 0 ? 0.5 : -0.5', ui)
        self.assertIn('input.oninput({target: input})', ui)
        self.assertIn('if (e.target && e.target.id === "vol") return;', ui)

        # 3) Плейлист 1024 в Octal PSRAM, импорт/экспорт JSON/M3U/CSV цел.
        self.assertIn('OMNIA_RADIO_FAVORITES_MAX         1024U', favorites_h)
        self.assertIn('Плейлист · до 1024 станций', ui)
        self.assertIn('radioExport("m3u")', ui)
        self.assertIn('radioExport("json")', ui)
        self.assertIn('radioExport("csv")', ui)
        self.assertIn('"/api/radio/favorites/import"', web)

        # 4) Drag-and-drop: pointerdown/pointermove/pointerup (mouse+touch),
        #    ручка ⋮⋮ слева, touch-action:none, команда move + автосохранение;
        #    «Нумерация строк» — localStorage + моноширинный префикс.
        self.assertIn('radioDragStart(event, station, row)', ui)
        self.assertIn('document.addEventListener("pointermove", radioDragMove', ui)
        self.assertIn('document.addEventListener("pointerup", radioDragEnd', ui)
        # §Ревизия: ручка ⋮⋮ удалена — drag стартует с карточки по долгому
        # удержанию (radioRowPressBind), порог 220 мс / 8 px.
        self.assertIn('function radioRowPressBind(', ui)
        self.assertIn('let timer = null, sx = 0, sy = 0', ui)
        self.assertIn('touch-action:none', ui)
        self.assertIn('action:"move", url:station.url, before:beforeUrl', ui)
        self.assertIn('id="radioNumSw"', ui)
        self.assertIn('localStorage.setItem("omnia.num"', ui)
        self.assertIn('font-family:ui-monospace', ui)
        self.assertIn('radioNumbering ? (idx + 1) + ". "', ui)

        # 5) Скроллбары 12 px: webkit + scrollbar-width:auto, контрастный
        #    бегунок — обе CSS-секции (страница и список станций).
        self.assertGreaterEqual(ui.count('::-webkit-scrollbar{width:12px;height:12px}'), 2)
        self.assertIn('scrollbar-width:auto', ui)
        self.assertIn('.radio-scroll{', ui)

        # 6) LUFS: заголовок-метер (цель −18.0, окно 1.5 с, ±12 дБ),
        #    3 окна → медиана → trim; итог на AT32 через replaygain.
        self.assertIn('OMNIA_LUFS_TARGET_DB', lufs_h)
        self.assertIn('(-18.0f)', lufs_h)
        self.assertIn('OMNIA_LUFS_WINDOW_SEC', lufs_h)
        self.assertIn('1.5f', lufs_h)
        self.assertIn('OMNIA_LUFS_TRIM_MIN_HALF', lufs_h)
        self.assertIn('OMNIA_LUFS_TRIM_MAX_HALF', lufs_h)
        self.assertIn('omnia_lufs_median3', lufs_h)
        self.assertIn('omnia_lufs_replaygain_db', lufs_h)
        self.assertIn('win_count >= 3U', radio)
        self.assertIn('omnia_lufs_median3(s_lufs_values[0]', radio)
        self.assertIn('lufs_session_start(native_hz, generation)', radio)
        self.assertIn('lufs_deactivate()', radio)
        self.assertIn('RADIO_NVS_LUFS_EN', radio)
        self.assertIn('int8_t lufs_trim_half_db', favorites_h)
        self.assertIn('store_set_trim', store)
        self.assertIn('radio-lufs-0.bin', store)
        self.assertIn('radio-lufs-1.bin', store)
        self.assertIn('RADIO_FAVORITES_VERSION 2U', store)  # список остаётся v2
        self.assertIn('omnia_lufs_replaygain_db', web)
        self.assertIn('v.replaygain_db = omnia_lufs_replaygain_db', web)
        self.assertIn('v->replaygain_db <= 12.0f', policy)
        self.assertIn('OMNIA_REGAIN_MAX_DB', limits)
        self.assertIn('12.0f', limits[limits.index('OMNIA_REGAIN_MAX_DB'):])

        # API: пара GET/POST /api/radio/lufs + лёгкий ?url= и move/lufs.
        self.assertIn('"/api/radio/lufs"', ui)
        self.assertIn('.uri = "/api/radio/lufs",  .method = HTTP_GET', web)
        self.assertIn('.uri = "/api/radio/lufs",  .method = HTTP_POST', web)
        self.assertIn('strcmp(request.action, "move")', web)
        self.assertIn('strcmp(request.action, "lufs")', web)
        self.assertIn('radio_favorites_send_one', web)
        self.assertIn(r'\"lufs\":%d', web)
        self.assertIn('request->action, "lufs"', favorites)
        self.assertIn('request->action, "move"', favorites)

        # UI: тумблер, бейдж+сброс, автоскан с прогрессом и авто-включением.
        self.assertIn('id="radioLufsSw"', ui)
        self.assertIn('id="radioLufsScan"', ui)
        self.assertIn('id="lufsBadge"', ui)
        self.assertIn('id="lufsReset"', ui)
        self.assertIn('Остановить проверку (" + st.done', ui)
        self.assertIn('api("/api/radio/lufs", {enabled:true})', ui)
        # Сброс калибровки шлёт маркер INT8_MAX (127) — «не откалибрована».
        self.assertIn('action:"lufs", url:url, trim:127', ui)

        # Хост-тест метера зарегистрирован в общем прогоне.
        self.assertIn('tests/test_lufs_trim.c', run_sh)

    def test_favorites_ext_ram_bss_and_lufs_channels_hotfix(self):
        """Хотфикс внутренней SRAM и формулы BS.1770 (PR после #57):
        1) единственная копия omnia_radio_favorites_t и крупные буферы
           избранного — строго EXT_RAM_BSS_ATTR (Octal PSRAM) под
           мьютексом store; рабочая дубль-копия s_radio_favorites_work
           удалена, массива на 2048 станций больше нет;
        2) LUFS-метер хранит число каналов и делит sumsq на
           fed_frames × channels (ITU-R BS.1770) — без завышения
           стерео-уровня на 10·log10(2) = +3.01 дБ;
        3) CI проверяет линковку/map-файл (scripts/check_esp32_map.py):
           .dram0.bss в бюджете уровня PR #56, .ext_ram.bss ≤ 2.2 МБ.
        """
        store = (ROOT / 'src/esp32/web/omnia_radio_favorites_store.c').read_text()
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        radio = (ROOT / 'src/esp32/web/omnia_radio.c').read_text()
        lufs_h = (ROOT / 'src/esp32/web/omnia_lufs.h').read_text()
        lufs_test = (ROOT / 'tests/test_lufs_trim.c').read_text()
        workflow = (ROOT / '.github/workflows/build.yml').read_text()
        checker = (ROOT / 'scripts/check_esp32_map.py').read_text()

        # 1) Хранилище избранного и тело импорта — в PSRAM; рабочая
        # дубль-копия s_radio_favorites_work удалена: единственный список
        # живёт в store, правки/импорт/JSON идут по нему под мьютексом.
        store_h = (ROOT / 'src/esp32/web/omnia_radio_favorites_store.h').read_text()
        self.assertIn(
            'EXT_RAM_BSS_ATTR static omnia_radio_favorites_t s_favorites;',
            store)
        self.assertNotIn('omnia_radio_favorites_t s_radio_favorites_work', web)
        self.assertIn(
            'EXT_RAM_BSS_ATTR static char s_radio_favorites_post_body'
            '[OMNIA_RADIO_FAVORITES_JSON_MAX + 1U];', web)
        # Рекурсивный мьютекс store (httpd-задача против декодера) и
        # откат RAM-копии из активного слота после сбоя разбора.
        self.assertIn('void omnia_radio_favorites_store_lock(void);', store_h)
        self.assertIn('esp_err_t omnia_radio_favorites_store_reload(void);', store_h)
        self.assertIn('xSemaphoreCreateRecursiveMutexStatic', store)
        self.assertIn('omnia_radio_favorites_store_lock();', web)
        self.assertIn('omnia_radio_favorites_store_reload();', web)
        # Ни один файловый экземпляр списка в src/esp32 не может остаться
        # в обычной .bss: объявление без атрибута на той же строке — фейл.
        decl = re.compile(r'\bomnia_radio_favorites_t\s+\w+\s*;')
        sources = list((ROOT / 'src/esp32').rglob('*.c')) + \
            list((ROOT / 'src/esp32').rglob('*.cpp'))
        for path in sources:
            for number, line in enumerate(path.read_text().splitlines(), 1):
                if decl.search(line) and 'EXT_RAM_BSS_ATTR' not in line:
                    self.fail(f'{path}:{number}: omnia_radio_favorites_t '
                              f'без EXT_RAM_BSS_ATTR: {line.strip()}')
        # Крупная статика радио/LUFS-состояния — тоже PSRAM (примеры).
        self.assertIn('EXT_RAM_BSS_ATTR static omnia_lufs_meter_t '
                      's_lufs_meter;', radio)
        self.assertIn('EXT_RAM_BSS_ATTR static radio_worker_buffers_t '
                      's_worker;', radio)
        # Массивы > 256 Б в src/esp32 без атрибута не остаются: буфер
        # приёмника RMT (80 × 4 Б = 320 Б) — приём без DMA, ISR-копия.
        ir = (ROOT / 'src/esp32/ir_receiver.c').read_text()
        self.assertIn('EXT_RAM_BSS_ATTR static rmt_symbol_word_t '
                      'ir_symbols[80];', ir)

        # 2) BS.1770: каналы хранятся в метере, mean_sq = sumsq/(fed×ch).
        self.assertIn('uint8_t  channels;', lufs_h)
        self.assertIn('m->channels = (uint8_t)channels;', lufs_h)
        self.assertIn('(double)m->fed_frames * ch', lufs_h)
        # Хост-тест обновлён под новую формулу: стерео-векторы с учётом
        # каналов и явная проверка запомненного channels == 2.
        self.assertIn('m.channels = 2U;', lufs_test)
        self.assertIn('-6.7116', lufs_test)
        self.assertIn('assert(m.channels == 2U);', lufs_test)

        # 3) CI: карта линковки проверяется после сборки ESP32-прошивки.
        self.assertIn('scripts/check_esp32_map.py', workflow)
        self.assertIn('python3 scripts/check_esp32_map.py build', workflow)
        self.assertIn('DRAM0_BSS_BUDGET', checker)
        self.assertIn('EXT_RAM_BSS_MAX', checker)
        self.assertNotIn('EXT_RAM_BSS_MIN', checker)
        self.assertIn('"s_favorites"', checker)
        self.assertNotIn('"s_radio_favorites_work"', checker)
        # Локация символов — по .symtab ELF (GNU ld map не печатает
        # статику): скрипт парсит ELF без сторонних зависимостей.
        self.assertIn('def parse_elf', checker)
        self.assertIn('SHT_SYMTAB', checker)

    def test_radio_pipeline_decouples_http_decode_and_rebuffers_after_underrun(self):
        radio = (ROOT / 'src/esp32/web/omnia_radio.c').read_text()
        audio = (ROOT / 'src/esp32/audio_i2s_slave.c').read_text()
        prebuffer = (ROOT / 'src/esp32/omnia_pcm_prebuffer.c').read_text()
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        main = (ROOT / 'src/esp32/main.c').read_text()
        pools = (ROOT / 'src/esp32/include/omnia_esp32.h').read_text()
        event = radio[radio.index('static esp_err_t http_event('):
                      radio.index('static bool extract_playlist_url(')]
        audio_path = radio[radio.index('static bool audio_bytes('):
                           radio.index('static esp_err_t http_event(')]

        self.assertIn('process_response_body(', event)
        self.assertIn('audio_stream_bytes', audio_path)
        self.assertIn('compressed_ring_write', audio_path)
        self.assertNotIn('mp3dec_decode_frame', event)
        self.assertNotIn('decode_available', event)
        # Изоляция ядер (стабилизация 24/7, живой стенд IDLE0 TWDT):
        # decode возвращён на Core 1 рядом с I2S-feeder'ом (prio 22 > 7 —
        # feeder главнее); radio_task (TLS/сеть) и Wi-Fi остаются на Core 0.
        self.assertIn('xTaskCreateStaticPinnedToCore(', radio)
        self.assertIn('radio_decoder_task, "omnia_decode"', radio)
        self.assertIn('radio_task, "omnia_radio"', radio)
        self.assertIn('&s_decoder_tcb, 1)', radio)
        self.assertNotIn('&s_decoder_tcb, 0)', radio)
        self.assertIn('&s_radio_tcb, 0))', radio)
        self.assertIn('omnia_audio_pcm_stream_reset(false)', radio)
        self.assertIn('pools->compressed_size < OMNIA_COMPRESSED_RING_BYTES', radio)
        self.assertIn('pools->pcm_size < OMNIA_PCM_RING_BYTES', radio)
        self.assertIn('OMNIA_COMPRESSED_RING_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT', main)
        self.assertIn('OMNIA_PCM_RING_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT', main)
        self.assertIn('#define OMNIA_COMPRESSED_RING_BYTES     (1536U * 1024U)', pools)
        self.assertIn('#define OMNIA_PCM_RING_BYTES            (2560U * 1024U)', pools)
        self.assertIn('omnia_pcm_prebuffer_try_start', audio)
        self.assertIn('omnia_pcm_prebuffer_note_underrun', audio)
        self.assertRegex((ROOT / 'src/esp32/include/omnia_pcm_prebuffer.h').read_text(),
                         r'OMNIA_PCM_PREBUFFER_MIN_MS\s+600U')
        self.assertRegex((ROOT / 'src/esp32/include/omnia_pcm_prebuffer.h').read_text(),
                         r'OMNIA_PCM_PREBUFFER_DEFAULT_MS\s+1500U')
        self.assertRegex((ROOT / 'src/esp32/include/omnia_pcm_prebuffer.h').read_text(),
                         r'OMNIA_PCM_PREBUFFER_MAX_MS\s+2500U')
        self.assertIn('EXT_RAM_BSS_ATTR static radio_get_workspace_t', web)
        self.assertIn('EXT_RAM_BSS_ATTR static char s_wifi_scan_response[3072]', web)
        self.assertIn('MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT', audio)

    def test_static_websocket_context_is_never_freed_by_httpd(self):
        """Static sess_ctx markers must override httpd's default free()."""
        ws = (ROOT / 'src/esp32/web/omnia_ws.c').read_text()
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()

        self.assertIn('static void noop_free_ctx(void *ctx)', ws)
        self.assertIn('req->sess_ctx = &s_ws_session_marker;', ws)
        self.assertIn('req->free_ctx = noop_free_ctx;', ws)
        self.assertEqual(ws.count('req->sess_ctx ='), 1)
        self.assertIn('.user_ctx = NULL', web)
        self.assertIn('.user_ctx = NULL', ws + web)
        self.assertIn('config.global_user_ctx  = NULL', web)

    def test_radio_manual_redirect_autoheal_and_monitor_decoder(self):
        """Redirect TLS lifetimes, background retries and radio states are bounded."""
        radio = (ROOT / 'src/esp32/web/omnia_radio.c').read_text()
        parser_h = (ROOT / 'src/esp32/web/omnia_radio_parser.h').read_text()
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        platformio = (ROOT / 'platformio.ini').read_text()
        event = radio[radio.index('static esp_err_t http_event('):
                      radio.index('static bool extract_playlist_url(')]
        run = radio[radio.index('static void run_station('):
                    radio.index('static void radio_task(')]

        self.assertIn('.disable_auto_redirect = true', run)
        for status in ('301', '302', '307', '308'):
            self.assertIn(f'status == {status}', radio)
        self.assertIn('RADIO_MAX_REDIRECT_HOPS        12U', radio)
        self.assertIn('RADIO_AUTO_HEAL_MAX_RETRIES    5U', radio)
        self.assertIn('RADIO_AUTO_HEAL_DELAY_MS       500U', radio)
        # Неблокирующая сессия: open -> fetch_headers -> read; cleanup строго
        # после тела ответа и до решения о редиректе (TLS-сессия закрыта до
        # создания нового клиента для Location).
        open_at = run.index('esp_http_client_open(client, 0)')
        cleanup_at = run.index('esp_http_client_cleanup(client)', open_at)
        self.assertLess(open_at, cleanup_at)
        self.assertLess(run.index('esp_http_client_fetch_headers(client)'), cleanup_at)
        self.assertLess(run.index('esp_http_client_read('), cleanup_at)
        self.assertLess(cleanup_at, run.index('if (http_status_is_redirect(status))'))
        self.assertIn('compressed_ring_reopen(generation)', radio)
        self.assertIn('if (!autoheal_wait(cmd->generation, &reconnect_retries', run)
        self.assertNotIn('omnia_audio_pcm_stream_reset', run)
        self.assertNotIn('store_error("сетевая ошибка потока")', run)
        self.assertNotIn('set_state(OMNIA_RADIO_BUFFERING', event)
        self.assertIn('set_state(paused ? OMNIA_RADIO_PAUSED : OMNIA_RADIO_PLAYING, "")', radio)
        self.assertIn('OMNIA_RADIO_URL_CAP            1024U', parser_h)
        self.assertIn('char url[OMNIA_RADIO_URL_CAP], station[OMNIA_RADIO_STATION_CAP]', web)
        self.assertIn('s_radio_post_body[OMNIA_WEB_RADIO_POST_BODY_CAP]', web)
        # Два экранированных URL (§7.2) не влезали в 6144.
        self.assertIn('char body[8192]', web)
        self.assertRegex(platformio,
                         r'(?m)^monitor_filters\s*=\s*default,\s*esp32_exception_decoder\s*$')

    def test_radio_switch_cooperative_exit_and_gates_i2s_until_mp3_lock(self):
        """Смена станции/STOP: сетевая задача сама выходит из read-цикла и сама
        уничтожает HTTP-клиент. Кросс-поточные cancel/close запрещены — именно
        они давали tlsf_free: block already marked as free при переключении.
        """
        radio = (ROOT / 'src/esp32/web/omnia_radio.c').read_text()
        header = (ROOT / 'src/esp32/web/omnia_radio.h').read_text()
        audio = (ROOT / 'src/esp32/audio_i2s_slave.c').read_text()
        pcm_gate = (ROOT / 'src/esp32/omnia_pcm_prebuffer.c').read_text()
        pcm_header = (ROOT / 'src/esp32/include/omnia_pcm_prebuffer.h').read_text()

        # Гонку двойного free убрали насовсем: никаких cancel/close из чужих
        # потоков и никаких ссылок на активный клиент. Единственный вызов
        # esp_http_client_close(client) разрешён внутри самой сетевой задачи
        # (radio_http_get) перед cleanup() при 10-с live REBUF stall.
        self.assertNotIn('esp_http_client_cancel_request', radio)
        self.assertEqual(radio.count('esp_http_client_close('), 1)
        self.assertIn('if (rebuf_stuck_reconnect) {', radio)
        self.assertIn('(void)esp_http_client_close(client);', radio)
        self.assertNotIn('cancel_active_http_client', radio)
        self.assertNotIn('s_http_cancel_users', radio)
        self.assertNotIn('s_active_http_client', radio)
        self.assertNotIn('esp_http_client_perform', radio)
        record_error = radio[radio.index('static bool record_stream_error('):
                             radio.index('static void fail_stream(')]
        fail_stream = radio[radio.index('static void fail_stream('):
                           radio.index('/* The mailbox item')]
        self.assertIn('s_stream_generation == generation', record_error)
        self.assertIn('omnia_audio_pcm_stream_reset(false)', record_error)
        self.assertIn('record_stream_error(generation, message)', fail_stream)
        # Кооперативный выход: каждый виток чтения ограничен таймаутом 1000 мс
        # (при сохранённых 10 с start-watchdog и 8 с stall-watchdog) и проверяет
        # поколение потока (смена станции/STOP видны за один виток).
        self.assertIn('RADIO_HTTP_READ_TIMEOUT_MS     1000U', radio)
        self.assertIn('esp_http_client_set_timeout_ms(', radio)
        run = radio[radio.index('static void run_station('):
                    radio.index('static void radio_task(')]
        session = run[run.index('esp_http_client_open(client, 0)'):
                      run.index('esp_http_client_cleanup(client)')]
        self.assertIn('stream_active(cmd->generation)', session)
        self.assertIn('ESP_ERR_HTTP_EAGAIN', session)
        self.assertIn('esp_http_client_fetch_headers(client)', session)
        self.assertIn('esp_http_client_read(', session)
        # cleanup() — единственный владелец (сетевая задача), и только в ней.
        queue = radio[radio.index('static esp_err_t queue_command_ex('):
                      radio.index('static void update_title(')]
        self.assertNotIn('esp_http_client_cleanup', queue)
        self.assertNotIn('esp_http_client', queue)
        decoder = radio[radio.index('static void radio_decoder_task('):
                       radio.index('static bool audio_bytes(')]
        self.assertNotIn('esp_http_client', decoder)
        self.assertIn('RADIO_HTTP_SOCKET_RCVTIMEO_MS  OMNIA_RADIO_SOCKET_RCVTIMEO_MAX_MS', radio)
        self.assertIn('RADIO_HTTP_TIMEOUT_MS          RADIO_HTTP_SOCKET_RCVTIMEO_MS', radio)
        self.assertIn('RADIO_HTTP_BUFFER_BYTES        16384', radio)
        self.assertIn('if (content_type_is_unsupported(s_parser.content_type, s_worker.url))', radio)
        # Gate пропускает FLAC/AAC/Opus/Vorbis/Ogg и прогрессивные M4A/MP4, режет прочее video/.
        self.assertIn('text_contains_ci(content_type, "flac")', radio)
        self.assertIn('text_contains_ci(content_type, "aac")', radio)
        self.assertIn('text_contains_ci(content_type, "opus")', radio)
        self.assertIn('text_contains_ci(content_type, "vorbis")', radio)
        self.assertIn('text_contains_ci(content_type, "mp4")', radio)
        self.assertIn('text_contains_ci(content_type, "m4a")', radio)
        self.assertIn('text_starts_ci(content_type, "video/")', radio)
        self.assertIn('omnia_at32_get_recent_status(&before, RADIO_AT32_STATUS_MAX_AGE_MS)', radio)
        self.assertIn('.timeout_ms = (int)RADIO_HTTP_SOCKET_RCVTIMEO_MS', radio)
        self.assertIn('.buffer_size = RADIO_HTTP_BUFFER_BYTES', radio)
        self.assertIn('omnia_audio_pcm_stream_reset(false)', queue)
        pcm_writer = radio[radio.index('static void write_decoded_pcm('):
                          radio.index('static void radio_decoder_task(')]
        self.assertIn('set_audio_rate(hz)', pcm_writer)
        self.assertIn('(samples > 0 && !frame_header_seen)', decoder)
        # FLAC/AAC/Opus/Vorbis идут через push-ABI плагин, MP3 — minimp3.
        self.assertIn('session_is_plugin(s_session_codec)', decoder)
        self.assertIn('s_plugin_ops->decode_chunk(', decoder)
        self.assertIn('write_pcm_s32(', decoder)
        self.assertLess(pcm_writer.index('set_audio_rate(hz)'),
                        pcm_writer.index('omnia_audio_pcm_stream_reset(true)'))
        network = radio[radio.index('static void radio_task('):
                       radio.index('esp_err_t omnia_radio_init(')]
        self.assertNotIn('omnia_audio_pcm_stream_reset(true)', network)
        for field in ('codec[8]', 'bitrate_kbps', 'sample_rate_hz', 'content_type'):
            self.assertIn(field, header)
        self.assertRegex(pcm_header, r'OMNIA_PCM_PREBUFFER_MAX_MS\s+2500U')
        pop = audio[audio.index('static size_t pcm_ring_pop('):
                   audio.index('size_t omnia_audio_pcm_write(')]
        # Частичное чтение при открытом гейте (пакет стабилизации эфира):
        # кольцо отдаёт всё есть, без сохранения кадров «до полного блока».
        self.assertIn('const size_t to_read = (avail_frames < max_frames) ? '
                      'avail_frames', pop)
        self.assertIn('if (avail_frames == 0U)', pop)
        self.assertIn('omnia_pcm_prebuffer_note_underrun(&g_pcm_prebuffer);', pop)
        self.assertIn('return 0U;', pop)
        self.assertIn('OMNIA_PCM_PREBUFFER_STEP_MS', pcm_gate)
        self.assertIn('s_state.bitrate_kbps', radio)
        self.assertIn('s_state.sample_rate_hz', radio)
        # Stage-2: стартовый watchdog (кап10 с/окно 6 с) проверяется на каждой
        # итерации ДОжога мусора — сплошной поток битых байтов не обходит лимит.
        timeout_guard = decoder.index('omnia_start_wd_tick')
        no_sync_discard = decoder.index('available > RADIO_MP3_SYNC_RETAIN_BYTES')
        self.assertLess(timeout_guard, no_sync_discard,
                        'continuous invalid bytes must not bypass the start watchdog')
        self.assertIn('omnia_start_wd_arm', decoder)
        self.assertIn('omnia_start_wd_take_fast_reconnect', decoder)

    def test_radio_dual_slope_wifi_backpressure_and_mobile_playlist(self):
        radio = (ROOT / 'src/esp32/web/omnia_radio.c').read_text()
        policy = (ROOT / 'src/esp32/web/omnia_mp3_stream.h').read_text()
        audio = (ROOT / 'src/esp32/audio_i2s_slave.c').read_text()
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        store = (ROOT / 'src/esp32/web/omnia_radio_favorites_store.c').read_text()
        wifi = (ROOT / 'src/esp32/web/omnia_wifi.c').read_text()
        startup = wifi[wifi.index('esp_err_t omnia_wifi_start(void)'):wifi.index('static void ap_hold_cb(TimerHandle_t t)\n{')]
        self.assertIn('ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));', startup)
        self.assertLess(startup.index('esp_wifi_start()'), startup.index('esp_wifi_set_ps(WIFI_PS_NONE)'))
        self.assertNotIn('esp_wifi_set_ps(', radio)
        for source in (ROOT / 'src/esp32').rglob('*.c'):
            if source.name != 'omnia_ui_html.c':
                self.assertNotIn('WIFI_PS_MIN_MODEM', source.read_text())
                self.assertNotIn('WIFI_PS_MAX_MODEM', source.read_text())
        run = radio[radio.index('static void run_station('):radio.index('static void radio_task(')]
        self.assertIn('.user_agent = "Lavf/60.16.100"', run)
        self.assertIn('esp_http_client_set_header(client, "Accept-Encoding", "identity;q=1,*;q=0")', run)
        self.assertLess(run.index('"Accept-Encoding"'), run.index('esp_http_client_open(client, 0)'))
        self.assertIn('RADIO_MP3_DECODE_MIN_BYTES', radio)
        self.assertIn('omnia_mp3_no_sync_discard(available, false)', radio)
        self.assertIn('copied == omnia_byte_ring_size(&s_compressed_ring)', radio)
        self.assertIn('(info.hz > 0 || samples > 0)', radio)
        self.assertIn('(4U * 1024U)', policy)
        self.assertIn('omnia_pcm_ring_write(g_pools->pcm_ring', audio)
        # Stage-2: write-циклы size_t; MP3-блок уходит в общий write_pcm_s32.
        self.assertIn('offset += written;', radio)
        self.assertIn('write_pcm_s32(s_pcm_block,', radio)
        self.assertIn('offset += bytes_written;', audio)
        self.assertIn('block_bytes - offset', audio)
        self.assertIn('RADIO_FAVORITES_VERSION 2U', store)
        self.assertIn('get_le16(&header[8]) != 1U', store)
        # Запись шлёт структурную чек-сумму, загрузка сверяет её по сырым
        # байтам файла (streaming): старые слоты с длинными URL проходят
        # проверку целостности при компактной записи 384 Б.
        self.assertIn('favorites_checksum(favorites, RADIO_FAVORITES_VERSION)', store)
        self.assertIn('hash != expected_checksum', store)
        self.assertIn('strcmp(request.action, "star")', web)
        self.assertIn('item->starred ?', web)
        for token in ('role="tablist"', 'role="tabpanel"', 'aria-controls="radioSearchPanel"',
                      'aria-controls="radioPlaylistPanel"', 'id="srcToggle"', 'aria-expanded',
                      'text-overflow:ellipsis;white-space:nowrap', 'overscroll-behavior-y:contain',
                      'radioNowAdd', 'is-playing', 'is-selected', 'event.stopPropagation()'):
            self.assertIn(token, ui)
        self.assertNotIn('play.textContent = "Играть"', ui)
        self.assertNotIn('★ В избранном', ui)

    def test_asset_generator_rejects_corrupt_utf8_and_nul(self):
        import importlib.util
        spec = importlib.util.spec_from_file_location('assets', ROOT / 'scripts/gen_web_assets.py')
        assets = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(assets)
        for invalid in (b'', b'hello\x00world', b'\xff'):
            with self.assertRaises((ValueError, UnicodeDecodeError)):
                assets.render(invalid)
        rendered = assets.render('Поиск эфира ★'.encode())
        self.assertIn('Source SHA-256:', rendered)

    def test_radio_play_autounmutes_and_stop_returns_play_icon(self):
        """Флагманский плеер: Play снимает MUTE тракта, Stop возвращает ▶.

        Контракт из железа: после MUTE звук не начинался без отдельного
        нажатия «Снять MUTE», а после Stop центральная кнопка оставалась
        иконкой паузы и не перезапускала последнюю станцию.
        """
        radio = (ROOT / 'src/esp32/web/omnia_radio.c').read_text()
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()

        play = radio[radio.index('esp_err_t omnia_radio_play('):
                     radio.index('esp_err_t omnia_radio_set_paused(')]
        self.assertIn('omnia_at32_get_latest_status(&at32)', play)
        self.assertIn('at32.muted', play)
        self.assertIn('OMNIA_CMD_UNMUTE', play)

        # UI: Play немедленно рисует снятие MUTE и размучивает тракт.
        self.assertIn('if (shownMuted) sendMute(false);', ui)
        # Центральная кнопка: ▶ во всех состояниях, кроме живого эфира.
        self.assertIn('const showPlay = radioLive ? radioPaused : true;', ui)
        self.assertIn('radioLastSelection ? "Играть последнюю станцию"', ui)

        # Пакетный импорт сохраняется одной записью во Flash — через
        # debounced mark_dirty (фоновая задача fav_flash, окно 5000 мс).
        import_handler = web[web.index('static esp_err_t h_radio_favorites_import'):
                             web.index('static esp_err_t h_radio_post(')]
        self.assertEqual(
            import_handler.count('omnia_radio_favorites_store_mark_dirty('), 1)
        self.assertNotIn('omnia_radio_favorites_store_save(', import_handler)
        self.assertIn('omnia_radio_favorites_parse_playlist(', import_handler)

    def test_http_sockets_and_bssid_lock(self):
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        wifi = (ROOT / 'src/esp32/web/omnia_wifi.c').read_text()
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        self.assertIn('config.max_open_sockets  = 8;', web)
        self.assertIn('config.recv_wait_timeout = 5;', web)
        self.assertIn('config.send_wait_timeout = 5;', web)
        self.assertIn('config.lru_purge_enable = true;', web)
        self.assertIn('sta.sta.bssid_set = g_cfg.sta_bssid_set;', wifi)
        self.assertIn('memcpy(sta.sta.bssid, g_cfg.sta_bssid', wifi)
        self.assertIn('wifiSelectedBssid = n.bssid || "";', ui)
        self.assertIn('bssid:bssid', ui)

    def test_mdns_and_ap_hold_present(self):
        """mDNS omnia.local и задержка гашения AP настроены явно."""
        wifi = (ROOT / 'src/esp32/web/omnia_wifi.c').read_text()
        hdr = (ROOT / 'src/esp32/web/omnia_wifi.h').read_text()
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()

        self.assertIn('omnia.local', hdr + web)
        self.assertIn('OMNIA_WIFI_MDNS_HOST', hdr)
        self.assertIn('omnia_mdns_start', web)

        # Задержка гашения AP: 15..20 с по требованию заказчика
        import re
        m = re.search(r'#define\s+AP_HOLD_AFTER_IP_MS\s+(\d+)U', wifi)
        self.assertIsNotNone(m, 'AP_HOLD_AFTER_IP_MS не задан')
        hold_ms = int(m.group(1))
        self.assertGreaterEqual(hold_ms, 15000, 'задержка меньше 15 с')
        self.assertLessEqual(hold_ms, 20000, 'задержка больше 20 с')

        # В GOT_IP не должно быть мгновенного set_mode(STA)
        got_ip = wifi[wifi.index('IP_EVENT_STA_GOT_IP'):]
        got_ip = got_ip[:got_ip.index('IP_EVENT_STA_LOST_IP')]
        self.assertNotIn('esp_wifi_set_mode(WIFI_MODE_STA)', got_ip,
                         'AP нельзя гасить прямо в обработчике GOT_IP')

    def test_keepalive_lives_in_bridge_not_tone(self):
        """PING шлётся постоянно из at32_bridge, а не только при активном тоне.

        Регресс с железа: вход «Тон» держался 3 с и звук пропадал — AT32 глушит
        тракт, если 3 с не видел кадров (uart_link.c: OMNIA_UART_WATCHDOG_TIMEOUT_MS).
        Keepalive жил в omnia_tone и работал только при активном тоне.
        """
        bridge = (ROOT / 'src/esp32/at32_bridge.c').read_text()
        tone = (ROOT / 'src/esp32/omnia_tone.c').read_text()

        # в мосте есть периодический PING и он короче watchdog AT32 (3000 мс)
        import re
        m = re.search(r'#define\s+BRIDGE_KEEPALIVE_MS\s+(\d+)U', bridge)
        self.assertIsNotNone(m, 'BRIDGE_KEEPALIVE_MS не задан')
        period = int(m.group(1))
        self.assertLess(period, 3000, 'период PING должен быть меньше watchdog AT32')
        self.assertGreaterEqual(period, 400, 'слишком частый PING забьёт UART')
        self.assertIn('OMNIA_CMD_PING', bridge)
        self.assertIn('keepalive_task', bridge)

        # в тоне PING больше не отправляется
        self.assertNotIn('OMNIA_CMD_PING', tone,
                         'PING должен жить в at32_bridge, а не в omnia_tone')

    def test_volume_slider_not_overwritten(self):
        """Ползунок громкости: дебаунс, только последнее значение, без откатов.

        Регресс с железа: бегунок дёргался и возвращался к −24 дБ, показывал
        чужие цифры — опрос /api/state перетирал локальное значение.
        """
        import re
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()

        # состояние, защищающее от перезаписи
        for flag in ('volDragging', 'volAckPending', 'volPending'):
            self.assertIn(flag, ui, f'нет флага {flag}')
        self.assertIn('!volDragging && !volAckPending', ui)

        # Дебаунс ИМЕННО громкости — 120..150 мс. Ищем внутри блока обработчика
        # громкости: рядом есть дебаунс подсветки (тоже 120 мс), и проверка
        # «любая задержка в диапазоне» проходила бы даже при сломанной громкости.
        start = ui.index('$("vol").oninput')
        block = ui[start:ui.index('$("bl").oninput')]
        delays = [int(x) for x in re.findall(r'\}, (\d+)\);', block)]
        self.assertTrue(delays, 'в блоке громкости нет setTimeout с задержкой')
        self.assertTrue(all(120 <= d <= 150 for d in delays),
                        f'дебаунс громкости вне 120..150 мс: {delays}')
        # ACK обязателен: без него ползунок отпускается раньше ответа устройства
        self.assertIn('volAckPending = true', block)

        # отправка громкости не идёт через send() с глобальным busy
        self.assertIn('api("/api/volume"', ui)
        self.assertNotIn('if (busy) return;', ui,
                         'глобальный busy глотал команды — его не должно остаться')

    def test_audio_mute_fs_and_status_sequences_are_sample_gated(self):
        """PB0/XSMT and Fs may advance only after the DSP sample ramp completes."""
        uart = (ROOT / 'src/at32/uart_link.c').read_text()
        dsp = (ROOT / 'src/at32/dsp_engine.c').read_text()
        i2s = (ROOT / 'src/at32/i2s_fullduplex.c').read_text()
        self.assertIn('#define OMNIA_MUTE_FADE_MS 50U', uart)
        self.assertIn('omnia_dsp_mute_ramp_complete(g_dsp)', uart)
        dispatch = uart.split('static void dispatch_rx_frame', 1)[1]
        mute = dispatch.split('case OMNIA_CMD_MUTE:', 1)[1].split('case OMNIA_CMD_UNMUTE:', 1)[0]
        self.assertLess(mute.index('wait_for_mute_ramp()'), mute.index('omnia_hw_set_dac_xsmt(false)'))
        unmute = dispatch.split('case OMNIA_CMD_UNMUTE:', 1)[1].split('case OMNIA_CMD_SET_VOLUME:', 1)[0]
        self.assertLess(unmute.index('omnia_hw_set_dac_xsmt(true)'), unmute.index('omnia_delay_ms(5U)'))
        self.assertLess(unmute.index('omnia_delay_ms(5U)'), unmute.index('omnia_dsp_set_mute'))
        self.assertIn('omnia_dsp_is_fully_muted(g_dsp_ptr)', i2s)
        self.assertIn('command_changes_state(hdr->cmd)', uart)
        self.assertIn('send_status_now();', uart)
        self.assertIn('mute_curve_lookup', dsp)

    def test_fs_switch_tone_level_volume_confirmation_and_scan_guard(self):
        uart = (ROOT / 'src/at32/uart_link.c').read_text()
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        api = (ROOT / 'src/esp32/web/omnia_web_api.c').read_text()
        tone_h = (ROOT / 'src/esp32/include/omnia_tone.h').read_text()
        protocol = (ROOT / 'shared/omnia_protocol.h').read_text()
        self.assertIn('switch_fs_preserving_mute(f->sample_rate_hz)', uart)
        self.assertNotIn('OMNIA_STATUS_ERR_NOT_MUTED', uart.split('case OMNIA_CMD_SET_FS:', 1)[1].split('case OMNIA_CMD_SET_I2S_SOURCE:', 1)[0])
        self.assertIn('.tone_level_dbfs = -12.0f', api)
        self.assertIn('dbfs:-12', ui)
        self.assertIn('OMNIA_TONE_DEFAULT_DBFS  (-12.0f)', tone_h)
        self.assertIn('target_vol_db', protocol)
        self.assertIn('confirmVolumeStatus(generation)', ui)
        self.assertIn('function scanQuiet(){', ui)
        self.assertIn('if (scanQuiet()) return;    // сканирование Wi-Fi', ui)

    def test_scan_dedups_repeater_ssid(self):
        """Скан объединяет одинаковые SSID (роутер + репитер), беря сильнейший."""
        merge = (ROOT / 'src/esp32/omnia_wifi_merge.c').read_text()
        wifi = (ROOT / 'src/esp32/web/omnia_wifi.c').read_text()
        self.assertIn('omnia_wifi_scan_merge', wifi,
                      'scan_collect должен использовать чистую функцию слияния')
        self.assertIn('strcmp', merge)
        self.assertIn('rssi > out[k].rssi', merge)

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

    # ── Stage 1: инженерный фундамент тракта (P1/P3/P5) и эргономика ──

    def test_fs_controller_forbids_manual_fs_during_radio_stream(self):
        """Аудит §5.3/P1: единый контроллер Fs: ручной SET_FS во время эфира
        отклоняется 409, успешный переход синхронизирует частоту радио,
        полная транзакция MUTE→drain/reset→SET_FS→UNMUTE — в set_audio_rate."""
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        radio = (ROOT / 'src/esp32/web/omnia_radio.c').read_text()
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()

        h_fs = web[web.index('static esp_err_t h_fs('):web.index('static esp_err_t h_source(')]
        self.assertIn('check_csrf', h_fs)
        self.assertIn('omnia_radio_get_status', h_fs)
        for state in ('OMNIA_RADIO_CONNECTING', 'OMNIA_RADIO_BUFFERING',
                      'OMNIA_RADIO_PLAYING', 'OMNIA_RADIO_PAUSED'):
            self.assertIn(state, h_fs)
        self.assertIn('RADIO_STREAMING', h_fs)
        self.assertIn('send_json(req, 409', h_fs)
        self.assertIn('omnia_radio_sync_fs(f.sample_rate_hz)', h_fs)
        self.assertIn('omnia_at32_send_cmd_sync(OMNIA_CMD_SET_FS', h_fs)
        # post_cmd больше не шлёт SET_FS: нужна синхронизация локальной частоты.
        self.assertNotIn('post_cmd(req, OMNIA_CMD_SET_FS', web)
        # Единственный контроллер транзакции — set_audio_rate() декодера.
        self.assertIn('MUTE → drain/reset → SET_FS → UNMUTE', web)
        self.assertIn('void omnia_radio_sync_fs(uint32_t hz)', radio)
        # UI запрещает Fs-кнопки во время эфира (команда заведомо получит 409).
        self.assertIn('b.disabled = !on || radioLive;', ui)
        self.assertIn('Смена Fs недоступна во время эфира', ui)

    def test_radio_autoheal_stall_budget_and_health_reset(self):
        """Аудит §3.6/P1: короткий таймаут read(200 мс) не фатален; >8 с без
        входных данных — обрыв сессии; 3 с здоровья или новые валидные кадры
        обнуляют autoheal (24/7)."""
        radio = (ROOT / 'src/esp32/web/omnia_radio.c').read_text()
        run = radio[radio.index('static void run_station('):
                    radio.index('static void radio_task(')]
        self.assertIn('RADIO_HTTP_STALL_TIMEOUT_US', radio)
        self.assertIn('(8LL * 1000000LL)', radio)
        self.assertIn('RADIO_AUTO_HEAL_HEALTHY_RESET_US', radio)
        self.assertIn('(3LL * 1000000LL)', radio)
        self.assertIn('RADIO_AUTO_HEAL_MAX_RETRIES    5U', radio)
        self.assertIn('note_playback_health', run)
        self.assertIn('playback_healthy', radio)
        self.assertIn('compressed_ring_used', radio)
        # EAGAIN/EWOULDBLOCK — продолжение чтения, а не break: первый виток
        # ветки таймаута завершается continue до проверки стоппа.
        read_loop = run[run.index('esp_http_client_read('):
                        run.index('esp_http_client_cleanup(client)')]
        timeout_branch = 'if (n == -ESP_ERR_HTTP_EAGAIN ||'
        self.assertIn(timeout_branch, read_loop)
        self.assertIn('omnia_radio_read_would_block(n, read_errno)', read_loop)
        self.assertLess(read_loop.index(timeout_branch),
                        read_loop.index('note_playback_health(&healthy_since_us'))
        self.assertIn('RADIO_HTTP_STALL_TIMEOUT_US', read_loop)
        self.assertIn('нет входных данных дольше 8 с', run)
        # n == 0 — реальный FIN сервера, отдельный путь от таймаута.
        self.assertIn('n == 0: реальное закрытие сокета сервером (FIN)', run)

    def test_radio_buffering_watchdog_and_id3v2_any_size_skip(self):
        """Аудит §7.1/P1: 6 с BUFFERING без прогресса после MP3 lock →
        диагностика этапов + понятный ERROR; ID3v2 любого размера пропускается."""
        radio = (ROOT / 'src/esp32/web/omnia_radio.c').read_text()
        policy = (ROOT / 'src/esp32/web/omnia_mp3_stream.h').read_text()
        decoder = radio[radio.index('static void radio_decoder_task('):
                        radio.index('static bool audio_bytes(')]
        self.assertIn('RADIO_BUFFERING_WATCHDOG_US', radio)
        self.assertIn('(6LL * 1000000LL)', radio)
        self.assertIn('buffering_stuck', decoder)
        self.assertIn('BUFFERING watchdog (6 с)', decoder)
        self.assertIn('omnia_audio_pcm_filled_frames', decoder)
        self.assertIn('compressed_ring_used', decoder)
        self.assertIn('fail_stream(generation, "Буферизация зависла', decoder)
        # One warning/diagnostic episode while the network task owns reconnect.
        warning_at = decoder.index('ESP_LOGW(TAG, "BUFFERING watchdog (6 с)')
        guard_at = decoder.rindex('if (!s_watchdog_reconnect)', 0, warning_at)
        self.assertGreater(guard_at, decoder.rindex('} else if (now >= buffer_fill_deadline_us)', 0, warning_at))
        reconnect_at = decoder.index('s_watchdog_reconnect = true', warning_at)
        self.assertGreater(reconnect_at, guard_at)
        # После успешного старта (mp3_frame=1) watchdog ведёт в Auto-Heal
        # (переподключение), ERROR — только если старт невозможен.
        self.assertIn('s_watchdog_reconnect = true', decoder)
        self.assertIn('BUFFERING watchdog → Auto-Heal', decoder)
        self.assertIn('buffering-watchdog: переподключение', radio)
        self.assertGreaterEqual(radio.count('s_watchdog_reconnect = false'), 2,
                                'флаг watchdog гаснет в autoheal и queue_command')
        # Толерантный MP3 (эталон Youradio findNextSync): мусор жжётся сразу,
        # чужой слой/битый кадр пропускаются, эфир не обрывается.
        self.assertIn('(size_t)info.frame_bytes >= available', decoder)
        self.assertIn('available > RADIO_MP3_SYNC_RETAIN_BYTES', decoder)
        self.assertNotIn('Неподдерживаемый MPEG Layer', decoder)
        # Пропуск тега не расходует лимит «MP3 lock» и сбрасывается на EOF.
        self.assertIn('id3_skip_remaining', decoder)
        # Stage-2: пропуск тега паузирует стартовый кап (вместо first_audio_us).
        self.assertIn('id3_pause_from_us = now_wd;   /* пропуск тега', decoder)
        self.assertIn('id3_skip_remaining = 0U;  /* тег оборван на EOF', decoder)
        self.assertIn('omnia_mp3_id3v2_size', decoder)
        self.assertIn('RADIO_ID3V2_HEADER_BYTES', policy)
        self.assertIn('RADIO_ID3V2_MAX_BYTES', policy)
        # Хостовые проверки ABI и ID3v2 подключены к единому входу тестов.
        run_sh = (ROOT / 'tests/run_host_tests.sh').read_text()
        self.assertIn('tests/test_decoder_abi.c', run_sh)
        self.assertIn('tests/test_station_id.c', run_sh)
        mp3_test = (ROOT / 'tests/test_mp3_stream.c').read_text()
        self.assertIn('check_id3v2', mp3_test)
        self.assertIn('check_tolerant_stream', mp3_test)

    def test_live_board_defects_units_names_daylight(self):
        """Дефекты живого теста платы/браузера после Этапа 1: единицы счётчика
        PCM-кольца + стресс-тест 10 М фреймов, человеческие имена станций без
        raw UUID в «Сейчас играет», контрастная подсветка в дневной теме."""
        radio = (ROOT / 'src/esp32/web/omnia_radio.c').read_text()
        audio = (ROOT / 'src/esp32/audio_i2s_slave.c').read_text()
        ring_h = (ROOT / 'src/esp32/include/omnia_pcm_ring.h').read_text()
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        run_sh = (ROOT / 'tests/run_host_tests.sh').read_text()
        # 1. «Переполнение счётчика» — был разнобой единиц: кольцо хранит
        # байты, наружу отдаём фреймы; wrap-around — в одном чистом хелпере.
        self.assertIn('static inline size_t omnia_pcm_ring_read(', ring_h)
        self.assertIn('omnia_pcm_ring_read(', audio)
        self.assertIn('g_pools->pcm_filled / (2U * sizeof(int32_t))', audio)
        self.assertIn('tests/test_pcm_ring_stress.c', run_sh)
        stress = (ROOT / 'tests/test_pcm_ring_stress.c').read_text()
        self.assertIn('10000000U', stress)
        self.assertIn('wr == (rd + filled) % RING_BYTES', stress)
        # 3. Имя станции из запроса (name/title) главнее ICY; UUID-подобные
        # значения не считаются именем; UI чистит последние остатки.
        self.assertIn('human_station_name(', radio)
        self.assertIn('s_station_name_authoritative', radio)
        self.assertIn('radioHumanName', ui)
        self.assertIn('stationName + " · " + radioStateName', ui)
        # 4. Дневная тема: собственные (более контрастные) правила подсветки —
        # общее правило .net перекрывало .is-playing/.is-selected.
        self.assertIn('body[data-persona="daylight"] .radio-entry.is-selected{', ui)
        self.assertIn('body[data-persona="daylight"] .radio-entry.is-playing{', ui)
        self.assertIn('box-shadow:inset 3px 0 0', ui)

    def test_decoder_plugin_abi_is_clean_and_host_tested(self):
        """Аудит §4.2–4.3/P3: чистый интерфейс декодера под AAC/FLAC —
        probe/decode_chunk/reset/get_info, нативный int32 PCM, коды
        NEED_INPUT/NEED_OUTPUT/FORMAT_CHANGED/EOF/ERROR, без esp-зависимостей."""
        dec_h = (ROOT / 'src/esp32/web/omnia_decoder.h').read_text()
        for token in ('OMNIA_DECODER_ABI_VERSION', 'omnia_decoder_ops_t',
                      'probe', 'decode_chunk', 'reset', 'get_info',
                      'OMNIA_DECODER_NEED_INPUT', 'OMNIA_DECODER_NEED_OUTPUT',
                      'OMNIA_DECODER_FORMAT_CHANGED', 'OMNIA_DECODER_EOF',
                      'OMNIA_DECODER_ERROR', 'OMNIA_DECODER_PCM_S32_24',
                      'int32_t', 'consumed', 'produced'):
            self.assertIn(token, dec_h)
        for esp_dep in ('esp_err.h', 'freertos', 'esp_timer', 'driver/'):
            self.assertNotIn(esp_dep, dec_h)
        abi_test = (ROOT / 'tests/test_decoder_abi.c').read_text()
        self.assertIn('OMNIA_DECODER_ABI_VERSION', abi_test)
        self.assertIn('OMNIA_DECODER_FORMAT_CHANGED', abi_test)
        self.assertIn('OMNIA_DECODER_NEED_OUTPUT', abi_test)

    def test_station_identity_survives_http_redirect(self):
        """Аудит §7.2/P5: requested_url + station_id (FNV-1a 64 от исходного
        URL) несутся в /api/radio и /api/state; UI подсвечивает строку по
        station_id даже после redirect; лёгкий срез жеста громкости не тянет
        radio-поля."""
        radio_h = (ROOT / 'src/esp32/web/omnia_radio.h').read_text()
        radio = (ROOT / 'src/esp32/web/omnia_radio.c').read_text()
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        station_id_h = (ROOT / 'src/esp32/web/omnia_station_id.h').read_text()
        cq = chr(92) + '"'   # литерал \" внутри C-формат-строки

        self.assertIn('char requested_url[OMNIA_RADIO_URL_CAP];', radio_h)
        self.assertIn('char station_id[OMNIA_STATION_ID_CAP];', radio_h)
        self.assertIn('omnia_station_id_from_url(s_submit_command.url, station_id)', radio)
        self.assertIn('copy_text(s_state.requested_url', radio)
        self.assertIn('void omnia_radio_get_identity', radio)
        self.assertIn('0xcbf29ce484222325', station_id_h)
        # /api/radio и свежая ветка /api/state несут идентичность станции.
        radio_get = web[web.index('static esp_err_t h_radio_get('):
                        web.index('static esp_err_t h_radio_favorites_get(')]
        self.assertIn('requested_url\\":\\"%s\\",\\"station_id\\":\\"%s', radio_get)
        self.assertIn('station_id', radio_get)
        self.assertIn('omnia_radio_get_web_snapshot(&radio_snap);', web)
        self.assertIn('omnia_web_format_radio_json(&radio_snap', web)
        # Лёгкий срез (жест громкости) radio-поля не собирает.
        light = web[web.index('static esp_err_t h_state_light'):
                    web.index('static esp_err_t h_state(')]
        self.assertNotIn('station_id', light)
        # UI: зеркало FNV-1a и матч строки по station_id/URL.
        self.assertIn('function stationIdFor(url){', ui)
        self.assertIn('row.dataset.stationId = stationIdFor(url);', ui)
        self.assertIn('row.dataset.stationId === sid', ui)
        self.assertIn('data.requested_url || data.url', ui)

    def test_main_screen_source_strip_smart_mute_and_compact_add(self):
        """Приёмка Stage 1 (Б1–Б3): полоса 4 входов сверху, красный MUTE —
        только пользовательский, компактная строка громкости, +/✓ в общем
        круглом ряду транспорта (UX-пакет), тестовые блоки с главного
        экрана убраны (Б4)."""
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        player = ui[ui.index('id="screen-player"'):ui.index('id="screen-dsp"')]

        # Б1: полоса источников — первый элемент экрана, 4 колонки.
        self.assertLess(player.index('id="srcBtns"'), player.index('id="pTrack"'))
        self.assertIn('.src-strip .btns{grid-template-columns:repeat(4,1fr)}', ui)
        # Б4: мусорных тестовых блоков на главном больше нет.
        for gone in ('id="stations"', 'id="stSrc"', 'id="stFs"', 'id="stBp"',
                     'Аудиовход ESP32-S3 (I2S)', 'Bit-perfect</b>'):
            self.assertNotIn(gone, player)

        # Б2: smart MUTE — флаг пользовательского намерения.
        self.assertIn('let userMute = false;', ui)
        self.assertIn('userMute = !current;', ui)
        self.assertIn('const redMute = userMute && effectiveMuted;', ui)
        self.assertIn('if (!state.muted && !audioPendingCount) userMute = false;', ui)
        self.assertIn('$("muteBtn").classList.toggle("sel", redMute);', ui)
        # Компактная одна строка: [dB][бегунок][MUTE], без подписей −96/0.
        self.assertIn('class="row vol-row"', player)
        self.assertNotIn('−96 dB', player)

        # Б3 (пересмотр UX-пакетом): заголовок трека — на всю ширину
        # строки, ✓/+ переехала в общий круглый ряд транспорта.
        self.assertIn('class="track-row"', player)
        track_row = player[player.index('class="track-row"'):
                           player.index('class="artist"')]
        self.assertIn('id="pTrack"', track_row)
        self.assertNotIn('id="radioNowAdd"', track_row)
        player_transport = player[player.index('<div class="transport">'):
                                  player.index('<div class="bar">')]
        self.assertIn('id="radioNowAdd"', player_transport)
        # Контракт центральной кнопки не тронут.
        self.assertIn('const showPlay = radioLive ? radioPaused : true;', ui)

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

    def test_source_switch_is_sample_gated_and_restores_mute(self):
        uart = (ROOT / 'src/at32/uart_link.c').read_text()
        body = uart.split('static omnia_err_code_t switch_source_preserving_mute', 1)[1]
        body = body.split('bool omnia_uart_switch_fs_safely', 1)[0]
        self.assertIn('omnia_policy_source(s, true', body)
        self.assertIn('omnia_dsp_set_mute(g_dsp, true, OMNIA_MUTE_FADE_MS)', body)
        self.assertIn('if (!wait_for_mute_ramp())', body)
        self.assertIn('omnia_hw_set_dac_xsmt(false)', body)
        self.assertIn('omnia_i2s_set_source_mode(src', body)
        self.assertIn('restore_mute_after_fs(was_muted)', body)

    def test_tone_starts_without_waiting_for_unmute_and_tracks_fs(self):
        """Тон стартует сразу: генератор и UNMUTE, без ожидания подтверждения."""
        tone = (ROOT / 'src/esp32/omnia_tone.c').read_text()
        start = tone.split('omnia_tone_err_t omnia_tone_start', 1)[1]
        self.assertNotIn('omnia_at32_set_volume(0.0f', start)
        self.assertNotIn('ensure_at32_unmuted', tone)
        self.assertLess(start.index('omnia_audio_set_test_generator(true'),
                        start.index('OMNIA_CMD_UNMUTE'))
        self.assertIn('s_running  = true;', start.split('OMNIA_CMD_MUTE', 1)[0])

        audio = (ROOT / 'src/esp32/audio_i2s_slave.c').read_text()
        bridge = (ROOT / 'src/esp32/at32_bridge.c').read_text()
        self.assertIn('(2.0f * (float)M_PI * tone_hz) / (float)fs_hz', audio)
        # Первые 60 мс генератор отдаёт нули: прогрев DMA до синуса.
        self.assertIn('I2S_TONE_LEAD_MS    60U', audio)
        self.assertIn('g_silence_frames = 0U', audio)
        self.assertIn('omnia_audio_set_sample_rate(st.sample_rate_hz)', bridge)
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        self.assertIn('Тон 1 кГц, −12 dBFS', ui)

    def test_wifi_scan_busy_state_has_watchdog_and_ui_timeout(self):
        wifi = (ROOT / 'src/esp32/web/omnia_wifi.c').read_text()
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        self.assertIn('WIFI_SCAN_TIMEOUT_MS 20000U', wifi)
        self.assertIn('scan_expire_if_stuck();', wifi)
        self.assertIn('timed_out', web)
        self.assertIn('r.timed_out', ui)

    def test_audio_commands_serialize_and_mute_desire_tracks_rapid_taps(self):
        """MUTE не стоит в очереди /api/state и не ждёт ACK, чтобы отрисоваться."""
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        self.assertIn('audioCommandTail', ui)
        self.assertIn('audioPendingCount', ui)
        self.assertIn('controller.abort()', ui)
        # Желаемое состояние выводится из «намерения», когда команда в полёте.
        self.assertIn('const shownMuted = (muteDesired !== null && audioPendingCount > 0)', ui)
        self.assertIn('(muteDesired !== null && audioPendingCount > 0)\n    ? muteDesired : !!st.muted', ui)
        # MUTE идёт своим путём: сразу api('/api/mute'), не через FIFO send().
        mute_fn = ui.split('function sendMute(desired){', 1)[1].split('\n}', 1)[0]
        self.assertIn('muteDesired = desired;', mute_fn)
        self.assertIn('api("/api/mute", {on:desired, hard:true})', mute_fn)
        self.assertIn('render();', mute_fn)          # реакция на тап — до сети
        self.assertNotIn('audioCommandTail', mute_fn)
        self.assertNotIn('send("/api/mute"', ui)
        # В радио-транспорте отдельный Play/Pause управляет сетью; MUTE остаётся отдельным.
        self.assertIn('$("muteBtn").onclick = () => toggleMute(true);', ui)
        self.assertIn('$("pStop").onclick = () => radioControl("stop");', ui)
        self.assertIn('$("pPlay").onclick = () => {', ui)
        self.assertIn('radioControl("pause")', ui)
        self.assertIn('radioControl("resume")', ui)

    def test_tone_has_no_transient_start_stop_states(self):
        """Кнопка активна сразу: промежуточных состояний start/stop больше нет."""
        tone = (ROOT / 'src/esp32/omnia_tone.c').read_text()
        tone_h = (ROOT / 'src/esp32/include/omnia_tone.h').read_text()
        self.assertNotIn('s_starting', tone)
        self.assertNotIn('s_stopping', tone)
        self.assertNotIn('omnia_tone_is_starting', tone_h + tone)
        self.assertNotIn('omnia_tone_is_stopping', tone_h + tone)
        self.assertIn('s_running = false', tone)
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        self.assertNotIn('\"starting\":%s', web)
        self.assertNotIn('tone.starting', web)
        self.assertIn('omnia_tone_is_running()', web)
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        self.assertNotIn('Запуск тона…', ui)
        # Кнопка сквозного тона переключается мгновенно, без «стартую…».
        self.assertIn('toneActive ? "Остановить тон" : "Сквозной тон (10 с)"', ui)

    def test_tone_fs_change_keeps_i2s_channel_and_flushes_silence(self):
        """Смена Fs не пересоздаёт канал: только сброс фазы и 100 мс нулей."""
        audio = (ROOT / 'src/esp32/audio_i2s_slave.c').read_text()
        setter = audio.split('esp_err_t omnia_audio_set_sample_rate', 1)[1].split('\n}', 1)[0]
        self.assertNotIn('i2s_del_channel', audio)
        self.assertNotIn('i2s_new_channel(&chan_cfg, &g_tx_chan, NULL);\n    if (err != ESP_OK)', audio)
        self.assertNotIn('restart_i2s_tx_dma', audio)
        self.assertNotIn('audio_epoch', audio)
        self.assertIn('g_tone_phase = 0.0f;', setter)
        self.assertIn('I2S_FS_SETTLE_MS', setter)
        self.assertIn('g_silence_frames = (fs_hz * I2S_FS_SETTLE_MS) / 1000U;', setter)
        feeder = audio[ audio.index('static void core1_i2s_feeder_task('):
                       audio.index('esp_err_t omnia_audio_i2s_init(')]
        pcm_start = feeder.index('if (!tone_en) {')
        pcm_end = feeder.index('\n        } else {', pcm_start)
        pcm_branch = feeder[pcm_start:pcm_end]
        pop_call = 'pcm_ring_pop(block, I2S_FEED_CHUNK_FRAMES,'
        self.assertIn('if (silence > 0U)', pcm_branch)
        self.assertLess(pcm_branch.index('if (silence > 0U)'),
                        pcm_branch.index(pop_call))
        # Тишина при перестройке Fs уходит через микро-фейд-аут 45 мс (S-кривая),
        # а не сырые нули (анти-поп на УНЧ без линии MUTE).
        self.assertLess(pcm_branch.index('omnia_fade_silence(&g_fade, block'),
                        pcm_branch.index(pop_call))
        # Канал создаётся ровно один раз — при инициализации.
        self.assertEqual(audio.count('i2s_new_channel('), 1)

    def test_wifi_scan_request_is_instant_and_starts_in_background(self):
        """HTTP только взводит заявку; драйвер трогает фоновая задача."""
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        wifi = (ROOT / 'src/esp32/web/omnia_wifi.c').read_text()
        handler = web[web.index('static esp_err_t h_wifi_scan'):]
        handler = handler.split('\n}', 1)[0]
        self.assertIn('omnia_wifi_scan_request()', handler)
        self.assertNotIn('esp_wifi_scan_start', handler)
        self.assertIn('"{\\"ok\\":true,\\"scanning\\":true}"', handler)
        self.assertIn('WIFI_SCAN_DELAY_MS   150U', wifi)
        self.assertIn('xSemaphoreTake(g_scan_wake', wifi)
        self.assertIn('api("/api/wifi/scan?start=1"', ui)
        self.assertIn('await pollScan(', ui)


    def test_websocket_push_with_http_fallback(self):
        """Состояние идёт по WS из задачи httpd; HTTP-поллинг — только фолбэк."""
        ws = (ROOT / 'src/esp32/web/omnia_ws.c').read_text()
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        cfg = (ROOT / 'sdkconfig.defaults').read_text()
        cmake = (ROOT / 'src/esp32/CMakeLists.txt').read_text()

        # WS включён в IDF и собирается компонентом
        self.assertIn('CONFIG_HTTPD_WS_SUPPORT=y', cfg)
        self.assertIn('esp32/web/omnia_ws.c', cmake)

        # Отправка только из задачи httpd — UART-поток трогает лишь флаг
        self.assertIn('httpd_queue_work(s_server, ws_push_work, NULL)', ws)
        self.assertIn('httpd_ws_send_frame_async', ws)
        self.assertNotIn('httpd_ws_send_frame_async', (ROOT / 'src/esp32/at32_bridge.c').read_text())
        self.assertIn('__attribute__((weak)) void omnia_ws_notify(void);',
                      (ROOT / 'src/esp32/at32_bridge.c').read_text())
        self.assertIn('on_status_updated();', (ROOT / 'src/esp32/at32_bridge.c').read_text())

        # Origin проверяется; handshake не пытается читать ещё несуществующий WS-кадр.
        self.assertIn('omnia_web_origin_allowed', ws)
        handler = ws[ws.index('esp_err_t omnia_ws_handler('):]
        self.assertIn('httpd_ws_get_fd_info(req->handle, fd)', handler)
        self.assertIn('req->sess_ctx != &s_ws_session_marker', handler)
        self.assertIn('req->sess_ctx = &s_ws_session_marker;', handler)
        self.assertNotIn('if (req->method == HTTP_GET)', handler)
        self.assertLess(handler.index('if (first_callback)'),
                        handler.index('httpd_ws_recv_frame(req'))
        self.assertIn('recv_errno == EAGAIN', handler)
        self.assertIn('recv_errno == EWOULDBLOCK', handler)
        self.assertIn('keeping session', handler)
        self.assertIn('return ESP_FAIL; /* non-retryable receive errors', handler)
        self.assertIn('.is_websocket = true', web)
        self.assertIn('omnia_ws_bind(s_server)', web)
        self.assertIn('bool omnia_web_origin_allowed(const char *origin)', web + (ROOT / 'src/esp32/web/omnia_web.h').read_text())

        # UI: WS при живом канале, HTTP-поллинг только как фолбэк
        self.assertIn('new WebSocket(', ui)
        self.assertIn('if (wsConnected) return;', ui)
        self.assertIn('setInterval(tick, 1000);', ui)
        # один сборщик состояния для HTTP и WS (HTTP — статик PSRAM, см.
        # стабилизацию 24/7: буфер 2304 Б больше не живёт на стеке)
        self.assertIn('omnia_web_build_state(s_state_buf, sizeof(s_state_buf))', web)
        self.assertIn('omnia_ws_notify();', web)
        self.assertIn('location.host + "/ws"', ui)

    def test_wifi_scan_is_smart_in_sta_mode(self):
        """Скан: явные параметры, passive-повтор, кэш, текущая сеть, лог status."""
        wifi = (ROOT / 'src/esp32/web/omnia_wifi.c').read_text()
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        cfg = (ROOT / 'sdkconfig.defaults')
        self.assertIn('WIFI_SCAN_ACTIVE_MAX_MS   120U', wifi)
        self.assertIn('WIFI_SCAN_TYPE_PASSIVE', wifi)
        self.assertIn('WIFI_SCAN_PASSIVE_MS', wifi)
        self.assertIn('esp_wifi_sta_get_ap_info', wifi)
        self.assertIn('scan_prepend_current()', wifi)
        self.assertIn('wifi_event_sta_scan_done_t', wifi)
        self.assertIn('status=%u', wifi)
        self.assertIn('точек=%u', wifi)
        # последний удачный список не затирается неудачей
        self.assertIn('Пустой результат — не повод терять прежний список', wifi)
        # UI приостанавливает фоновые запросы на время скана
        self.assertIn('SCAN_QUIET_MS', ui)
        self.assertIn('scanQuietUntil', ui)
        self.assertIn('Список из кэша', ui)

    def test_scan_done_handler_stays_off_sys_evt_stack(self):
        """WIFI_EVENT_SCAN_DONE: разбор списка не в sys_evt (стек ~3 КБ).

        Регресс со стенда: обработчик события сам собирал список с массивом
        wifi_ap_record_t[20] (~2.6 КБ), и плата уходила в Panic/stack overflow
        сразу после строки «Скан завершён: status=0».
        """
        wifi = (ROOT / 'src/esp32/web/omnia_wifi.c').read_text()
        start = wifi.index('case WIFI_EVENT_SCAN_DONE:')
        end = wifi.index('case WIFI_EVENT_AP_START:')
        handler = wifi[start:end]
        # Комментарий может упоминать прежнюю ошибку — проверяем только код.
        code = re.sub(r'/\*.*?\*/', '', handler, flags=re.S)
        self.assertNotIn('scan_collect(', code)
        self.assertNotIn('esp_wifi_scan_get_ap_records', code)
        self.assertNotIn('ESP_LOGI', code)
        self.assertIn('g_scan_done_pending = true;', code)
        self.assertIn('xSemaphoreGive(g_scan_wake)', code)
        # Разбор — в задаче скана, у неё стек с запасом.
        self.assertIn('if (g_scan_done_pending) {', wifi)
        self.assertIn('scan_collect(status);', wifi)
        self.assertIn('"wifi_scan", 6144', wifi)
        # Тяжёлые буферы — статические, а не на стеке задачи.
        self.assertIn('static wifi_ap_record_t recs[OMNIA_WIFI_SCAN_MAX];', wifi)
        self.assertIn('static omnia_wifi_scan_raw_t raw[OMNIA_WIFI_SCAN_MAX];', wifi)
        self.assertIn('static omnia_wifi_scan_ap_t merged[OMNIA_WIFI_SCAN_MAX];', wifi)

    def test_ssid_copy_is_bounded_and_terminated(self):
        """SSID ровно 32 байта без нуля не должен читаться за границей."""
        wifi = (ROOT / 'src/esp32/web/omnia_wifi.c').read_text()
        self.assertIn('static void copy_ssid(char *dst, size_t cap, const uint8_t *src, size_t src_len)', wifi)
        self.assertIn('if (src_len > cap - 1U) src_len = cap - 1U;', wifi)
        # длину берём из размера поля структуры драйвера, а не из strnlen
        self.assertIn('copy_ssid(raw[i].ssid, sizeof(raw[i].ssid), recs[i].ssid, sizeof(recs[i].ssid));', wifi)
        self.assertIn('copy_ssid(ssid, sizeof(ssid), rec.ssid, sizeof(rec.ssid));', wifi)

    def test_backlight_keeps_requested_value_without_display(self):
        """Яркость: запрошенное значение в RAM+NVS и отдаётся даже без экрана."""
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        lcd = (ROOT / 'src/esp32/lcd_st7789.c').read_text()
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        # Запрошенная яркость хранится отдельно от применённой и живёт в NVS.
        self.assertIn('static uint8_t s_bl_target', web)
        self.assertIn('nvs_set_u8(h, OMNIA_WEB_BL_KEY, pct)', web)
        self.assertIn('nvs_get_u8(h, OMNIA_WEB_BL_KEY, &pct)', web)
        self.assertIn('uint8_t omnia_web_backlight_target(void)', web)
        self.assertIn('bool omnia_web_backlight_applied(void)', web)
        self.assertIn('bool omnia_lcd_backlight_ready(void)', lcd)
        # В состоянии — target + applied, причём и при online:false.
        self.assertIn('\\"backlight\\":%u,\\"backlight_applied\\":%s', web)
        self.assertEqual(web.count('omnia_web_backlight_applied()'), 3)
        self.assertEqual(web.count('(unsigned)omnia_web_backlight_target()'), 2)
        # Команда всегда запоминает значение и отвечает applied, а не ошибкой.
        self.assertIn('s_bl_target = want;', web)
        self.assertIn('bl_save(want);', web)
        self.assertNotIn('OMNIA_WEB_ERR_AT32);\n    }\n    omnia_ws_notify();', web)
        # UI держит бегунок за пользователем, как у громкости.
        self.assertIn('let blDragging = false, blPending = null;', ui)
        self.assertIn('if (!blDragging && blPending === null) {', ui)
        self.assertIn('blPending = v;', ui)
        self.assertIn('addEventListener("pointerdown"', ui)

    def test_header_is_product_branding_with_transport_badge(self):
        """Шапка: OMNIA / NETWORK AUDIO STREAMER + статусы + навигация SPA."""
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        header = ui[ui.index('<header>'):ui.index('</header>')]
        self.assertIn('<h1>OMNIA</h1>', header)
        self.assertIn('Network Audio Streamer', header)
        self.assertNotIn('Fla', header)          # никакого «флагманский/flagship»
        self.assertIn('id="link"', header)
        self.assertIn('id="tr"', header)
        self.assertNotIn('AT32', header)
        # §Часть3.2: при активной AT32 бейдж — просто «Active».
        self.assertIn('on ? "Active" : "DSP V-Core • No Link"', ui)
        self.assertIn('"DSP V-Core • No Link"', ui)
        self.assertNotIn('AT32 на связи', ui)
        # Канал связи виден текстом, а не только в title.
        self.assertIn('tr.textContent = wsConnected ? "WebSocket" : "HTTP";', ui)
        self.assertIn('#tr.ws{', ui)
        self.assertIn('#tr.http{', ui)
        # AT32 остаётся только в диагностике сервисного меню.
        self.assertIn('id="dBus"', ui)
        self.assertIn('AT32 отвечает', ui)
        self.assertIn('id="dTr"', ui)
        # Навигация: три экрана иконками, переключение без перезагрузки.
        for screen in ('player', 'dsp', 'settings'):
            self.assertIn(f'data-screen="{screen}"', header)
        self.assertIn('<svg', header)

    def test_spa_screens_and_client_side_routing(self):
        """Три экрана + сервисное меню: переключение только в браузере."""
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        for name in ('player', 'dsp', 'settings', 'service'):
            self.assertIn(f'id="screen-{name}"', ui)
        # Роутинг в браузере: класс active и hash, без запросов к устройству.
        self.assertIn('const SCREENS = ["player", "dsp", "settings", "service"];', ui)
        self.assertIn('function showScreen(name, remember)', ui)
        self.assertIn("s.classList.toggle(\"active\", s.id === \"screen-\" + name)", ui)
        self.assertIn('window.addEventListener("hashchange"', ui)
        self.assertIn('history.replaceState(null, "", "#" + name)', ui)
        # Экран «Плеер»: карточка воспроизведения и источник.
        player = ui[ui.index('id="screen-player"'):ui.index('id="screen-dsp"')]
        self.assertIn('id="pPlay"', player)
        self.assertIn('id="pTrack"', player)
        self.assertIn('id="srcBtns"', player)
        # §Часть2.3: MUTE переехал в Сервисное меню — на плеере его нет.
        self.assertNotIn('id="muteBtn"', player)
        self.assertIn('id="vol"', player)
        # Частота/кодек и честная цепочка сигнала — на самой карточке (§8.5).
        for badge in ('id="pFs"', 'id="pCodec"', 'id="pChain"'):
            self.assertIn(badge, player)
        # Fs — инженерная ручная настройка в сервисном меню, не в DSP Studio.
        dsp = ui[ui.index('id="screen-dsp"'):ui.index('id="screen-settings"')]
        self.assertNotIn('data-fs="44100"', dsp)
        self.assertNotIn('data-fs="48000"', dsp)
        for block in ('Bit-Perfect Bypass', 'A/B Compare', 'PEQ 5 + 10', 'Anti-Ad',
                      'VBB', 'Studio AETHER', 'Dynamic Loudness', 'Time-Alignment',
                      'Limiter'):
            self.assertIn(block, dsp)
        # Настройки: яркость, Wi-Fi и вход в сервисное меню внизу.
        settings = ui[ui.index('id="screen-settings"'):ui.index('id="screen-service"')]
        self.assertIn('id="bl"', settings)
        self.assertIn('id="scanBtn"', settings)
        self.assertIn('id="toService"', settings)
        self.assertLess(settings.index('id="bl"'), settings.index('id="toService"'))
        # Сервисное меню: тон, MCLK, диагностика, Live OSD.
        service = ui[ui.index('id="screen-service"'):ui.index('<div id="toast">')]
        # Два независимых генератора: внутренний тон ядра DSP и сквозной
        # аудиотракт → ядро DSP (видимых имён чипов в блоке нет).
        self.assertIn('id="toneBtn"', service)
        self.assertIn('id="at32ToneBtn"', service)
        self.assertIn('Внутренний тон · ядро DSP', service)
        self.assertIn('Сквозной тестовый тон · аудиотракт → ядро DSP', service)
        gen = service[service.index('Тестовые генераторы'):
                      service.index('Синхронизация')]
        for chip in ('AT32', 'ESP32'):
            self.assertNotIn(chip, gen, f'{chip} не должен быть в генераторах')
        self.assertIn('id="mclkSw"', service)
        self.assertIn('id="dCpu"', service)
        self.assertIn('id="osdSw"', service)
        # Возврат из сервисного меню — тоже без перезагрузки.
        self.assertIn('$("backFromService").onclick = () => showScreen("settings");', ui)

    def test_player_volume_sits_above_source_and_play_icon_follows_mute(self):
        """Громкость — сразу под плеером; иконка транспорта меняется по MUTE."""
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        player = ui[ui.index('id="screen-player"'):ui.index('id="screen-dsp"')]
        # Порядок важен для телефона: полоса источников — самой первой под шапкой;
        # MUTE (§Часть2.3) живёт в Сервисном меню рядом с тон-генератором, а
        # блок громкости освобождён под длинный и плавный ползунок.
        self.assertLess(player.index('id="srcBtns"'), player.index('id="pPlay"'))
        self.assertLess(player.index('id="srcBtns"'), player.index('id="vol"'))
        self.assertNotIn('id="muteBtn"', player)
        service = ui[ui.index('id="screen-service"'):ui.index('<div id="toast">')]
        self.assertGreater(service.index('id="muteBtn"'),
                           service.index('id="toneBtn"'),
                           'MUTE sits next to the tone generator in Service')
        # Обе иконки в разметке, переключение — классом, а не генерацией SVG.
        self.assertIn('class="i-pause"', player)
        self.assertIn('class="i-play"', player)
        self.assertIn('.transport button.is-muted .i-play{display:block}', ui)
        self.assertIn('$("pPlay").classList.toggle("is-muted", showPlay);', ui)

    def test_live_osd_is_draggable_and_remembers_position(self):
        """Плашка OSD таскается мышью и пальцем, позиция — в localStorage."""
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        self.assertIn('id="osdGrip"', ui)
        self.assertIn('const OSD_POS_KEY = "omnia.osdPos";', ui)
        drag = ui.split('const osdGrip = $("osdGrip");', 1)[1].split('window.addEventListener("resize"', 1)[0]
        # pointer-события покрывают и мышь, и тачскрин одним кодом.
        for ev in ('pointerdown', 'pointermove', 'pointerup', 'pointercancel'):
            self.assertIn(f'osdGrip.addEventListener("{ev}"', drag)
        self.assertIn('setPointerCapture', drag)
        self.assertIn('osdSavePos(r.left, r.top);', drag)
        self.assertIn('JSON.stringify({x:Math.round(x), y:Math.round(y)})', ui)
        self.assertIn('osdApplyPos(osdLoadPos());', ui)
        # Утащить плашку за край и «потерять» нельзя.
        clamp = ui.split('function osdClamp(', 1)[1].split('\n}', 1)[0]
        self.assertIn('window.innerWidth - w - 4', clamp)
        self.assertIn('window.innerHeight - h - 4', clamp)
        # Тачскрин не прокручивает страницу при перетаскивании.
        self.assertIn('touch-action:none', ui)

    def test_state_light_slice_skips_wifi_and_temperature(self):
        """?light=1 — маленький срез для жеста громкости, без Wi-Fi и датчика."""
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        self.assertIn('static esp_err_t h_state_light(httpd_req_t *req)', web)
        light = web.split('static esp_err_t h_state_light', 1)[1].split('static esp_err_t h_state(httpd_req_t *req)', 1)[0]
        # Только то, что нужно бегунку и плееру.
        for field in ('vol_db', 'vol_target_db', 'muted', 'source', 'fs_hz'):
            self.assertIn(f'\\"{field}\\"', light)
        # Ни Wi-Fi-полей, ни SSID, ни температуры — их сбор и есть основная цена.
        for heavy in ('ap_ssid', 'sta_ssid', 'json_escape', 'metrics_temp_c10',
                      'last_disconnect_text', 'heap_caps_get_free_size'):
            self.assertNotIn(heavy, light)
        # Диспетчеризация по query «light=1».
        self.assertIn('httpd_query_key_value(query, "light", val, sizeof(val))', web)
        # Децибелы печатаются без %f: иначе -Wformat-truncation на маленьком буфере.
        self.assertIn('static void fmt_db_tenths(', web)
        self.assertNotIn('%.1f,\\\"vol_target_db\\\"', light)

    def test_volume_glide_is_smooth_and_bridge_does_not_retry_volume(self):
        """Плавность громкости: отдельный слив в AT32 и без ретраев в мосту.

        Регресс с железа: шаги ползунка шли с ramp 40 мс (слышно ступеньками), а
        потерянный ACK превращался в 3 попытки по 400 мс — мост занят, следующая
        команда (часто MUTE) ждала, кнопка «залипала».
        """
        dsp = (ROOT / 'src/at32/dsp_engine.c').read_text()
        self.assertIn('#define OMNIA_VOL_GLIDE_MS 120.0f', dsp)
        targets = dsp.split('static void update_volume_targets', 1)[1].split('\n}', 1)[0]
        self.assertIn('calc_slew_coeff(ctx->sample_rate_hz, OMNIA_VOL_GLIDE_MS)', targets)
        # ramp_ms == 0 — контракт «мгновенно» (Bit-Perfect должен входить в тот
        # же блок), а обычная команда громкости игнорирует его время.
        self.assertIn('if (ramp_ms == 0U) {', targets)
        self.assertIn('ctx->gain_slewing_coeff  = 1.0f;', targets)
        self.assertIn('ctx->servo_slewing_coeff = calc_slew_coeff(ctx->sample_rate_hz, OMNIA_VOL_SERVO_MS)', targets)

        bridge = (ROOT / 'src/esp32/at32_bridge.c').read_text()
        self.assertIn('#define BRIDGE_VOLUME_TIMEOUT_MS 60U', bridge)
        self.assertIn('(cmd == OMNIA_CMD_SET_VOLUME) ? 1 : BRIDGE_MAX_RETRIES', bridge)
        self.assertIn('BRIDGE_VOLUME_TIMEOUT_MS);', bridge)

        # UI: во время жеста шлём только изменившееся значение и лёгкий срез.
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        self.assertIn('function scheduleVolumeDuringDrag(){', ui)
        self.assertIn('if (volAckPending) return;', ui)
        self.assertIn('Math.abs(volDragLastSent - volPending) < 0.5', ui)
        self.assertIn('const path = volDragging ? "/api/state?light=1" : "/api/state";', ui)

    def test_player_sources_are_honest_stubs_without_tone_on_home(self):
        """Главная: активен «Стример», USB-DAC/MicroSD/BT — отключённые заготовки.

        Стендовый тон с главного экрана убран намеренно (регресс с железа: вход
        «Тон» легко включить случайно, и звук пропадает) — он живёт только в
        сервисном меню, где рядом написано «только стенд».
        """
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        player = ui[ui.index('id="screen-player"'):ui.index('id="screen-dsp"')]
        self.assertNotIn('Тон', player)
        # Все 4 входа одной горизонтальной полосой в самом верху (приёмка Б1).
        self.assertIn('class="card src-strip"', player)
        self.assertLess(player.index('id="srcBtns"'), player.index('id="pTrack"'))
        # Заготовки входов объявлены данными, а не разметкой.
        self.assertIn('const SRC = [', ui)
        start = ui.index('const SRC = [')
        srcs = ui[start:ui.index('];', start)]
        self.assertIn('{id:"esp32", name:"NETWORK",   on:true}', srcs)
        # Порядок полосы: NETWORK | USB / SD | USB-DAC | BLUETOOTH.
        self.assertLess(srcs.index('id:"esp32"'), srcs.index('id:"sd"'))
        self.assertLess(srcs.index('id:"sd"'), srcs.index('id:"usb"'))
        self.assertLess(srcs.index('id:"usb"'), srcs.index('id:"bt"'))
        # «Стример» как название входа больше не используется (как у Hi-Fi плееров).
        self.assertNotIn('"Стример"', (ROOT / 'src/esp32/web/omnia_ui.html').read_text())
        for stub, label in (('sd', 'USB / SD'), ('usb', 'USB-DAC'), ('bt', 'BLUETOOTH')):
            self.assertIn(f'{{id:"{stub}"', srcs)
            self.assertIn(f'name:"{label}"', srcs)
        self.assertNotIn('id:"tone"', srcs)
        # Отдельной карточки «Источник» внизу больше нет — она переехала наверх.
        self.assertNotIn('<div class="lbl">Источник</div>', player[player.index('id="pTrack"'):])
        self.assertIn('id="srcNote"', player)
        # Отключённая заготовка не отправляет команду и помечена классом stub.
        self.assertIn('b.classList.add("stub");', ui)
        self.assertIn('"#srcBtns button:not(.stub), button[data-fs], #muteBtn, #toneBtn, #at32ToneBtn"', ui)
        # Внутренний тон AT32 — режим источника, а не новый эндпоинт.
        self.assertIn('send("/api/source", {src: at32 ? "esp32" : "tone"});', ui)
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        self.assertEqual(web.count('"/api/tone"'), 1)
        self.assertNotIn('/api/tone/at32', web)

    def test_personas_and_ring_modes_are_client_side(self):
        """6 тем §8.2/§Часть2.3 и режимы кольца §8.4 — только в браузере."""
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        # Все шесть тем есть и переключаются CSS-переменными (§Часть2.3).
        for persona in ('obsidian', 'mcintosh', 'amber', 'pure', 'daylight',
                        'stealth'):
            self.assertIn(f'data-persona="{persona}"', ui)
        # Obsidian Cyan&Red — тема по умолчанию (:root), остальные — оверрайды.
        for persona in ('mcintosh', 'amber', 'pure', 'daylight', 'stealth'):
            self.assertIn(f'body[data-persona="{persona}"]', ui)
        self.assertIn('--acc:#38BDF8', ui)   # Obsidian Cyan&Red (§Часть2.3) по умолчанию
        self.assertIn('document.body.dataset.persona = name;', ui)
        self.assertIn('const PERSONAS = ["obsidian", "mcintosh", "amber", "pure", "daylight", "stealth"];', ui)
        # Светлая тема: не только переменные — тёмные rgba-подложки тоже
        # перекрыты, иначе на белом фоне текст и бейджи «слепнут».
        daylight = ui.split('body[data-persona="daylight"]{', 1)[1].split('\n  }', 1)[0]
        for var in ('--bg:#f', '--card:#ffffff', '--txt:#12181d', '--acc:#'):
            self.assertIn(var, daylight)
        self.assertIn('body[data-persona="daylight"] #link{', ui)
        self.assertIn('body[data-persona="daylight"] button.sel{', ui)
        # Переключение темы не ходит на устройство: ни api(), ни fetch().
        start = ui.index('function applyPersona(')
        block = ui[start:ui.index('document.querySelectorAll("#personaBtns button")')]
        self.assertNotIn('api(', block)
        self.assertNotIn('fetch(', block)
        self.assertIn('localStorage.setItem("omnia.persona", name)', ui)
        # Режимы кольца из §8.4 включая фирменный Lub-Dub Heartbeat.
        for ring in ('music', 'breathe', 'ruby', 'heartbeat'):
            self.assertIn(f'data-ring="{ring}"', ui)
        self.assertIn('const RING_MODES = ["music", "breathe", "ruby", "heartbeat"];', ui)
        self.assertIn('localStorage.setItem("omnia.ring", name)', ui)
        # Кольцо пока заготовка: никаких новых HTTP-эндпоинтов.
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        for uri in ('/api/ring', '/api/persona', '/api/theme'):
            self.assertNotIn(uri, web)

    def test_settings_hold_automation_stubs_and_service_entry(self):
        """Настройки: USB-триггер и ИК-пульт как заготовки, сервисное меню внизу."""
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        settings = ui[ui.index('id=\"screen-settings\"'):ui.index('id=\"screen-service\"')]
        # Заготовки отключены (disabled): включатся вместе с драйверами.
        self.assertIn('id="usbTrigSw" disabled', settings)
        self.assertIn('id="irSw" disabled', settings)
        self.assertIn('Авто-триггер USB-DAC', settings)
        self.assertIn('ИК-пульт', settings)
        # Кнопка сервисного меню — последняя карточка экрана.
        self.assertLess(settings.index('id="usbTrigSw"'), settings.index('id="toService"'))
        self.assertLess(settings.index('id="wifiSave"'), settings.index('id="toService"'))
        self.assertLess(settings.index('id="bl"'), settings.index('id="toService"'))

    def test_live_osd_monitor_uses_light_sys_metrics(self):
        """Live OSD: плавающая плашка и лёгкие поля sys в /api/state."""
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        self.assertIn('id="osd"', ui)
        self.assertIn('function renderOsd()', ui)
        self.assertIn('if (!osdOn()) { box.classList.add("hide"); return; }', ui)
        self.assertIn('backdrop-filter:blur', ui)
        # Метрики берутся из состояния (WS/HTTP), а не отдельными запросами.
        for field in ('o1', 'o2', 'o3', 'o5', 'o6'):
            self.assertIn(f'$("{field}").textContent', ui)
        # В прошивке — только лёгкие чтения счётчиков и регистра температуры.
        self.assertIn('\\"sys\\":{\\"heap_free\\":%u,\\"heap_min\\":%u,\\"heap_block\\":%u,', web)
        self.assertIn('heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)', web)
        self.assertIn('heap_caps_get_free_size(MALLOC_CAP_SPIRAM)', web)
        self.assertIn('temperature_sensor_get_celsius', web)
        self.assertNotIn('uxTaskGetSystemState', web)      # тяжёлых опросов нет
        # Поле есть и в offline-ветке: OSD живёт без аудиоядра.
        self.assertEqual(web.count('\\"sys\\":{'), 2)

    def test_backlight_keeps_requested_value_without_display(self):
        """Яркость: запрошенное значение в RAM+NVS и отдаётся даже без экрана."""
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        lcd = (ROOT / 'src/esp32/lcd_st7789.c').read_text()
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        # Запрошенная яркость хранится отдельно от применённой и живёт в NVS.
        self.assertIn('static uint8_t s_bl_target', web)
        self.assertIn('nvs_set_u8(h, OMNIA_WEB_BL_KEY, pct)', web)
        self.assertIn('nvs_get_u8(h, OMNIA_WEB_BL_KEY, &pct)', web)
        self.assertIn('uint8_t omnia_web_backlight_target(void)', web)
        self.assertIn('bool omnia_web_backlight_applied(void)', web)
        self.assertIn('bool omnia_lcd_backlight_ready(void)', lcd)
        # В состоянии — target + applied, причём и при online:false.
        self.assertIn('\\"backlight\\":%u,\\"backlight_applied\\":%s', web)
        self.assertEqual(web.count('omnia_web_backlight_applied()'), 3)
        self.assertEqual(web.count('(unsigned)omnia_web_backlight_target()'), 2)
        # Команда всегда запоминает значение и отвечает applied, а не ошибкой.
        self.assertIn('s_bl_target = want;', web)
        self.assertIn('bl_save(want);', web)
        self.assertNotIn('OMNIA_WEB_ERR_AT32);\n    }\n    omnia_ws_notify();', web)
        # UI держит бегунок за пользователем, как у громкости.
        self.assertIn('let blDragging = false, blPending = null;', ui)
        self.assertIn('if (!blDragging && blPending === null) {', ui)
        self.assertIn('blPending = v;', ui)
        self.assertIn('addEventListener("pointerdown"', ui)

    def test_header_is_product_branding_with_transport_badge(self):
        """Шапка: OMNIA / NETWORK AUDIO STREAMER + статусы + навигация SPA."""
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        header = ui[ui.index('<header>'):ui.index('</header>')]
        self.assertIn('<h1>OMNIA</h1>', header)
        self.assertIn('Network Audio Streamer', header)
        self.assertNotIn('Fla', header)          # никакого «флагманский/flagship»
        self.assertIn('id="link"', header)
        self.assertIn('id="tr"', header)
        self.assertNotIn('AT32', header)
        # §Часть3.2: при активной AT32 бейдж — просто «Active».
        self.assertIn('on ? "Active" : "DSP V-Core • No Link"', ui)
        self.assertIn('"DSP V-Core • No Link"', ui)
        self.assertNotIn('AT32 на связи', ui)
        # Канал связи виден текстом, а не только в title.
        self.assertIn('tr.textContent = wsConnected ? "WebSocket" : "HTTP";', ui)
        self.assertIn('#tr.ws{', ui)
        self.assertIn('#tr.http{', ui)
        # AT32 остаётся только в диагностике сервисного меню.
        self.assertIn('id="dBus"', ui)
        self.assertIn('AT32 отвечает', ui)
        self.assertIn('id="dTr"', ui)
        # Навигация: три экрана иконками, переключение без перезагрузки.
        for screen in ('player', 'dsp', 'settings'):
            self.assertIn(f'data-screen="{screen}"', header)
        self.assertIn('<svg', header)

    def test_spa_screens_and_client_side_routing(self):
        """Три экрана + сервисное меню: переключение только в браузере."""
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        for name in ('player', 'dsp', 'settings', 'service'):
            self.assertIn(f'id="screen-{name}"', ui)
        # Роутинг в браузере: класс active и hash, без запросов к устройству.
        self.assertIn('const SCREENS = ["player", "dsp", "settings", "service"];', ui)
        self.assertIn('function showScreen(name, remember)', ui)
        self.assertIn("s.classList.toggle(\"active\", s.id === \"screen-\" + name)", ui)
        self.assertIn('window.addEventListener("hashchange"', ui)
        self.assertIn('history.replaceState(null, "", "#" + name)', ui)
        # Экран «Плеер»: карточка воспроизведения и источник.
        player = ui[ui.index('id="screen-player"'):ui.index('id="screen-dsp"')]
        self.assertIn('id="pPlay"', player)
        self.assertIn('id="pTrack"', player)
        self.assertIn('id="srcBtns"', player)
        # §Часть2.3: MUTE переехал в Сервисное меню — на плеере его нет.
        self.assertNotIn('id="muteBtn"', player)
        self.assertIn('id="vol"', player)
        # Частота/кодек и честная цепочка сигнала — на самой карточке (§8.5).
        for badge in ('id="pFs"', 'id="pCodec"', 'id="pChain"'):
            self.assertIn(badge, player)
        # Fs — инженерная ручная настройка в сервисном меню, не в DSP Studio.
        dsp = ui[ui.index('id="screen-dsp"'):ui.index('id="screen-settings"')]
        self.assertNotIn('data-fs="44100"', dsp)
        self.assertNotIn('data-fs="48000"', dsp)
        for block in ('Bit-Perfect Bypass', 'A/B Compare', 'PEQ 5 + 10', 'Anti-Ad',
                      'VBB', 'Studio AETHER', 'Dynamic Loudness', 'Time-Alignment',
                      'Limiter'):
            self.assertIn(block, dsp)
        # Настройки: яркость, Wi-Fi и вход в сервисное меню внизу.
        settings = ui[ui.index('id="screen-settings"'):ui.index('id="screen-service"')]
        self.assertIn('id="bl"', settings)
        self.assertIn('id="scanBtn"', settings)
        self.assertIn('id="toService"', settings)
        self.assertLess(settings.index('id="bl"'), settings.index('id="toService"'))
        # Сервисное меню: тон, MCLK, диагностика, Live OSD.
        service = ui[ui.index('id="screen-service"'):ui.index('<div id="toast">')]
        # Два независимых генератора: внутренний тон ядра DSP и сквозной
        # аудиотракт → ядро DSP (видимых имён чипов в блоке нет).
        self.assertIn('id="toneBtn"', service)
        self.assertIn('id="at32ToneBtn"', service)
        self.assertIn('Внутренний тон · ядро DSP', service)
        self.assertIn('Сквозной тестовый тон · аудиотракт → ядро DSP', service)
        gen = service[service.index('Тестовые генераторы'):
                      service.index('Синхронизация')]
        for chip in ('AT32', 'ESP32'):
            self.assertNotIn(chip, gen, f'{chip} не должен быть в генераторах')
        self.assertIn('id="mclkSw"', service)
        self.assertIn('id="dCpu"', service)
        self.assertIn('id="osdSw"', service)
        # Возврат из сервисного меню — тоже без перезагрузки.
        self.assertIn('$("backFromService").onclick = () => showScreen("settings");', ui)

    def test_live_osd_monitor_uses_light_sys_metrics(self):
        """Live OSD: плавающая плашка и лёгкие поля sys в /api/state."""
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        self.assertIn('id="osd"', ui)
        self.assertIn('function renderOsd()', ui)
        self.assertIn('if (!osdOn()) { box.classList.add("hide"); return; }', ui)
        self.assertIn('backdrop-filter:blur', ui)
        # Метрики берутся из состояния (WS/HTTP), а не отдельными запросами.
        for field in ('o1', 'o2', 'o3', 'o5', 'o6'):
            self.assertIn(f'$("{field}").textContent', ui)
        # В прошивке — только лёгкие чтения счётчиков и регистра температуры.
        self.assertIn('\\"sys\\":{\\"heap_free\\":%u,\\"heap_min\\":%u,\\"heap_block\\":%u,', web)
        self.assertIn('heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)', web)
        self.assertIn('heap_caps_get_free_size(MALLOC_CAP_SPIRAM)', web)
        self.assertIn('temperature_sensor_get_celsius', web)
        self.assertNotIn('uxTaskGetSystemState', web)      # тяжёлых опросов нет
        # Поле есть и в offline-ветке: OSD живёт без аудиоядра.
        self.assertEqual(web.count('\\"sys\\":{'), 2)

    def test_service_menu_keeps_engineering_controls_off_player(self):
        """Инженерное — только в сервисном меню, плеер остаётся чистым.

        После перехода на SPA «главный экран» — это секция #screen-player, а не
        весь документ: проверяем, что стендовый тон, MCLK, диагностика и яркость
        не просочились на плеер.
        """
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        player = ui[ui.index('id="screen-player"'):ui.index('id="screen-dsp"')]
        for control in ('id="vol"', 'id="srcBtns"'):
            self.assertIn(control, player)
        # §Часть2.3: MUTE переехал в сервисное меню — рядом с тон-генератором.
        self.assertNotIn('id="muteBtn"', player)
        self.assertIn('id="muteBtn"',
                      ui[ui.index('id="screen-service"'):ui.index('<div id="toast">')])
        for control in ('id="toneBtn"', 'id="mclkSw"', 'id="dCpu"', 'id="wifiSave"',
                        'id="bl"', 'id="osd"'):
            self.assertNotIn(control, player)
            self.assertIn(control, ui)
        service = ui[ui.index('id="screen-service"'):ui.index('<div id="toast">')]
        for control in ('id="toneBtn"', 'id="mclkSw"', 'id="dCpu"', 'id="osdSw"'):
            self.assertIn(control, service)
        # Раскрытое состояние больше не нужно: экран — отдельная секция SPA,
        # её выбор запоминается в localStorage.
        self.assertIn('localStorage.setItem("omnia.screen", name)', ui)

    def test_osd_metrics_cost_and_tsens_optional_dependency(self):
        """Метрики OSD: только счётчики аллокатора + датчик температуры.

        Тяжёлых обходов (uxTaskGetSystemState, esp_get_free_heap_size с
        фрагментацией) быть не должно: сборка состояния идёт раз в секунду и на
        каждый пуш WS.
        """
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        self.assertIn('#include "esp_heap_caps.h"', web)
        self.assertIn('#include "driver/temperature_sensor.h"', web)
        self.assertIn('static void metrics_temp_init_once(void)', web)
        for heavy in ('uxTaskGetSystemState', 'vTaskGetRunTimeStats',
                      'heap_caps_print_heap_info', 'esp_get_free_heap_size'):
            self.assertNotIn(heavy, web)
        # Буфер состояния обязан вмещать JSON с sys-полями, radio-идентичностью
        # (§7.2) и полями битности/битрейта (Этап 2.1) — иначе обрезка на
        # /api/state и в WS-пуше. Стабилизация 24/7: 2304 Б живут в статике
        # Octal PSRAM, а НЕ на стеке httpd-задачи (дефицит внутренней SRAM).
        self.assertIn('static EXT_RAM_BSS_ATTR char s_state_buf[2304];', web)
        self.assertNotIn('char buf[2304];', web)
        ws = (ROOT / 'src/esp32/web/omnia_ws.c').read_text()
        self.assertIn('#define OMNIA_WS_TX_MAX          2304U', ws)
        # esp_driver_tsens подключается только если он есть в дереве IDF:
        # в IDF 5.3 это отдельный компонент, в старой ветке PlatformIO — часть driver.
        cmake = (ROOT / 'src/esp32/CMakeLists.txt').read_text()
        self.assertIn('omnia_optional_tsens.cmake', cmake)
        self.assertNotIn('    esp_driver_tsens\n)', cmake)
        opt = (ROOT / 'cmake/omnia_optional_tsens.cmake').read_text()
        self.assertIn('esp_driver_tsens/include/driver/temperature_sensor.h', opt)
        self.assertIn('list(APPEND OMNIA_ESP32_REQUIRES esp_driver_tsens)', opt)

    def test_legacy_and_deferred_default_off(self):
        text = (ROOT / 'src/at32/include/omnia_at32.h').read_text()
        for feature in ('BT', 'USB_DAC'):
            self.assertRegex(text, rf'#define\s+OMNIA_ENABLE_{feature}\s+0\b')
        storage = (ROOT / 'src/at32/spi_flash_sfdp.c').read_text()
        self.assertIn('#if 0', storage)
        self.assertIn('quarantined legacy implementation', storage)

    def test_stage2_1_unified_start_flagship_and_playlist(self):
        """Этап 2.1: единый стартовый watchdog (10 с, без 35-с циклов
        Auto-Heal), yield от task_wdt, пакетное чтение 16 КиБ, флагманские
        бейджи битности/битрейта, FLAC-фильтр по тегам, CSV ё-радио и
        автозапуск последней станции/источника при подаче питания."""
        radio = (ROOT / 'src/esp32/web/omnia_radio.c').read_text()
        radio_h = (ROOT / 'src/esp32/web/omnia_radio.h').read_text()
        wd_h = (ROOT / 'src/esp32/web/omnia_start_watchdog.h').read_text()
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        web_h = (ROOT / 'src/esp32/web/omnia_web.h').read_text()
        parser = (ROOT / 'src/esp32/web/omnia_radio_parser.c').read_text()
        fav = (ROOT / 'src/esp32/web/omnia_radio_favorites.c').read_text()
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        main_c = (ROOT / 'src/esp32/main.c').read_text()

        # --- 1) Единый стартовый watchdog: снятие капа только после
        # устойчивого PLAYING (гейт prebuffer-буфера), не по первому кадру.
        write_block = radio[radio.index('static void write_pcm_s32('):
                            radio.index('static session_codec_t detect_session_codec(')]
        self.assertNotIn('omnia_start_wd_started', write_block,
                         'кап снимается только в radio_decoder_task')
        self.assertIn(
            'stream_active(generation) && !omnia_audio_pcm_is_buffering()) {',
            radio)
        self.assertIn('const bool buffering_stuck = s_start_wd.start_completed',
                      radio,
                      'BUFFERING-watchdog на старте выключен (не хватает старт)')
        ah = radio[radio.index('static bool autoheal_wait('):
                   radio.index('static void run_station(')]
        self.assertIn('if (!s_start_wd.start_completed)', ah,
                      'до устойчивого PLAYING — не цикл 5×700мс, а стартовые правила')
        self.assertIn('omnia_start_wd_take_fast_reconnect', ah)
        self.assertIn('Старт эфира не удался: %s — поток остановлен', ah)
        self.assertIn('пока start_completed == false', wd_h)
        # Динамический кап (функция цели буфера) и 1 быстрый реконнект —
        # в чистом watchdog (п.1: 4000 мс → 20 с, мёртвый поток — STALL 6 с).
        self.assertIn('static inline int64_t omnia_start_timeout_us(uint32_t target_ms)',
                      wd_h)
        self.assertIn('OMNIA_START_TIMEOUT_MIN_US', wd_h)
        self.assertIn('if (!autoheal_wait(cmd->generation, &reconnect_retries',
                      radio[radio.index('static void run_station('):])

        # --- 2) task_wdt на Core 1: уступка каждые ≥10 мс активной работы.
        self.assertRegex(radio, r'#define RADIO_DECODER_YIELD_INTERVAL_US')
        self.assertIn('now_us - *last_yield_us >= RADIO_DECODER_YIELD_INTERVAL_US',
                      radio)
        self.assertIn('vTaskDelay(pdMS_TO_TICKS(1))', radio)

        # --- 3) Пакетное чтение TLS 16 КиБ без искусственных пауз.
        self.assertRegex(radio, r'#define RADIO_HTTP_READ_BYTES\s+16384U')
        self.assertIn('sizeof(s_worker.http_read_scratch)', radio)

        # --- 4) Флагманские бейджи: bits_per_sample + bitrate_kbps везде.
        self.assertIn('uint8_t  bits_per_sample;', radio_h)
        self.assertIn('s_plugin_format.valid_bits', radio)
        self.assertIn('s_state.bits_per_sample = 16U', radio)      # MP3
        self.assertIn('omnia_web_format_radio_json(&radio_snap', web)  # /api/state (через снимок)
        web_api = (ROOT / 'src/esp32/web/omnia_web_api.c').read_text()
        self.assertIn('\\"bits_per_sample\\":', web_api)            # /api/state и /api/radio
        self.assertIn('icy-br', parser)
        self.assertIn('bits_per_sample', ui)
        self.assertIn('FLAC|ALAC|WAV|AIFF|APE', ui)
        for token in ('-BIT', ' KBPS', ' КГЦ'):
            self.assertIn(token, ui)

        # --- 5) FLAC-фильтр по codec + названию + тегам.
        self.assertIn('station.tags', ui)
        self.assertIn('entry.flac', ui)
        self.assertIn('format === "flac"', ui)

        # --- 6) CSV ё-радио: импорт в парсере плейлистов + экспорт из API.
        self.assertIn('csv_detect_delim', fav)
        self.assertIn('csv_split_line', fav)
        self.assertIn('playlist_append_csv', fav)
        self.assertIn('strcmp(format, "csv")', web)
        self.assertIn('radio_favorites_send_csv', web)
        self.assertIn('radioExport("csv")', ui)
        self.assertIn('.csv', ui)   # input accept

        # --- 7) Автозапуск: NVS-ключи, API, задача возобновления.
        self.assertIn('#define OMNIA_WEB_AUTOPLAY_KEY', web)
        self.assertEqual(web.count('"/api/autoplay"'), 2, 'GET + POST')
        h_auto = web[web.index('static esp_err_t h_autoplay('):
                     web.index('/* POST /api/tone')]
        self.assertIn('check_csrf', h_auto)
        self.assertIn('omnia_web_autoplay_enabled', web_h)
        self.assertIn('omnia_web_save_last_source', web_h)
        self.assertIn('radio_save_last_station', radio)
        self.assertIn('void omnia_radio_get_last(', radio_h)
        self.assertIn('static void autoplay_task(', main_c)
        self.assertIn('xTaskCreate(autoplay_task', main_c)
        self.assertIn('omnia_radio_get_last(url', main_c)
        self.assertIn('id="autoplaySw"', ui)
        self.assertIn('api("/api/autoplay"', ui)
        # h_source запоминает последний источник (после успешной команды).
        h_src = web[web.index('static esp_err_t h_source('):
                    web.index('static esp_err_t h_autoplay(')]
        self.assertIn('omnia_web_save_last_source(s.source)', h_src)

    def test_stage2_1_hotfix_tab_csv_yield250_gapless_autoplay_top(self):
        """Хотфикс по живым логам с d7f6e56: настоящие .csv ё-радио с
        табуляцией «Название\\tURL\\t0»; снятие ~50 % потери CPU декодера
        (исторически при HZ=100; сейчас HZ=1000, yield раз в 250 мс) при
        неизменном 10-секундном стартовом капе и старте по выбранному
        пресету (600/1500/2500 мс);
        gapless Auto-Heal: при FIN во время PLAYING PCM-кольцо не сбрасывается
        и I2S не глушится, пока подушка готового звука цела; Autoplay —
        в самом верху настроек."""
        fav = (ROOT / 'src/esp32/web/omnia_radio_favorites.c').read_text()
        radio = (ROOT / 'src/esp32/web/omnia_radio.c').read_text()
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        prebuffer = (ROOT / 'src/esp32/include/omnia_pcm_prebuffer.h').read_text()
        watchdog = (ROOT / 'src/esp32/web/omnia_start_watchdog.h').read_text()

        # 1) Серверный парсер CSV: '\t' — третий кандидат разделителя.
        self.assertIn("static const char delims[3] = { ';', ',', '\\t' };", fav)
        self.assertIn("Название\\tURL\\t0", fav)
        # UI-валидация: те же три разделителя, включая табуляцию.
        self.assertIn('function radioCsvHasUrlColumn', ui)
        self.assertIn("[';', ',', '\\t']", ui)

        # 2) Yield декодера раз в 250 мс: при HZ=1000 1 тик = 1 мс, доля пауз
        # ≤ 0.4 %, запас до порога task_wdt (5 с) — 20×.
        self.assertRegex(radio,
                         r'#define RADIO_DECODER_YIELD_INTERVAL_US \(250LL \* 1000LL\)')
        self.assertIn('vTaskDelay(pdMS_TO_TICKS(1))', radio)
        # Стартовые правила: минимум 600 мс подушки и динамический кап
        # 12–20 с по активной цели (п.1: дальние Hi-Res FLAC из Чили).
        self.assertRegex(prebuffer, r'#define OMNIA_PCM_PREBUFFER_MIN_MS\s+600U')
        self.assertIn('#define OMNIA_START_TIMEOUT_MIN_US    (12LL * 1000000LL)',
                      watchdog)
        self.assertIn('omnia_start_timeout_us(uint32_t target_ms)', watchdog)
        # Кап задаётся от активной цели каждый цикл декодера.
        self.assertIn('omnia_start_wd_set_target(&s_start_wd, omnia_audio_get_prebuffer_ms())',
                      radio)

        # 3) Gapless: при FIN/RST с целой подушкой кольцо не сбрасывают.
        ah = radio[radio.index('static bool autoheal_wait('):
                   radio.index('static void run_station(')]
        self.assertIn('gapless_pcm_ready', ah)
        self.assertIn('gapless_socket_reason', ah)
        self.assertNotIn('stream_reset', ah)        # autoheal не трогает кольцо
        self.assertNotIn('OMNIA_CMD_MUTE', ah)      # и не глушит I2S
        self.assertIn('if (!s_start_wd.start_completed)', ah)  # старт-правила целы

        # 4) Autoplay — в самом верху экрана настроек, переключатель один.
        settings = ui[ui.index('id="screen-settings"'):ui.index('id="screen-service"')]
        self.assertIn('Автозапуск при включении (Autoplay)', settings)
        self.assertLess(settings.index('id="autoplaySw"'), settings.index('id="bl"'),
                        'переключатель автозапуска должен быть выше первой карточки «Экран»')
        self.assertEqual(ui.count('id="autoplaySw"'), 1)

    def test_stabilization_24_7_machinegun_dma52_core1_ogg_eos(self):
        """Стабилизация 24/7 по итогам полного прогона всех форматов
        (MP3/AAC 320k, FLAC 16/24 44.1-192 кГц, Ogg-FLAC):

        1) Tmr Svc (stack overflow) и дефицит внутренней SRAM: стек таймера
           4096, буфер состояния 2304 Б из стека — в статик PSRAM;
        2) 23-мс «пулемёт» на пачковых потоках убран: ранний выход по
           KEEP_FRAMES удалён, гейт закрывается только при used == 0;
        3) DMA I2S 13 × 512 = 52 КБ (~140-160 мс) вместо 80 КБ;
        4) декодер возвращён на Core 1 (IDLE0 TWDT), yield-хелпер во всех
           ветках цикла включая поиск кадра;
        5) MIME audio/aac/aacp → AAC-декодер (никогда minimp3), ID3
           v2.3/v2.4 детектируется и пропускается;
        6) логический OggS EOS живой сессии не даёт EOF — сегментный
           рестарт Ogg-FLAC;
        7) импорт плейлиста ?mode=append|replace;
        8) тумблер «Сейчас играет» (+/✓-акцент, повторное нажатие снимает),
           нейтральный бейдж до захвата кодека, реальный KBPS у FLAC;
        9) кнопка ↑ в дневной теме — светлая карточка со стрелкой.
        """
        audio = (ROOT / 'src/esp32/audio_i2s_slave.c').read_text()
        gate_h = (ROOT / 'src/esp32/include/omnia_pcm_prebuffer.h').read_text()
        gate_c = (ROOT / 'src/esp32/omnia_pcm_prebuffer.c').read_text()
        esp32 = (ROOT / 'src/esp32/include/omnia_esp32.h').read_text()
        radio = (ROOT / 'src/esp32/web/omnia_radio.c').read_text()
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        wifi = (ROOT / 'src/esp32/web/omnia_wifi.c').read_text()
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        sdkconfig = (ROOT / 'sdkconfig.defaults').read_text()
        flac = (ROOT / 'src/esp32/web/omnia_flac_decoder.cpp').read_text()
        fav_h = (ROOT / 'src/esp32/web/omnia_radio_favorites.h').read_text()
        flac_test = (ROOT / 'tests/test_flac_decoder.cpp').read_text()

        # --- 1) Tmr Svc + внутренняя SRAM.
        self.assertIn('CONFIG_FREERTOS_TIMER_TASK_STACK_DEPTH=4096', sdkconfig)
        self.assertIn('Аудит колбэков программных таймеров FreeRTOS', wifi)
        self.assertIn('static EXT_RAM_BSS_ATTR char s_state_buf[2304];', web)
        self.assertNotIn('char buf[2304];', web)

        # --- 2) Анти-«пулемёт»: без KEEP_FRAMES; used == 0 → полная подушка.
        self.assertNotIn('OMNIA_PCM_PREBUFFER_KEEP_FRAMES', gate_h)
        self.assertNotIn('KEEP_FRAMES', gate_c)
        self.assertNotIn('KEEP_FRAMES', audio)
        # used > 0 при открытом гейте → кадры уходят в DMA (гейт закрывается
        # только при РЕАЛЬНОМ опустошении avail == 0).
        self.assertIn('if (avail_frames == 0U)', audio)
        self.assertIn('feed_frames = got;', audio)
        self.assertIn('omnia_pcm_prebuffer_note_underrun(&g_pcm_prebuffer);', audio)
        self.assertRegex(gate_h, r'OMNIA_PCM_PREBUFFER_MIN_MS\s+600U')
        self.assertRegex(gate_h, r'OMNIA_PCM_PREBUFFER_MAX_MS\s+2500U')
        self.assertRegex(gate_h, r'OMNIA_PCM_PREBUFFER_ADAPT_SPAN_MS\s+100U')
        # Стартовый порог и плавное окно 600-700 мс без раннего выхода.
        self.assertIn('return false;', gate_c)

        # --- 3) DMA: 13 × 512 × 8 Б = 52 КБ (~139-151 мс автономности).
        self.assertIn('#define OMNIA_DMA_DESC_COUNT            13U', esp32)
        self.assertIn('#define OMNIA_DMA_FRAMES_PER_DESC       512U', esp32)

        # --- 4) Декодер на Core 1, yield-хелпер во всех ветках.
        self.assertIn('&s_decoder_tcb, 1)', radio)
        self.assertNotIn('&s_decoder_tcb, 0)', radio)
        self.assertIn('static void decoder_yield_if_due(int64_t *last_yield_us)',
                      radio)
        self.assertGreaterEqual(radio.count('decoder_yield_if_due(&last_yield_us)'),
                                3, 'вершина цикла + после mp3dec + no-sync discard')
        self.assertIn('vTaskDelay(pdMS_TO_TICKS(1))', radio)

        # --- 5) AAC по MIME; ID3 v2.3/v2.4; детекция ждёт конца тега.
        self.assertIn('const bool content_aac', radio)
        self.assertIn('if (content_aac) return SESSION_AAC;', radio)
        self.assertIn('(b[3] == 3U || b[3] == 4U)', radio)
        self.assertNotIn('b[3] == 0x04U + 0x03U', radio)
        self.assertIn('id3_skip_remaining == 0U', radio)

        # --- 6) Ogg-FLAC: логический EOS не рвёт живую сессию.
        self.assertIn('if (pkt.is_eos)', flac)
        self.assertIn('soft_reset_logical_stream();', flac)
        self.assertIn('test_ogg_eos_segment_restart', flac_test)

        # --- 7) Импорт: ?mode=append|replace + merge-парсер.
        self.assertIn('httpd_query_key_value(query, "mode"', web)
        self.assertIn('omnia_radio_favorites_parse_playlist_merge', web)
        self.assertIn('omnia_radio_favorites_parse_playlist_merge', fav_h)

        # --- 8/9) UI: тумблер, бейджи, режим импорта, дневная кнопка ↑.
        self.assertIn('id="radioImportMode"', ui)
        self.assertIn('<option value="append">Добавить к текущему</option>', ui)
        self.assertIn('"?mode=" + mode', ui)
        self.assertIn('now.setAttribute("aria-pressed"', ui)
        self.assertIn('#radioNowAdd[aria-pressed="true"]', ui)
        self.assertIn('await radioFavoriteRemove(saved.url)', ui)
        self.assertIn('radioClip(name, 95)', ui)
        self.assertIn('radioClip(url, 1023)', ui)
        self.assertIn('"~" + kbps + " KBPS"', ui)
        self.assertIn('"поток • ожидание фрейма..."', ui)
        self.assertIn('body[data-persona="daylight"] #toTop', ui)

        # Ogg-FLAC content-type-гейт и накопление ≥128 байт — не тронуты.
        self.assertIn('!text_contains_ci(content_type, "ogg")', radio)
        self.assertIn('if (content_type_is_unsupported(s_parser.content_type, s_worker.url))',
                      radio)
        self.assertIn('#define RADIO_CODEC_DETECT_MIN_BYTES   128U', radio)
        self.assertIn('available < RADIO_CODEC_DETECT_MIN_BYTES && !eof', radio)
        # Сигнатура OggS + fLaC внутри первых 512 байт — детекция цела.
        self.assertIn("'fLaC'", radio)

    def test_sram_audit_pipeline_and_flagship_ui_polish(self):
        """Часть A (аудит SRAM, 600–700 мс, 0 мс gapless reconnect, Ogg-FLAC,
        стабильный KBPS) + Часть B (STOP хранит станцию, MUTE в плеере,
        длинный ползунок громкости, компактная полоса источников без мусора)."""
        sdk = (ROOT / 'sdkconfig.defaults').read_text()
        for opt in (
            'CONFIG_SPIRAM_USE_MALLOC=y',
            'CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=2048',
            'CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL=65536',
            'CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY=y',
            'CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y',
        ):
            self.assertIn(opt, sdk)

        lcd = (ROOT / 'src/esp32/lcd_st7789.c').read_text()
        self.assertIn('#define LCD_STRIP_LINES     16', lcd)
        self.assertIn('.max_transfer_bytes = LCD_STRIP_BYTES', lcd)
        self.assertIn('MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT', lcd)
        self.assertIn('s_dma_strip = heap_caps_malloc(LCD_STRIP_BYTES', lcd)

        psram_h = (ROOT / 'src/esp32/third_party/psram_compat.hpp').read_text()
        self.assertIn('MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT', psram_h)
        flac_core = re.sub(
            r'/\*.*?\*/|//[^\n]*', '',
            (ROOT / 'src/esp32/third_party/flac_decoder/flac_decoder.cpp').read_text(),
            flags=re.S,
        )
        self.assertNotIn('std::malloc', flac_core)
        self.assertNotIn('MALLOC_CAP_INTERNAL', flac_core)
        self.assertNotIn('std::vector', flac_core)
        self.assertIn('ps_ptr<int32_t>', flac_core)

        aac = (ROOT / 'src/esp32/web/omnia_aac_decoder.cpp').read_text()
        # Сырой кадр до downmix: 8 ch × 2048 сэмплов (SBR ×2) = 16384 int16.
        self.assertIn('OMNIA_AAC_EXT_BSS int16_t g_pcm16[16384];', aac)
        # П.2: вендорный downMatrix=1 на 5.1 отдавал тишину — сводим сами.
        self.assertIn('conf->downMatrix = 0;', aac)
        self.assertIn('aac_downmix_inplace', aac)
        self.assertIn('OMNIA_AAC_LOGI', aac)

        radio = (ROOT / 'src/esp32/web/omnia_radio.c').read_text()
        self.assertIn('EXT_RAM_BSS_ATTR static mp3dec_t s_mp3;', radio)
        self.assertIn('EXT_RAM_BSS_ATTR static omnia_radio_status_t s_state;', radio)
        self.assertIn('EXT_RAM_BSS_ATTR static radio_cmd_t s_submit_command;', radio)
        self.assertIn('#define RADIO_PLUGIN_WINDOW_BYTES    65536U', radio)
        self.assertIn('#define RADIO_GAPLESS_RECONNECT_DELAY_MS 0U', radio)
        self.assertIn('.keep_alive_enable = true', radio)
        self.assertIn('#include "omnia_bitrate.h"', radio)
        self.assertIn('consumed == 0U && produced == 0U', radio)
        # STOP не затирает метаданные станции (очистка только при PLAY).
        qcmd_start = radio.index('static esp_err_t queue_command_ex(')
        qcmd = radio[qcmd_start:radio.index('\nstatic ', qcmd_start + 1)]
        qcmd_mux = qcmd[qcmd.index('portENTER_CRITICAL(&s_state_mux);'):]
        self.assertLess(qcmd_mux.index('if (kind == RADIO_CMD_PLAY)'),
                        qcmd_mux.index("s_state.title[0] = '\\0';"))
        self.assertLess(qcmd_mux.index('if (kind == RADIO_CMD_PLAY)'),
                        qcmd_mux.index("s_state.codec[0] = '\\0';"))
        # omnia_radio_set_paused не кладёт omnia_radio_status_t на стек httpd.
        paused_fn = radio[radio.index('esp_err_t omnia_radio_set_paused('):
                          radio.index('void omnia_radio_stop(')]
        paused_code = re.sub(r'/\*.*?\*/', '', paused_fn, flags=re.S)
        self.assertNotIn('omnia_radio_status_t', paused_code)

        # 8 проверенных non-flash/non-NVS задач со стеками в PSRAM.
        for path, name in (
            ('src/esp32/web/omnia_radio.c', 'omnia_radio'),
            ('src/esp32/web/omnia_radio.c', 'omnia_decode'),
            ('src/esp32/omnia_mdns.c', 'omnia_mdns'),
            ('src/esp32/web/omnia_web.c', 'omnia_tone_start'),
            ('src/esp32/web/omnia_ws.c', 'omnia_ws_push'),
            ('src/esp32/rgb_lubdub.c', 'omnia_rgb'),
            ('src/esp32/at32_bridge.c', 'at32_uart_rx'),
            ('src/esp32/at32_bridge.c', 'at32_keepalive'),
        ):
            src = (ROOT / path).read_text()
            self.assertIn('EXT_RAM_BSS_ATTR', src)
            self.assertIn('xTaskCreateStatic', src)
            self.assertIn(f'"{name}"', src)

        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        self.assertIn('static EXT_RAM_BSS_ATTR omnia_web_radio_snapshot_t radio_snap;', web)
        self.assertIn('EXT_RAM_BSS_ATTR static radio_get_workspace_t s_radio_get_workspace;', web)

        audio = (ROOT / 'src/esp32/audio_i2s_slave.c').read_text()
        self.assertNotIn('DMA=80 КБ', audio)

        flac_plugin = (ROOT / 'src/esp32/web/omnia_flac_decoder.cpp').read_text()
        self.assertIn('ogg_sync_scan', flac_plugin)
        self.assertIn('g_is_ogg', flac_plugin)

        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        player = ui[ui.index('id="screen-player"'):ui.index('id="screen-dsp"')]
        transport = player[player.index('class="transport"'):player.index('class="bar"')]
        self.assertIn('id="pStop"', transport)
        self.assertNotIn('id="muteBtn"', transport)
        self.assertNotIn('id="pNote"', player)
        self.assertNotIn('Интернет-радио · MP3', player)
        self.assertNotIn('заготовки: кнопки отключены', player)
        for desc in (
            'Web-радио и DLNA',
            'Локальные файлы (USB-флешка / microSD)',
            'Внешний транспорт USB Audio',
            'Приёмник BT LDAC / aptX HD',
        ):
            self.assertIn(desc, ui)
        self.assertIn('id="netModeBtns"', player)
        self.assertIn('Web-радио', player)
        self.assertIn('DLNA', player)
        self.assertIn('stopped:"остановлено"', ui)

    def test_ogg_flac_eos_buffer_nvs_autoheal_and_opus_vorbis(self):
        """1) Ogg-FLAC main-loop EOS soft-reset (без EOF);
        2) Настраиваемый сетевой буфер 0.6/1.5(дефолт)/2.5 с (NVS + API + UI)
           и гарантированный сброс Auto-Heal в 0/5 после 10 с здорового звука;
        3) Ogg Opus и Ogg Vorbis через omnia_decoder.h строго в PSRAM."""
        flac_cpp = (ROOT / 'src/esp32/web/omnia_flac_decoder.cpp').read_text()
        self.assertIn('if (pkt.is_eos)', flac_cpp)
        self.assertIn('soft_reset_logical_stream();', flac_cpp)
        self.assertIn('g_header_ready = false;', flac_cpp)
        self.assertIn('OMNIA_DECODER_NEED_INPUT', flac_cpp)

        pb_h = (ROOT / 'src/esp32/include/omnia_pcm_prebuffer.h').read_text()
        for macro, val in (
            ('OMNIA_PCM_PREBUFFER_FAST_MS', '600U'),
            ('OMNIA_PCM_PREBUFFER_BALANCED_MS', '1500U'),
            ('OMNIA_PCM_PREBUFFER_DEFAULT_MS', '1500U'),
            ('OMNIA_PCM_PREBUFFER_STRONG_MS', '2500U'),
        ):
            self.assertRegex(pb_h, rf'#define {macro}\s+{val}')

        web_c = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        self.assertIn('"radio_buf_ms"', web_c)
        self.assertIn('"/api/radio/buffer"', web_c)
        self.assertIn('omnia_audio_set_prebuffer_ms(ms)', web_c)
        self.assertIn('nvs_set_u16', web_c)
        self.assertIn('nvs_get_u16', web_c)
        main_c = (ROOT / 'src/esp32/main.c').read_text()
        self.assertIn('omnia_web_radio_buffer_ms()', main_c)
        self.assertIn('omnia_audio_set_prebuffer_ms(', main_c)
        audio_c = (ROOT / 'src/esp32/audio_i2s_slave.c').read_text()
        self.assertIn('omnia_audio_set_prebuffer_ms(', audio_c)
        self.assertIn('omnia_audio_get_prebuffer_ms(', audio_c)

        radio_c = (ROOT / 'src/esp32/web/omnia_radio.c').read_text()
        # NVS/flash запрещён на PSRAM-стеках задач радио.
        self.assertNotIn('omnia_web_radio_buffer_ms', radio_c)
        self.assertIn('(%u -> 0/%u)', radio_c)
        self.assertIn('RADIO_AUTO_HEAL_HEALTHY_RESET_US', radio_c)
        self.assertIn('SESSION_OPUS', radio_c)
        self.assertIn('SESSION_VORBIS', radio_c)
        self.assertIn('OpusHead', radio_c)
        self.assertIn('"vorbis"', radio_c)
        self.assertIn('omnia_opus_ops()', radio_c)
        self.assertIn('omnia_vorbis_ops()', radio_c)
        self.assertIn('expand_mono_s32_inplace', radio_c)

        psram_hpp = (ROOT / 'src/esp32/third_party/psram_compat.hpp').read_text()
        self.assertIn('MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT', psram_hpp)
        self.assertLess(psram_hpp.index('#include "esp_attr.h"'),
                        psram_hpp.index('#ifndef IRAM_ATTR'))
        for plugin in ('omnia_flac_decoder.cpp', 'omnia_opus_decoder.cpp', 'omnia_vorbis_decoder.cpp'):
            src = (ROOT / 'src/esp32/web' / plugin).read_text()
            self.assertIn('EXT_RAM_BSS_ATTR', src)
            self.assertNotIn('std::malloc', src)
            self.assertNotIn('MALLOC_CAP_INTERNAL', src)

        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        self.assertIn('id="radioBufferSel"', ui)
        self.assertIn('Сетевой буфер радио', ui)
        self.assertIn('value="600"', ui)
        self.assertIn('value="auto" selected', ui)
        self.assertIn('value="2500"', ui)
        self.assertIn('/api/radio/buffer', ui)
        self.assertIn('<option value="opus">Opus</option>', ui)
        self.assertIn('<option value="vorbis">Vorbis</option>', ui)

        cmake = (ROOT / 'src/esp32/CMakeLists.txt').read_text()
        for src in (
            'esp32/web/omnia_opus_decoder.cpp',
            'esp32/web/omnia_vorbis_decoder.cpp',
            'esp32/third_party/opus_decoder/opus_decoder.cpp',
            'esp32/third_party/vorbis_decoder/vorbis_decoder.cpp',
        ):
            self.assertIn(src, cmake)

    def test_radio_final_stabilization_contract(self):
        """Финальная стабилизация радио: FreeRTOS 1000 Гц, полные 16 КиБ чтения
        сокета без дробления на 4 КБ, таймаут чтения 1000 мс, Accept: */* и
        Icy-MetaData: 1, детекция цикла редиректов A->B->A, быстрый целочисленный
        FLAC-декодер в Octal PSRAM (IRAM_ATTR только на горячих циклах), сброс
        Auto-Heal за 3 с и по новым валидным кадрам, 12 редиректов + Lavf UA,
        первичный старт по выбранному пресету (600/1500/2500 мс)."""
        sdk = (ROOT / 'sdkconfig.defaults').read_text()
        self.assertRegex(sdk, r'(?m)^CONFIG_FREERTOS_HZ=1000$')

        radio = (ROOT / 'src/esp32/web/omnia_radio.c').read_text()
        self.assertIn('_Static_assert(CONFIG_FREERTOS_HZ == 1000', radio)
        self.assertIn('#include "omnia_radio_pacing.h"', radio)
        self.assertNotIn('RADIO_HTTP_PACE_HIGH_FREE_BYTES', radio)
        self.assertIn('omnia_radio_pace_read_len(', radio)
        self.assertIn('OMNIA_RADIO_PACE_DELAY_MS', radio)
        self.assertIn('RADIO_HTTP_READ_TIMEOUT_MS     1000U', radio)
        self.assertIn('esp_http_client_set_header(client, "Icy-MetaData", "1")', radio)
        self.assertIn('esp_http_client_set_header(client, "Accept", "*/*")', radio)
        self.assertIn('omnia_radio_is_redirect_loop(', radio)
        self.assertIn('prev_redirect_url', radio)
        self.assertIn('check_new_connection_frames(', radio)
        self.assertIn('s_compressed_written_bytes += written;', radio)
        self.assertIn('s_compressed_consumed_bytes += consumed;', radio)
        self.assertIn('note_decoded_frame_accepted()', radio)
        self.assertIn('RADIO_AUTO_HEAL_HEALTHY_RESET_US (3LL * 1000000LL)', radio)
        self.assertIn('RADIO_MAX_REDIRECT_HOPS        12U', radio)
        self.assertIn('status == 303', radio)
        self.assertIn('.user_agent = "Lavf/60.16.100"', radio)
        self.assertNotIn('vTaskDelay(pdMS_TO_TICKS(3))', radio)
        self.assertIn('!s_watchdog_reconnect', radio)

        pacing = (ROOT / 'src/esp32/web/omnia_radio_pacing.h').read_text()
        self.assertNotIn('OMNIA_RADIO_PACE_CHUNK_BYTES', pacing)
        self.assertIn('omnia_radio_is_redirect_loop', pacing)

        cmake = (ROOT / 'src/esp32/CMakeLists.txt').read_text()
        self.assertIn('esp32/third_party/flac_decoder/flac_decoder.cpp', cmake)
        self.assertNotIn('esp32/third_party/micro_flac/flac_decoder.cpp', cmake)
        self.assertIn('esp32/third_party/micro_flac/micro_ogg/ogg_demuxer.cpp', cmake)

        flac_core = (ROOT / 'src/esp32/third_party/flac_decoder/flac_decoder.cpp').read_text()
        for fn in ('decode_rice_partition', 'restore_lpc_32', 'restore_lpc_64'):
            self.assertIn(f'static IRAM_ATTR', flac_core)
            self.assertIn(fn, flac_core)
        self.assertNotIn('micro_flac/flac_decoder', (ROOT / 'src/esp32/web/omnia_flac_decoder.cpp').read_text())

        audio = (ROOT / 'src/esp32/audio_i2s_slave.c').read_text()
        self.assertNotIn('vTaskDelay(pdMS_TO_TICKS(5))', audio)
        self.assertIn('if (bytes_written == 0U) vTaskDelay(pdMS_TO_TICKS(1));', audio)

        pb_h = (ROOT / 'src/esp32/include/omnia_pcm_prebuffer.h').read_text()
        pb_c = (ROOT / 'src/esp32/omnia_pcm_prebuffer.c').read_text()
        # Первый старт — сразу по выбранному пресету: принудительное занижение
        # стартового порога до 600 мс (START_MS + initial_start) убрано.
        self.assertNotIn('initial_start', pb_h)
        self.assertNotIn('initial_start', pb_c)
        self.assertNotIn('OMNIA_PCM_PREBUFFER_START_MS', pb_h)
        self.assertNotIn('OMNIA_PCM_PREBUFFER_START_MS', pb_c)
        self.assertIn('gate->target_ms = gate->base_ms;', pb_c)

        run_sh = (ROOT / 'tests/run_host_tests.sh').read_text()
        self.assertIn('tests/test_radio_pacing.c', run_sh)

    def test_diag_uart_fade_and_flac_single_frame(self):
        """Стабилизация после TPA3221-стенда (PR после #53):
        1) FLAC: ровно один кадр за decode_chunk (пакетный декод до 4 кадров
           из PR #53 убран — burst ~200 КБ по шине PSRAM глушить I2S feeder),
           окно пика 16 КиБ -> 64 КиБ только по возврату NEED_INPUT;
        2) накопление сжатого кольца MP3/AAC до 1024 КиБ с возобновлением
           чтения только при занятости <= 992 КиБ (гистерезис 32 КиБ);
           FLAC/Opus/Vorbis — полные 1.5 МиБ;
        3) микро-фейд 45 мс S-кривой (fade-in при открытии гейта, fade-out перед
           закрытием/стопом/сменой станции) — без поп-щелчков на УНЧ
           без линии MUTE;
        4) подробный UART-лог [DIAG] шагом 250 мс + мгновенные [DIAG-EVT],
           тумблер в Сервисном меню, NVS omnia_cfg/diag_uart, /api/diag/uart.
        """
        # --- 1) FLAC: строго один кадр за вызов, адаптивное окно 16/64 КиБ.
        flac = (ROOT / 'src/esp32/web/omnia_flac_decoder.cpp').read_text()
        self.assertNotIn('batch_count', flac)
        self.assertNotIn('batch_produced', flac)
        self.assertIn('ровно ОДИН FLAC-кадр', flac)
        radio = (ROOT / 'src/esp32/web/omnia_radio.c').read_text()
        self.assertIn('#define RADIO_FLAC_WINDOW_BASE_BYTES 16384U', radio)
        self.assertIn('s_flac_wide_window = true', radio)
        self.assertIn('s_flac_wide_window = false', radio)
        self.assertIn('(s_session_codec == SESSION_FLAC)', radio)

        # --- 2) Целевое заполнение кольца зависит от формата.
        pacing = (ROOT / 'src/esp32/web/omnia_radio_pacing.h').read_text()
        self.assertIn('#define OMNIA_RADIO_PACE_MP3_TARGET_BYTES (1024U * 1024U)',
                      pacing)
        self.assertIn('#define OMNIA_RADIO_PACE_MP3_REFILL_HYSTERESIS_BYTES (32U * 1024U)',
                      pacing)
        self.assertIn('OMNIA_RADIO_PACE_MP3_RESUME_BYTES', pacing)
        self.assertIn('omnia_radio_pace_gate_step', pacing)
        self.assertIn('omnia_radio_pace_ring_free', pacing)
        self.assertIn('omnia_radio_pace_ring_free(', radio)
        self.assertIn('compressed_ring_target_bytes', radio)

        # --- 3) Микро-фейд 45 мс S-кривой на 24-битном PCM.
        fade_h = (ROOT / 'src/esp32/include/omnia_fade.h').read_text()
        self.assertRegex(fade_h, r'#define OMNIA_FADE_MS\s+45U')
        audio = (ROOT / 'src/esp32/audio_i2s_slave.c').read_text()
        for fn in ('omnia_fade_audio(', 'omnia_fade_silence(',
                   'omnia_fade_scale_out(', 'omnia_fade_gate_open('):
            self.assertIn(fn, audio)
        self.assertIn('#include "omnia_fade.h"', audio)
        self.assertIn('#include "omnia_diag.h"', audio)

        # --- 4) [DIAG] 250 мс, события, NVS и API.
        diag_c = (ROOT / 'src/esp32/omnia_diag.c').read_text()
        self.assertIn('#define DIAG_PERIOD_MS  250U', diag_c)
        self.assertIn('"[DIAG-EVT] %s"', diag_c)
        self.assertIn('"diag_uart"', diag_c)
        self.assertIn('"omnia_cfg"', diag_c)
        diag_h = (ROOT / 'src/esp32/include/omnia_diag.h').read_text()
        self.assertIn('[DIAG] NET', diag_h)
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        self.assertIn('"/api/diag/uart"', web)
        self.assertIn('h_diag_uart', web)
        diag_routes = re.findall(r'\{\s*\.uri\s*=\s*"([^"]+)"', web)
        self.assertEqual(sum(uri == '/api/diag/uart' for uri in diag_routes), 2,
                         'GET и POST /api/diag/uart должны занимать слоты')
        main = (ROOT / 'src/esp32/main.c').read_text()
        self.assertIn('omnia_diag_start()', main)
        cmake = (ROOT / 'src/esp32/CMakeLists.txt').read_text()
        self.assertIn('esp32/omnia_diag.c', cmake)
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        self.assertIn('id="diagSw"', ui)
        self.assertIn('/api/diag/uart', ui)
        self.assertIn('Подробный UART-лог буферов (250 мс)', ui)

        # Телеметрия унифицирована: пуш от активного источника + события
        # звеньев тракта (радио сейчас; USB/SD/BT/USB-DAC — тем же API).
        self.assertIn('omnia_diag_dec_frame(', radio)
        self.assertIn('omnia_diag_net_update(', radio)
        self.assertIn('omnia_diag_event(', radio)
        self.assertIn('omnia_diag_event(', audio)
        self.assertIn('omnia_audio_pcm_get_diag', diag_c)
        self.assertIn('omnia_audio_i2s_fill_ms', diag_c)

        # Хост-тесты фейда и формата [DIAG] подключены к прогону.
        run_sh = (ROOT / 'tests/run_host_tests.sh').read_text()
        self.assertIn('tests/test_fade.c', run_sh)
        self.assertIn('tests/test_diag_format.c', run_sh)

    def test_tcp_wnd_bdp_and_first_start_by_preset(self):
        """Дальние потоки и старт по пресету (PR после #54, стенд [DIAG]):
        1) sdkconfig: приёмное TCP-окно lwIP 32 КиБ по закону BDP — дефолтные
           5744 Б при RTT 0.2 с физически режут скачивание до ~28 КБ/с
           (потоки 320 kbps/FLAC упирались в потолок 26 КБ/с и проваливались
           в underrun); recvmbox 32/64; буферы lwIP/TLS остаются в PSRAM
           (SPIRAM_USE_MALLOC + ALWAYSINTERNAL=2048), запас INTERNAL >= 75 КБ
           / DMA >= 68 КБ под ST7789 + LVGL 60 FPS не расходуется;
        2) первый старт открывает звук по выбранному base_ms (600/1500/2500),
           а не по принудительному 600 мс (initial_start/START_MS убраны);
        3) чанк ICY-стейджинга RADIO_HTTP_CHUNK_BYTES 8192 Б (был 2048),
           сокет по-прежнему читается пачками 16 КБ (RADIO_HTTP_READ_BYTES).
        """
        sdkconfig = (ROOT / 'sdkconfig.defaults').read_text()
        self.assertIn('CONFIG_LWIP_TCP_WND_DEFAULT=32768', sdkconfig)
        self.assertIn('CONFIG_LWIP_TCP_RCV_SCALE=0', sdkconfig)
        self.assertIn('# CONFIG_LWIP_WND_SCALE is not set', sdkconfig)
        self.assertIn('CONFIG_LWIP_TCP_RECVMBOX_SIZE=64', sdkconfig)
        self.assertIn('CONFIG_LWIP_TCPIP_RECVMBOX_SIZE=64', sdkconfig)
        # Крупные буферы lwIP/TLS — только в Octal PSRAM.
        self.assertIn('CONFIG_SPIRAM_USE_MALLOC=y', sdkconfig)
        self.assertIn('CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=2048', sdkconfig)
        self.assertIn('CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y', sdkconfig)

        radio = (ROOT / 'src/esp32/web/omnia_radio.c').read_text()
        self.assertIn('#define RADIO_HTTP_CHUNK_BYTES         8192U', radio)
        self.assertIn('#define RADIO_HTTP_READ_BYTES          16384U', radio)
        # Ни один файл не тащит удалённые символы быстрого старта.
        for rel in ('src/esp32/audio_i2s_slave.c',
                    'src/esp32/web/omnia_radio.c'):
            self.assertNotIn('OMNIA_PCM_PREBUFFER_START_MS',
                             (ROOT / rel).read_text())

        # DMA-пул I2S (13 × 512 × 8 Б = 52 КБ) и целевой запас не тронуты.
        esp32 = (ROOT / 'src/esp32/include/omnia_esp32.h').read_text()
        self.assertIn('#define OMNIA_DMA_DESC_COUNT            13U', esp32)
        self.assertIn('#define OMNIA_DMA_FRAMES_PER_DESC       512U', esp32)

    def test_boot_volume_flac_resync_and_net_budget(self):
        """Финальная полировка после стендa b6585d8 (PR после #55):
        1) безопасный старт громкости: AT32 init -30 дБ (не 0.0), NVS
           последней громкости на ESP32 с дебаунсом 1.5 с и восстановление
           в app_main() ДО автозапуска последней станции;
        2) FLAC-фоновый реконнект: мягкий сброс сохраняет STREAMINFO —
           синхронизация по первому sync-кадру 0xFFF8..0xFFFF без ожидания
           нового BOS/STREAMINFO (смена станции — полный reset);
        3) сетевая фаза старта — отдельный бюджет 8 с до Radio locked;
           стартовый кап (12–20 с по цели) живёт от первых аудио-байтов.
        """
        # --- 1) Громкость: AT32 -30 дБ + NVS/дебаунс ESP32 + порядок в app_main.
        dsp = (ROOT / 'src/at32/dsp_engine.c').read_text()
        self.assertRegex(dsp, r'target_vol_db\s+= -30\.0f')
        self.assertNotIn('target_vol_db      = 0.0f', dsp)
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        self.assertIn('OMNIA_WEB_VOL_KEY           "vol_db"', web)
        self.assertIn('#define OMNIA_WEB_VOL_SAVE_DELAY_US (1500 * 1000)', web)
        self.assertIn('if (err == ESP_OK) omnia_web_save_volume_db(v.volume_db);',
                      web)
        web_h = (ROOT / 'src/esp32/web/omnia_web.h').read_text()
        self.assertIn('float omnia_web_volume_db(void);', web_h)
        self.assertIn('void  omnia_web_save_volume_db(float vol_db);', web_h)
        main_c = (ROOT / 'src/esp32/main.c').read_text()
        self.assertIn('const float boot_vol_db = omnia_web_volume_db();', main_c)
        self.assertNotIn('set_volume(-24', main_c)
        vol_at = main_c.index('const float boot_vol_db')
        # Восстановление громкости строго ДО восстановления источника/эфира.
        self.assertLess(vol_at, main_c.index('const omnia_cmd_source_t src_cmd'))
        self.assertLess(vol_at, main_c.index('xTaskCreate(autoplay_task'))

        # --- 2) FLAC: soft-сброс сохраняет STREAMINFO, полный — зачищает.
        flac = (ROOT / 'src/esp32/web/omnia_flac_decoder.cpp').read_text()
        self.assertIn('void omnia_flac_reset_session(void)', flac)
        sr_i = flac.index('void soft_reset_logical_stream()')
        sr_body = flac[sr_i:flac.index('\n}', sr_i)]
        self.assertNotIn('g_header_ready = false', sr_body)
        self.assertNotIn('memset(&g_stream_info', sr_body)
        # Полный reset при смене станции по-прежнему зачищает заголовок.
        fr_i = flac.index('static void omnia_flac_reset(void *ctx)')
        fr_body = flac[fr_i:flac.index('\n}', fr_i)]
        self.assertIn('g_header_ready = false;', fr_body)
        plugins = (ROOT / 'src/esp32/web/omnia_decoder_plugins.h').read_text()
        self.assertIn('void omnia_flac_reset_session(void);', plugins)
        radio = (ROOT / 'src/esp32/web/omnia_radio.c').read_text()
        self.assertIn('if (s_session_codec == SESSION_FLAC) '
                      'omnia_flac_reset_session();', radio)

        # --- 3) Сетевой бюджет 8 с + Radio locked.
        wd = (ROOT / 'src/esp32/web/omnia_start_watchdog.h').read_text()
        self.assertIn('#define OMNIA_START_NET_BUDGET_US (8LL * 1000000LL)', wd)
        self.assertIn('static inline bool omnia_start_wd_net_expired', wd)
        self.assertIn('#define RADIO_START_NET_FAIL_MSG', radio)
        self.assertGreaterEqual(radio.count('omnia_start_wd_net_expired('), 3)
        self.assertIn('s_radio_locked = true;', radio)
        self.assertIn('Radio locked: подключение', radio)
        self.assertIn('s_net_phase_t0_us = esp_timer_get_time();', radio)

        # Хост-тесты обновлены в существующих файлах (регистрация есть).
        run_sh = (ROOT / 'tests/run_host_tests.sh').read_text()
        self.assertIn('tests/test_start_watchdog.c', run_sh)
        self.assertIn('tests/test_flac_decoder.cpp', run_sh)
        self.assertIn('tests/test_dsp_and_proto.c', run_sh)


    def test_hotfix_part1_critical_fixes_and_part2_ui(self):
        """Часть1: LUFS flash crash, TLS-пауза, S-фейд 45 мс; Часть2: UI."""
        radio = (ROOT / 'src/esp32/web/omnia_radio.c').read_text()
        main_c = (ROOT / 'src/esp32/main.c').read_text()
        fade_h = (ROOT / 'src/esp32/include/omnia_fade.h').read_text()
        audio = (ROOT / 'src/esp32/audio_i2s_slave.c').read_text()
        web_c = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        pb_h = (ROOT / 'src/esp32/include/omnia_pcm_prebuffer.h').read_text()
        flac = (ROOT / 'src/esp32/web/omnia_flac_decoder.cpp').read_text()
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        run_sh = (ROOT / 'tests/run_host_tests.sh').read_text()

        # --- 1.1 LUFS Flash Crash: отложенный слот + запись из app_main. ---
        self.assertIn('EXT_RAM_BSS_ATTR static lufs_pending_t s_lufs_pending;',
                      radio)
        self.assertIn('lufs_queue_trim_save(lufs_url, trim);', radio)
        # Прямой Flash-вызов из задачи декодера (PSRAM-стек) убран.
        self.assertNotIn('omnia_radio_favorites_store_set_trim(s_lufs_url',
                         radio)
        self.assertIn('void omnia_radio_lufs_flush_pending(void)', radio)
        self.assertIn('s_lufs_pending_lock', radio)
        self.assertIn('omnia_radio_lufs_flush_pending();', main_c)

        # --- 1.2b: пауза TLS 100 мс после cleanup перед новым подключением. ---
        cleanup_i = radio.index('esp_http_client_cleanup(client);')
        after = radio[cleanup_i:cleanup_i + 420]
        self.assertIn('vTaskDelay(pdMS_TO_TICKS(100));', after)

        # --- 1.2a: полный сброс Ogg-демью, STREAMINFO сохраняется. ---
        self.assertIn('if (g_ogg_init) ogg_ptr()->reset();', flac)
        self.assertIn('g_ogg_pkt_tail.reset();', flac)
        self.assertIn('OggDemuxer::reset()', flac)
        flac_test = (ROOT / 'tests/test_flac_ogg_eos_unit.cpp').read_text()
        self.assertIn('test_reset_session_new_serial_resync', flac_test)
        self.assertIn('test_reset_session_new_serial_resync();', flac_test)

        # --- 1.3: S-кривая 45 мс, settle 40 мс, fade раньше паузы PLL. ---
        self.assertRegex(fade_h, r'#define OMNIA_FADE_MS\s+45U')
        self.assertIn('0.5 * (1.0 - cos(OMNIA_FADE_PI * t))', fade_h)
        self.assertIn('double  t;', fade_h)
        self.assertIn('#define I2S_FS_SETTLE_MS   40U', audio)
        feeder = audio[audio.index('static void core1_i2s_feeder_task('):
                       audio.index('esp_err_t omnia_audio_i2s_init(')]
        self.assertIn('fade_running', feeder)
        self.assertIn('settle-пауза отсчитывается ПОСЛЕ завершения', feeder)
        self.assertIn('S-кривой', run_sh)
        self.assertIn('tests/test_fade.c', run_sh)

        # --- Часть2 (прошивка): авто-глубина буфера по потоку. ---
        self.assertIn('OMNIA_PCM_PREBUFFER_AUTO_MS', pb_h)
        self.assertIn('OMNIA_PCM_PREBUFFER_AUTO_LOW_MS', pb_h)
        self.assertIn('OMNIA_PCM_PREBUFFER_AUTO_FLAC_MS', pb_h)
        self.assertIn('800U', pb_h)
        self.assertRegex(pb_h, r'OMNIA_PCM_PREBUFFER_AUTO_FLAC_MS\s+4000U')
        # Авто-цель выше ручного потолка: гейт зажимает своим пределом.
        self.assertRegex(pb_h, r'OMNIA_PCM_PREBUFFER_GATE_MAX_MS\s+'
                               r'OMNIA_PCM_PREBUFFER_AUTO_FLAC_MS')
        self.assertIn('omnia_pcm_prebuffer_clamp_gate_ms(ms);', audio)
        self.assertIn('radio_auto_prebuffer_sync();', radio)
        self.assertIn('static void radio_auto_prebuffer_sync(void)', radio)
        self.assertIn('void omnia_audio_set_prebuffer_auto_ms(uint32_t ms)',
                      audio)
        self.assertIn('bool omnia_audio_prebuffer_is_auto(void)', audio)
        self.assertIn('strcmp(mode, "auto") == 0', web_c)
        self.assertIn('return "auto";', web_c)

        # --- Часть2 (UI): карточка буфера в Сервисном меню, режим «Авто». ---
        player = ui[ui.index('id="screen-player"'):ui.index('id="screen-dsp"')]
        settings = ui[ui.index('id="screen-settings"'):
                      ui.index('id="screen-service"')]
        service = ui[ui.index('id="screen-service"'):ui.index('id="diagPanel"')]
        header = ui[ui.index('<header>'):ui.index('</header>')]
        self.assertIn('id="radioBufferSel"', service)
        self.assertNotIn('id="radioBufferSel"', settings)
        self.assertIn('value="auto" selected', ui)
        self.assertIn('Авто (по потоку, по умолчанию)', ui)
        self.assertIn('radioBufferSaved = "auto"', ui)
        self.assertIn('want === "auto" ? 0', ui)

        # LUFS-тумблер и автоскан — в Настройках, не в плейлисте.
        self.assertIn('id="radioLufsSw"', settings)
        self.assertNotIn('id="radioLufsSw"', player)
        self.assertIn('id="radioLufsScan"', settings)
        # Компактный бейдж у слайдера — только значение, без префикса.
        self.assertIn('id="lufsBadge"', player)
        self.assertIn('badge.textContent = (tenths > 0 ? "+" : "")', ui)

        # Диагностика: show/hide панели мгновенно, без F5.
        sw_i = ui.index('$("diagPanelSw").onchange')
        self.assertIn('diagPanelApply();', ui[sw_i:sw_i + 320])

        # Единая геометрия кнопок.
        self.assertRegex(ui, r'button\{font:inherit;font-size:15px;'
                             r'min-height:38px;padding:10px 12px;'
                             r'border-radius:11px;')

        # Wi-Fi-сигнал: лесенка в шапке и в списке сетей.
        self.assertIn('id="hdrWifi"', header)
        self.assertIn('function wifiBars(', ui)
        self.assertIn('.net .sig{display:inline-flex;align-items:flex-end',
                      ui)
        self.assertIn('.wifi-ico{display:inline-flex;align-items:flex-end',
                      ui)

        # Экспорт: одна кнопка с выпадающим меню, radioExport сохранён.
        self.assertIn('id="radioExportBtn"', player)
        self.assertIn('function radioExportMenu(', ui)
        self.assertIn('id="radioExportMenu"', player)
        for fmt in ('json', 'm3u', 'csv'):
            self.assertIn(f'radioExport("{fmt}")', ui)

        # Фирменный inline-SVG логотип в шапке (§Часть1.2: чистые контуры,
        # viewBox 380×116 — без текстовых элементов и слогана).
        self.assertIn('aria-label="OMNIA V-CORE"', header)
        self.assertIn('viewBox="0 0 380 116"', header)
        self.assertIn('width="164" height="50"', header)
        self.assertIn('stroke="var(--logo-fg)"', header)
        self.assertIn('stroke-width="6.5"', header)
        self.assertIn('fill="var(--logo-accent)"', header)
        self.assertIn('<rect x="16" y="18" width="58" height="36" rx="18"/>',
                      header)
        self.assertIn('M94,54 V18 L124,45 L154,18 V54', header)
        self.assertIn('<circle cx="45" cy="36" r="4.2"', header)
        self.assertIn('<path d="M78,76 L89,98 L100,76"/>', header)
        self.assertIn('<circle cx="186" cy="87" r="10.5"', header)
        self.assertNotIn('<text', header)
        self.assertNotIn('ALL-IN-ONE', header)
        # Шесть тем задают --logo-fg/--logo-accent.
        for token in ('--logo-fg:#E0F2FE', '--logo-accent:#EF4444',
                      '--logo-fg:#F4F4F5', '--logo-accent:#10B981',
                      '--logo-fg:#FDBA74', '--logo-fg:#18181B',
                      '--logo-accent:#DC2626'):
            self.assertIn(token, ui)


    def test_final_polish_hires_start_lufs_marker_and_ui(self):
        """Финальная полировка: динамический кап + ранний старт Hi-Res FLAC, маркер
        INT8_MAX «не откалибрована», скан доступности с очисткой «трупов»,
        логотип по референсу, Wi-Fi dBm в шапке, кнопки 40 px, авто-буфер."""
        wd = (ROOT / 'src/esp32/web/omnia_start_watchdog.h').read_text()
        pb_h = (ROOT / 'src/esp32/include/omnia_pcm_prebuffer.h').read_text()
        radio = (ROOT / 'src/esp32/web/omnia_radio.c').read_text()
        favorites = (ROOT / 'src/esp32/web/omnia_radio_favorites.c').read_text()
        store = (ROOT / 'src/esp32/web/omnia_radio_favorites_store.c').read_text()
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        header = ui[ui.index('<header>'):ui.index('</header>')]
        settings = ui[ui.index('id="screen-settings"'):
                      ui.index('id="screen-service"')]

        # --- 1) Дальние Hi-Res FLAC: кап 12–20 с по цели + старт на 4000 мс. ---
        self.assertIn('#define OMNIA_START_TIMEOUT_MIN_US    (12LL * 1000000LL)', wd)
        self.assertIn('omnia_start_timeout_us(uint32_t target_ms)', wd)
        self.assertRegex(pb_h,
                         r'#define OMNIA_PCM_PREBUFFER_AUTO_FLAC_START_MS\s+1400U')
        self.assertIn('s_start_wd.start_completed', radio)
        self.assertIn('OMNIA_PCM_PREBUFFER_AUTO_FLAC_MS;', radio)
        self.assertNotIn('OMNIA_PCM_PREBUFFER_AUTO_FLAC_START_MS;', radio)

        # --- 2) Маркер INT8_MAX = «ещё не откалибрована». ---
        self.assertIn('item->lufs_trim_half_db = INT8_MAX;', favorites)
        self.assertIn('request->trim_half_db == INT8_MAX', favorites)
        self.assertIn('!= INT8_MAX) ++count', store)
        self.assertIn('half_db != INT8_MAX', store)
        self.assertIn('raw == INT8_MAX', radio)
        self.assertIn('trim == INT8_MAX', radio)
        # Миграция старого дефолта 1500 → auto (одноразово).
        self.assertIn('OMNIA_WEB_RADIO_BUF_MIG_KEY', web)
        self.assertIn('"radio_buf_mig"', web)

        # --- 3) UI: единый сканер (охват + правило завершения), «трупы». ---
        self.assertIn('id="radioScanScope"', settings)
        self.assertIn('id="radioScanAfter"', settings)
        self.assertNotIn('id="radioAvailScan"', ui)
        self.assertIn('id="deadRemoveBtn"', settings)
        self.assertIn('Запустить проверку', settings)
        self.assertIn('const LUFS_UNCAL = 127;', ui)
        self.assertIn('function lufsCalibrated(', ui)
        self.assertIn('radioDeadUrls', ui)
        self.assertIn('!lufsCalibrated(s.lufs)', ui)
        self.assertIn('className = "lufs-chip"', ui)
        self.assertIn('className = "dead-x"', ui)
        self.assertIn('Удалить недоступные', ui)
        self.assertIn('action:"lufs", url:url, trim:127', ui)

        # --- 4) Wi-Fi: лесенка + цифровой dBm в шапке. ---
        self.assertIn('id="hdrWifiDbm"', header)
        self.assertIn('dbmEl.textContent = (w.rssi || 0) + " dBm";', ui)

        # --- 5) Единая высота 40 px контролов панели плейлиста. ---
        self.assertIn('height:40px;white-space:nowrap;display:inline-flex', ui)

        # --- 6) Логотип по референсу (§Часть1.2): капсула O + точка,
        # арки M, плавная N, точка-I и шеврон-A — без слогана. ---
        self.assertIn('<rect x="16" y="18" width="58" height="36" rx="18"/>',
                      header)
        self.assertIn('M174,54 V26 Q174,18 182,18', header)
        self.assertIn('M246,30 V54', header)
        self.assertIn('M266,54 L295,18 L324,54', header)
        self.assertIn('<path d="M16,68 H324" stroke-width="1.5" opacity="0.3"/>',
                      header)
        self.assertNotIn('ALL-IN-ONE NETWORK STREAMER &amp; STUDIO DSP', header)

    def test_final_ux_marquee_search_sleep_logo_vector(self):
        """Финальный UX-PR (§Части1–3): векторный логотип без текста,
        сетка тем 2×3, единый syncMarquee для обеих строк «Сейчас играет»,
        круглая ✓/+ и MUTE в Сервисном меню (транспорт из 4 кнопок),
        бесконечный поиск порциями по 60 с зеркалами и фильтрами,
        шапка плейлиста с жанром/случайной/таймером сна,
        mediaSession и горячие клавиши ПК."""
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        header = ui[ui.index('<header>'):ui.index('</header>')]

        # --- Часть 1: логотип — только контуры, viewBox 380×116. ---
        self.assertIn('viewBox="0 0 380 116"', header)
        self.assertIn('width="164" height="50"', header)
        self.assertNotIn('<text', header)
        self.assertNotIn('ALL-IN-ONE', header)
        # O: капсула rx=18 + точка (45,36); M: две прямые диагонали к
        # вершине V (124,45) со скруглёнными вершинами — геометрия референса.
        self.assertIn('<rect x="16" y="18" width="58" height="36" rx="18"/>',
                      header)
        self.assertIn('M94,54 V18 L124,45 L154,18 V54', header)
        self.assertIn('stroke-linecap="round" stroke-linejoin="round"', header)
        # N: скруглённые переходы; I: штрих y=30..54 + точка сверху;
        # A: шеврон без перекладины + точка у основания.
        self.assertIn('M174,54 V26 Q174,18 182,18', header)
        self.assertIn('M246,30 V54', header)
        self.assertIn('M266,54 L295,18 L324,54', header)
        self.assertIn('<circle cx="246" cy="18" r="4.2"', header)
        self.assertIn('<circle cx="295" cy="48" r="4.2"', header)
        # Разделитель y=68 (opacity 0.3) и подпись V-C•R E геометрическими
        # контурами, отцентрированная по x=170 (крупная точка r=10.5).
        self.assertIn('<path d="M16,68 H324" stroke-width="1.5" opacity="0.3"/>',
                      header)
        self.assertIn('<path d="M78,76 L89,98 L100,76"/>', header)
        self.assertIn('<path d="M114,87 H126"/>', header)
        self.assertIn('M159.4,79.9 A11,11 0 1 0 159.4,94.1', header)
        self.assertIn('<path d="M262,76 H244 V98 H262 M244,87 H258"/>', header)
        self.assertIn('<circle cx="186" cy="87" r="10.5"', header)

        # --- Часть 1: сетка тем ровно 2×3 (Stealth Monochrome влезает). ---
        self.assertIn('#personaBtns{grid-template-columns:repeat(3,1fr)}', ui)

        # --- Часть 2: единый syncMarquee + ResizeObserver для двух строк. ---
        self.assertIn('function syncMarquee(', ui)
        self.assertIn('function setMarquee(', ui)
        self.assertIn('new ResizeObserver', ui)
        self.assertIn('.mq-in{display:inline-block', ui)
        self.assertIn('mqRO.observe($("pTrack"))', ui)
        self.assertIn('mqRO.observe($("pArtist"))', ui)
        # Пауза по краям 2.5 с и при hover/touch.
        self.assertIn('const hold = 2.5', ui)
        self.assertIn('mouseenter', ui)
        self.assertIn('touchstart', ui)

        # --- Часть 2 (UX-пакет): ✓/+ — круглая в общем ряду транспорта. ---
        self.assertIn('#radioNowAdd{padding:0;border-radius:50%', ui)
        self.assertNotIn('#radioNowAdd{width:32px', ui)

        # --- Часть 2: MUTE в Сервисном меню; ряд — 4 транспортных + ✓/+. ---
        transport = ui[ui.index('<div class="transport">'):ui.index('<div class="bar">')]
        self.assertEqual(transport.count('<button'), 5,
                         'unified row: 4 transport buttons + save toggle')
        self.assertNotIn('muteBtn', transport)
        self.assertIn('id="muteBtn"',
                      ui[ui.index('id="screen-service"'):])
        self.assertGreater(ui.index('id="muteBtn"'),
                           ui.index('id="toneBtn"'),
                           'MUTE sits next to the tone generator')

        # --- Часть 3: бесконечный поиск — порции 60, зеркала, observer. ---
        self.assertIn('limit=60&offset=', ui)
        self.assertIn('radioSearchLoading', ui)
        self.assertIn('radioSearchDone', ui)
        self.assertIn('new IntersectionObserver', ui)
        self.assertIn('function radioAttachSentinel(', ui)
        self.assertIn('load-sentinel', ui)
        for mirror in ('all', 'de1', 'nl1', 'at1'):
            self.assertIn(f'"{mirror}"', ui)
        self.assertIn('RADIO_MIRRORS', ui)

        # --- Часть 3: селекты битрейт/страна/жанр + чипы в один клик. ---
        for select_id in ('radioBitrate', 'radioCountry', 'radioGenre'):
            self.assertIn(f'id="{select_id}"', ui)
        for option in ('≥192', 'Lossless', '>RU<', '>DE<', '>JP<'):
            self.assertIn(option, ui)
        # §Ревизия: чипы жанров убраны — селект «Жанр»: ТОП-подборки + каталог.
        self.assertNotIn('id="genreChips"', ui)
        self.assertIn('RADIO_TOPS', ui)
        for top in ('top-world', 'top-flac', 'top-320', 'top-new'):
            self.assertIn(top, ui)
        self.assertIn('bitrateMin=192', ui)
        self.assertIn('codec=flac', ui)
        for genre in ('Synthwave', 'Retrowave', 'Vaporwave', 'Lo-Fi', 'Ambient',
                      'Deep House', 'Drum & Bass', 'Classic Rock',
                      'Soundtracks', 'Русский эфир', 'Русский рок', 'Liquid DnB'):
            self.assertIn(genre, ui)
        # URL уже в плейлисте → «✓ В списке» без дубля.
        self.assertIn('"✓ В списке"', ui)
        # П.5: UI отвечает на серверный duplicate («Станция уже есть…»).
        self.assertIn('Станция уже есть в плейлисте', ui)
        self.assertIn('r.duplicate', ui)
        # П.3: ключ кэша v2, TTL пустых и очистка имени для byname.
        self.assertIn('omnia.stationLogos.v2', ui)
        self.assertIn('STATION_LOGOS_TTL_MS', ui)
        self.assertIn('function stationSearchName(', ui)
        self.assertIn('Soma FM Groove Salad 320K AAC HLS Surround', ui)

        # --- Часть 3: шапка плейлиста — жанр/категория + 🎲. ---
        self.assertIn('id="radioGenreFilter"', ui)
        self.assertIn('Жанр / Категория ▾', ui)
        self.assertIn('★ Избранные', ui)
        self.assertIn('Откалиброванные LUFS', ui)
        self.assertIn('id="radioRandomBtn"', ui)
        self.assertIn('radioVisibleFavorites', ui)

        # --- Часть 3: таймер сна — 60-сек затухание и восстановление. ---
        self.assertIn('id="sleepTimer"', ui)
        for minutes in ('>15 мин<', '>30 мин<', '>45 мин<', '>60 мин<'):
            self.assertIn(minutes, ui)
        self.assertIn('function sleepCancel(', ui)
        self.assertIn('function sleepTick(', ui)
        self.assertIn('(-96 - sleepFadeFrom) * p', ui)
        self.assertIn('if (restore && faded && from !== null) sendVolumeNow(from)',
                      ui)

        # --- Часть 3: mediaSession и горячие клавиши ПК. ---
        self.assertIn('navigator.mediaSession.metadata', ui)
        self.assertIn('new MediaMetadata', ui)
        self.assertIn('"previoustrack"', ui)
        self.assertIn('"nexttrack"', ui)
        self.assertIn('event.code === "Space"', ui)
        for key in ('ArrowUp', 'ArrowDown', 'ArrowLeft', 'ArrowRight'):
            self.assertIn(key, ui)


    def test_final_ux2_mobile_src_osd_row_settings_lufs(self):
        """Финальный UX-PR: компактная мобильная шапка (2 строки), свернутый
        панель ИСТОЧНИК, LIVE OSD по умолчанию выключен (localStorage),
        компактная строка плейлиста (drag по долгому удержанию, LUFS-бейдж
        под названием, звезда-иконка, меню ⋮ с Редактировать/Удалить,
        marquee на играющей строке), ТОП-подборки + каталог жанров в селекте,
        select в цвет темы, сон/нумерация в Настройках, LUFS: стоп-скан,
        цель −18.0 и перескан текущей."""
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()
        header = ui[ui.index('<header>'):ui.index('</header>')]

        # --- Часть 1: мобильная шапка — nav прямой ребёнок header,
        # статус-полоска второй строкой с равномерным распределением. ---
        self.assertIn('@media (max-width:640px)', ui)
        self.assertIn('.statusline{order:3;width:100%;justify-content:space-between;gap:4px}',
                      ui)
        self.assertIn('nav{order:2}', ui)
        # nav выведен из .statusline (двухстрочный mobile-макет).
        status_end = header.index('class="statusline"')
        nav_pos = header.index('<nav id="nav"')
        self.assertGreater(nav_pos, status_end, 'nav must follow statusline')

        # --- ИСТОЧНИК: свёрнут по умолчанию, компактная строка + шеврон. ---
        self.assertIn('id="srcToggle"', ui)
        self.assertIn('aria-expanded="false"', ui)
        self.assertIn('id="srcBody" class="src-body" hidden', ui)
        self.assertIn('function updateSourceNote(', ui)
        self.assertIn('$("srcCurrent").textContent = (src ? src.name : "NETWORK") + " · " + mode',
                      ui)

        # --- LIVE OSD: по умолчанию ВЫКЛ, состояние в localStorage. ---
        self.assertIn('localStorage.getItem("omnia.osd") === "1"', ui)
        self.assertNotIn('osdSw.checked = true; /* default', ui)

        # --- Круглая ✓/+: размер даёт .transport button (54/46 px),
        # знак — высококонтрастный, 18 px. ---
        self.assertIn('#radioNowAdd{padding:0;border-radius:50%;font-size:18px;',
                      ui)

        # --- Часть 2: строка плейлиста. ---
        self.assertIn('function radioRowPressBind(', ui)
        self.assertIn('let timer = null, sx = 0, sy = 0', ui)
        self.assertIn('row._suppressClick', ui)
        self.assertNotIn('pl-grip', ui)
        self.assertIn('star.className = "fav-star no-drag"', ui)
        self.assertIn('menu.className = "row-menu no-drag"', ui)
        self.assertIn('rename.textContent = "Редактировать"', ui)
        self.assertIn('remove.textContent = "Удалить"', ui)
        self.assertIn('meta.appendChild(chip)', ui)
        self.assertIn('title._mqPlain = title.textContent', ui)
        self.assertIn('setMarquee(title, title._mqPlain);', ui)

        # --- Часть 3: ТОП + каталог жанров, select в цвет темы. ---
        self.assertIn('const RADIO_TOPS', ui)
        self.assertNotIn('genreChips', ui)
        self.assertIn('color-scheme:dark', ui)
        self.assertIn('body[data-persona="daylight"] select{color-scheme:light}', ui)
        self.assertIn('select option{background:var(--card2);color:var(--txt)}', ui)

        # --- Шапка плейлиста разгружена: сон и нумерация в Настройках. ---
        settings = ui[ui.index('id="screen-settings"'):]
        self.assertIn('id="sleepTimer"', settings)
        self.assertIn('id="radioNumSw"', settings)
        head = ui[ui.index('class="playlist-head"'):
                   ui.index('id="radioResults"')]
        self.assertNotIn('id="sleepTimer"', head)
        self.assertNotIn('radioStarredOnly', ui)

        # --- LUFS: стоп-скан, цель −18.0, перескан текущей. ---
        self.assertNotIn('id="scanStopBtn"', ui)   # п.5: одна кнопка «Запустить/Остановить проверку»
        self.assertIn('Остановить проверку (', ui)
        self.assertIn('Цель −18.0 LUFS', ui)
        self.assertIn('id="lufsRescanBtn"', ui)
        self.assertIn('lufsRescanTimer', ui)
        self.assertIn('trim:127', ui)

    def test_flagship_help_texts(self):
        """§Часть5: справки LUFS и сетевого буфера — содержание по ТЗ
        (BS.1770, медиана трёх окон, три контура буфера) и БЕЗ имён
        микроконтроллеров/чипов (только «выделенное ядро DSP» и т.п.)."""
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text(encoding='utf-8')

        def help_block(anchor):
            start = ui.index(anchor)
            return re.sub(r'\s+', ' ',
                          ui[start:ui.index('</div>', start)])

        lufs = help_block('id="lufsHelp"')
        buf = help_block('id="bufHelp"')
        # LUFS (дословно по ТЗ пакета стабилизации): цель −18,0 LUFS,
        # стандарт, три отрезка по 1,5 с + медиана, цикл DSP без сдвига
        # ползунка, точный 0,0 дБ, кнопки скана и сброса ×.
        self.assertIn('ITU-R BS.1770', lufs)
        self.assertIn('целевой уровень', lufs)
        self.assertIn('−18,0 LUFS', lufs)
        self.assertIn('три отрезка по 1,5 секунды', lufs)
        self.assertIn('устойчивую медиану', lufs)
        self.assertIn('выделенного ядра DSP', lufs)
        self.assertIn('динамика записи не сжимается', lufs)
        self.assertIn('точный уровень 0,0 дБ', lufs)
        self.assertIn('«Запустить проверку»', lufs)
        self.assertIn('«Только без замера»', lufs)
        self.assertIn('«После проверки»', lufs)
        self.assertIn('«Перемерить текущую»', lufs)
        self.assertIn('кнопка ×', lufs)
        # Буфер (дословно): три независимых контура, авто-глубина под
        # характер потока, изолированный выходной ~150 мс, локальные
        # накопители/входы реального времени.
        self.assertIn('музыка не спотыкалась', buf)
        self.assertIn('стыках HLS-сегментов', buf)
        self.assertIn('Аудиотракт опирается на три независимых контура', buf)
        self.assertIn('входной потоковый буфер', buf)
        self.assertIn('основной буфер готового аудио', buf)
        self.assertIn('800 мс для лёгких станций', buf)
        self.assertIn('1500 мс для 256–320 кбит/с', buf)
        self.assertIn('4000 мс для Lossless FLAC', buf)
        self.assertNotIn('2400 мс', ui)
        self.assertIn('~150 мс', buf)
        self.assertIn('локальных накопителей', buf)
        self.assertIn('мгновенной перемотки', buf)
        self.assertIn('реального времени', buf)
        self.assertIn('остаётся минимальным', buf)
        # Ни в одной справке — имён чипов/микроконтроллеров/памяти.
        for block in (lufs, buf):
            for chip in ('ESP32', 'AT32', 'Octal', 'PSRAM', 'DMA-SRAM',
                         'xtensa', 'LX7', 'ESP-IDF'):
                self.assertNotIn(chip, block, f'{chip} не должен быть в справке')

    def test_live_efir_stabilization_batch(self):
        """Пакет «стабилизация живого эфира» (7 пунктов приёмки):
        дебаунс Flash-записи плейлиста 5000 мс, guard null.items,
        жёсткий приоритет I2S/FLAC-старт 4000 мс, омнивородный HLS
        (fMP4 FLAC / 5.1 / MPEG-TS), логотип в квадрате обложки,
        видимые подписи генераторов без имён чипов, возврат внутренней
        SRAM (EXT_RAM для буферов HLS)."""
        store = (ROOT / 'src/esp32/web/omnia_radio_favorites_store.c').read_text()
        store_h = (ROOT / 'src/esp32/web/omnia_radio_favorites_store.h').read_text()
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        audio = (ROOT / 'src/esp32/audio_i2s_slave.c').read_text()
        radio = (ROOT / 'src/esp32/web/omnia_radio.c').read_text()
        hls = (ROOT / 'src/esp32/web/omnia_hls_seg.c').read_text()
        hls_h = (ROOT / 'src/esp32/web/omnia_hls_seg.h').read_text()
        aac = (ROOT / 'src/esp32/web/omnia_aac_decoder.cpp').read_text()
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text(encoding='utf-8')

        # --- 1) Дебаунс записи radio_fav_store: dirty + таймер 5000 мс +
        # фоновая задача tskIDLE_PRIORITY + 2 на Core 0; веб отвечает без
        # синхронного store_save; принудительный сброс перед выключением. ---
        self.assertIn('void omnia_radio_favorites_store_mark_dirty(void);', store_h)
        self.assertIn('void omnia_radio_favorites_store_flush_if_dirty(void);',
                      store_h)
        self.assertIn('#define RADIO_FAVORITES_FLUSH_DELAY_US (5000 * 1000)', store)
        self.assertIn('esp_timer_start_once(s_save_timer, '
                      'RADIO_FAVORITES_FLUSH_DELAY_US)', store)
        self.assertIn('xTaskCreatePinnedToCore(favorites_flush_task, "fav_flash"',
                      store)
        self.assertIn('tskIDLE_PRIORITY + 2', store)
        self.assertIn(', 0)', store)          # pin Core 0
        self.assertIn('esp_register_shutdown_handler(favorites_shutdown_handler)',
                      store)
        self.assertIn('heap_caps_malloc(sizeof(*snap), MALLOC_CAP_SPIRAM',
                      store)
        fav_handler = web[web.index('static esp_err_t h_radio_favorites_post('):
                          web.index('static esp_err_t h_radio_favorites_import')]
        self.assertIn('omnia_radio_favorites_store_mark_dirty();', fav_handler)
        self.assertNotIn('omnia_radio_favorites_store_save(', fav_handler)
        self.assertIn('omnia_radio_favorites_store_flush_if_dirty();', web)
        # П.5: add идёт через store_add — единый нормализованный ключ URL
        # (http/https, регистр хоста, завершающий '/'), дубль -> duplicate.
        favorites = (ROOT / 'src/esp32/web/omnia_radio_favorites.c').read_text()
        self.assertIn('int omnia_radio_favorites_url_key(', favorites)
        self.assertIn('int omnia_radio_favorites_find_url(', favorites)
        self.assertIn('esp_err_t omnia_radio_favorites_store_add(', store_h)
        self.assertIn('omnia_radio_favorites_find_url(&s_favorites, url)', store)
        self.assertIn('omnia_radio_favorites_store_add(', fav_handler)
        self.assertIn('\\"duplicate\\":true', fav_handler)

        # --- 2) Guard «Cannot read properties of null (reading items)»:
        # последний удачный плейлист + data && Array.isArray(data.items) +
        # повтор при реконнекте WebSocket. ---
        self.assertIn('let radioFavoritesLoaded = false;', ui)
        self.assertIn('if (data && Array.isArray(data.items)){', ui)
        self.assertNotIn('radioFavorites = Array.isArray(result.items)', ui)
        onopen = ui[ui.index('sock.onopen = () => {'):
                    ui.index('sock.onmessage')]
        self.assertIn('void radioFavoritesRefresh();', onopen)

        # --- 3) Жёсткий приоритет I2S: фидер Core 1 = configMAX_PRIORITIES - 2,
        # декодер ≤ tskIDLE_PRIORITY + 4, частичные чтения кольца без нулей,
        # FLAC-старт сразу на полной цели 4000 мс. ---
        self.assertIn('configMAX_PRIORITIES - 2, NULL, 1)', audio)
        self.assertIn('tskIDLE_PRIORITY + 4', radio)
        self.assertIn('feed_frames = got;', audio)
        self.assertIn('const size_t to_read = (avail_frames < max_frames) ? '
                      'avail_frames', audio)
        self.assertIn('want = OMNIA_PCM_PREBUFFER_AUTO_FLAC_MS;      '
                      '/* 4000 мс — сразу цель */', radio)

        # --- 4) Омнивородный HLS: fMP4 FLAC STREAMINFO →42-байтовый
        # префикс; channelConfiguration в ADTS; MPEG-TS демуксер;
        # FAAD2 downmix5.1. ---
        self.assertIn('uint8_t streaminfo[34];', hls_h)
        self.assertIn('bool flac_header_sent;', hls_h)
        self.assertIn('memcmp(p + co + 4U, "dfLa", 4) == 0', hls)
        self.assertIn('memcpy(hdr, "fLaC", 4U);', hls)
        self.assertIn('hdr[7] = 0x22U;', hls)
        self.assertIn('void omnia_hls_seg_begin_ts(omnia_hls_seg_ctx_t *ctx);',
                      hls_h)
        self.assertIn('hls_ts_parse_pat', hls)
        self.assertIn('hls_ts_parse_pmt', hls)
        self.assertIn('stream_type == 0x0FU', hls)
        self.assertIn('stream_type == 0x03U', hls)
        self.assertIn('ctx->ts', hls)
        self.assertIn('has_suffix_ci(url, ".ts")', radio)
        self.assertIn('conf->downMatrix = 0;', aac)
        self.assertIn('conf->defObjectType = 2;', aac)
        # Каналы 1..7 (в т.ч. 6 = 5.1) в ADTS-заголовке.
        self.assertIn('if (cfg >= 1U && cfg <= 7U)', hls)
        self.assertIn('if (ch >= 1U && ch <= 7U)', hls)

        # --- 5) Логотип станции — в большом квадрате обложки; иконки-
        # перекрестия у строки заголовка нет; fallback — чистая карточка. ---
        art = ui[ui.index('class="art"'):ui.index('class="track-row"')]
        self.assertIn('id="pArtFallback"', art)
        self.assertIn('OMNIA · NOW PLAYING', art)
        self.assertIn('id="pLogoImg"', art)
        self.assertNotIn('pLogoMono', ui)
        self.assertNotIn('now-logo', ui)
        self.assertIn('object-fit:contain', ui)
        self.assertIn('id="pTrack"'.replace('pTrack', 'pTrack'),
                      ui[ui.index('class="track-row"'):
                         ui.index('class="artist"')])
        # У строки заголовка — только бегущая строка и «+» (иконок нет).
        track_row = ui[ui.index('class="track-row"'):
                       ui.index('class="artist"')]
        self.assertNotIn('logo', track_row.lower())

        # --- 6) Подписи тестовых генераторов — «ядро DSP» / «аудиотракт»
        # (проверено выше в test_flagship_*); здесь — JS-состояние кнопки. ---
        self.assertIn('"Внутренний тон · ядро DSP";', ui)
        self.assertNotIn('"Внутренний тон AT32";', ui)

        # --- 7) Возврат внутренней SRAM: буферы HLS-сессии в Octal PSRAM. ---
        self.assertIn('EXT_RAM_BSS_ATTR static char s_hls_location['
                      'OMNIA_RADIO_URL_CAP];', radio)
        self.assertIn('EXT_RAM_BSS_ATTR static char s_hls_origin['
                      'OMNIA_RADIO_URL_CAP];', radio)
        self.assertIn('EXT_RAM_BSS_ATTR static bool s_hls_logged_init;', radio)
        self.assertIn('EXT_RAM_BSS_ATTR static uint32_t s_hls_gen;', radio)

    def test_bench_followup_order_index_status_and_logos(self):
        """Стенд, второй проход: move пишет только индекс порядка, HLS FLAC
        логирует префикс, статус эфира едет в каждом кадре состояния,
        логотипы ищутся по вариантам адреса и точному имени."""
        store = (ROOT / 'src/esp32/web/omnia_radio_favorites_store.c').read_text()
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        radio = (ROOT / 'src/esp32/web/omnia_radio.c').read_text()
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text(encoding='utf-8')
        check_map = (ROOT / 'scripts/check_esp32_map.py').read_text()

        # --- 1) Индекс порядка: свои слоты, буферы только в Octal PSRAM. ---
        self.assertIn('"/radio-order-0.bin"', store)
        self.assertIn('"/radio-order-1.bin"', store)
        for decl in ('uint16_t s_order[OMNIA_RADIO_FAVORITES_MAX];',
                     'uint8_t s_order_file[RADIO_ORDER_FILE_SIZE];',
                     'uint8_t s_chunk[RADIO_FAVORITES_CHUNK_BYTES];',
                     'omnia_radio_favorite_t s_order_swap;'):
            self.assertIn('EXT_RAM_BSS_ATTR static ' + decl, store)
        for symbol in ('"s_order"', '"s_order_file"', '"s_chunk"'):
            self.assertIn(symbol, check_map)
        # Веб отдаёт move в store и НЕ помечает весь список грязным.
        handler = web[web.index('static esp_err_t h_radio_favorites_post('):
                      web.index('static esp_err_t h_radio_favorites_import')]
        move = handler[handler.index('strcmp(request.action, "move")'):
                       handler.index('strcmp(request.action, "lufs")')]
        self.assertIn('omnia_radio_favorites_store_move(', move)
        self.assertNotIn('mark_dirty();', move)
        # Состав: крупный непрерывный буфер 32 КиБ без пауз (журнал —
        # radio-delta.log; полный слот пишется только при компакции).
        self.assertRegex(store, r'RADIO_FAVORITES_CHUNK_BYTES\s+32768U')
        self.assertNotIn('RADIO_FAVORITES_CHUNK_PAUSE_MS', store)
        self.assertIn('крупным непрерывным буфером', store)

        # --- 3) HLS FLAC: один лог префикса; CONNECTING → BUFFERING есть и
        # на HLS-пути записи (раньше только в feed_audio_data). ---
        init = radio[radio.index('static void hls_parse_init('):
                     radio.index('static bool hls_seg_sink_write(')]
        self.assertIn('hls_log_flac_prefix();', init)
        sink = radio[radio.index('static bool hls_seg_sink_write('):
                     radio.index('static bool hls_seg_sink(')]
        self.assertIn('set_state(OMNIA_RADIO_BUFFERING, "");', sink)

        # --- 4) Состояние эфира — в JSON состояния (WebSocket и /api/state). ---
        build = web[web.index('esp_err_t omnia_web_build_state('):
                    web.index('static esp_err_t h_index(')]
        self.assertIn('omnia_web_format_radio_json(&radio_snap', build)
        self.assertIn('omnia_radio_get_web_snapshot(&radio_snap);', build)
        apply = ui[ui.index('function applyState(s){'):ui.index('function wsConnect(){')]
        self.assertIn('radioApplyFrame(s);', apply)
        onopen = ui[ui.index('sock.onopen = () => {'):ui.index('sock.onmessage')]
        self.assertIn('void radioRefresh();', onopen)
        # Логотипы — только браузер; адреса локальной сети не подставляются.
        self.assertIn('"/json/stations/byname/"', ui)
        self.assertIn('function stationUrlVariants(', ui)
        self.assertIn('function stationIconUsable(', ui)
        self.assertNotIn('radio-browser', web + radio)

    def test_six_point_batch_tabs_ctx_logo_reset_and_scan_limit(self):
        """Новый заход (ветка 56d481b0): 6 пунктов стенда — I2S-порции,
        стартовая вкладка «Плейлист», контекстный ⏮/⏭, логотип-цепочка,
        массовый сброс LUFS и лимит станции автоскана от буфера."""
        store = (ROOT / 'src/esp32/web/omnia_radio_favorites_store.c').read_text()
        store_h = (ROOT / 'src/esp32/web/omnia_radio_favorites_store.h').read_text()
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        favorites = (ROOT / 'src/esp32/web/omnia_radio_favorites.c').read_text()
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()

        # 1) Полное сохранение (компакция): крупный буфер 32 КиБ без пауз.
        self.assertRegex(store, r'RADIO_FAVORITES_CHUNK_BYTES\s+32768U')
        self.assertNotIn('RADIO_FAVORITES_CHUNK_PAUSE_MS', store)

        # 2) Стартовая вкладка «Плейлист», выбор в localStorage, скролл
        #    к играющей строке — один раз (первая загрузка/клик по треку).
        self.assertRegex(ui, r'<button id="radioPlaylistTab" role="tab" aria-selected="true"')
        self.assertRegex(ui, r'<div id="radioSearchPanel"[^>]* hidden>')
        self.assertIn('localStorage.setItem("omnia.radioTab"', ui)
        self.assertIn('localStorage.getItem("omnia.radioTab")', ui)
        self.assertIn('function radioScrollToPlaying(', ui)
        self.assertIn('row.scrollIntoView({block: "center", behavior: "smooth"})', ui)
        self.assertIn('radioScrollToPlaying();           /* первая загрузка — один раз */', ui)
        self.assertIn('radioScrollToPlaying(true);', ui)
        # Память панели «Источник»: открытость + последний источник.
        self.assertIn('localStorage.setItem("omnia.srcOpen"', ui)
        self.assertIn('localStorage.setItem("omnia.src", s.id)', ui)
        self.assertIn('localStorage.getItem("omnia.srcOpen")', ui)

        # 3) Контекстные ⏮/⏭ и ←/→: список запуска (поиск или плейлист).
        self.assertIn('let radioMoveCtx = "playlist";', ui)
        self.assertIn('radioVisibleSearch = visible;', ui)
        self.assertIn('function radioMoveIn(list, delta){', ui)
        self.assertIn('if (radioMoveCtx === "search")', ui)
        self.assertIn('radioVisibleFavorites.length ? radioVisibleFavorites : radioFavorites', ui)
        self.assertIn('radioMoveCtx = ctx || "playlist";', ui)

        # 4) Логотипы в #pArt до 100%: без lazy, naturalWidth, search-fallback,
        #    console.debug при неудаче всех зеркал.
        self.assertNotIn('loading="lazy"', ui)
        self.assertIn('img.naturalWidth > 0', ui)
        self.assertIn('/json/stations/search?name=', ui)
        self.assertIn('console.debug("[logo] зеркала каталога недоступны:', ui)
        self.assertIn('console.debug("[logo] каталог не дал favicon:', ui)

        # 5) «Сбросить все замеры (N)»: UI → web → validate → store (marker 127,
        #    sidecar в фоне fav_flash через s_lufs_dirty).
        self.assertIn('id="lufsResetAllBtn"', ui)
        self.assertIn('action:"lufs_reset_all"', ui)
        self.assertIn('function radioLufsResetBtnUpdate(', ui)
        self.assertIn('Сброшено замеров: ', ui)
        self.assertIn('omnia_radio_favorites_store_lufs_reset_all', store_h)
        self.assertIn('static volatile bool s_lufs_dirty', store)
        self.assertIn('if (s_lufs_dirty && lufs_save() == ESP_OK) s_lufs_dirty = false;', store)
        self.assertIn('favorites_schedule_flush();   /* фоновая запись sidecar', store)
        self.assertIn('strcmp(request.action, "lufs_reset_all")', web)
        self.assertIn('strcmp(request->action, "lufs_reset_all")', favorites)

        # 6) Лимит станции автоскана — от активного порога буфера:
        #    FLAC/4000 мс → 20 с + 6.5 с = 26.5 с.
        self.assertIn('function lufsStationLimitMs(', ui)
        self.assertIn('const timedOut = connectTimedOut || measureTimedOut;', ui)
        self.assertIn('return Math.max(20000, cap + 6500);', ui)

    def test_unified_scanner_and_two_column_player(self):
        """UX-пакет после PR #70: двухколоночная карточка «Сейчас играет»
        >480 px, логотип 4% без просвечивающей заглушки, единый сканер
        «Доступность + LUFS» с единым лимитом станции и мгновенным trim."""
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()

        # 1) Карточка: сетка 148 px слева, контент справа; логотип 4%.
        self.assertIn('@media (min-width:481px){', ui)
        self.assertIn('grid-template-columns:148px minmax(0,1fr)', ui)
        self.assertIn('width:148px;height:148px;aspect-ratio:auto', ui)
        self.assertIn('padding:4%', ui)
        self.assertNotIn('padding:14%', ui)
        self.assertIn('.art:has(#pLogoImg:not([hidden])) .art-fb{display:none}',
                      ui, 'заглушка полностью скрыта, пока логотип виден')
        # ✓/+ — в общем круглом ряду, из строки заголовка убрана.
        transport = ui[ui.index('<div class="transport">'):
                       ui.index('<div class="bar">')]
        self.assertIn('id="radioNowAdd"', transport)
        track_row = ui[ui.index('class="track-row"'):
                       ui.index('class="artist"')]
        self.assertNotIn('id="radioNowAdd"', track_row)

        # 2) Единый сканер в Настройках: охват и правило завершения.
        settings = ui[ui.index('id="screen-settings"'):
                      ui.index('id="screen-service"')]
        for needle in ('id="radioScanScope"', 'Только без замера',
                       'Весь плейлист', 'id="radioScanAfter"',
                       'Остановить эфир', 'Вернуть исходную',
                       'Оставить последнюю', 
                       'id="radioLufsScan"', 'id="lufsRescanBtn"',
                       'id="lufsResetAllBtn"', 'id="deadRemoveBtn"'):
            self.assertIn(needle, settings)
        self.assertNotIn('id="radioAvailScan"', ui)

        # 3) Единый лимит станции для всех проходов (скан + перескан).
        self.assertIn('function radioLufsScanTick(', ui)
        self.assertIn('const timedOut = connectTimedOut || measureTimedOut;', ui)
        self.assertIn('else if (Date.now() - started > lufsStationLimitMs()){',
                      ui)

        # 4) Мгновенная запись trim в локальный список + без ложного тоста.
        self.assertIn('radioLufsScanHit(s, item.lufs)', ui)
        self.assertIn('const late = radioLufsFind(s.url);', ui)

        # 5) Правило «После сканирования» в Finish.
        self.assertIn('st.after === "restore" && radioIsHttpUrl(st.originUrl || "")',
                      ui)
        self.assertIn('else if (st.after !== "keep") await radioControl("stop");', ui)
        self.assertIn('originUrl:originUrl, originName:originName', ui)

    def test_wifi_group_lufs_frame_and_scan_phases(self):
        """Пакет hostname, кадр статуса с LUFS-trim, мгновенный
        бейдж (вкл. 0.0 дБ), этапы сканера и контрольная проверка перед таймаутом."""
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text(encoding='utf-8')
        gen = (ROOT / 'src/esp32/web/omnia_ui_html.c').read_text(encoding='utf-8')
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text(encoding='utf-8')
        radio = (ROOT / 'src/esp32/web/omnia_radio.c').read_text(encoding='utf-8')
        radio_h = (ROOT / 'src/esp32/web/omnia_radio.h').read_text(encoding='utf-8')
        wifi = (ROOT / 'src/esp32/web/omnia_wifi.c').read_text(encoding='utf-8')
        sdk = (ROOT / 'sdkconfig.defaults').read_text(encoding='utf-8')

        # 1) lwIP: окно зафиксировано 32 КиБ без масштаба, mbox 64, PSRAM для буферов.
        for line in ('CONFIG_LWIP_TCP_RCV_SCALE=0',
                     'CONFIG_LWIP_TCP_WND_DEFAULT=32768',
                     'CONFIG_LWIP_TCP_RECVMBOX_SIZE=64',
                     'CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y'):
            self.assertIn(line, sdk)
        self.assertIn('# CONFIG_LWIP_WND_SCALE is not set', sdk)
        self.assertIn('lwIP: tcp rx win %d, rcv scale %d, tcpip mbox %d', wifi)

        # 2) Имя устройства: DHCP-hostname STA до connect, mDNS-хост omnia.
        self.assertIn('esp_netif_set_hostname(g_sta_netif, OMNIA_WIFI_MDNS_HOST)', wifi)
        self.assertIn('OMNIA_WIFI_MDNS_HOST', wifi)

        # 3) Кадр статуса несёт поправку станции и lufs_url (WS и HTTP — один builder).
        web_api = (ROOT / 'src/esp32/web/omnia_web_api.c').read_text()
        self.assertIn('jw_append_str(&w, ",\\"lufs_url\\":\\"");', web_api)
        self.assertIn('omnia_web_radio_lufs_report(', web_api)
        self.assertIn('omnia_radio_get_web_snapshot(&radio_snap);', web)
        self.assertIn('int8_t omnia_radio_lufs_report_half_db(void);', radio_h)
        self.assertIn('void omnia_radio_lufs_report_url(char *out, size_t cap);', radio_h)
        self.assertIn('omnia_web_radio_lufs_report(session, calibrated, trim,', radio)

        # 4) Мгновенная запись из кадра: нормализованный lufs_url + playing, бейдж, N, 0.0 дБ.
        self.assertIn('function radioLufsKey(url)', ui)
        self.assertIn('function radioApplyLufsFrame(live)', ui)
        self.assertIn('radioApplyLufsFrame(live);', ui)
        self.assertIn('const lufsFav = url ? radioLufsFind(url) : null;', ui)
        self.assertIn('if (typeof trim !== \"number\" || !isFinite(trim) || trim === LUFS_UNCAL) return;', ui)
        self.assertIn('const lufsUrl = typeof live.lufs_url === \"string\"', ui)

        # 5) Этапы сканера: отдельные часы подключения и окон замера.
        self.assertIn('const LUFS_MEASURE_MS = 8000;', ui)
        self.assertIn('if (isCurrent && d.state === \"playing\" && !st.playAt) st.playAt = now;', ui)
        self.assertIn('const connectTimedOut = !st.playAt && elapsed > lufsStationLimitMs();', ui)
        self.assertIn('const measureTimedOut = !!st.playAt && (now - st.playAt) > LUFS_MEASURE_MS;', ui)
        self.assertIn('Не откалибровалась за отведённое время — пропускаем', ui)
        # Тексты кнопок пакета (п.5).
        self.assertIn('Перемерить текущую', ui)
        self.assertIn('Сбросить все (N)', ui)
        self.assertIn('Остановить проверку (', ui)
        self.assertIn('Цель −18.0 LUFS', ui)
        self.assertIn('wifi-grp', ui)
        self.assertIn('.wifi-grp{display:inline-flex;align-items:center;gap:5px;white-space:nowrap}', ui)
        self.assertIn('.art .art-fb{display:block;text-align:center;padding:12px;width:100%', ui)

        # Сгенерированный массив совпадает с HTML.
        self.assertIn('Source SHA-256:', gen)

    def test_radio_delta_log_journal(self):
        """Журнал radio-delta.log: одиночные правки дописывают одну запись
        512 Б (заголовок с magic/base_generation/op/CRC32 + payload), а НЕ
        переписывают основной слот; компакция — только импорт/clear/32 ops
        и пишет слот крупным буфером 32 КиБ без пауз."""
        store = (ROOT / 'src/esp32/web/omnia_radio_favorites_store.c').read_text()
        store_h = (ROOT / 'src/esp32/web/omnia_radio_favorites_store.h').read_text()
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        check_map = (ROOT / 'scripts/check_esp32_map.py').read_text()

        # Формат записи и рабочий буфер строго в PSRAM.
        self.assertIn('"/radio-delta.log"', store)
        self.assertRegex(store, r'RADIO_DELTA_HEADER_SIZE\s+24U')
        self.assertRegex(store, r'RADIO_DELTA_PAYLOAD_SIZE\s+488U')
        self.assertRegex(store, r'RADIO_DELTA_OP_ADD\s+1U')
        self.assertRegex(store, r'RADIO_DELTA_OP_UPDATE\s+2U')
        self.assertRegex(store, r'RADIO_DELTA_OP_DELETE\s+3U')
        self.assertRegex(store, r'RADIO_DELTA_COMPACT_OPS\s+32U')
        self.assertIn('EXT_RAM_BSS_ATTR static uint8_t s_delta_record[', store)
        self.assertIn('"s_delta_record"', check_map)
        self.assertIn('s_delta_magic', store)

        # Append именно в журнал ("ab"), replay — с проверкой CRC и
        # base_generation; порядок загрузки: слот -> индекс -> журнал.
        self.assertIn('fopen(RADIO_DELTA_LOG, "ab")', store)
        self.assertIn('fopen(RADIO_DELTA_LOG, "rb")', store)
        self.assertIn('delta_record_crc', store)
        load_at = store.index('order_load_raw();')
        self.assertLess(load_at, store.index('delta_replay();', load_at))

        # Одиночные операции идут в журнал, а не в store_save_to.
        add = store[store.index('esp_err_t omnia_radio_favorites_store_add('):]
        add = add[:add.index('/* ---- Одиночные правки через журнал')]
        self.assertIn('delta_append(RADIO_DELTA_OP_ADD', add)
        self.assertNotIn('store_save_to(', add)
        for fn, op in (('omnia_radio_favorites_store_rename',
                        'RADIO_DELTA_OP_UPDATE'),
                       ('omnia_radio_favorites_store_set_star',
                        'RADIO_DELTA_OP_UPDATE'),
                       ('omnia_radio_favorites_store_remove',
                        'RADIO_DELTA_OP_DELETE')):
            seg = store[store.index('esp_err_t ' + fn + '('):]
            seg = seg[:1200]
            self.assertIn(f'delta_append({op}', seg, fn)
            self.assertIn(f'esp_err_t {fn}(', store_h)

        # Компакция сбрасывает журнал после успешной записи слота.
        save = store[store.index('static esp_err_t store_save_to('):]
        save = save[:save.index('omnia_radio_favorites_store_save(')]
        self.assertIn('remove(RADIO_DELTA_LOG)', save)
        self.assertIn('s_journal_ops = 0U;', save)

        # Веб: star/remove/rename — журнальные операции стора; полный
        # mark_dirty помечает только clear/replace (компакция).
        self.assertIn('omnia_radio_favorites_store_rename(', web)
        self.assertIn('omnia_radio_favorites_store_set_star(', web)
        self.assertIn('omnia_radio_favorites_store_remove(', web)

    def test_esp32_preprocessor_conditionals_balanced(self):
        """Регрессия CI: непарный #endif в omnia_radio.c ломал обе ESP-IDF сборки.
        Проверяем баланс #if/#endif в изменённых ESP32-исходниках без IDF."""
        import re
        files = ['src/esp32/web/omnia_radio.c', 'src/esp32/web/omnia_web.c',
                 'src/esp32/web/omnia_wifi.c', 'src/esp32/web/omnia_radio.h',
                 'src/esp32/web/omnia_radio_favorites.c', 'src/esp32/web/omnia_radio_parser.c',
                 'src/esp32/web/omnia_radio_pacing.h', 'src/esp32/include/omnia_pcm_prebuffer.h']
        for rel in files:
            depth = []
            in_comment = False
            for lineno, line in enumerate((ROOT / rel).read_text(encoding='utf-8').splitlines(), 1):
                s_line = line.strip()
                if in_comment:
                    if '*/' in s_line:
                        in_comment = False
                    continue
                if s_line.startswith('/*') and '*/' not in s_line:
                    in_comment = True
                    continue
                m = re.match(r'#\s*(if|ifdef|ifndef|elif|else|endif)\b', s_line)
                if not m:
                    continue
                kw = m.group(1)
                if kw in ('if', 'ifdef', 'ifndef'):
                    depth.append(lineno)
                elif kw == 'endif':
                    self.assertTrue(depth, f'{rel}:{lineno}: #endif без #if')
                    depth.pop()
            self.assertEqual(depth, [], f'{rel}: незакрытые #if на строках {depth}')

    def test_dlna_dmr_contract(self):
        """DLNA DMR «OMNIA V-CORE» (раздел 5.4a): состав, инварианты SOAP и бюджеты.

        Поведение проверяется хост-тестами (tests/test_dlna_proto.c) и UI-тестами
        (tests/test_radio_ui.cjs); здесь — статические инварианты, которые
        нельзя нарушить без явного решения в спецификации."""
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        wifi = (ROOT / 'src/esp32/web/omnia_wifi.c').read_text()
        radio = (ROOT / 'src/esp32/web/omnia_radio.c').read_text()
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text(encoding='utf-8')
        mdns_c = (ROOT / 'src/esp32/omnia_mdns.c').read_text()
        mdns_parse_h = (ROOT / 'src/esp32/include/omnia_mdns_parse.h').read_text()
        check_map = (ROOT / 'scripts/check_esp32_map.py').read_text()
        cmake = (ROOT / 'src/esp32/CMakeLists.txt').read_text()
        sdk = (ROOT / 'sdkconfig.defaults').read_text()
        host = (ROOT / 'tests/run_host_tests.sh').read_text()

        # Состав: три модуля ESP + чистая логика + хост-тест; старого парсера нет.
        for rel in ('src/esp32/web/omnia_dlna.c', 'src/esp32/web/omnia_dlna.h',
                    'src/esp32/web/omnia_dlna_proto.c', 'src/esp32/web/omnia_dlna_proto.h',
                    'src/esp32/web/omnia_dlna_http.c', 'src/esp32/web/omnia_dlna_http.h',
                    'tests/test_dlna_proto.c'):
            self.assertTrue((ROOT / rel).exists(), f'{rel} must exist')
        for rel in ('src/esp32/omnia_dlna_parse.c', 'src/esp32/include/omnia_dlna_parse.h'):
            self.assertFalse((ROOT / rel).exists(), f'{rel} is a retired parser')
        for src in ('esp32/web/omnia_dlna.c', 'esp32/web/omnia_dlna_proto.c',
                    'esp32/web/omnia_dlna_http.c'):
            self.assertIn(src, cmake)
        self.assertIn('test_dlna_proto.c', host)
        self.assertIn('tests/test_radio_ui.cjs', host)

        dlna = (ROOT / 'src/esp32/web/omnia_dlna.c').read_text(encoding='utf-8')
        proto = (ROOT / 'src/esp32/web/omnia_dlna_proto.c').read_text(encoding='utf-8')
        http = (ROOT / 'src/esp32/web/omnia_dlna_http.c').read_text(encoding='utf-8')

        # SOAP-слой (порт 80): никаких вызовов радио/AT32, никаких бессрочных ожиданий.
        for name, text in (('omnia_dlna_http.c', http), ('omnia_dlna_proto.c', proto)):
            self.assertNotIn('omnia_radio_', text, f'{name}: SOAP must not call radio')
            self.assertNotIn('omnia_at32_', text, f'{name}: SOAP must not call AT32')
            self.assertNotIn('portMAX_DELAY', text, f'{name}: no unbounded waits')
        self.assertNotIn('GENA', http)
        self.assertNotIn('SUBSCRIBE', http)
        self.assertNotIn('ContentDirectory', http)
        self.assertIn('return soap_fault(req, "503 Service Unavailable"', http)
        self.assertIn('Connection', http)
        self.assertIn('"close"', http)
        self.assertIn('httpd_sess_trigger_close', http)
        # Отказ SOAP виден в UART (действие + код); длинное тело не даёт 413.
        self.assertIn('ESP_LOGW(DLNA_HTTP_TAG, "SOAP %s: отказ UPnP %d', http)
        self.assertNotIn('413 Payload Too Large', http)
        self.assertIn('хвост сброшен', http)
        # Метаданные best-effort: строгий разбор только у URI (разбор в proto).
        self.assertIn('capture_text(gt + 1, out->meta, sizeof(out->meta), false)', proto)
        self.assertIn('parse_char_ref(e, el, &cp)', proto)

        # Задача DLNA: радио и громкость — только здесь; EOF-хук из радио неблокирующий.
        self.assertIn('omnia_radio_consume_natural_eof()', dlna)
        self.assertIn('omnia_radio_soft_stop(', dlna)
        self.assertIn('omnia_at32_send_cmd_sync(OMNIA_CMD_SET_VOLUME', dlna)
        self.assertIn('IP_ADD_MEMBERSHIP', dlna)
        self.assertIn('IP_EVENT_STA_GOT_IP', dlna)
        self.assertIn('IP_EVENT_STA_LOST_IP', dlna)
        self.assertIn('239.255.255.250', dlna)
        self.assertIn('htons(DLNA_SSDP_PORT)', dlna)
        self.assertIn('"dlna_cfg"', dlna)
        for key in ('dlna_en', 'next_en', 'takeover_en', 'vol_en'):
            self.assertIn(f'"{key}"', dlna)
        # Четыре флага по умолчанию выключены.
        self.assertIn('omnia_dlna_flags_t f = { false, false, false, false };', dlna)
        self.assertIn('omnia_radio_consume_natural_eof(void)', radio)
        self.assertIn('omnia_dlna_notify_natural_eof();', radio)
        self.assertNotIn('omnia_dlna_http', radio)
        # Временный DLNA-трек не сохраняется в last_station и в избранное.
        self.assertIn('opts.save_last = false;', dlna)
        self.assertIn('opts.finite_track = true;', dlna)

        # Takeover действует только при dlna_en.
        self.assertIn('if (!f || !f->dlna_en) return false;', proto)
        self.assertIn('return f->takeover_en || source_dlna;', proto)

        # Web-API и маршруты.
        self.assertIn('{ .uri = "/api/dlna",     .method = HTTP_GET', web)
        self.assertIn('{ .uri = "/api/dlna/source"', web)
        self.assertIn('omnia_dlna_http_register(s_server)', web)
        self.assertIn('config.max_uri_handlers  = 48;', web)
        self.assertIn('/dlna/ctl/AVTransport', http)
        self.assertIn('"/dlna/description.xml"', http)
        self.assertIn('omnia_dlna_init()', web)

        # Сокеты и sdkconfig: не меняются.
        self.assertIn('config.max_open_sockets  = 8;', web)
        self.assertIn('CONFIG_LWIP_MAX_SOCKETS=16', sdk)
        self.assertIn('CONFIG_LWIP_TCP_WND_DEFAULT=32768', sdk)
        self.assertIn('CONFIG_LWIP_TCP_RCV_SCALE=0', sdk)
        self.assertNotIn('CONFIG_LWIP_WND_SCALE=y', sdk)

        # Бюджет памяти: крупные буферы — EXT_RAM_BSS_ATTR и в REQUIRED_IN_EXT_RAM.
        for name in ('s_dlna_mailbox', 's_dlna_status', 's_dlna_soap_in', 's_dlna_soap_out',
                     's_dlna_desc', 's_dlna_req', 's_dlna_ssdp_rx', 's_dlna_ssdp_tx'):
            self.assertIn(f'\"{name}\"', check_map, f'{name} must be in REQUIRED_IN_EXT_RAM')
            decl = [line for line in (dlna + http).splitlines() if re.search(rf'\b{name}\b', line)
                    and 'static' in line]
            self.assertTrue(decl, f'{name} declaration missing')
            self.assertTrue(all('EXT_RAM_BSS_ATTR' in line for line in decl),
                            f'{name} must be declared with EXT_RAM_BSS_ATTR')
        self.assertNotIn('s_ssdp_', check_map)

        # UI: кнопка DLNA активна только по dlna_en; карточка очереди через hidden.
        self.assertIn('id=\"netDlnaBtn\"', ui)
        self.assertIn('id=\"dlnaQueueCard\"', ui)
        self.assertIn('id=\"radioCard\"', ui)
        self.assertIn('id=\"dlnaBackBtn\"', ui)
        self.assertIn('Вернуться к Web-радио', ui)
        self.assertIn('Не задан — управляется из приложения на телефоне', ui)
        for sw in ('dlnaEnSw', 'dlnaNextSw', 'dlnaTakeSw', 'dlnaVolSw'):
            self.assertIn(f'id=\"{sw}\"', ui)
        self.assertNotIn('syncNetModeFromState', ui)
        self.assertNotIn('selectNetMode', ui)

        # mDNS и видимое имя: без изменений.
        self.assertIn('#define OMNIA_MDNS_HTTP_SERVICE   \"_http._tcp.local\"', mdns_parse_h)
        self.assertIn('#define OMNIA_MDNS_INSTANCE_LABEL \"OMNIA V-CORE\"', mdns_parse_h)
        self.assertIn('omnia_mdns_build_service_response', mdns_c)
        self.assertIn('OMNIA_MDNS_HTTP_SERVICE', mdns_c)
        self.assertNotIn('ssdp', wifi.lower())

    def test_progressive_m4a_mp4_via_omnia_hls_seg(self):
        """Прогрессивное воспроизведение локальных M4A/MP4 (AAC/FLAC) через omnia_hls_seg."""
        hls_h = (ROOT / 'src/esp32/web/omnia_hls_seg.h').read_text(encoding='utf-8')
        hls_c = (ROOT / 'src/esp32/web/omnia_hls_seg.c').read_text(encoding='utf-8')
        parser = (ROOT / 'src/esp32/web/omnia_radio_parser.c').read_text(encoding='utf-8')
        radio = (ROOT / 'src/esp32/web/omnia_radio.c').read_text(encoding='utf-8')

        for sym in ('omnia_mp4_prog_t', 'omnia_mp4_prog_begin', 'omnia_mp4_prog_feed',
                    'omnia_mp4_prog_reset', 'omnia_mp4_prog_codec',
                    'omnia_mp4_prog_aac_params', 'omnia_mp4_prog_has_streaminfo',
                    'omnia_mp4_prog_flac_format', 'omnia_mp4_prog_saw_mdat'):
            self.assertIn(sym, hls_h)
            self.assertIn(sym, hls_c)

        # Content-Type и суффиксы M4A/MP4 принимаются парсером и идут в MP4-ветку.
        self.assertIn('contains_ci(value, "audio/")', parser)
        self.assertIn('contains_ci(value, "application/mp4")', parser)
        self.assertIn('contains_ci(value, "video/mp4")', parser)
        for token in ('audio/mp4', 'audio/x-m4a', 'application/mp4', 'video/mp4'):
            self.assertIn(token, radio)
        self.assertIn('content_type_is_mp4(', radio)
        self.assertIn('omnia_mp4_prog_begin(&s_mp4_prog)', radio)
        self.assertIn('omnia_mp4_prog_feed(&s_mp4_prog,', radio)
        self.assertIn('omnia_mp4_prog_reset(&s_mp4_prog)', radio)
        self.assertIn('omnia_hls_mp4_parse_init(', radio)
        self.assertIn('omnia_mp4_prog_aac_params(', hls_c)
        self.assertIn('omnia_mp4_prog_flac_format(&s_mp4_prog', radio)

    def test_temporary_stream_save_separation_contract(self):
        """Временные локальные потоковые ссылки (http://<lan-ip>:<ephemeral>/...)
        не сохраняются в плейлист; удаление уже сохранённых записей остаётся свободным."""
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text(encoding='utf-8')
        store = (ROOT / 'src/esp32/web/omnia_radio_favorites_store.c').read_text()
        fav = (ROOT / 'src/esp32/web/omnia_radio_favorites.c').read_text()

        self.assertIn('Временная локальная ссылка нельзя сохранить как радиостанцию', ui)
        self.assertIn('Временная локальная ссылка нельзя сохранить в плейлист радио', web)
        self.assertIn('send_temporary_stream_save_error', web)
        self.assertIn('radio_save_blocked_temporary(url)', web)
        self.assertIn('if (save && radio_save_blocked_temporary(url))', web)
        self.assertIn('omnia_radio_favorites_url_is_temporary_stream(request.url)', web)
        self.assertIn('bool omnia_radio_favorites_url_is_temporary_stream(const char *url)', fav)
        self.assertNotIn('dlna', fav.lower())
        fav_post = web[web.index('static esp_err_t h_radio_favorites_post'):web.index('static esp_err_t h_radio_favorites_import')]
        self.assertNotIn('dlna', fav_post.lower())

        now_add = ui[ui.index('$("radioNowAdd").onclick'):ui.index('$("radioSearchBtn").onclick')]
        self.assertLess(now_add.index('if (saved)'), now_add.index('radioSaveBlocked'))
        self.assertIn('await radioFavoriteRemove(saved.url)', now_add)
        self.assertIn('!saved && radioSaveBlocked(url)', ui)
        self.assertIn('radioFavorites.filter(s => !radioIsTemporaryPlaylistEntry(s))', ui)

        add = store[store.index('esp_err_t omnia_radio_favorites_store_add('):]
        self.assertLess(add.index('omnia_radio_favorites_find_url'),
                        add.index('omnia_radio_favorites_url_is_temporary_stream'))
        self.assertIn('ESP_ERR_INVALID_ARG', add)

    def test_finite_eof_gate_autostart_guard_and_soft_stop(self):
        """Конечные треки: естественный EOF без Auto-Heal, защита NVS last_station
        от конечных треков и мягкий стоп веб-радио перед Play."""
        radio = (ROOT / 'src/esp32/web/omnia_radio.c').read_text(encoding='utf-8')
        radio_parser_h = (ROOT / 'src/esp32/web/omnia_radio_parser.h').read_text(encoding='utf-8')
        radio_parser_c = (ROOT / 'src/esp32/web/omnia_radio_parser.c').read_text(encoding='utf-8')
        pcm_h = (ROOT / 'src/esp32/include/omnia_pcm_prebuffer.h').read_text(encoding='utf-8')
        pcm_c = (ROOT / 'src/esp32/omnia_pcm_prebuffer.c').read_text(encoding='utf-8')
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text(encoding='utf-8')

        # 1) PCM EOF gate: без ложного underrun при естественном EOF.
        self.assertIn('eof_pending', pcm_h)
        self.assertIn('omnia_pcm_prebuffer_mark_eof', pcm_c)
        self.assertIn('omnia_pcm_prebuffer_release_eof', pcm_c)

        # 2) Радио: конечный трек ждёт хвост PCM/I2S и уходит в STOPPED без ERROR.
        self.assertIn('omnia_audio_pcm_mark_eof();', radio)
        self.assertIn('wait_and_finish_finite_eof(', radio)
        self.assertIn('omnia_radio_is_natural_http_eof(', radio)
        self.assertIn('save_last && !finite_track', radio)
        self.assertIn('void omnia_radio_soft_stop(uint32_t fade_ms)', radio)

        # 3) Чистые политики EOF/Auto-Heal живут в хост-тестируемом парсере.
        self.assertIn('bool omnia_radio_is_natural_http_eof(', radio_parser_h)
        self.assertIn('bool omnia_radio_should_autoheal_on_eof(', radio_parser_h)
        self.assertIn('if (finite_track) return false;', radio_parser_c)

        # 4) Web API: stop через soft-stop без DLNA-ветки.
        self.assertIn('omnia_radio_soft_stop(60U);', web)
        self.assertIn('strcmp(action, "stop")', web)

    def test_lwip_tcp_wnd_pinned_32k_sdkconfig_sync(self):
        """Закреплённое окно lwIP: CONFIG_LWIP_TCP_WND_DEFAULT=32768, RCV_SCALE=0,
        LWIP_WND_SCALE выключен; sync-скрипт перезаписывает устаревший sdkconfig
        и отказывает в defaults с иными закреплёнными значениями."""
        import os, subprocess, sys, tempfile
        sdk = (ROOT / 'sdkconfig.defaults').read_text(encoding='utf-8')
        cmake = (ROOT / 'CMakeLists.txt').read_text(encoding='utf-8')
        pio = (ROOT / 'platformio.ini').read_text(encoding='utf-8')
        sync_py = (ROOT / 'scripts/sync_esp32_sdkconfig.py').read_text(encoding='utf-8')
        radio = (ROOT / 'src/esp32/web/omnia_radio.c').read_text(encoding='utf-8')
        wifi = (ROOT / 'src/esp32/web/omnia_wifi.c').read_text(encoding='utf-8')

        for line in ('CONFIG_LWIP_TCP_WND_DEFAULT=32768',
                     'CONFIG_LWIP_TCP_RCV_SCALE=0',
                     'CONFIG_LWIP_TCP_RECVMBOX_SIZE=64',
                     'CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y'):
            self.assertIn(line, sdk)
        self.assertIn('# CONFIG_LWIP_WND_SCALE is not set', sdk)
        self.assertNotIn('CONFIG_LWIP_WND_SCALE=y', sdk)
        self.assertNotIn('131072', sdk)

        self.assertIn('sync_esp32_sdkconfig.py', cmake)
        self.assertIn('pre:scripts/sync_esp32_sdkconfig.py', pio)
        self.assertIn('PINNED_VALUES', sync_py)
        self.assertIn('"CONFIG_LWIP_TCP_WND_DEFAULT": "32768"', sync_py)
        self.assertIn('"CONFIG_LWIP_TCP_RCV_SCALE": "0"', sync_py)
        self.assertIn('PINNED_UNSET = ("CONFIG_LWIP_WND_SCALE",)', sync_py)
        self.assertIn('_Static_assert(CONFIG_LWIP_TCP_WND_DEFAULT == 32768', radio)
        self.assertIn('lwIP: tcp rx win %d, rcv scale %d, tcpip mbox %d', wifi)

        script = ROOT / 'scripts/sync_esp32_sdkconfig.py'
        with tempfile.TemporaryDirectory() as td:
            stale = os.path.join(td, 'sdkconfig.esp32s3_omnia')
            with open(stale, 'w', encoding='utf-8') as fh:
                fh.write(
                    "CONFIG_LWIP_WND_SCALE=y\n"
                    "CONFIG_LWIP_TCP_RCV_SCALE=2\n"
                    "CONFIG_LWIP_TCP_WND_DEFAULT=131072\n"
                    "CONFIG_LWIP_TCPIP_RECVMBOX_SIZE=16\n"
                    "CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y\n"
                )
            chk_before = subprocess.run(
                [sys.executable, str(script), '--defaults',
                 str(ROOT / 'sdkconfig.defaults'), '--check', stale],
                capture_output=True, text=True)
            self.assertEqual(chk_before.returncode, 1)
            self.assertIn('CONFIG_LWIP_TCP_WND_DEFAULT: 131072 -> 32768', chk_before.stdout)
            self.assertIn('CONFIG_LWIP_WND_SCALE: y -> unset (pinned)', chk_before.stdout)

            sync_run = subprocess.run(
                [sys.executable, str(script), '--defaults',
                 str(ROOT / 'sdkconfig.defaults'), stale],
                capture_output=True, text=True)
            self.assertEqual(sync_run.returncode, 0)

            with open(stale, 'r', encoding='utf-8') as fh:
                after = fh.read()
            self.assertIn('CONFIG_LWIP_TCP_WND_DEFAULT=32768', after)
            self.assertIn('# CONFIG_LWIP_WND_SCALE is not set', after)
            self.assertNotIn('CONFIG_LWIP_WND_SCALE=y', after)
            self.assertIn('CONFIG_LWIP_TCP_RCV_SCALE=0', after)
            self.assertIn('CONFIG_LWIP_TCPIP_RECVMBOX_SIZE=64', after)

            chk_after = subprocess.run(
                [sys.executable, str(script), '--defaults',
                 str(ROOT / 'sdkconfig.defaults'), '--check', stale],
                capture_output=True, text=True)
            self.assertEqual(chk_after.returncode, 0)

            # defaults с иным закреплённым окном — отказ (rc=2), а не тихая подмена.
            bad_defaults = os.path.join(td, 'defaults.bad')
            with open(bad_defaults, 'w', encoding='utf-8') as fh:
                fh.write(sdk.replace('CONFIG_LWIP_TCP_WND_DEFAULT=32768',
                                     'CONFIG_LWIP_TCP_WND_DEFAULT=131072'))
            bad = subprocess.run(
                [sys.executable, str(script), '--defaults', bad_defaults, '--check', stale],
                capture_output=True, text=True)
            self.assertEqual(bad.returncode, 2)

    def test_finite_stall_lufs_binding_and_live_rebuf_watchdog(self):
        """Регрессии стенда:
        1) Конечные треки (файлы .m4a/.mp4) и PAUSED не рвутся 8-с HTTP stall
           при бэкпрешере/WAIT/буферизованном PCM.
        2) LUFS сбрасывается немедленно на PLAY/STOP, привязан к s_lufs_url и
           нормализованному URL в lufs_trim_lookup(), radio.lufs_url и UI.
        3) Живой эфир: 10-с watchdog REBUF (PCM==0) + 0 байт из сокета ->
           закрытие сокета и Auto-Heal; SO_RCVTIMEO <= 4 с; неблокирующий
           снимок радио для /api/state и WS-кадра статуса.
        """
        radio = (ROOT / 'src/esp32/web/omnia_radio.c').read_text()
        pacing = (ROOT / 'src/esp32/web/omnia_radio_pacing.h').read_text()
        web_api = (ROOT / 'src/esp32/web/omnia_web_api.c').read_text()
        web = (ROOT / 'src/esp32/web/omnia_web.c').read_text()
        ws = (ROOT / 'src/esp32/web/omnia_ws.c').read_text()
        audio = (ROOT / 'src/esp32/audio_i2s_slave.c').read_text()
        ui = (ROOT / 'src/esp32/web/omnia_ui.html').read_text()

        # 1) Пауза 8-с таймера простоя для конечных треков (.m4a/.mp4) и PAUSED.
        self.assertIn('omnia_radio_stall_timer_should_pause(', pacing)
        self.assertIn('omnia_radio_stall_timer_should_pause(', radio)
        self.assertIn('if (s_paused)', radio)

        # 2) Сброс LUFS на каждом PLAY и STOP, привязка s_lufs_url, нормализованный lookup.
        self.assertIn('lufs_reset_immediate()', radio)
        self.assertIn('omnia_radio_lufs_report_url(', radio)
        self.assertIn('omnia_radio_favorites_url_key(url, want, sizeof(want))', radio)
        self.assertIn('omnia_web_radio_lufs_report(', radio)
        self.assertIn('jw_append_str(&w, ",\\"lufs_url\\":\\"");', web_api)
        self.assertIn('const lufsUrl = typeof live.lufs_url === \"string\"', ui)
        self.assertIn('if (!enteredPlaying) return;', ui)

        # 3A) 10-с watchdog живого эфира в REBUF (PCM==0) + SO_RCVTIMEO <= 4 с.
        self.assertIn('OMNIA_RADIO_SOCKET_RCVTIMEO_MAX_MS          4000U', pacing)
        self.assertIn('OMNIA_RADIO_LIVE_REBUF_STALL_TIMEOUT_US     (10LL * 1000000LL)', pacing)
        self.assertIn('omnia_radio_rebuf_wd_step(', pacing)
        self.assertIn('omnia_radio_rebuf_wd_step(', radio)
        self.assertIn('RADIO_HTTP_SOCKET_RCVTIMEO_MS', radio)
        self.assertIn('_Static_assert(RADIO_HTTP_SOCKET_RCVTIMEO_MS <= 4000U', radio)
        self.assertIn('esp_http_client_close(client);', radio)
        self.assertIn('REBUF (PCM=0) + NET 0 Б/с > 10 с', radio)

        # 3B) Неблокирующий снимок состояния радио для /api/state и WS.
        self.assertIn('omnia_audio_pcm_is_buffering_try(', audio)
        self.assertIn('omnia_radio_get_web_snapshot(', radio)
        self.assertIn('omnia_radio_get_web_snapshot(&radio_snap);', web)
        self.assertIn('omnia_web_format_radio_json(&radio_snap', web)
        self.assertIn('omnia_web_build_state(json, sizeof(s_state_json))', ws)
        self.assertIn('pdMS_TO_TICKS(5)', ws)


if __name__ == '__main__':
    unittest.main()
