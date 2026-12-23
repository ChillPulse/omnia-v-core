/* Dependency-free interaction harness executing the production radio JS. */
const fs = require('node:fs');
const vm = require('node:vm');
const assert = require('node:assert/strict');
const html = fs.readFileSync('src/esp32/web/omnia_ui.html', 'utf8');
for (const match of html.matchAll(/<script\b[^>]*>([\s\S]*?)<\/script>/g)) new vm.Script(match[1]);
class Element {
  constructor(tag = 'div') {
    this.tagName = tag; this.children = []; this.dataset = {}; this.attributes = {};
    this.className = ''; this.value = ''; this.checked = false; this.disabled = false;
    this.style = {}; /* renderPlayer пишет width/height прогресс-бара */
    this.classList = {
      contains: name => this.className.split(/\s+/).includes(name),
      add: name => { if (!this.classList.contains(name)) this.className = (this.className + ' ' + name).trim(); },
      remove: name => { this.className = this.className.split(/\s+/).filter(c => c && c !== name).join(' '); },
      toggle: (name, on) => {
        const names = new Set(this.className.split(/\s+/).filter(Boolean));
        if (on) names.add(name); else names.delete(name);
        this.className = [...names].join(' ');
      }
    };
  }
  set textContent(value) { this.text = value; this.children = []; }
  get textContent() { return this.text || this.children.map(c => c.textContent).join(''); }
  setAttribute(key, value) { this.attributes[key] = value; }
  append(...children) { for (const child of children) { this.children.push(child); child.parent = this; } }
  appendChild(child) { this.append(child); }
  /* Ручка ⋮⋮ вставляется ПЕРЕД инфо-кнопкой (production: Element.prepend). */
  prepend(...children) { this.children.unshift(...children); for (const child of children) child.parent = this; }
  addEventListener() {}
  focus() { this.focused = true; }
  /* Рекурсивный поиск по классу: restore меню ⋮ находит .row-pop внутри
   * .row-menu (в проде querySelector ищет по всему поддереву). */
  querySelector(selector) {
    const cls = selector.slice(1);
    const walk = node => {
      for (const c of node.children){
        if (c.classList && c.classList.contains(cls)) return c;
        const hit = walk(c);
        if (hit) return hit;
      }
      return null;
    };
    return walk(this);
  }
  async click() {
    if (this.disabled) return;
    const event = { stopped: false, stopPropagation() { this.stopped = true; } };
    for (let target = this; target && !event.stopped; target = target.parent)
      if (target.onclick) await target.onclick(event);
  }
}
const nodes = Object.create(null);
const $ = id => nodes[id] ||= new Element();
$('radioFormat').value = 'all';
let items = [], plays = 0, radio = {state:'stopped'}, lufsEnabled = false;
const toasts = [];   /* лог toast() для ассертов сообщений (п.5 duplicate) */
const context = vm.createContext({
  assert, URL, console, $, setInterval() {}, state:{muted:false}, muteDesired:null, audioPendingCount:0,
  toasts,   /* общий массив с toast-стабом: ассерты сообщений внутри vm */
  /* Таймеры стаба выполняются сразу: окна suppressClick / отложенное
   * вешание сброса перестановки не требуют реального времени. */
  setTimeout(fn) { if (typeof fn === 'function') fn(); return 0; },
  clearTimeout() {},
  toast(msg, kind) { toasts.push({msg, kind: kind || ''}); },
  confirm: () => true, prompt: () => 'Renamed', sendMute() {},
  document: {
    createElement: tag => new Element(tag),
    querySelectorAll: () => [...$('radioFavorites').children, ...$('radioResults').children],
    /* Вешание глобальных обработчиков (закрытие меню «Экспорт ▾» по клику
     * вне) — в проде всегда есть; в стабе просто no-op. */
    addEventListener() {}
  },
  async api(path, body) {
    if (path === '/api/radio/lufs') {
      if (body && typeof body.enabled === 'boolean') lufsEnabled = body.enabled;
      return {ok:true, enabled:lufsEnabled};
    }
    if (path.startsWith('/api/radio/favorites?')) {
      /* Лёгкий ?url=... — опрос trim одной станции (автоскан LUFS). */
      const url = decodeURIComponent(path.split('url=')[1] || '');
      const hit = items.find(s => s.url === url);
      return {items: hit ? [{...hit}] : []};
    }
    if (path === '/api/radio/favorites') {
      if (body) {
        /* Серверная дедупликация (п.5): дубль URL -> duplicate:true, без
         * изменения списка — UI обязан сообщить и вернуть true. */
        if (body.action === 'add' && items.some(s => s.url === body.url))
          return {ok:true, duplicate:true, items: items.map(s => ({...s}))};
        if (body.action === 'add') items.push({...body, starred:false});
        if (body.action === 'star') items.find(s => s.url === body.url).starred = body.starred;
        if (body.action === 'rename') items.find(s => s.url === body.url).name = body.name;
        if (body.action === 'remove') items = items.filter(s => s.url !== body.url);
        if (body.action === 'clear') items = [];
        if (body.action === 'move') {
          const from = items.findIndex(s => s.url === body.url);
          if (from >= 0) {
            const moved = items.splice(from, 1)[0];
            const to = body.before ? items.findIndex(s => s.url === body.before) : items.length;
            items.splice(to < 0 ? items.length : to, 0, moved);
          }
        }
        if (body.action === 'lufs') items.find(s => s.url === body.url).lufs = body.trim;
      }
      return {items: items.map(s => ({...s}))};
    }
    if (path === '/api/radio') {
      if (body && body.action === 'play') { ++plays; radio = {...body, state:'playing'}; }
      if (body && body.action === 'stop') { radio = {...radio, state:'stopped'}; }
      return {...radio};
    }
    throw Error('Unexpected API ' + path);
  },
  render() { vm.runInContext('radioUpdateSelection()', context); },
  getPlays: () => plays
});
vm.runInContext('let radioData = null, radioLastSelection = null, radioFavorites = [];', context);
const start = html.indexOf('/* ---------- Web-радио:');
const end = html.indexOf('/* ---------- экран «DSP»', start);
vm.runInContext(html.slice(start, end), context);
/* renderPlayer() объявлен до радио-блока: подгружаем его определение, чтобы
   проверить «Сейчас играет» на боевом JS (дефект живого теста — raw UUID). */
