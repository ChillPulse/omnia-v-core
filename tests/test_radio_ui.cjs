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
  scrollIntoView(opts) {
    this.scrollIntoViewCalls = (this.scrollIntoViewCalls || 0) + 1;
    this.scrollIntoViewOpts = opts;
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
/* Журнал api()-вызовов, режим имитации потери связи и перехват обработчиков
 * document/navigator — для тестов устойчивости сканера (п.2 стенда). */
const apiCalls = [];
/* Имитация /api/dlna (раздел 5.4a): серверное состояние четырёх переключателей. */
const dlnaServer = {dlna_en:false, next_en:false, takeover_en:false, vol_en:false,
  source_dlna:false, title:'', artist:'', now_title:'', next_set:false,
  next_title:'', next_artist:''};
let apiFailMode = null;            /* 'network' | 'timeout' | null */
const documentListeners = {};
const wakeLockEvents = [];
const context = vm.createContext({
  assert, URL, console, $, setInterval() {}, state:{muted:false}, muteDesired:null, audioPendingCount:0,
  toasts,   /* общий массив с toast-стабом: ассерты сообщений внутри vm */
  /* localStorage (п.2): вкладки и панель «Источник» помнят выбор. */
  localStorage: (() => {
    const m = new Map();
    return {
      getItem: k => m.has(String(k)) ? m.get(String(k)) : null,
      setItem: (k, v) => m.set(String(k), String(v)),
      removeItem: k => m.delete(String(k)),
      clear: () => m.clear(),
    };
  })(),
  /* Wake Lock: запрос и освобождение фиксируются в wakeLockEvents. */
  navigator: {wakeLock: {request: async type => {
    wakeLockEvents.push('request:' + type);
    return {release: async () => { wakeLockEvents.push('release'); }, addEventListener() {}};
  }}},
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
    hidden: false,
    addEventListener(type, fn) { (documentListeners[type] ||= []).push(fn); }
  },
  async api(path, body) {
    apiCalls.push(path);
    if (apiFailMode === 'network') throw new Error('нет связи с OMNIA');
    if (apiFailMode === 'timeout') throw new Error('таймаут запроса');
    if (path === '/api/dlna') {
      if (body && body.key) dlnaServer[body.key] = !!body.on;
      /* как в прошивке: выключение dlna_en сбрасывает источник DLNA */
      if (body && body.key === 'dlna_en' && !body.on) dlnaServer.source_dlna = false;
      return Object.assign({ok:true}, dlnaServer);
    }
    if (path === '/api/dlna/source') {
      if (body && body.on && !dlnaServer.dlna_en) return {ok:false, error:'DLNA_DISABLED'};
      dlnaServer.source_dlna = !!(body && body.on);
      return {ok:true};
    }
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
        /* П.5: массовый сброс — сервер возвращает число сброшенных. */
        if (body.action === 'lufs_reset_all') {
          let reset = 0;
          for (const s of items) if (s.lufs !== 127) { s.lufs = 127; ++reset; }
          return {ok:true, reset, count: items.length};
        }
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
  getPlays: () => plays,
  /* Синхронизация серверного списка стаба с radioFavorites из vm (п.5). */
  syncItems: () => {
    items = vm.runInContext('radioFavorites.map(s => ({...s}))', context);
  },
  setServerLufs: lufs => { for (const s of items) s.lufs = lufs; },
  setRadio: r => { radio = r; }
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
/* П.3: radioMove/radioMoveIn + проводка pPrev/pNext — отдельный слайс. */
const mvStart = html.indexOf('function radioMoveIn(');
const mvEnd = html.indexOf('/* ═══ §Часть3.3: Таймер сна', mvStart);
assert(mvStart > 0 && mvEnd > mvStart, 'radioMove slice found');
vm.runInContext(html.slice(mvStart, mvEnd), context);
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
assert.equal((transportBlock.match(/<button/g) || []).length, 5,
  'unified control row: 4 transport buttons + save toggle');
assert(!transportBlock.includes('muteBtn'), 'MUTE moved out of transport');
assert(html.indexOf('id="muteBtn"') > html.indexOf('id="toneBtn"'),
  'MUTE sits next to the tone generator in Service menu');
assert(html.includes('#radioNowAdd{padding:0;border-radius:50%'),
  'save toggle keeps its own high-contrast round glyph');
assert(html.includes('#radioNowAdd{padding:0;border-radius:50%;font-size:18px'),
  'save toggle sized for the transport row');
assert(html.includes('#personaBtns{grid-template-columns:repeat(3,1fr)}'),
  'persona grid is 2x3 so Stealth Monochrome fits');
/* UX-пакет: двухколоночная карточка, крупный логотип, единый сканер. */
assert(transportBlock.includes('id="radioNowAdd"'),
  'save button lives in the unified transport row');
assert(!html.includes('id="radioAvailScan"'),
  'old quick-scan button merged into the single scanner');
assert(html.includes('id="radioScanScope"') &&
  html.includes('Только без замера') && html.includes('Весь плейлист'),
  'scan scope select (uncalibrated by default / whole playlist)');
assert(html.includes('id="radioScanAfter"') &&
  html.includes('Остановить эфир') && html.includes('Вернуть исходную') &&
  html.includes('Оставить последнюю'), 'after-scan select');
assert(html.includes('padding:4%'), 'logo padding reduced from 14% to 4%');
assert(html.includes('.art:has(#pLogoImg:not([hidden])) .art-fb{display:none}'),
  'fallback fully hidden while the logo is shown');
assert(html.includes('@media (min-width:481px)') &&
  html.includes('grid-template-columns:148px minmax(0,1fr)'),
  'two-column player grid above 480px');
assert(html.includes('function radioLufsScanTick('),
  'scan tick is a named function (shared by timer and tests)');
assert(html.includes('limit=60&offset='), 'search fetches pages of 60');
assert(html.includes('radioSearchLoading'), 'load-more re-entry guard exists');
assert(html.includes('new IntersectionObserver'), 'infinite scroll observer');

/* §Часть4/ревизия: логотип станции — внутри большого квадрата обложки;
   у строки заголовка никаких иконок. Статические маркеры. */
assert(html.includes('id="pLogoImg"') && html.includes('id="pArtFallback"'),
  'player logo img + clean cover-card fallback exist');
assert(html.includes('id="pArt"'), 'logo lives in the big cover square');
assert(!html.includes('loading="lazy"'), 'logo img loads eagerly (100% до показа)');
assert(html.includes('referrerpolicy="no-referrer"'), 'logo img sends no referrer');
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
assert(!trackRow.includes('id="radioNowAdd"'),
  'save toggle moved out of the title row (full-width track)');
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
/* П.2: по умолчанию открыта «Плейлист»; выбор вкладки живёт в localStorage. */
vm.runInContext(`(() => {
  assert.equal($('radioPlaylistTab').attributes['aria-selected'], 'true',
    'Playlist tab is active by default');
  assert.equal($('radioPlaylistPanel').hidden, false, 'playlist panel visible');
  assert.equal($('radioSearchPanel').hidden, true, 'search panel hidden');
  radioSelectTab(false);
  assert.equal(localStorage.getItem('omnia.radioTab'), 'search', 'tab choice persisted');
  radioSelectTab(true);
  assert.equal(localStorage.getItem('omnia.radioTab'), 'playlist');
  assert.equal($('radioSearchPanel').hidden, true, 'back to Playlist');
})()`, context);
const pendingBlock = vm.runInContext(`(async () => {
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
  assert.ok($('radioLufsScan').textContent.includes('Остановить проверку (0 / 1)'),
    'progress counts uncalibrated stations only');
  $('radioLufsScan').onclick();
  assert.equal($('radioLufsScan').textContent, 'Запустить проверку',
    'stop restores the unified scanner label');
  assert.equal(radioLufsScanState, null, 'scan state cleared on stop');

  /* UX-пакет: охват скана — селект; «Весь плейлист» включает и
   * откалиброванные станции. */
  $('radioScanScope').value = 'all';
  await radioLufsScanStart();
  assert.ok($('radioLufsScan').textContent.includes(
    'Остановить проверку (0 / ' + radioFavorites.length + ')'),
    'scope=all scans the whole playlist');
  $('radioLufsScan').onclick();
  assert.equal(radioLufsScanState, null, 'scope=all scan stops cleanly');
  $('radioScanScope').value = 'uncalibrated';

  /* Тик сканера: готовая поправка сразу пишется в локальный список
   * и появляется в бейдже строки — без ожидания полной перезагрузки. */
  radioFavorites = [{name:'T1', url:'https://t1.example/', starred:false, lufs:127}];
  radioFavoritesLoaded = true;
  syncItems();
  setServerLufs(-10);              /* прошивка уже прислала поправку */
  radioLufsScanState = {mode:'lufs', list:radioFavorites.slice(), i:0, total:1,
    done:0, timer:0, startedAt:Date.now() - 3000,
    originUrl:'', originName:'', after:'stop'};
  radioData = {state:'playing', station:'T1', url:'https://t1.example/',
    requested_url:'https://t1.example/'};
  radioLufsScanTick();
  for (let i = 0; i < 8; ++i) await settle();
  assert.equal(radioFavorites[0].lufs, -10,
    'trim written into the local playlist immediately');
  assert.ok($('lufsBadge').textContent.includes('-5.0'),
    'player badge shows the fresh value immediately');
  const findChip = n => {
    if (n.classList && n.classList.contains('lufs-chip')) return n;
    for (const c of (n.children || [])){ const h = findChip(c); if (h) return h; }
    return null;
  };
  const rowChip = findChip($('radioFavorites').children[0]);
  assert.ok(rowChip && rowChip.textContent.includes('-5.0'),
    'row badge redraws instantly with the fresh value');
  assert.equal(radioLufsScanState, null, 'scan advances to completion');

  /* Ложный тост «Не откалибровалась»: поправка уже в локальном списке,
   * даже если опрос вернул устаревший маркер 127 после таймаута. */
  radioFavorites = [{name:'T2', url:'https://t2.example/', starred:false, lufs:-10}];
  syncItems();
  setServerLufs(127);              /* устаревший ответ сервера */
  radioLufsScanState = {mode:'lufs', list:radioFavorites.slice(), i:0, total:1,
    done:0, timer:0, startedAt:Date.now() - 60000,
    originUrl:'', originName:'', after:'stop'};
  radioData = {state:'playing', station:'T2', url:'https://t2.example/',
    requested_url:'https://t2.example/'};
  toasts.length = 0;
  radioLufsScanTick();
  for (let i = 0; i < 8; ++i) await settle();
  assert.ok(!toasts.some(t => t.msg.includes('Не откалибровалась')),
    'no false “failed to calibrate” toast');
  assert.ok(!toasts.some(t => t.msg.includes('Недоступна')),
    'calibrated station is not marked dead');
  assert.equal(radioLufsScanState, null, 'stale timeout still advances');

  /* Правило «После сканирования»: по умолчанию — остановить эфир. */
  const originU = 'https://origin.example/stream';
  radioFavorites = [{name:'O', url:originU, starred:false, lufs:127}];
  syncItems();
  await radioPlay(originU, 'O', false);   /* эфир идёт */
  radioLufsScanState = {mode:'lufs', list:radioFavorites.slice(), i:1, total:1,
    done:1, timer:0, startedAt:0, originUrl:originU, originName:'O',
    after:'stop'};
  await radioLufsScanFinish(true, 'Скан завершён: 1 / 1');
  assert.equal(radioData.state, 'stopped', 'default policy stops the stream');

  /* «Оставить последнюю»: эфир продолжает звучать. */
  await radioPlay(originU, 'O', false);
  radioLufsScanState = {mode:'lufs', list:radioFavorites.slice(), i:1, total:1,
    done:1, timer:0, startedAt:0, originUrl:originU, originName:'O',
    after:'keep'};
  await radioLufsScanFinish(true, 'Скан завершён: 1 / 1');
  assert.equal(radioData.state, 'playing', 'keep policy leaves the stream on');

  /* «Вернуть исходную станцию»: после прохода играет станция со старта. */
  const lastU = 'https://last-scanned.example/';
  await radioPlay(lastU, 'Last', false);
  const playsBeforeRestore = getPlays();
  radioLufsScanState = {mode:'lufs', list:radioFavorites.slice(), i:1, total:1,
    done:1, timer:0, startedAt:0, originUrl:originU, originName:'O',
    after:'restore'};
  await radioLufsScanFinish(true, 'Скан завершён: 1 / 1');
  assert.equal(getPlays(), playsBeforeRestore + 1, 'restore replays the origin');
  assert.equal(radioData.url, originU, 'origin station is playing again');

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
    $('pLogoImg').naturalWidth = 100;   /* стаб Element: пиксели есть */
    $('pLogoImg').onload();
    assert.equal($('pLogoImg').hidden, false, 'cover is shown in the big square');
    assert.equal($('pArtFallback').hidden, true);
    /* naturalWidth = 0 — «битая» картинка: fallback остаётся, адрес не
     * считается успехом. */
    $('pArtFallback').hidden = false;
    $('pLogoImg').hidden = true;
    $('pLogoImg').naturalWidth = 0;
    $('pLogoImg').onload();
    assert.equal($('pArtFallback').hidden, false, 'broken image keeps the fallback');
    assert.equal($('pLogoImg').hidden, true, 'broken image stays hidden');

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

    /* П.4: запасной stations/search — первая запись с пригодным favicon. */
    catalog = {'/json/stations/search?name=Groove Salad&': [
      {name:'Groove Salad', favicon:''},
      {name:'Groove Salad 24/7', favicon:'https://icon.example/gs24.png'}]};
    assert.equal(await show('https://ice5.example/gs-mp3', 'Groove Salad'),
      'https://icon.example/gs24.png', 'search fallback picks first usable favicon');
    assert.ok(calls.some(p => p.startsWith('/json/stations/search?name=')),
      'fallback queries stations/search');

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

  /* ===== П.2: мягкий скролл плейлиста к играющей строке ===== */
  radioFavorites = [{name:'Alpha', url:'https://a.example/', starred:false},
                    {name:'Beta', url:'https://b.example/', starred:false}];
  radioFavoritesLoaded = true;
  radioFavoritesRender();
  radioData = null;
  radioPlaylistScrolled = false;
  radioScrollToPlaying();
  for (const row of $('radioFavorites').children)
    assert.equal(row.scrollIntoViewCalls || 0, 0, 'no playing row — no scroll');
  radioData = {state:'playing', station:'Beta', title:'', url:'https://b.example/',
    requested_url:'https://b.example/'};
  radioUpdateSelection();
  radioScrollToPlaying();
  let scrollRow = $('radioFavorites').children[1];
  assert.equal(scrollRow.scrollIntoViewCalls, 1, 'first load scrolls exactly once');
  assert.deepEqual(scrollRow.scrollIntoViewOpts, {block:'center', behavior:'smooth'},
    'smooth centered scroll');
  radioScrollToPlaying();          /* повторный кадр/вызов — без прокрутки */
  assert.equal(scrollRow.scrollIntoViewCalls, 1, 'regular frames do not scroll');
  radioFavoritesRender();          /* перерисовка списка сама не скроллит */
  radioUpdateSelection();
  assert.equal($('radioFavorites').children[1].scrollIntoViewCalls || 0, 0,
    're-render does not scroll');
  radioSelectTab(false);           /* пользователь ушёл в «Поиск» */
  $('pTrack').onclick();           /* клик по «Сейчас играет» — показать строку */
  scrollRow = $('radioFavorites').children[1];
  assert.equal($('radioPlaylistTab').attributes['aria-selected'], 'true',
    'pTrack click switches back to Playlist tab');
  assert.equal(scrollRow.scrollIntoViewCalls, 1, 'pTrack click forces one scroll');

  /* ===== П.3: ⏮/⏭ листают список запуска (слайс загружен выше) ===== */
  {
    /* Из «Поиска эфира» — по текущей выдаче, с заворотом. */
    radioSearchResults = [
      {name:'S1', url:'https://s1.example/', details:'MP3 128 kbps', format:'mp3'},
      {name:'S2', url:'https://s2.example/', details:'MP3 128 kbps', format:'mp3'},
      {name:'S3', url:'https://s3.example/', details:'MP3 128 kbps', format:'mp3'}];
    $('radioSearch').value = '';
    radioRenderSearchResults();
    assert.equal(radioVisibleSearch.length, 3, 'search context captured');
    await $('radioResults').children[0].click();
    assert.equal(radioData.url, 'https://s1.example/', 'launched from search');
    radioMove(1); await settle();
    assert.equal(radioData.url, 'https://s2.example/', '⏭ walks search results');
    radioMove(-1); await settle();
    assert.equal(radioData.url, 'https://s1.example/', '⏮ walks back');
    radioMove(1); radioMove(1); await settle();
    assert.equal(radioData.url, 'https://s3.example/', 'wrap stays inside search');

    /* Из «Плейлиста» — только видимые строки (категория ★ Избранные). */
    $('radioGenreFilter').value = 'starred';
    radioFavorites = [
      {name:'A', url:'https://pa.example/', starred:true},
      {name:'B', url:'https://pb.example/', starred:false},
      {name:'C', url:'https://pc.example/', starred:true}];
    radioFavoritesRender();
    assert.equal(radioVisibleFavorites.length, 2, 'only starred rows are visible');
    await $('radioFavorites').children[0].click();
    assert.equal(radioData.url, 'https://pa.example/', 'launched from playlist');
    radioMove(1); await settle();
    assert.equal(radioData.url, 'https://pc.example/', '⏭ skips the hidden row');
    radioMove(-1); await settle();
    assert.equal(radioData.url, 'https://pa.example/', '⏮ wraps within visible');
    $('radioGenreFilter').value = 'all';

    /* Пустая выдача поиска — понятный тост, без падения. */
    radioMoveCtx = 'search';
    radioVisibleSearch = [];
    toasts.length = 0;
    radioMove(1);
    assert.equal(toasts.length, 1, 'empty search list toasts once');
    assert.equal(toasts[0].msg, 'Список поиска пуст');
    radioMoveCtx = 'playlist';
  }

  /* ===== П.6: лимит станции автоскана от активного порога буфера ===== */
  {
    $('radioBufferSel').value = 'auto';
    radioData = null;
    assert.equal(lufsStationLimitMs(), 20000, 'non-FLAC auto keeps the 20 s floor');
    $('radioBufferSel').value = '2500';
    assert.equal(lufsStationLimitMs(), 20500, '2500 ms: 14 s cap + 6.5 s of windows');
    $('radioBufferSel').value = '600';
    assert.equal(lufsStationLimitMs(), 20000, 'fast preset stays within the floor');
    $('radioBufferSel').value = 'auto';
    radioData = {state:'playing', codec:'flac', url:'https://flac.example/'};
    assert.equal(lufsStationLimitMs(), 26500,
      'FLAC target 4000 ms: 20 s ramp + 6.5 s (3 windows × 1.5 s)');
    radioData = null;
    $('radioBufferSel').value = 'auto';
  }

  /* ===== П.5: кнопка «Сбросить все замеры (N)» ===== */
  radioFavorites = [{name:'X', url:'https://x1.example/', starred:false, lufs:12},
                    {name:'Y', url:'https://y1.example/', starred:false, lufs:127}];
  radioFavoritesLoaded = true;
  radioFavoritesRender();
  assert.equal($('lufsResetAllBtn').classList.contains('hide'), false,
    'button shown while calibrated stations exist');
  assert.equal($('lufsResetAllBtn').textContent, 'Сбросить все (1)',
    'N counts entries with trim != 127');
  /* Во время автоскана — защита, список не трогается. */
  radioLufsScanState = {i:0};
  toasts.length = 0;
  await $('lufsResetAllBtn').click();
  assert.ok(toasts.some(t => t.msg === 'Дождитесь окончания скана'),
    'scan guard toasts');
  assert.equal(radioFavorites[0].lufs, 12, 'guarded click keeps trims');
  radioLufsScanState = null;
  syncItems();   /* стаб сервера видит тот же список */
  toasts.length = 0;
  await $('lufsResetAllBtn').click();
  assert.equal(radioFavorites[0].lufs, 127, 'calibrated entry reset to marker');
  assert.equal(radioFavorites[1].lufs, 127, 'uncalibrated entry untouched');
  assert.ok(toasts.some(t => t.msg === 'Сброшено замеров: 1'),
    'reset toast reports the count');
  radioFavoritesRender();
  assert.equal($('lufsResetAllBtn').classList.contains('hide'), true,
    'button hides when nothing to reset');


  /* ===== п.6: кадр статуса → поправка в локальную запись строго по URL и playing ===== */
  radioFavorites = [
    {name:'Frm', url:'https://Frame.Example:443/live/', starred:false, lufs:127},
    {name:'Other', url:'https://other.example/live/', starred:false, lufs:127}
  ];
  radioFavoritesLoaded = true;
  radioFavoritesRender();
  radioData = {state:'playing', station:'Frm', url:'https://frame.example/live',
    requested_url:'https://frame.example/live', station_id:'frm-id'};
  radioUpdateSelection();
  assert.equal($('lufsBadge').classList.contains('hide'), true, 'no badge before any trim');

  /* Чужой lufs_url не применяется ни к играющей станции, ни к чужой строке. */
  radioApplyFrame({state:'ok', radio:{station_id:'frm-id', url:'https://frame.example/live',
    state:'playing', lufs:-8, lufs_url:'https://other.example/live/'}});
  assert.equal(radioFavorites[0].lufs, 127, 'foreign lufs_url does not overwrite playing station');
  assert.equal(radioFavorites[1].lufs, 127, 'foreign lufs_url does not touch other playlist row');

  /* Конфликтующий station_id не применяется даже при совпадающем lufs_url. */
  radioApplyFrame({state:'ok', radio:{station_id:'other-id', url:'https://frame.example/live',
    state:'playing', lufs:-7, lufs_url:'https://frame.example/live'}});
  assert.equal(radioFavorites[0].lufs, 127, 'conflicting station_id rejects lufs frame');

  /* Расхождение live.url и live.lufs_url не применяется. */
  radioApplyFrame({state:'ok', radio:{station_id:'frm-id', url:'https://other.example/live',
    state:'playing', lufs:-7, lufs_url:'https://frame.example/live'}});
  assert.equal(radioFavorites[0].lufs, 127, 'mismatched live.url vs live.lufs_url is rejected');

  /* Отсутствующий или пустой lufs_url не применяется. */
  radioApplyFrame({state:'ok', radio:{station_id:'frm-id', url:'https://frame.example/live',
    state:'playing', lufs:-5, lufs_url:''}});
  assert.equal(radioFavorites[0].lufs, 127, 'empty lufs_url is rejected');

  /* До входа в playing (connecting / buffering / stopped) поправка НЕ применяется. */
  radioData = {state:'connecting', station:'Frm', url:'https://frame.example/live',
    requested_url:'https://frame.example/live', station_id:'frm-id'};
  radioApplyFrame({state:'ok', radio:{station_id:'frm-id', url:'https://frame.example/live',
    state:'connecting', lufs:-6, lufs_url:'http://FRAME.example/live'}});
  assert.equal(radioFavorites[0].lufs, 127, 'connecting state rejects lufs frame');

  radioData = {state:'buffering', station:'Frm', url:'https://frame.example/live',
    requested_url:'https://frame.example/live', station_id:'frm-id'};
  radioApplyFrame({state:'ok', radio:{station_id:'frm-id', url:'https://frame.example/live',
    state:'buffering', lufs:-6, lufs_url:'http://FRAME.example/live'}});
  assert.equal(radioFavorites[0].lufs, 127, 'buffering state rejects lufs frame');

  /* Та же схема/регистр/слэш, но уже playing — применяется к строке плейлиста. */
  radioApplyFrame({state:'ok', radio:{station_id:'frm-id', url:'https://frame.example/live',
    state:'playing', lufs:-6, lufs_url:'http://FRAME.example/live'}});
  assert.equal(radioFavorites[0].lufs, -6, 'frame trim written once entered playing with matching lufs_url');
  assert.ok($('lufsBadge').textContent.includes('-3.0'), 'player badge shows the frame trim');
  assert.equal($('lufsResetAllBtn').textContent, 'Сбросить все (1)', 'N counter updated from frame');
  const findChipF = n => {
    if (n.classList && n.classList.contains('lufs-chip')) return n;
    for (const c of (n.children || [])){ const h = findChipF(c); if (h) return h; }
    return null;
  };
  assert.ok(findChipF($('radioFavorites').children[0]).textContent.includes('-3.0'),
    'row chip redraws from the frame');
  /* Точный 0.0 дБ — валидная поправка, а маркер 127 ничего не трогает. */
  radioApplyFrame({state:'ok', radio:{station_id:'frm-id', url:'https://frame.example/live',
    state:'playing', lufs:0, lufs_url:'https://frame.example/live'}});
  assert.equal(radioFavorites[0].lufs, 0, 'exact 0.0 dB is a valid trim');
  assert.ok($('lufsBadge').textContent.includes('0.0'), 'badge shows 0.0 дБ from frame');
  assert.equal($('lufsBadge').classList.contains('hide'), false, '0.0 dB badge visible');
  radioApplyFrame({state:'ok', radio:{station_id:'frm-id', url:'https://frame.example/live',
    state:'playing', lufs:127, lufs_url:'https://frame.example/live'}});
  assert.equal(radioFavorites[0].lufs, 0, 'marker 127 in a frame does not clear the trim');
  radioFavoritesRender();
  /* Дожидаемся фонового radioRefresh() от перехода buffering->playing выше. */
  for (let i = 0; i < 8; ++i) await settle();

  /* Перезагрузка страницы / radioRefresh() при уже играющей станции с lufs_url. */
  radioFavorites[0].lufs = 127;
  syncItems();
  radioData = null;
  radioLastSelection = {url:'https://frame.example/live', name:'Frm'};
  setRadio({state:'playing', station:'Frm', url:'https://frame.example/live',
    requested_url:'https://frame.example/live', station_id:'frm-id',
    lufs:-4, lufs_url:'http://FRAME.EXAMPLE:80/live/'});
  radioFavorites = [{name:'Frm', url:'https://frame.example:443/live/', starred:false, lufs:127}];
  await radioRefresh();
  assert.equal(radioFavorites[0].lufs, -4,
    'radioRefresh() applies lufs when reloaded on an already-playing station');

  /* ===== п.6: этапы сканера — подключение и окна замера раздельно ===== */
  radioFavorites = [{name:'Slow', url:'https://slow.example/', starred:false, lufs:127}];
  syncItems();
  setServerLufs(127);
  radioData = {state:'connecting', station:'Slow', url:'https://slow.example/',
    requested_url:'https://slow.example/'};
  radioLufsScanState = {mode:'lufs', list:radioFavorites.slice(), i:0, total:1, done:0,
    timer:0, startedAt:Date.now() - 15000, playAt:0, originUrl:'', originName:'', after:'stop'};
  toasts.length = 0;
  radioLufsScanTick();
  for (let i = 0; i < 8; ++i) await settle();
  assert.ok(radioLufsScanState !== null, 'slow connect inside its budget keeps scanning');
  assert.equal(toasts.length, 0, 'no toast while the stream is still connecting');

  /* Долгий старт aacp (90 с от клика), но эфир только что пошёл: окно замера
   * считается с playing, а не с клика — таймаута нет. */
  radioData.state = 'playing';
  radioLufsScanState.startedAt = Date.now() - 90000;
  radioLufsScanTick();
  for (let i = 0; i < 8; ++i) await settle();
  assert.ok(radioLufsScanState !== null && radioLufsScanState.playAt > 0,
    'measure window starts at the first playing state, not at the click');
  assert.equal(toasts.length, 0, 'long connect does not eat the measure window');

  /* Окно замера истекло, но свежий trim уже готов в плейлисте: успех, без тоста. */
  radioLufsScanState.playAt = Date.now() - 60000;
  setServerLufs(-4);
  toasts.length = 0;
  radioLufsScanTick();
  for (let i = 0; i < 8; ++i) await settle();
  assert.equal(radioLufsScanState, null, 'fresh trim before timeout counts as success');
  assert.equal(radioFavorites[0].lufs, -4, 'control check writes the trim into the row');
  assert.ok(!toasts.some(t => t.msg.includes('Не откалибровалась')),
    'no false “failed to calibrate” toast after a control check hit');

  /* Окно истекло и поправки нет — честный тост пропуска. */
  radioFavorites = [{name:'Dud', url:'https://dud.example/', starred:false, lufs:127}];
  syncItems();
  setServerLufs(127);
  radioData = {state:'playing', station:'Dud', url:'https://dud.example/',
    requested_url:'https://dud.example/'};
  radioLufsScanState = {mode:'lufs', list:radioFavorites.slice(), i:0, total:1, done:0,
    timer:0, startedAt:Date.now() - 90000, playAt:Date.now() - 60000,
    originUrl:'', originName:'', after:'stop'};
  toasts.length = 0;
  radioLufsScanTick();
  for (let i = 0; i < 8; ++i) await settle();
  assert.ok(toasts.some(t => t.msg.includes('Не откалибровалась')),
    'real timeout after measurement still reports the skip');

  /* Временные локальные потоковые ссылки (http://<lan-ip>:<ephemeral>/...):
   * добавление запрещено, удаление уже сохранённой записи — нет. */
  const tempUrl = 'http://192.168.1.50:8080/track.mp3';
  const webUrl = 'https://web.example/live';
  assert.equal(radioSaveBlocked(tempUrl), true, 'ephemeral LAN stream cannot be saved');
  assert.equal(radioSaveBlocked(webUrl), false, 'ordinary web station can be saved');
  assert.equal(radioSaveBlocked('https://radio.example/dlna/track'), false,
    'DLNA-looking path token no longer blocks a public station');
  radioData = {state:'playing', station:'Temp', url:tempUrl, requested_url:tempUrl};
  radioFavorites = [];
  radioUpdateSelection();
  assert.equal($('radioNowAdd').disabled, true, 'temporary stream now-playing cannot be added');
  assert.equal($('radioNowAdd').title,
    'Временная локальная ссылка нельзя сохранить как радиостанцию');

  radioData = {state:'playing', station:'Web', source:'radio',
    url:webUrl, requested_url:webUrl};
  radioFavorites = [{name:'Web', url:webUrl, lufs:127}];
  radioUpdateSelection();
  assert.equal($('radioNowAdd').disabled, false, 'ordinary Web radio stays removable');

  /* An already-saved temporary entry remains removable through the same button. */
  radioData = {state:'playing', station:'Temp', url:tempUrl, requested_url:tempUrl};
  radioFavorites = [{name:'Local stream', url:tempUrl, lufs:127}];
  radioUpdateSelection();
  assert.equal($('radioNowAdd').disabled, false, 'existing temporary entry can be removed');
  assert.equal($('radioNowAdd').title, 'Убрать из плейлиста');
  const originalFavoriteRemove = radioFavoriteRemove;
  let removedUrl = '';
  radioFavoriteRemove = async url => { removedUrl = url; return true; };
  await $('radioNowAdd').onclick();
  assert.equal(removedUrl, tempUrl, 'temporary-stream restriction does not block remove');
  radioFavoriteRemove = originalFavoriteRemove;

  /* The availability + LUFS scanner skips temporary local stream entries. */
  radioData = {state:'playing', station:'Web', source:'radio',
    url:webUrl, requested_url:webUrl};
  radioFavorites = [
    {name:'Web', url:webUrl, lufs:127},
    {name:'Local stream', url:tempUrl, lufs:127}
  ];
  radioDeadUrls.clear();
  $('radioLufsSw').checked = true;
  $('radioScanScope').value = 'all';
  if (radioLufsScanState && typeof clearInterval === 'function')
    clearInterval(radioLufsScanState.timer);
  radioLufsScanState = null;
  const originalRadioPlay = radioPlay;
  radioPlay = async () => {};
  await radioLufsScanStart();
  assert.equal(radioLufsScanState.list.length, 1,
    'scanner excludes temporary local stream entries');
  assert.equal(radioLufsScanState.list[0].url, webUrl);
  assert.equal(radioDeadUrls.has(tempUrl), false,
    'skipped temporary entry is never marked as a dead Web station');
  if (typeof clearInterval === 'function') clearInterval(radioLufsScanState.timer);
  radioLufsScanState = null;
  radioPlay = originalRadioPlay;
  console.log('[OK] temporary local stream save restriction, deletion exception and scanner exclusions');

  console.log('[OK] DLNA save restriction, deletion exception and scanner exclusions');

  console.log('[OK] Radio UI: tabs, +/✓, ★ filter, edit/remove propagation, play/pause/stop preservation, station_id redirect highlight, human names без UUID в «Сейчас играет», FLAC-фильтр по тегам, CSV-кнопка, Hi-End бейдж, нумерация/ drag-and-drop / LUFS-бейдж / единый сканер «Доступность + LUFS» (охват, правило завершения, мгновенный trim), логотип станции в квадрате обложки + кэш favicon + поиск byurl/byname, живой суффикс статуса по кадрам WebSocket, финальный UX: 5 кнопок (4 транспорта + ✓/+), двухколоночная карточка >480px, бесконечный поиск, marquee, таймер сна');
})()`, context).catch(error => { console.error(error); process.exitCode = 1; });

/* ==========================================================================
 * Часть4 + DLNA-UI: быстрые скроллбары, flex-подстрока, кнопка DLNA.
 * Внешняя (outer) секция: синхронна, поэтому безопасна поверх async-тестов.
 * ========================================================================== */
{
  /* --- Статика разметки/CSS --- */
  const dlnaBtnTag = (html.match(/<button[^>]*id="netDlnaBtn"[^>]*>/) || [''])[0];
  assert(dlnaBtnTag.includes('data-net-mode="dlna"'), 'DLNA net-mode button exists');
  assert(!/\bdisabled\b/.test(dlnaBtnTag) && !/class="[^"]*\bstub\b/.test(dlnaBtnTag),
    'DLNA net-mode button is active in the source block (no disabled, no stub)');
  assert(html.includes('.radio-entry-info small{display:flex;align-items:center;gap:6px;min-width:0'),
    'subrow is flex with gap 6px');
  assert(/\.radio-entry-url\{[^}]*flex:1 1 auto;min-width:0;overflow:hidden/.test(html),
    'url text shrinks (flex:1 1 auto, min-width:0)');
  assert(/\.radio-entry-url\{[^}]*text-overflow:ellipsis;white-space:nowrap/.test(html),
    'url text ellipsizes on one line');
  assert(/\.lufs-chip\{[^}]*flex:0 0 auto/.test(html), 'LUFS chip is non-evictable');
  assert(/\.lufs-chip\{[^}]*white-space:nowrap/.test(html), 'LUFS chip nowrap');
  assert(/\.dead-x\{[^}]*flex:0 0 auto/.test(html), 'dead-x is non-evictable');
  assert(html.includes('metaText.className = "radio-entry-url"'),
    'radioMakeEntry wraps detail in .radio-entry-url span');
  assert(/\.fastscroll\{[^}]*width:26px/.test(html), '26px touch capture zone');
  assert(/\.fastscroll\{[^}]*touch-action:none/.test(html), 'fastscroll touch-action none');
  assert(/\.fastscroll-thumb\{[^}]*width:6px/.test(html), '6px visible thumb');
  assert(html.includes('@media (max-width:640px){.fastscroll-page{display:block}'),
    'page fastscroll only on narrow screens');
  assert(/\.fastscroll-page\{[^}]*position:fixed/.test(html), 'page bar is fixed');
  assert(/\.fastscroll-page\{[^}]*bottom:86px/.test(html),
    'page track stops above the Up button');
  assert(html.includes('enhanceFastScrolls();'), 'fastscroll init call exists');
  assert(html.includes('function makeFastScroll('), 'makeFastScroll factory exists');

  /* --- NetMode: в этой сборке DLNA — заглушка, режим всегда «Web-радио» --- */
  const nmStart = html.indexOf('const SRC = [');
  const nmEnd = html.indexOf('function renderHeader()', nmStart);
  assert(nmStart > 0 && nmEnd > nmStart, 'netMode slice found');
  vm.runInContext(html.slice(nmStart, nmEnd), context);
  assert.equal(vm.runInContext('netMode', context), 'radio', 'netMode starts radio');
  vm.runInContext('applyNetMode("radio");', context);
  assert.equal($('srcCurrent').textContent, 'NETWORK · Web-радио',
    'collapsed source line shows Web-радио');
  assert.equal(vm.runInContext('typeof selectNetMode', context), 'undefined',
    'DLNA mode switching is not wired in this build');
  console.log('[OK] netMode: режим по умолчанию Web-радио');

  /* --- Fastscroll: wrap, геометрия бегунка, drag, smooth-toggle --- */
  const origAdd = Element.prototype.addEventListener;
  Element.prototype.addEventListener = function(type, fn) {
    (this._handlers ||= {})[type] = fn;
  };
  const parent = new Element('div');
  parent.insertBefore = (node, ref) => {
    parent.children.push(node); node.parent = parent; node.ref = ref;
  };
  const scroller = new Element('div');
  scroller.className = 'netlist radio-scroll';
  scroller.scrollTop = 0; scroller.scrollHeight = 5000; scroller.clientHeight = 500;
  scroller.parentNode = parent;
  parent.children.push(scroller); scroller.parent = parent;
  const origQSA = context.document.querySelectorAll;
  context.document.querySelectorAll = sel =>
    sel === '.radio-scroll' ? [scroller] : origQSA(sel);
  const fsStart = html.indexOf('function makeFastScroll(');
  const fsEnd = html.indexOf('/* Панель диагностики', fsStart);
  assert(fsStart > 0 && fsEnd > fsStart, 'fastscroll slice found');
  vm.runInContext(html.slice(fsStart, fsEnd), context);
  vm.runInContext('enhanceFastScrolls();', context);
  const fs = scroller._fastScroll;
  assert(fs && fs.bar, 'fastscroll bar created for .radio-scroll');
  assert.ok(fs.bar.className.includes('fastscroll'), 'bar has fastscroll class');
  const thumb = fs.bar.children[0];
  assert.equal(thumb.style.height, '50px', 'thumb 500^2/5000 = 50px');
  assert.equal(thumb.style.top, '0px', 'thumb at top initially');
  assert.equal(fs.bar.hidden, false, 'bar visible when content overflows');
  fs.bar.getBoundingClientRect = () => ({top: 0, height: 500});
  thumb.offsetHeight = 50;
  fs.bar._handlers.pointerdown({clientY: 10, preventDefault(){}});
  assert.equal(scroller.style.scrollBehavior, 'auto', 'smooth disabled during drag');
  fs.bar._handlers.pointermove({clientY: 110});
  assert.equal(scroller.scrollTop, 1000, 'drag +100px * ratio 10 -> scrollTop 1000');
  assert.equal(thumb.style.top, '100px', 'thumb follows drag proportionally');
  fs.bar._handlers.pointerup({});
  assert.equal(scroller.style.scrollBehavior, '', 'smooth restored after drag');
  /* Короткий список: дорожка скрыта. */
  scroller.scrollHeight = 400; fs.update();
  assert.equal(fs.bar.hidden, true, 'bar hidden when everything fits');
  context.document.querySelectorAll = origQSA;
  Element.prototype.addEventListener = origAdd;
  console.log('[OK] fastscroll: обёртка, геометрия бегунка, drag одним пальцем, hide при коротком списке');
}

/* ==========================================================================
 * Устойчивость сканера «Доступность + LUFS» (п.2 стенда): селекты в
 * localStorage, очередь прохода, Wake Lock, visibilitychange, пауза при потере
 * связи, восстановление очереди на паузе после перезагрузки.
 * ========================================================================== */
function findNestedCriticalSections(src){
  const code = src.replace(/\/\*[\s\S]*?\*\//g, ' ').replace(/\/\/[^\n]*/g, '')
                  .replace(/"(\\.|[^"\\\n])*"/g, '""');
  const found = [];
  const stack = [];
  let fn = '';
  for (const line of code.split('\n')){
    const head = line.match(/^[A-Za-z_][^;#]*?\b(\w+)\s*\([^;]*\)\s*\{?\s*$/);
    if (head && !/^(if|for|while|switch|return)\b/.test(line)) fn = head[1];
    const enter = line.match(/portENTER_CRITICAL\(&(\w+)\)/);
    if (enter){
      if (stack.length) found.push({fn, outer: stack[stack.length - 1], inner: enter[1]});
      stack.push(enter[1]);
    }
    if (/portEXIT_CRITICAL\(&\w+\)/.test(line) && stack.length) stack.pop();
  }
  return found;
}
function criticalBodiesWith(src, pattern){
  const lines = src.split('\n');
  let depth = 0; const hits = [];
  lines.forEach((l, i) => {
    const code = l.replace(/\/\/.*$/, '');
    if (depth > 0 && pattern.test(code)) hits.push(i + 1);
    if (/portENTER_CRITICAL\(/.test(code)) depth++;
    if (/portEXIT_CRITICAL\(/.test(code)) depth = Math.max(0, depth - 1);
  });
  return hits;
}

async function runScanResilienceTests(){
  const URLS = ['https://s1.example/', 'https://s2.example/', 'https://s3.example/'];
  const ctxRun = code => vm.runInContext(code, context);
  const flush = async () => { for (let i = 0; i < 8; ++i) await context.settle(); };
  const fire = type => (documentListeners[type] || []).forEach(fn => fn({}));
  const pollCalls = () => apiCalls.filter(p => p.startsWith('/api/radio/favorites?url=')).length;
  const hasClass = (el, name) => String(el.className || '').split(/\s+/).includes(name);
  const reset = () => {
    ctxRun('if (radioLufsScanState && radioLufsScanState.timer) clearInterval(radioLufsScanState.timer); radioLufsScanState = null;');
    context.localStorage.clear();
    apiFailMode = null; apiCalls.length = 0; wakeLockEvents.length = 0; toasts.length = 0;
    context.document.hidden = false;
  };
  const setFavorites = urls => ctxRun(
    `radioFavorites = ${JSON.stringify(urls.map((u, n) => ({name: 'S' + n, url: u, starred: false, lufs: 127})))}; radioFavoritesLoaded = true;`);
  const runningState = (i, extra = '') => ctxRun(`radioLufsScanState = {mode:'lufs', list:radioFavorites.slice(), i:${i}, total:radioFavorites.length, done:${i}, timer:0, startedAt:Date.now(), playAt:0, originUrl:'https://origin.example/', originName:'Origin', after:'restore', scope:'uncalibrated', paused:false, fails:0, ${extra}};
    radioData = {state:'playing', station:'S${i}', url:radioFavorites[${i}].url, requested_url:radioFavorites[${i}].url};`);
  const pauseMsg = 'Связь с OMNIA потеряна — проверка приостановлена';

  /* 1. Селекты: сохранение, восстановление при открытии, отбраковка мусора. */
  reset();
  $('radioScanScope').options = [{value:'uncalibrated'}, {value:'all'}];
  $('radioScanAfter').options = [{value:'stop'}, {value:'restore'}, {value:'keep'}];
  $('radioScanScope').value = 'all';
  $('radioScanAfter').value = 'restore';
  ctxRun('radioScanSelectSave()');
  assert.equal(context.localStorage.getItem('omnia.scanScope'), 'all', 'scope saved');
  assert.equal(context.localStorage.getItem('omnia.scanAfter'), 'restore', 'after saved');
  $('radioScanScope').value = 'uncalibrated';
  $('radioScanAfter').value = 'stop';
  ctxRun('radioScanSelectRestore()');
  assert.equal($('radioScanScope').value, 'all', 'scope restored on page open');
  assert.equal($('radioScanAfter').value, 'restore', 'after restored on page open');
  context.localStorage.setItem('omnia.scanScope', 'bogus');
  $('radioScanScope').value = 'uncalibrated';
  ctxRun('radioScanSelectRestore()');
  assert.equal($('radioScanScope').value, 'uncalibrated', 'unknown stored value ignored');
  console.log('[OK] scanner selects: localStorage save/restore, invalid value ignored');

  /* 2. Очередь прохода сохраняется; Wake Lock берётся на старт и снимается на стоп. */
  reset();
  setFavorites(URLS);
  $('radioScanScope').value = 'uncalibrated';
  $('radioScanAfter').value = 'restore';
  ctxRun("radioLufsScanState = null; radioData = {state:'stopped'}; radioLastSelection = {url:'https://origin.example/', name:'Origin'};");
  await ctxRun('radioLufsScanStart()');
  await flush();
  const q = JSON.parse(context.localStorage.getItem('omnia.scanQueue'));
  assert.ok(q, 'queue saved on start');
  assert.deepEqual(q.urls, URLS, 'queue keeps the pass URL list');
  assert.equal(q.i, 0, 'queue keeps the index');
  assert.equal(q.after, 'restore', 'queue keeps the after rule');
  assert.equal(q.scope, 'uncalibrated', 'queue keeps the scope');
  assert.equal(q.originUrl, 'https://origin.example/', 'origin saved for restore');
  assert.ok(wakeLockEvents.includes('request:screen'), 'wake lock requested on start');
  $('radioLufsScan').onclick();
  await flush();
  assert.equal(context.localStorage.getItem('omnia.scanQueue'), null, 'queue cleared on stop');
  assert.ok(wakeLockEvents.includes('release'), 'wake lock released on stop');
  console.log('[OK] scanner queue: saved on start, cleared on stop, wake lock acquire/release');

  /* 3. Три ошибки опроса подряд → пауза на текущем индексе. */
  reset();
  setFavorites(URLS);
  runningState(1);
  apiFailMode = 'network';
  ctxRun('radioLufsScanTick()'); await flush();
  ctxRun('radioLufsScanTick()'); await flush();
  assert.equal(ctxRun('radioLufsScanState.paused'), false, 'two failures do not pause yet');
  ctxRun('radioLufsScanTick()'); await flush();
  assert.equal(ctxRun('radioLufsScanState.paused'), true, 'third failure in a row pauses the pass');
  assert.equal(ctxRun('radioLufsScanState.i'), 1, 'pause keeps the current index (no skipping)');
  assert.equal(JSON.parse(context.localStorage.getItem('omnia.scanQueue')).i, 1, 'paused position saved');
  assert.equal(toasts.filter(t => t.msg === pauseMsg).length, 1, 'pause toast shown once');
  assert.ok($('radioLufsScan').textContent.includes('Продолжить проверку (1 / 3)'), 'button offers continue');
  assert.ok(!hasClass($('radioLufsScanReset'), 'hide'), 'reset button visible while paused');
  console.log('[OK] link loss: 3 consecutive poll failures pause on the current index');

  /* 4. Нет ответа дольше 5 с (таймаут опроса) → пауза сразу. */
  reset();
  setFavorites(URLS);
  runningState(0);
  apiFailMode = 'timeout';
  ctxRun('radioLufsScanTick()'); await flush();
  assert.equal(ctxRun('radioLufsScanState.paused'), true, 'poll timeout pauses at once');
  assert.equal(ctxRun('radioLufsScanState.i'), 0, 'no station skipped on timeout');
  assert.equal(toasts.filter(t => t.msg === pauseMsg).length, 1, 'timeout pause toast shown');
  console.log('[OK] link loss: poll without answer > 5 s pauses at once');

  /* 5. Продолжить с паузы; Сбросить очередь удаляет сохранённый проход. */
  apiFailMode = null;
  $('radioLufsScan').onclick();
  await flush();
  assert.equal(ctxRun('radioLufsScanState.paused'), false, 'continue resumes the pass');
  assert.ok($('radioLufsScan').textContent.includes('Остановить проверку (0 / 3)'),
    'running label after resume');
  assert.ok(hasClass($('radioLufsScanReset'), 'hide'), 'reset hidden while running');
  apiFailMode = 'timeout';
  ctxRun('radioLufsScanTick()'); await flush();
  apiFailMode = null;
  assert.equal(ctxRun('radioLufsScanState.paused'), true, 'paused again');
  $('radioLufsScanReset').onclick();
  assert.equal(ctxRun('radioLufsScanState'), null, 'reset discards the pass');
  assert.equal(context.localStorage.getItem('omnia.scanQueue'), null, 'reset clears saved queue');
  assert.equal($('radioLufsScan').textContent, 'Запустить проверку', 'idle label after reset');
  console.log('[OK] pause: continue resumes on the same index, reset discards the queue');

  /* 6. visibilitychange: внеочередной тик, прогресс и селекты не сбрасываются. */
  reset();
  setFavorites(URLS);
  runningState(0);
  $('radioScanScope').value = 'all';
  $('radioScanAfter').value = 'keep';
  context.document.hidden = true;
  fire('visibilitychange'); await flush();
  assert.equal(pollCalls(), 0, 'no tick while the page is hidden');
  context.document.hidden = false;
  fire('visibilitychange'); await flush();
  assert.equal(pollCalls(), 1, 'returning to the page runs one immediate scanner tick');
  assert.equal(ctxRun('radioLufsScanState.i'), 0, 'progress kept on visibility return');
  assert.equal(ctxRun('radioLufsScanState.paused'), false, 'no pause from visibility return');
  assert.equal($('radioScanScope').value, 'all', 'scope select kept on visibility return');
  assert.equal($('radioScanAfter').value, 'keep', 'after select kept on visibility return');
  assert.ok(wakeLockEvents.includes('request:screen'), 'wake lock re-acquired on return');
  reset();
  console.log('[OK] visibilitychange: immediate tick without losing progress or selects');

  /* 7. После перезагрузки проход возвращается на паузе, без автозапуска эфира. */
  reset();
  context.localStorage.setItem('omnia.scanQueue', JSON.stringify({v:1,
    urls:['https://s1.example/', 'https://gone.example/', 'https://s2.example/'],
    i:2, done:1, total:3, originUrl:'https://origin.example/', originName:'Origin',
    scope:'all', after:'restore'}));
  setFavorites(URLS);
  const callsBefore = apiCalls.length;
  ctxRun('radioScanQueueRestore()');
  assert.equal(apiCalls.length, callsBefore, 'restore makes no network or playback calls');
  const restored = ctxRun('radioLufsScanState');
  assert.ok(restored && restored.paused === true, 'restored on pause, nothing auto-played');
  assert.equal(restored.list.length, 2, 'station removed since save is skipped');
  assert.equal(restored.i, 1, 'index shifted past the missing station');
  assert.equal(restored.list[restored.i].url, 'https://s2.example/', 'resumes on the saved station');
  assert.equal(restored.scope, 'all');
  assert.equal(restored.after, 'restore');
  assert.equal(restored.originUrl, 'https://origin.example/', 'origin restored for after=restore');
  assert.ok($('radioLufsScan').textContent.includes('Продолжить проверку (1 / 2)'),
    'restored button offers continue');
  reset();
  console.log('[OK] reload: queue restored on pause, index shifted past removed stations');

  /* 8. Вложенные спинлоки radio: единственное допустимое — stream→state в record_stream_error. */
  const radioC = fs.readFileSync('src/esp32/web/omnia_radio.c', 'utf8');
  assert.deepEqual(findNestedCriticalSections(radioC),
    [{fn: 'record_stream_error', outer: 's_stream_mux', inner: 's_state_mux'}],
    'only the documented stream->state pairing may nest');
  assert.ok(!/portENTER_CRITICAL\(&s_state_mux\);\s*portENTER_CRITICAL\(&s_snapshot_mux\)/.test(radioC) &&
            !/portENTER_CRITICAL\(&s_lufs_mux\);\s*portENTER_CRITICAL\(&s_\w+_mux\)/.test(radioC),
    'no nesting into snapshot/lufs locks');
  const forbidden = /ESP_LOG[A-Z]*\(|omnia_diag_event|omnia_at32_\w+|omnia_radio_favorites_store_lock|malloc|heap_caps_malloc/;
  assert.deepEqual(criticalBodiesWith(radioC, forbidden), [],
    'no logs, diag, AT32, favorites lock or allocation inside critical sections');
  console.log('[OK] radio spinlocks: no extra nesting, no logs/alloc/AT32 under portENTER_CRITICAL');
}

/* ---------- DLNA (раздел 5.4a): видимость карточек и переключателей ---------- */
async function runDlnaCardTests(){
  const ctxRun = code => vm.runInContext(code, context);
  const flush = async () => { for (let i = 0; i < 8; ++i) await context.settle(); };
  const reset = () => { apiCalls.length = 0; toasts.length = 0; };
  const radioCard = $('radioCard');
  const dlnaCard = $('dlnaQueueCard');
  const dlnaBtn = $('netDlnaBtn');
  const sw = {dlna_en:$('dlnaEnSw'), next_en:$('dlnaNextSw'), takeover_en:$('dlnaTakeSw'), vol_en:$('dlnaVolSw')};

  /* 1. По умолчанию все переключатели выключены, DLNA-кнопка неактивна, радио-карточка видна. */
  await ctxRun('dlnaLoad()'); await flush();
  assert.deepEqual(Object.values(dlnaServer).slice(0, 4), [false, false, false, false],
    'all four DLNA switches default to off');
  assert.equal(dlnaBtn.disabled, false, 'DLNA source button active (one click enables dlna_en)');
  assert.equal(dlnaCard.hidden, true, 'queue card hidden while dlna_en = 0');
  assert.equal(radioCard.hidden, false, 'radio card visible while dlna_en = 0');
  console.log('[OK] DLNA defaults: switches off, source button active, radio card visible');

  /* 2. Включение dlna_en через карточку настроек: кнопка становится активной. */
  sw.dlna_en.checked = true;
  await sw.dlna_en.onchange({target: sw.dlna_en}); await flush();
  assert.equal(dlnaServer.dlna_en, true, 'dlna_en posted to /api/dlna');
  assert.equal(dlnaBtn.disabled, false, 'DLNA source button still active when dlna_en = 1');
  assert.equal(sw.takeover_en.disabled, false, 'takeover switch usable when dlna_en = 1');
  assert.equal(radioCard.hidden, false, 'radio card still visible before picking DLNA');
  console.log('[OK] dlna_en on: source button enabled');

  /* 3. Переключатели независимы: next_en / takeover_en / vol_en не трогают друг друга. */
  sw.next_en.checked = true;
  await sw.next_en.onchange({target: sw.next_en}); await flush();
  assert.deepEqual([dlnaServer.dlna_en, dlnaServer.next_en, dlnaServer.takeover_en, dlnaServer.vol_en],
    [true, true, false, false], 'next_en independent');
  sw.vol_en.checked = true;
  await sw.vol_en.onchange({target: sw.vol_en}); await flush();
  assert.equal(dlnaServer.vol_en, true, 'vol_en posted');
  assert.equal(dlnaServer.takeover_en, false, 'takeover untouched by vol_en');
  console.log('[OK] switches are independent (next_en, vol_en)');

  /* 4. Выбор источника DLNA: радио-карточка скрыта, очередь DLNA видна. */
  await dlnaBtn.click(); await flush();
  assert.equal(dlnaServer.source_dlna, true, 'source posted as DLNA');
  assert.equal(ctxRun('netMode'), 'dlna', 'netMode switches to dlna');
  assert.equal(radioCard.hidden, true, 'radio card hidden in NETWORK · DLNA');
  assert.equal(dlnaCard.hidden, false, 'queue card shown in NETWORK · DLNA');
  assert.equal($('dlnaNext').textContent, 'Не задан — управляется из приложения на телефоне',
    'next line shows the phone-managed hint when nothing is queued');
  assert.ok(/PLAYING|PAUSED|STOPPED$/.test($('dlnaNow').textContent), 'now line shows transport status: ' + $('dlnaNow').textContent);
  console.log('[OK] DLNA source: radio card hidden, queue card shown');

  /* 5. Возврат на Web-радио: карточка очереди скрыта, радио-карточка вернулась. */
  await $('dlnaBackBtn').click(); await flush();
  assert.equal(dlnaServer.source_dlna, false, 'source posted back to radio');
  assert.equal(ctxRun('netMode'), 'radio', 'netMode back to radio');
  assert.equal(dlnaCard.hidden, true, 'queue card hidden after return to Web-радио');
  assert.equal(radioCard.hidden, false, 'radio card visible again after return');
  console.log('[OK] return to Web-радио: radio card restored, queue card hidden');

  /* 6. dlna_en = 0 всегда прячет очередь и отключает кнопку, даже в режиме DLNA. */
  await dlnaBtn.click(); await flush();
  sw.dlna_en.checked = false;
  await sw.dlna_en.onchange({target: sw.dlna_en}); await flush();
  assert.equal(dlnaCard.hidden, true, 'queue card hidden when dlna_en turned off');
  assert.equal(radioCard.hidden, false, 'radio card visible when dlna_en turned off');
  assert.equal(dlnaBtn.disabled, false, 'DLNA button stays active when dlna_en turned off');
  assert.equal(ctxRun('netMode'), 'radio', 'mode falls back to radio when DLNA disabled');
  console.log('[OK] dlna_en off: queue card hidden, radio card restored, DLNA disabled');

  /* 7. Одно нажатие DLNA при dlna_en = 0 включает dlna_en и сразу выбирает источник.
   *    Остальные переключатели не меняются (next_en/vol_en остаются как были,
   *    takeover_en остаётся выключенным). */
  dlnaServer.dlna_en = false;
  dlnaServer.source_dlna = false;
  await ctxRun('dlnaLoad()'); await flush();
  assert.equal(sw.dlna_en.checked, false, 'dlna_en switch off before one-click enable');
  reset();
  await dlnaBtn.click(); await flush();
  const enableAt = apiCalls.indexOf('/api/dlna');
  const sourceAt = apiCalls.indexOf('/api/dlna/source');
  assert.ok(enableAt >= 0 && sourceAt > enableAt, 'dlna_en posted before the source: ' + apiCalls.join(' '));
  assert.equal(dlnaServer.dlna_en, true, 'one click turns dlna_en on');
  assert.equal(dlnaServer.source_dlna, true, 'one click selects DLNA source');
  assert.equal(dlnaServer.takeover_en, false, 'takeover_en untouched by one click');
  assert.equal(dlnaServer.next_en, true, 'next_en untouched by one click');
  assert.equal(dlnaServer.vol_en, true, 'vol_en untouched by one click');
  assert.equal(ctxRun('netMode'), 'dlna', 'UI switches to NETWORK · DLNA');
  assert.equal(radioCard.hidden, true, 'radio card hidden after one click');
  assert.equal(dlnaCard.hidden, false, 'queue card shown after one click');
  assert.equal(sw.dlna_en.checked, true, 'dlna_en switch reflects the one-click enable');
  console.log('[OK] one click on DLNA enables dlna_en and selects the DLNA source');

  /* 8. Метаданные DIDL-Lite: title/artist текущего и следующего трека —
   *    в обеих строках карточки очереди и в главной «Сейчас играет». */
  dlnaServer.title = 'Night Drive';
  dlnaServer.artist = 'Neon Coast';
  dlnaServer.now_title = 'Night Drive';
  dlnaServer.next_set = true;
  dlnaServer.next_title = 'Morning';
  dlnaServer.next_artist = 'Solar Fields';
  ctxRun("radioData = {state:'stopped', station:'', title:''};");
  await ctxRun('dlnaLoad()'); await flush();
  assert.equal(ctxRun('netMode'), 'dlna', 'still DLNA mode for metadata display');
  assert.equal($('dlnaNow').textContent, 'Neon Coast — Night Drive · STOPPED',
    'queue now-line: artist — title + transport status');
  assert.equal($('dlnaNext').textContent, 'Solar Fields — Morning',
    'queue next-line: next artist — next title');
  ctxRun("radioData = {state:'playing', station:'DLNA', title:''};");
  ctxRun('renderPlayer();');
  assert.equal($('pTrack').textContent, 'Night Drive',
    'main now-playing heading shows DLNA title, not station "DLNA"');
  assert.equal($('pArtist').textContent, 'Neon Coast · DLNA · в эфире',
    'main now-playing subtitle shows DLNA artist');
  console.log('[OK] DLNA metadata: queue card and main now-playing show title/artist');

  /* 9. Автоперехват (takeover): прошивка выставила source_dlna на Play —
   *    следующий опрос /api/dlna переключает UI в DLNA сам. */
  await $('dlnaBackBtn').click(); await flush();
  assert.equal(ctxRun('netMode'), 'radio', 'back on Web-радио before takeover simulation');
  dlnaServer.source_dlna = true;   /* как прошивка в handle_play при takeover_en */
  await ctxRun('dlnaLoad()'); await flush();
  assert.equal(ctxRun('netMode'), 'dlna', 'UI auto-switches to DLNA when source_dlna arrives');
  assert.equal(dlnaCard.hidden, false, 'queue card shown after takeover poll');
  assert.equal(radioCard.hidden, true, 'radio card hidden after takeover poll');
  console.log('[OK] takeover: source_dlna from firmware switches UI to DLNA');

  /* 10. Безопасный повторный клик DLNA: источник уже DLNA и трек играет —
   *     повторного POST /api/dlna/source нет, воспроизведение не тронуто. */
  reset();
  await dlnaBtn.click(); await flush();
  assert.ok(!apiCalls.includes('/api/dlna/source'),
    'repeated DLNA click does not repost source: ' + apiCalls.join(' '));
  assert.equal(ctxRun('netMode'), 'dlna', 'still DLNA after repeated click');
  assert.equal(dlnaCard.hidden, false, 'queue card still shown after repeated click');
  console.log('[OK] repeated DLNA click is a no-op (no repost, no stop)');

  /* 11. ⏮/⏭ в DLNA-режиме не листают радиостанции: radioMove — страж,
   *     кнопки отключены; plays счётчик не двигается. */
  const playsBeforeSkip = context.getPlays();
  ctxRun('radioMove(1);'); ctxRun('radioMove(-1);'); await flush();
  assert.equal(context.getPlays(), playsBeforeSkip, 'radioMove in DLNA mode must not play a station');
  assert.equal($('pPrev').disabled, true, 'prev button disabled in DLNA mode');
  assert.equal($('pNext').disabled, true, 'next button disabled in DLNA mode (no server skip)');
  console.log('[OK] DLNA prev/next: radioMove guard + disabled buttons');

  /* 12. Возврат на Web-радио: кнопки снова активны, radioMove листает. */
  await $('dlnaBackBtn').click(); await flush();
  assert.equal(ctxRun('netMode'), 'radio', 'back to radio mode');
  assert.equal($('pPrev').disabled, false, 'prev re-enabled on Web-радио');
  assert.equal($('pNext').disabled, false, 'next re-enabled on Web-радио');
  ctxRun("radioVisibleFavorites = []; radioMoveCtx = 'playlist';" +
    "radioFavorites = [{url:'https://radio.example/one', name:'One'}," +
    " {url:'https://radio.example/two', name:'Two'}];" +
    "radioLastSelection = radioFavorites[0];");
  const playsBeforeRadioMove = context.getPlays();
  ctxRun('radioMove(1);'); await flush();
  assert.equal(context.getPlays(), playsBeforeRadioMove + 1, 'radioMove works again on Web-радио');
  console.log('[OK] Web-радио prev/next restored after DLNA');

  /* 13. Исходники прошивки по новым поведениям (снапшоты ESP-кода в хосте —
   *     #4 оптимистичная громкость с окном 800 мс, #5 sniff+диагностика). */
  const dlnaC = fs.readFileSync('src/esp32/web/omnia_dlna.c', 'utf8');
  const dlnaHttpC = fs.readFileSync('src/esp32/web/omnia_dlna_http.c', 'utf8');
  const webC = fs.readFileSync('src/esp32/web/omnia_web.c', 'utf8');
  assert.ok(dlnaHttpC.includes('omnia_dlna_optimistic_volume(r->volume)'),
    'SetVolume posts optimistic volume before answering');
  assert.ok(dlnaHttpC.includes('omnia_dlna_optimistic_mute(r->mute)'),
    'SetMute posts optimistic mute before answering');
  assert.ok(dlnaHttpC.indexOf('omnia_dlna_post_volume(r->volume)') <
            dlnaHttpC.indexOf('omnia_dlna_optimistic_volume(r->volume)'),
    'optimistic update only after successful mailbox post');
  assert.ok(dlnaC.includes('(800LL * 1000LL)'), 'optimistic hold window is ~800 ms');
  assert.ok(dlnaC.includes('confirmed_volume') && dlnaC.includes('vol_hold_until_us'),
    'unconfirmed optimistic value rolls back to confirmed after hold');
  assert.ok(dlnaC.includes('s_dlna_diag_logged') && dlnaC.includes('omnia_radio_sniff_format('),
    'one diagnostic format line per DLNA track start');
  assert.ok(dlnaC.includes('ALAC') && dlnaC.includes('ESP_LOGW'),
    'ALAC inside ftyp warns explicitly as unsupported');
  assert.ok(dlnaC.includes('s_source_dlna = true'),
    'dlna_task marks DLNA source when a Play actually starts the track');
  assert.ok(webC.includes('\\"title\\":\\"%s\\"') && webC.includes('\\"artist\\":\\"%s\\"') &&
            webC.includes('\\"next_title\\":\\"%s\\"') && webC.includes('\\"next_artist\\":\\"%s\\"'),
    '/api/dlna snapshot carries title/artist/next_title/next_artist');
  console.log('[OK] firmware sources: optimistic volume hold, format diagnostics, snapshot fields');
  reset();
}


pendingBlock
  .then(() => runScanResilienceTests())
  .then(() => runDlnaCardTests())
  .catch(error => { console.error(error); process.exitCode = 1; });