const rpStart = html.indexOf('function renderPlayerOffline(){');
const rpEnd = html.indexOf('/* ---------- Web-радио:', rpStart);
vm.runInContext(html.slice(rpStart, rpEnd), context);
/* Канал состояния: applyState()/wsConnect() с поддельным WebSocket. */
const wsStart = html.indexOf('function applyState(s){');
const wsEnd = html.indexOf('/* Страница ушла в фон', wsStart);
assert(wsStart > 0 && wsEnd > wsStart, 'state channel block found');
context.window = {WebSocket: class { constructor() { context.lastSocket = this; } close() {} }};
context.WebSocket = context.window.WebSocket;
context.location = {protocol:'http:', host:'omnia.local'};
context.settle = () => new Promise(resolve => setImmediate(resolve));
vm.runInContext('let ws = null, wsWanted = true, wsRetryTimer = null, wsConnected = false;' +
  'const WS_RETRY_MS = 2500; function scanQuiet(){ return false; }' +
  html.slice(wsStart, wsEnd), context);
/* Этап 2.1: разметка CSV (экспорт + импорт .csv) — проверяем по исходнику,
 * mock-элементы HTML не парсят. */
assert(html.includes('id="radioExportCsv"'), 'CSV export button exists');
assert(html.includes('.csv'), 'import input accepts .csv files');
/* Б6: явный режим импорта — «Добавить к текущему» по умолчанию. */
assert(html.includes('id="radioImportMode"'), 'import mode select exists');
assert(html.includes('<option value="append">Добавить к текущему</option>'),
  'append is the default import mode');
assert(html.includes('<option value="replace">Заменить текущий</option>'),
  'replace mode offered explicitly');
assert(html.includes('"?mode=" + mode'), 'import request carries ?mode=');
assert(html.includes('<option value="opus">Opus</option>'), 'Opus filter option exists');
assert(html.includes('<option value="vorbis">Vorbis</option>'), 'Vorbis filter option exists');
assert(html.includes('id="radioBufferSel"'), 'radioBufferSel select exists');
/* П.4: подпись селекта и справка i — глубина FLAC-подушки 4000 мс
 * (старые 2400 мс не возвращаются). */
assert(html.includes('4000 мс для Lossless FLAC'),
  'buffer help states 4000 ms for Lossless FLAC');
assert(!html.includes('2400 мс'), 'no stale 2400 ms buffer depth anywhere');
assert(html.includes('value="auto" selected'), 'auto-by-stream is the default buffer mode');
assert(html.includes('id="radioExportBtn"'), 'single Export dropdown button exists');
/* §Части1–3 (финальный UX): векторный логотип без текста и слогана,
   транспорт ровно из 4 круглых кнопок с MUTE в Сервисном меню,
   бесконечный поиск порциями, шапка плейлиста и таймер сна. */
const headerBlock = html.slice(html.indexOf('<header>'), html.indexOf('</header>'));
assert(headerBlock.includes('viewBox="0 0 380 116"'), 'logo viewBox is 380x116');
assert(!headerBlock.includes('<text'), 'logo has no text elements');
assert(!headerBlock.includes('ALL-IN-ONE'), 'logo slogan removed');
const transportBlock = html.slice(html.indexOf('<div class="transport">'),
                                  html.indexOf('<div class="bar">'));
assert.equal((transportBlock.match(/<button/g) || []).length, 4,
  'transport keeps exactly 4 round buttons');
assert(!transportBlock.includes('muteBtn'), 'MUTE moved out of transport');
assert(html.indexOf('id="muteBtn"') > html.indexOf('id="toneBtn"'),
  'MUTE sits next to the tone generator in Service menu');
assert(html.includes('#radioNowAdd{width:32px;height:32px'),
  'now-playing +/\\u2713 toggle is a round 32x32 button');
assert(html.includes('#personaBtns{grid-template-columns:repeat(3,1fr)}'),
  'persona grid is 2x3 so Stealth Monochrome fits');
assert(html.includes('limit=60&offset='), 'search fetches pages of 60');
assert(html.includes('radioSearchLoading'), 'load-more re-entry guard exists');
assert(html.includes('new IntersectionObserver'), 'infinite scroll observer');

/* §Часть4/ревизия: логотип станции — внутри большого квадрата обложки;
   у строки заголовка никаких иконок. Статические маркеры. */
assert(html.includes('id="pLogoImg"') && html.includes('id="pArtFallback"'),
  'player logo img + clean cover-card fallback exist');
assert(html.includes('id="pArt"'), 'logo lives in the big cover square');
assert(html.includes('loading="lazy"') && html.includes('referrerpolicy="no-referrer"'),
  'logo img is lazy and sends no referrer');
assert(html.includes('omnia.stationLogos.v2'), 'logo cache key is omnia.stationLogos.v2');
assert(html.includes('/json/stations/byurl?'), 'existing stations resolve favicon via byurl');
assert(html.includes('object-fit:contain'), 'logo contained with soft padding');
assert(!html.includes('id="pLogoMono"'), 'no monogram glyph in the player');
assert(!html.includes('now-logo'), 'no now-logo box in the player');
/* Строка заголовка: только бегущая строка и «+». */
const trackRow = html.slice(html.indexOf('class="track-row"'),
                             html.indexOf('class="artist"'));
assert(!trackRow.toLowerCase().includes('logo') && !trackRow.includes('✕'),
  'track title row has no logo or close icon');
assert(html.includes('id="pArtFallback"') && html.includes('OMNIA · NOW PLAYING'),
  'clean original card as fallback (no placeholder glyphs)');
assert(html.includes('favicon: String(station.favicon || "")'),
  'favicon field is client-side only in radioMapStation');
assert(html.includes('if (favicon) stationLogoSet(url, favicon);'),
  'radioAddButton caches catalog favicon on add');
assert(html.includes('.radio-entry.is-reordering{outline:2px solid var(--acc)'),
  'is-reordering is an independent outline (no border/background clash)');
assert(html.includes('function radioReorderClear('),
  'explicit reorder-state reset exists');
assert(html.includes('function radioRowMenuRestore('),
  'menu/reorder state restored by url after render');
assert(html.includes('id="sleepTimer"'), 'sleep timer select exists');
assert(html.includes('id="radioGenreFilter"'), 'playlist genre select exists');
assert(html.includes('id="radioRandomBtn"'), 'random station button exists');
assert(html.includes('navigator.mediaSession.metadata'), 'mediaSession metadata');
vm.runInContext(`(async () => {
  await radioFavoritesRefresh();
  await $('radioPlaylistTab').click();
  assert.equal($('radioPlaylistTab').attributes['aria-selected'], 'true');
  assert.equal($('radioSearchPanel').hidden, true);
  assert.equal($('radioPlaylistPanel').hidden, false);
  $('radioPlaylistTab').onkeydown({key:'ArrowLeft', preventDefault(){}});
  assert.equal($('radioSearchTab').attributes['aria-selected'], 'true');
  assert.equal($('radioSearchTab').focused, true);
  radioSearchResults = [{name:'Long station', url:'https://one.example/' + 'x'.repeat(600), details:'MP3 320 kbps', format:'mp3'}];
  radioRenderSearchResults();
  let row = $('radioResults').children[0];
  assert.equal(row.children[1].textContent, '+');
  await row.children[1].click();
  assert.equal(getPlays(), 0, '+ must not bubble to playback');
  assert.equal(radioFavorites.length, 1);
  assert.equal(radioFavorites[0].starred, false);
  /* Б7: немедленное обновление вкладки «Плейлист» после сохранения из Поиска. */
  assert.equal($('radioFavorites').children.length, 1,
    'Playlist tab must show the station right after add');
  row = $('radioResults').children[0];
  assert.equal(row.children[1].textContent, '✓');
  assert.equal(row.children[1].disabled, true);
  await row.children[0].click();
  assert.equal(getPlays(), 1, 'station name button bubbles to row play');
  assert.equal(row.classList.contains('is-playing'), true);
  assert.equal($('radioNowAdd').textContent, '✓');
  radioData.state = 'paused'; radioUpdateSelection();
  assert.equal(row.classList.contains('is-playing'), false);
  assert.equal(row.classList.contains('is-selected'), true);
  /* §Ревизия: строки плейлиста — [0] инфо, [1] ★, [2] меню ⋮ (✎/✕ внутри
   * popover'а); карточка целиком — drag-область, ручка ⋮⋮ удалена. */
  let saved = $('radioFavorites').children[0];
  assert.equal(saved.children[0].className, 'radio-entry-info', 'info card is the drag surface, no grip');
  await saved.children[1].click();
  assert.equal(getPlays(), 1, 'star must not play');
  assert.equal(radioFavorites[0].starred, true);
  $('radioGenreFilter').value = 'starred'; radioFavoritesRender();
  assert.equal($('radioFavorites').children.length, 1);
  await $('radioFavorites').children[0].children[2].children[1].children[0].click();
  assert.equal(radioFavorites[0].name, 'Renamed');
  assert.equal(getPlays(), 1, 'rename must not play');
  await $('radioFavorites').children[0].children[1].click();
  assert.equal($('radioFavorites').children.length, 0, 'unstar removes filtered row only');
  assert.equal(radioFavorites.length, 1, 'unstar must keep playlist membership');
  $('radioGenreFilter').value = ''; radioFavoritesRender();
  await $('radioFavorites').children[0].children[2].children[1].children[1].click();
  assert.equal(radioFavorites.length, 0);
  assert.equal(getPlays(), 1, 'remove must not play');
  assert.equal($('radioNowAdd').textContent, '+');
  await $('radioNowAdd').click();
  assert.equal(radioFavorites.length, 1, 'now-playing + adds current station');
  assert.equal(getPlays(), 1);
  /* Б7: «Сейчас играет» — настоящий тумблер: ✓ с акцентом (aria-pressed),
   * повторное нажатие снимает станцию, третье — возвращает; не играет. */
  assert.equal($('radioNowAdd').textContent, '✓');
  assert.equal($('radioNowAdd').attributes['aria-pressed'], 'true');
  assert.equal($('radioNowAdd').disabled, false, 'saved state must stay clickable');
  await $('radioNowAdd').click();
  assert.equal(radioFavorites.length, 0, 'toggle: second press removes');
  assert.equal($('radioNowAdd').textContent, '+');
  assert.equal($('radioNowAdd').attributes['aria-pressed'], 'false');
  await $('radioNowAdd').click();
  assert.equal(radioFavorites.length, 1, 'toggle: third press re-adds');
  assert.equal($('radioNowAdd').textContent, '✓');
  assert.equal(getPlays(), 1, 'toggle must not trigger playback');
  /* Стабильный station_id (аудит §7.2): FNV-1a 64 — те же векторы, что в
   * tests/test_station_id.c у прошивки; алгоритм менять можно только синхронно. */
  assert.equal(stationIdFor(''), 'cbf29ce484222325');
  assert.equal(stationIdFor('a'), 'af63dc4c8601ec8c');
  assert.equal(stationIdFor('foobar'), '85944171f73967e8');
  assert.equal(stationIdFor('https://stream.radioparadise.com/mp3-320'), '5d82d4c641055dce');
  /* Регресс §7.2: после HTTP-редиректа рабочий URL потока другой, но строка
   * остаётся подсвеченной/играющей по station_id исходного URL. */
  const playedUrl = 'https://one.example/' + 'x'.repeat(600);
  const playedRow = $('radioResults').children[0];
  assert.equal(playedRow.dataset.url, playedUrl);
  assert.equal(playedRow.dataset.stationId, stationIdFor(playedUrl));
  radioData = {state:'playing', url:'https://cdn.example/redirected-stream',
    requested_url:playedUrl, station_id:stationIdFor(playedUrl)};
  radioUpdateSelection();
  assert.equal(playedRow.classList.contains('is-playing'), true, 'redirect must keep the row playing');
  /* Строка с другим (похожим) URL не подсвечивается ошибочно. */
  radioSearchResults = [
    {name:'Alpha', url:'https://one.example/alpha', details:'MP3 128 kbps', format:'mp3'},
    {name:'Beta', url:'https://one.example/beta', details:'MP3 128 kbps', format:'mp3'}
  ];
  radioRenderSearchResults();
  radioData = {state:'playing', url:'https://one.example/beta',
    requested_url:'https://one.example/beta', station_id:stationIdFor('https://one.example/beta')};
  radioUpdateSelection();
  const alphaRow = $('radioResults').children[0];
  const betaRow = $('radioResults').children[1];
  assert.equal(betaRow.classList.contains('is-playing'), true);
  assert.equal(alphaRow.classList.contains('is-playing'), false, 'similar URL must not highlight');
  assert.equal(alphaRow.classList.contains('is-selected'), false);
  /* «Сейчас играет» без raw UUID (дефект живого теста): заголовок — трек
   * (ICY StreamTitle), иначе человеческое название станции; подзаголовок —
   * станция и статус. UUID station_id («Radio <uuid>» и голый 32-hex) в UI
   * не попадает ни в одну строку. */
  radioData = {state:'playing', station:'Radio 019e214d-4f2a-7c3b-9d81-0a1b2c3d4e5f',
    title:'Astra — Neon Skyline'};
  renderPlayer();
  assert.equal($('pTrack').textContent, 'Astra — Neon Skyline', 'heading = ICY track title');
  assert.equal($('pArtist').textContent, 'Интернет-радио · в эфире',
    'uuid station must never render; status stays');
  radioData = {state:'playing', station:'019e214d4f2a7c3b9d810a1b2c3d4e5f', title:''};
  renderPlayer();
  assert.equal($('pTrack').textContent, 'Интернет-радио', 'bare 32-hex station_id stripped');
  assert.equal($('pArtist').textContent, 'Интернет-радио · в эфире');
  radioData = {state:'playing', station:'Nightride FM - Spacesynth', title:''};
  renderPlayer();
  assert.equal($('pTrack').textContent, 'Nightride FM - Spacesynth',
    'no title → human station name as heading');
  assert.equal($('pArtist').textContent, 'Nightride FM - Spacesynth · в эфире',
    'subtitle = station + status');
  radioData = {state:'buffering', station:'Nightride FM - Spacesynth', title:'Kavinsky — Nightcall'};
  renderPlayer();
  assert.equal($('pTrack').textContent, 'Kavinsky — Nightcall');
  assert.equal($('pArtist').textContent, 'Nightride FM - Spacesynth · буферизация…');
  /* Этап 2.1: FLAC-фильтр шире codec === "flac" — тег/название со словом
   * flac (JB Radio-2, Mother Earth, Naim, SuperStereo) тоже попадают. */
  $('radioFormat').value = 'flac';
  radioSearchResults = [
    {name:'JB Radio-2', url:'https://jb.example/a', details:'FLAC 1411 kbps', format:'other', flac:true},
    {name:'Mother Earth Radio', url:'https://me.example/b', details:'FLAC · Ambient', format:'flac', flac:true},
    {name:'Naim', url:'https://naim.example/c', details:'MP3 128 kbps', format:'mp3', flac:false},
    {name:'SuperStereo', url:'https://ss.example/d', details:'AAC 320 kbps', format:'aac', flac:false}
  ];
  radioRenderSearchResults();
  assert.equal($('radioResults').children.length, 2, 'flac filter must match tags/name, not only codec');
  $('radioFormat').value = 'mp3';
  radioRenderSearchResults();
  assert.equal($('radioResults').children.length, 1, 'mp3 filter unchanged');
  $('radioFormat').value = 'all';
  radioRenderSearchResults();
  assert.equal($('radioResults').children.length, 4, 'all shows everything');
  /* Этап 2.1: CSV-кнопка экспорта подключена. */
  assert.equal(typeof $('radioExportCsv').onclick, 'function');
  /* Хотфикс: UI-валидация CSV понимает табуляцию ё-радио «Название\tURL\t0». */
  assert.equal(radioCsvHasUrlColumn('Название\\tURL\\t0\\nJB\\thttps://jb.example/x\\t0\\n'),
    true, 'tab-separated ё-радио CSV must pass validation');
  assert.equal(radioCsvHasUrlColumn('Название;URL\\nJB;https://jb.example/x\\n'),
    true, 'semicolon CSV must pass validation');
  assert.equal(radioCsvHasUrlColumn('Name,http://x.example/y\\n'),
    true, 'comma CSV must pass validation');
  assert.equal(radioCsvHasUrlColumn('just some text\\nno urls here\\n'),
    false, 'text without URL column must be rejected');
  /* Этап 2.1: Hi-End бейдж «Сейчас играет» — Lossless и сжатые форматы. */
  radioData = {state:'playing', station:'X', title:'', codec:'FLAC',
    bits_per_sample:24, bitrate_kbps:0, sample_rate_hz:96000};
  renderPlayer();
  assert.equal($('pCodec').textContent, 'FLAC • 24-BIT • 96.0 КГЦ');
  assert.equal($('pFs').classList.contains('hide'), true, 'pFs hidden during radio (rate inside badge)');
  /* Б8: реальный битрейт FLAC в бейдже, когда прошивка его посчитала. */
  radioData = {state:'playing', station:'X', title:'', codec:'FLAC',
    bits_per_sample:16, bitrate_kbps:1150, sample_rate_hz:44100};
  renderPlayer();
  assert.equal($('pCodec').textContent, 'FLAC • 16-BIT • 44.1 КГЦ • ~1150 KBPS',
    'lossless badge carries real kbps');
  /* Б8: до захвата кодека — нейтральный поток, без ложного «МР3». */
  radioData = {state:'connecting', station:'Q', title:'', codec:'', bitrate_kbps:0};
  renderPlayer();
  assert.equal($('pCodec').textContent, 'поток • ожидание фрейма...',
    'pre-lock badge must be codec-neutral');
  radioData = {state:'playing', station:'Y', title:'', codec:'AAC',
    bits_per_sample:16, bitrate_kbps:320, sample_rate_hz:48000};
  renderPlayer();
  assert.equal($('pCodec').textContent, 'AAC • 320 KBPS • 48.0 КГЦ');
  radioData = {state:'playing', station:'Z', title:'', codec:'MP3',
    bits_per_sample:16, bitrate_kbps:320, sample_rate_hz:44100};
  renderPlayer();
  assert.equal($('pCodec').textContent, 'MP3 • 320 KBPS • 44.1 КГЦ');
  radioData = {state:'playing', station:'Opus FM', title:'', codec:'OPUS',
    bits_per_sample:16, bitrate_kbps:128, sample_rate_hz:48000};
  renderPlayer();
  assert.equal($('pCodec').textContent, 'OPUS • 128 KBPS • 48.0 КГЦ');
  radioData = {state:'playing', station:'Vorbis FM', title:'', codec:'VORBIS',
    bits_per_sample:16, bitrate_kbps:192, sample_rate_hz:44100};
  renderPlayer();
  assert.equal($('pCodec').textContent, 'VORBIS • 192 KBPS • 44.1 КГЦ');
  radioData = {state:'stopped', station:'', title:''};
  renderPlayer();
  assert.equal($('pCodec').textContent, 'PCM 24-bit');
  assert.equal($('pFs').classList.contains('hide'), false, 'pFs visible outside radio');
  /* STOP с выбранной станцией сохраняет название, трек и параметры потока. */
  radioData = {state:'stopped', station:'SomaFM Groove Salad', title:'Artist — Track',
    url:'https://ice1.somafm.com/groovesalad-256-mp3',
    requested_url:'https://ice1.somafm.com/groovesalad-256-mp3',
    codec:'MP3', bits_per_sample:16, bitrate_kbps:256, sample_rate_hz:44100};
  renderPlayer();
  assert.equal($('pTrack').textContent, 'Artist — Track');
  assert.equal($('pArtist').textContent, 'SomaFM Groove Salad · остановлено');
  assert.equal($('pCodec').textContent, 'MP3 • 256 KBPS • 44.1 КГЦ');
  assert.equal($('pFs').classList.contains('hide'), true, 'pFs stays hidden when stopped codec badge includes rate');
  assert.equal($('pDur').textContent, 'ОСТАНОВЛЕНО');
  assert.equal($('pBar').style.width, '0%');
  assert.equal($('pPlay').classList.contains('is-muted'), true, 'Play icon shown when stopped');
  /* STOP для lossless FLAC также сохраняет бейдж с битностью и ~KBPS. */
  radioData = {state:'stopped', station:'SECTOR Classical', title:'',
    url:'https://sectorradio.ru/classical-flac', codec:'FLAC',
    bits_per_sample:24, bitrate_kbps:950, sample_rate_hz:96000};
  renderPlayer();
  assert.equal($('pTrack').textContent, 'SECTOR Classical');
  assert.equal($('pArtist').textContent, 'SECTOR Classical · остановлено');
  assert.equal($('pCodec').textContent, 'FLAC • 24-BIT • 96.0 КГЦ • ~950 KBPS');
  /* После STOP (и перезагрузки страницы) radioRefresh восстанавливает radioLastSelection. */
  await radioControl('stop');
  radioLastSelection = null;
  await radioRefresh();
  assert.ok(radioLastSelection && radioLastSelection.url,
    'radioRefresh must hydrate radioLastSelection for stopped station relaunch');

  /* --- Флагманский UX: нумерация, drag-and-drop, LUFS-бейдж, автоскан --- */
  radioFavoritesRender();
  let plRow = $('radioFavorites').children[0];
  /* §Ревизия: ручка ⋮⋮ удалена — первым ребёнком идёт инфо-карточка. */
  assert.equal(plRow.children[0].className, 'radio-entry-info', 'info card is first, drag surface is the row');
  /* «Нумерация строк» (теперь переключатель в Настройках): префикс «1.» перед названием станции. */
  radioNumbering = true; $('radioNumSw').checked = true; radioFavoritesRender();
  plRow = $('radioFavorites').children[0];
  assert.ok(plRow.children[0].children[0].textContent.startsWith('1. '), 'numbering prefix in name');
  radioNumbering = false; $('radioNumSw').checked = false; radioFavoritesRender();

  /* Drag-and-drop: pointerdown/pointerup переносят станцию в конец,
   * локальный порядок меняется сразу, сервер получает move. */
  await radioFavoriteAdd('First', 'https://first.example/x');
  await radioFavoriteAdd('Second', 'https://second.example/x');
  const beforeOrder = radioFavorites.map(s => s.url);
  const dragStation = radioFavorites[0];
  const dragRow = $('radioFavorites').children[0];
  radioDragStart({button:0, preventDefault(){}, stopPropagation(){}, target:null},
                 dragStation, dragRow);
  radioDragEnd({preventDefault(){}});
  assert.notEqual(radioFavorites[0].url, beforeOrder[0], 'drag reordered the playlist');
  assert.equal(radioFavorites[radioFavorites.length - 1].url, beforeOrder[0],
    'dragged station moved to the end');
  await radioFavoritesRefresh(); /* дождаться подтверждения move на сервере */

  /* §Часть3: состояние перестановки живёт по URL станции: открытое меню ⋮
   * и .is-reordering переживают перерисовку, сброс — только явным
   * закрытием (radioReorderClear), без таймеров. */
  const rs0 = radioFavorites[0];
  const row0 = $('radioFavorites').children[0];
  row0.children[2].children[0].onclick({stopPropagation(){}});  /* открыть ⋮ */
  assert.equal(openRowMenuUrl, rs0.url, 'open menu remembered by station url');
  movingStationUrl = rs0.url;                                   /* «двигаем» */
  radioFavoritesRender();
  const row0b = $('radioFavorites').children.find(r => r.dataset.url === rs0.url);
  assert.ok(row0b.classList.contains('is-reordering'),
    'is-reordering restored on moved row after render');
  assert.equal(row0b.children[2].children[1].hidden, false,
    'open ⋮ menu restored after render');
  radioReorderClear();   /* явное закрытие меню */
  assert.equal(openRowMenuUrl, '', 'explicit close clears menu url');
  assert.equal(movingStationUrl, '', 'explicit close clears moving url');
  assert.ok(!row0b.classList.contains('is-reordering'),
    'is-reordering cleared only on explicit close');

  /* LUFS-бейдж рядом со слайдером: −3.5 дБ виден, сброс — тоже;
   * точные 0.0 дБ — легальная калибровка (видна); маркер 127 —
   * «не откалибрована», бейдж скрыт (§Часть2). */
  const badgeStation = radioFavorites.find(s => s.url === 'https://first.example/x');
  badgeStation.lufs = -7;
  radioData = {state:'playing', station:badgeStation.name, url:badgeStation.url,
    requested_url:badgeStation.url};
  radioUpdateSelection();
  assert.equal($('lufsBadge').classList.contains('hide'), false, 'LUFS badge visible');
  assert.ok($('lufsBadge').textContent.includes('-3.5'), 'badge shows -3.5 дБ');
  assert.equal($('lufsReset').classList.contains('hide'), false, 'reset button visible');
  badgeStation.lufs = 0;
  radioUpdateSelection();
  assert.equal($('lufsBadge').classList.contains('hide'), false,
    'calibrated 0.0 dB shows badge');
  assert.ok($('lufsBadge').textContent.includes('0.0'), 'badge shows 0.0 дБ');
  badgeStation.lufs = 127;
  radioUpdateSelection();
  assert.equal($('lufsBadge').classList.contains('hide'), true,
    'badge hidden for uncalibrated marker');

  /* Автоскан LUFS: авто-включает тумблер сервера, считает только
   * некалиброванные, прогресс «Сканирование: 0 / 1...», кнопка-стоп. */
  for (const s of radioFavorites) s.lufs = 5;
  radioFavorites[0].lufs = 127; /* маркер «не откалибрована» */
  $('radioLufsSw').checked = false;
  await radioLufsScanStart();
  assert.equal($('radioLufsSw').checked, true, 'scan auto-enables LUFS toggle');
  assert.ok($('radioLufsScan').textContent.includes('Сканирование: 0 / 1'),
    'progress counts uncalibrated stations only');
  $('radioLufsScan').onclick();
  assert.equal($('radioLufsScan').textContent, 'Автоскан LUFS', 'stop restores button');
  assert.equal(radioLufsScanState, null, 'scan state cleared on stop');

  /* §Часть4: логотип станции — кэш favicon применяется, битый/пустой
   * favicon уходит в вектор-монограмму; без записи — byurl (в стабе fetch
   * нет → stationLogoFetch рано выходит, кэш остаётся отрицательным). */
  stationLogoSet('https://logo.example/a', 'https://icon.example/x.png');
  radioData = {state:'playing', station:'L', title:'', url:'https://logo.example/a',
    requested_url:'https://logo.example/a'};
  stationLogoApply(true);
  assert.equal($('pLogoImg').src, 'https://icon.example/x.png',
    'cached favicon applied to player logo');
  stationLogoSet('https://logo.example/b', '');
  radioData = {state:'playing', station:'L', title:'', url:'https://logo.example/b',
    requested_url:'https://logo.example/b'};
  stationLogoApply(true);
  assert.equal($('pLogoImg').hidden, true, 'img hidden when favicon is empty');
  assert.equal($('pArtFallback').hidden, false, 'clean card shown without favicon');
  stationLogoApply(false);
  radioData = {state:'stopped'};
  stationLogoApply(true);
  assert.equal($('pArtFallback').hidden, false, 'clean card shown when playback stopped');
  /* byurl-путь не падает без fetch (стаб) и позитивно кэшируется. */
  stationLogoSet('https://logo.example/c', 'https://icon.example/y.png');
  assert.equal(stationLogoCache['https://logo.example/c'].i,
    'https://icon.example/y.png', 'logo cache stores favicon record {i,t}');
  assert.ok(stationLogoCache['https://logo.example/c'].t > 0,
    'logo cache record carries a timestamp');

  /* Хвост фонового автоскана из проверок выше: он сам меняет станцию. */
  for (let i = 0; i < 50; ++i) await settle();

  /* --- Живой суффикс статуса: каждый кадр WebSocket, без опроса радио. --- */
  {
    const realApi = api, realRender = render, realRefresh = radioRefresh;
    const liveUrl = 'https://hls.example/groovesalad/FLAC/program.m3u8';
    const sid = stationIdFor(liveUrl);
    const frame = (st, id) => ({ok:true, online:true, muted:false,
      radio:{state:st, station_id:id === undefined ? sid : id, url:liveUrl}});
    const suffix = () => $('pArtist').textContent;
    let refreshes = 0;
    render = () => renderPlayer();
    radioRefresh = async () => { ++refreshes; };   /* /api/radio «молчит» */
    try {
      wsConnect();
      const sock = lastSocket;
      sock.onopen();
      assert.equal(refreshes, 1, 'WS (re)connect re-reads the radio status at once');
      radioData = {state:'connecting', station:'Groove Salad', title:'',
        url:liveUrl, requested_url:liveUrl, station_id:sid};
      renderPlayer();
      assert.equal(suffix(), 'Groove Salad · подключение…');
      const seen = [];
      for (const st of ['buffering', 'playing', 'buffering', 'playing', 'connecting',
                        'playing', 'stopped', 'playing']){
        sock.onmessage({data: JSON.stringify(frame(st))});
        seen.push(suffix().split(' · ')[1]);
      }
      assert.deepEqual(seen, ['буферизация…', 'в эфире', 'буферизация…', 'в эфире',
        'подключение…', 'в эфире', 'остановлено', 'в эфире'],
        'suffix follows every status frame');
      assert.equal(refreshes, 9, 'each transition pulls the full radio status');
      sock.onmessage({data: JSON.stringify(frame('playing'))});
      assert.equal(refreshes, 9, 'an unchanged state costs no request');

      /* Обрыв WS во время «подключение…»: первый же кадр нового сокета. */
      radioData = Object.assign({}, radioData, {state:'connecting'});
      renderPlayer();
      sock.onclose();
      wsConnect();
      assert.notEqual(lastSocket, sock, 'a new socket is opened after a drop');
      lastSocket.onopen();
      lastSocket.onmessage({data: JSON.stringify(frame('playing'))});
      assert.equal(suffix(), 'Groove Salad · в эфире',
        'connecting never sticks after a WebSocket reconnect');

      /* Play только что нажат: кадр ещё про прежнюю станцию. */
      radioData = {state:'connecting', station:'Next', title:'', url:'https://next.example/a'};
      lastSocket.onmessage({data: JSON.stringify(frame('playing'))});
      assert.equal(suffix(), 'Next · подключение…', 'foreign station state is ignored');
      lastSocket.onmessage({data: JSON.stringify(
        frame('playing', stationIdFor('https://next.example/a')))});
      assert.equal(suffix(), 'Next · в эфире');
      /* Срез без поля radio (light / старая прошивка) ничего не ломает. */
      lastSocket.onmessage({data: '{"ok":true,"online":true}'});
      assert.equal(suffix(), 'Next · в эфире');
    } finally { api = realApi; render = realRender; radioRefresh = realRefresh; }
  }

  /* --- Логотип: варианты адреса в byurl, затем точное имя в byname. --- */
  {
    const saved = 'http://Radio.example:80/live';
    assert.deepEqual([...stationUrlVariants('http://radio.example/live/')],
      ['http://radio.example/live/', 'http://radio.example/live',
       'https://radio.example/live/', 'https://radio.example/live']);
    assert.deepEqual([...stationUrlVariants('https://radio.example:8443/a?b=1')],
      ['https://radio.example:8443/a?b=1', 'https://radio.example:8443/a/?b=1',
       'http://radio.example:8443/a?b=1', 'http://radio.example:8443/a/?b=1']);
    assert.equal(stationUrlVariants(saved)[0], saved, 'the saved spelling goes first');

    const calls = [];
    let catalog = {};
    fetch = async full => {
      const path = decodeURIComponent(full.slice(full.indexOf('/json/')));
      calls.push(path);
      const key = Object.keys(catalog).find(k => path.startsWith(k));
      return {ok:true, json: async () => key ? catalog[key] : []};
    };
    const show = async (url, name) => {
      radioFavorites = [{name:name, url:url, starred:false}];
      radioData = {state:'playing', station:name, title:'', url:url, requested_url:url};
      calls.length = 0;
      pLogoUrl = '';
      stationLogoApply();
      for (let i = 0; i < 40; ++i) await settle();
      const rec = stationLogoCache[url];
      return rec && typeof rec === 'object' ? rec.i : '';
    };
    /* В каталоге станция записана по https и со слэшем. */
    catalog = {'/json/stations/byurl?url=https://radio.example/live/':
      [{name:'Live', favicon:'https://icon.example/live.png'}]};
    assert.equal(await show('http://radio.example/live', 'Live'),
      'https://icon.example/live.png', 'byurl finds the https/slash variant');
    assert.equal(calls.length, 4);
    assert.equal($('pLogoImg').src, 'https://icon.example/live.png');
    $('pLogoImg').onload();
    assert.equal($('pLogoImg').hidden, false, 'cover is shown in the big square');
    assert.equal($('pArtFallback').hidden, true);

    /* byurl пуст (в плейлисте url_resolved) → точное имя, без учёта регистра. */
    const byName = [
      {name:'SomaFM Groove Salad Classic', favicon:'https://icon.example/classic.png'},
      {name:'SomaFM Groove Salad', favicon:''},
      {name:'somafm  groove salad', favicon:'https://icon.example/gs.png'}];
    catalog = {'/json/stations/byname/SomaFM Groove Salad?': byName};
    const resolved = 'https://ice4.example/groovesalad-128-mp3';
    assert.equal(await show(resolved, 'SomaFM Groove Salad'), 'https://icon.example/gs.png',
      'exact name fallback after empty byurl');
    assert.equal(calls.length, 5, 'four byurl variants, then one byname');
    calls.length = 0;
    stationLogoApply(true);
    await settle();
    assert.equal(calls.length, 0, 'a found logo is served from the cache');

    /* П.3: очистка имени от служебных суффиксов скобок/кодеков/частот. */
    assert.equal(stationSearchName('Soma FM Groove Salad 320K AAC HLS Surround'),
      'Soma FM Groove Salad', 'stream suffixes stripped for byname');
    assert.equal(stationSearchName('SomaFM Groove Salad'), 'SomaFM Groove Salad',
      'plain names pass through unchanged');
    assert.equal(stationSearchName('Groove Salad (SomaFM)'), 'Groove Salad',
      'bracket suffix stripped');
    assert.equal(stationSearchName('Drone Zone (FLAC 44.1kHz)'), 'Drone Zone',
      'brackets with format/frequency tokens stripped');
    assert.equal(stationSearchName('320K AAC'), '',
      'all-token name leaves nothing to search');

    /* Кейс стенда: один byname-запрос по ОЧИЩЕННОМУ имени. */
    catalog = {'/json/stations/byname/Soma FM Groove Salad?':
      [{name:'Soma FM Groove Salad', favicon:'https://icon.example/soma.png'}]};
    assert.equal(
      await show('https://soma.example/gs', 'Soma FM Groove Salad 320K AAC HLS Surround'),
      'https://icon.example/soma.png', 'byname uses the cleaned station name');
    assert.equal(calls.length, 5, 'four byurl variants, then one cleaned byname');
    assert.ok(calls.some(p => p.startsWith('/json/stations/byname/Soma FM Groove Salad?')),
      'cleaned name goes into the byname query');

    /* Похожее имя — не совпадение; заглушка «Интернет-радио» не ищется. */
    catalog = {'/json/stations/byname/': byName};
    assert.equal(await show('https://x.example/1', 'Groove'), '', 'substring is not a match');
    assert.equal(await show('https://x.example/2', 'Интернет-радио'), '');
    assert(!calls.some(path => path.includes('/byname/')), 'placeholder name is not searched');

    /* Отравленная запись каталога: адрес локальной сети в <img> не попадает. */
    for (const bad of ['HTTP://127.0.0.1:11434/api/tags', 'http://192.168.4.1/api/state',
                       'http://10.0.0.1/x.png', 'http://172.20.1.1/x.png', 'http://omnia.local/',
                       'http://localhost/x', 'http://[::1]/x', 'javascript:alert(1)', 'null'])
      assert.equal(stationIconUsable(bad), false, bad + ' must be rejected');
    assert.equal(stationIconUsable('http://172.15.1.1/x.png'), true);
    catalog = {
      '/json/stations/byurl': [{name:'p', favicon:'HTTP://127.0.0.1:11434/api/tags'}],
      '/json/stations/byname/Good FM?': [{name:'Good FM', favicon:'https://icon.example/ok.png'}]};
    assert.equal(await show('https://x.example/3', 'Good FM'), 'https://icon.example/ok.png',
      'a poisoned byurl hit falls through to the name search');

    /* «Не нашли» живёт ровно 24 часа (TTL), потом запись выпадает и поиск
     * повторяется; позитивы бессрочны; строки-значения v1 не кэшируются. */
    const now = Date.now();
    const kept = stationLogosFound({
      'https://a.example/': {i: '', t: now},
      'https://b.example/': {i: 'https://icon.example/b.png', t: now},
      'https://c.example/': {i: '', t: now - 25 * 60 * 60 * 1000},
      'https://d.example/': 'https://legacy.example/v1.png'});
    assert.deepEqual(Object.keys(kept), ['https://a.example/', 'https://b.example/'],
      'fresh empty kept (TTL), positive kept, expired empty and v1 strings dropped');
    assert.equal(kept['https://a.example/'].i, '', 'fresh empty keeps {i,t} shape');
    /* TTL живёт и в рантайме: свежий «не нашли» не долбит byname повторно,
     * истёкший — ищется заново, позитив не протухает. */
    stationLogoCache['https://fresh.example/'] = {i: '', t: Date.now()};
    stationLogoCache['https://stale.example/'] = {i: '', t: Date.now() - 25 * 3600 * 1000};
    stationLogoCache['https://pos.example/'] = {i: 'https://icon.example/p.png', t: 1};
    assert.equal(stationLogoHas('https://fresh.example/'), true,
      'fresh empty remembered for 24h');
    assert.equal(stationLogoHas('https://stale.example/'), false,
      'expired empty triggers a refetch');
    assert.equal(stationLogoHas('https://pos.example/'), true, 'positive never expires');
    delete stationLogoCache['https://fresh.example/'];
    delete stationLogoCache['https://stale.example/'];
    delete stationLogoCache['https://pos.example/'];
    /* Нет интернета: одна попытка, без цикла запросов. */
    fetch = async full => { calls.push(full); throw new Error('offline'); };
    assert.equal(await show('https://x.example/4', 'Offline FM'), '');
    const offline = calls.length;
    stationLogoApply(true);
    await settle();
    assert.equal(calls.length, offline, 'offline lookup is not retried in a loop');
    fetch = undefined;
  }

  /* §Часть2.1: setMarquee кладёт текст во внутренний span; повтор с тем же
   * текстом не перестраивает разметку (syncMarquee в стабе — ранний выход). */
  setMarquee($('pTrack'), 'Длинное имя станции · live');
  assert.equal($('pTrack').children.length, 1, 'marquee wraps text once');
  assert.equal($('pTrack').textContent, 'Длинное имя станции · live',
    'marquee text is readable through the wrapper');
  setMarquee($('pTrack'), 'Длинное имя станции · live');
  assert.equal($('pTrack').children.length, 1, 'same text does not rewrap');

  /* П.5: серверный дубль URL (нормализованный ключ) — UI сообщает
   * «Станция уже есть в плейлисте», возвращает true (радио продолжает
   * играть) и не плодит строку в плейлисте. */
  toasts.length = 0;
  const dupeUrl = 'https://dupe.example/live';
  assert.equal(await radioFavoriteAdd('Первое имя', dupeUrl), true);
  assert.ok(toasts.some(t => t.msg === 'Станция добавлена в плейлист' &&
    t.kind === 'good'), 'first add reports success');
  toasts.length = 0;
  assert.equal(await radioFavoriteAdd('Второе имя', dupeUrl), true,
    'duplicate add still returns true so playback continues');
  assert.ok(toasts.some(t => t.msg === 'Станция уже есть в плейлисте' && !t.kind),
    'neutral duplicate toast shown');
  assert.equal(radioFavorites.filter(s => s.url === dupeUrl).length, 1,
    'no duplicate row in the playlist');
  toasts.length = 0;

  console.log('[OK] Radio UI: tabs, +/✓, ★ filter, edit/remove propagation, play/pause/stop preservation, station_id redirect highlight, human names без UUID в «Сейчас играет», FLAC-фильтр по тегам, CSV-кнопка, Hi-End бейдж, нумерация/ drag-and-drop / LUFS-бейдж / автоскан, логотип станции в квадрате обложки + кэш favicon + поиск byurl/byname, живой суффикс статуса по кадрам WebSocket, финальный UX: 4 кнопки транспорта, бесконечный поиск, marquee, таймер сна');
})()`, context).catch(error => { console.error(error); process.exitCode = 1; });
