const app = document.querySelector('#app');
const modalRoot = document.querySelector('#modal-root');
const preview = new URLSearchParams(location.search).has('preview');
let state = {
  initialized: false,
  authenticated: false,
  equipment: {},
  scan: { pages: [], disputes: 0 },
  groups: [],
  history: [],
};
const bankDraft = { name: '', subject_id: '', parallel: '', positions: '', token_id: '' };
const tokenDraft = { drive_id: '', owner_id: '' };
const vaultBusy = new Set();
const tokenNotices = new Set();
let tokenDialog = '';
let page = 'works',
  works = [],
  nextWorks = null,
  workOffset = 0,
  tablePage = 0,
  loadingWorks = false,
  busy = false;
const icons = {
  works: 'preparation',
  scan: 'scanner',
  print: 'printer',
  history: 'timer',
  close: 'kege-cross',
  minimize: 'kege-line',
  logout: 'ending',
  right: 'arrow-right',
  left: 'arrow-left',
  empty: 'blank-type',
  download: 'kege-download',
  check: 'check',
  warning: 'question-bordered',
  reset: 'refresh',
  plus: 'plus',
};
const icon = (name) => `<i class="app-icon ${icons[name] || icons.works}" aria-hidden="true"></i>`;
const esc = (value) =>
  String(value ?? '').replace(
    /[&<>"']/g,
    (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' })[c],
  );
const date = (value) =>
  value
    ? new Date(value).toLocaleString('ru-RU', {
        day: '2-digit',
        month: '2-digit',
        year: 'numeric',
        timeZone: 'Europe/Moscow',
        hour: '2-digit',
        minute: '2-digit',
      })
    : 'Не печатали';
const button = (text, action, style = '', disabled = false, extra = '') =>
  `<button class="btn ${style.split(' ').includes('green') || style === 'selected' ? 'btn-success' : style.split(' ').includes('red') ? 'btn-danger' : style === 'white' ? 'btn-outline-primary' : 'btn-primary'} ${style}" data-action="${action}" ${disabled ? 'disabled' : ''} ${extra}>${text}</button>`;

function printButton(text, action, style, disabled, extra) {
  const id = /data-id="(\d+)"/.exec(extra)?.[1];
  const key = action.startsWith('trial-') ? 'trial-' + id : id;
  const activeAction = state.printing?.action || (state.printing?.download ? 'download' : 'print');
  const expectedAction = action.replace(/^trial-/, '');
  return Boolean(state.printing) && state.printing.key === key && activeAction === expectedAction
    ? button('Остановить', 'cancelPrint', 'red', false, extra)
    : (state.printQueue || []).some((job) => job.key === key && job.action === expectedAction)
      ? button('В очереди', action, style, true, extra)
      : button(text, action, style, disabled, extra);
}
async function call(action, data = {}) {
  const response = await window.station.call(action, data);
  if (!response.ok) throw new Error(response.error);
  if (response.result?.initialized !== undefined) state = response.result;
  return response.result;
}
function toast(message, error = false) {
  const element = document.createElement('div');
  element.className = `toast show${error ? ' failure' : ''}`;
  element.setAttribute('role', error ? 'alert' : 'status');
  const body = document.createElement('div');
  body.className = 'toast-body';
  body.textContent = message;
  element.append(body);
  document.querySelector('#toasts').append(element);
  setTimeout(() => element.remove(), 6500);
}
function unavailable(kind) {
  if (state.selected && !state.equipment[kind]) return 'Проверяется подключение оборудования';
  if (!state.selected) return 'Не выбрана работа';
  if (!state.equipment[kind]?.selected)
    return state.equipment[kind]?.status === 'multiple'
      ? 'Подключите одно подходящее устройство'
      : kind === 'scanner'
        ? 'Совместимый сканер не найден'
        : 'Принтер не найден';
  return '';
}
function titlebar() {
  return `<div class="titlebar"><img src="assets/icon.svg" alt=""><span>Станция обработки${preview ? ' (пример интерфейса)' : ''}</span><div class="window-actions"><button data-action="minimize" aria-label="Свернуть">${icon('minimize')}</button><button data-action="close" aria-label="Закрыть">${icon('close')}</button></div></div>`;
}
function navItem(id, title, symbol, reason = '') {
  return `<div class="nav-wrap"><button data-action="nav" data-page="${id}" class="app-menu-item ${page === id || (page === 'bank-create' && id === 'banks') || (page === 'token-create' && id === 'tokens') ? 'active' : ''}" ${reason ? 'disabled' : ''}><img class="nav-symbol" src="assets/nav/${id}.svg" alt=""><span>${title}</span></button></div>`;
}
let renderedPage = '';
let worksLoaded = false,
  worksAt = 0,
  protocolAt = 0,
  protocolLoading = false;
let lastMarkup = '';
let worksRefreshed = false;
let lastRenderKey = '';
let layoutObserver;
let layoutFrame;
const tableStates = new WeakMap();
const refreshing = new Set();
function render() {
  if (!state.initialized) return;
  syncTokenDialog();
  let data;
  if (page === 'works') data = [works, nextWorks, loadingWorks, busy];
  else if (['banks', 'bank-create', 'tokens', 'token-create'].includes(page)) data = [state.vault, [...vaultBusy]];
  else if (page === 'history')
    data = [state.history.length, state.history[0]?.time, state.history.at(-1)?.time];
  else if (page === 'printing') data = state.groups;
  else if (page === 'protocol')
    data = [
      protocolLoading,
      (state.protocol?.rows || []).map((row) => [
        row.id,
        row.label,
        row.kind,
        row.received,
        row.declared,
        row.blanks,
        row.uploader,
        row.updated_at,
        row.registration,
        row.extra,
        row.materials,
        row.has_protocol,
      ]),
    ];
  else if (page === 'trials') data = [state.trials, state.devices, state.trialScanning];
  else data = state.scan;
  const key = JSON.stringify([
    page,
    state.authenticated,
    state.vault?.operator,
    state.selected?.id,
    state.scanning,
    state.processing,
    state.equipment.scanner,
    [...refreshing],
    state.printing,
    state.printQueue,
    state.memoryAvailable !== undefined && state.memoryAvailable < 384 * 1024 * 1024,
    data,
  ]);
  if (key === lastRenderKey) return;
  lastRenderKey = key;
  if (!state.authenticated) {
    const markup = `${titlebar()}<main class="login-page"><form class="login-card" id="login"><div class="login-brand"><h1>Авторизация</h1></div><div class="field"><label for="login-name">Логин</label><input class="form-control" id="login-name" name="login" autocomplete="username" required autofocus></div><div class="field"><label for="login-password">Пароль</label><input class="form-control" id="login-password" name="password" type="password" autocomplete="current-password" required></div><div class="error" id="login-error" role="alert"></div>${button('Войти', 'login', '', busy)}<div class="login-note">Авторизация действует 14 дней</div></form></main>`;
    if (markup !== lastMarkup) app.innerHTML = markup;
    lastMarkup = markup;
    renderedPage = '';
    return;
  }
  if (!state.selected && ['scanning', 'printing', 'protocol'].includes(page)) page = 'works';
  const markup = `${titlebar()}<div class="layout"><aside class="sidebar app-sidebar"><nav class="nav">${navItem('works', 'Работа', 'works')}${navItem('scanning', 'Сканирование', 'scan', state.selected ? '' : 'Не выбрана работа')}${navItem('printing', 'Печать', 'print', state.selected ? '' : 'Не выбрана работа')}${navItem('protocol', 'Протокол', 'works', state.selected ? '' : 'Не выбрана работа')}${navItem('trials', 'Апробация', 'check')}${navItem('banks', 'Задания', 'check')}${state.vault?.operator ? navItem('tokens', 'Токены', 'check') : ''}${navItem('history', 'История', 'history')}</nav></aside><main class="main">${pageHeader()}<div class="page-body">${content()}</div></main></div>`.replace(/\s+title="[^"]*"/g, '');
  if (markup === lastMarkup) return;
  const preserve = renderedPage === page && app.querySelector('.layout');
  if (!preserve) {
    app.innerHTML = markup;
    layoutObserver?.disconnect();
    layoutObserver = new ResizeObserver(queueTableLayout);
    layoutObserver.observe(document.querySelector('.page-body'));
  } else {
    const template = document.createElement('template');
    template.innerHTML = markup;
    for (const selector of ['.sidebar', '.page-header']) {
      const current = app.querySelector(selector),
        next = template.content.querySelector(selector);
      if (current.outerHTML !== next.outerHTML) current.replaceWith(next);
    }
    const body = app.querySelector('.page-body'),
      nextBody = template.content.querySelector('.page-body');
    const currentTables = [...body.querySelectorAll('.table-scroll')],
      nextTables = [...nextBody.querySelectorAll('.table-scroll')];
    if (currentTables.length && currentTables.length === nextTables.length) {
      currentTables.forEach((container, index) => {
        const table = container.querySelector('table'),
          next = nextTables[index].querySelector('table');
        for (const part of ['thead', 'tbody', 'tfoot']) {
          const oldPart = table.querySelector(part),
            newPart = next.querySelector(part);
          if (
            part === 'tbody' &&
            page === 'history' &&
            oldPart &&
            newPart &&
            newPart.rows.length >= oldPart.rows.length &&
            oldPart.rows.length
          ) {
            const added = newPart.rows.length - oldPart.rows.length;
            const anchor = oldPart.rows[0].dataset.rowKey;
            if (anchor && newPart.rows[added]?.dataset.rowKey === anchor) {
              const prefix = document.createDocumentFragment();
              [...newPart.rows].slice(0, added).forEach((row) => prefix.append(row));
              oldPart.prepend(prefix);
              continue;
            }
          }
          if (oldPart?.outerHTML !== newPart?.outerHTML) {
            if (oldPart && newPart) oldPart.replaceWith(newPart);
            else if (oldPart) oldPart.remove();
            else if (newPart) table.append(newPart);
          }
        }
      });
      for (const selector of ['.pagination', '.trial-scanner']) {
        const current = body.querySelector(selector),
          next = nextBody.querySelector(selector);
        if (current?.outerHTML !== next?.outerHTML) {
          if (current && next) current.replaceWith(next);
          else if (current) current.remove();
          else if (next) body.querySelector('.surface')?.append(next);
        }
      }
    } else if (page === 'scanning' && body.querySelector('.scan-grid') && nextBody.querySelector('.scan-grid')) {
      const grid = body.querySelector('.scan-grid');
      const cards = new Map([...grid.children].map((card) => [card.dataset.stem, card]));
      const keep = new Set();
      for (const next of nextBody.querySelector('.scan-grid').children) {
        const stem = next.dataset.stem;
        keep.add(stem);
        const current = cards.get(stem);
        if (!current) grid.append(next.cloneNode(true));
        else {
          current.className = next.className;
          const label = current.querySelector('.scan-code');
          if (label.textContent !== next.querySelector('.scan-code').textContent)
            label.textContent = next.querySelector('.scan-code').textContent;
          const image = current.querySelector('img'), nextImage = next.querySelector('img');
          if (image && nextImage && image.getAttribute('src') !== nextImage.getAttribute('src'))
            image.src = nextImage.getAttribute('src');
        }
      }
      for (const [stem, card] of cards) if (!keep.has(stem)) card.remove();
      for (const selector of ['.notice', '.scan-footer']) {
        const current = body.querySelector(selector), next = nextBody.querySelector(selector);
        if (current?.outerHTML !== next?.outerHTML) {
          if (current && next) current.replaceWith(next);
          else if (current) current.remove();
          else if (next) body.querySelector('.scan-surface').prepend(next);
        }
      }
    } else if (body.innerHTML !== nextBody.innerHTML) {
      const top = body.querySelector('.scan-grid')?.scrollTop || 0;
      body.innerHTML = nextBody.innerHTML;
      const grid = body.querySelector('.scan-grid');
      if (grid) grid.scrollTop = top;
    }
  }
  renderedPage = page;
  lastMarkup = markup;
  queueTableLayout();
}
function queueTableLayout() {
  cancelAnimationFrame(layoutFrame);
  layoutFrame = requestAnimationFrame(fitTables);
}
function fitTables() {
  for (const container of document.querySelectorAll('.table-scroll')) {
    const table = container.querySelector('table'),
      rows = [...table.tBodies[0].rows];
    if (!tableStates.has(container)) {
      const data = { timer: null, lastScroll: 0, animation: null };
      tableStates.set(container, data);
      container.addEventListener(
        'scroll',
        () => {
          data.lastScroll = performance.now();
          if (data.animation) return;
          clearTimeout(data.timer);
          data.timer = setTimeout(() => {
            if (!container.isConnected) return;
            const row = table.tBodies[0]?.rows[0];
            if (!row) return;
            const height = row.getBoundingClientRect().height;
            const target = Math.min(
              container.scrollHeight - container.clientHeight,
              Math.max(0, Math.round(container.scrollTop / height) * height),
            );
            if (Math.abs(target - container.scrollTop) > 1) {
              const start = container.scrollTop, at = performance.now();
              const animate = (now) => {
                const progress = Math.min(1, (now - at) / 280);
                container.scrollTop = start + (target - start) * (1 - (1 - progress) ** 3);
                data.animation = progress < 1 ? requestAnimationFrame(animate) : null;
              };
              data.animation = requestAnimationFrame(animate);
            }
          }, 220);
        },
        { passive: true },
      );
      for (const event of ['wheel', 'touchstart', 'pointerdown', 'keydown'])
        container.addEventListener(event, () => {
          cancelAnimationFrame(data.animation);
          data.animation = null;
          clearTimeout(data.timer);
        }, { passive: true });
    }
    if (performance.now() - tableStates.get(container).lastScroll < 250) continue;
    const base = table.classList.contains('devices-table')
      ? 48
      : table.classList.contains('trial-table')
        ? 56
        : 60;
    container.style.height = '';
    container.style.setProperty('--station-row-height', base + 'px');
    if (
      !rows.length ||
      rows[0].querySelector('[colspan]') ||
      container.scrollHeight <= container.clientHeight + 1
    )
      continue;
    const fixed =
      (table.tHead?.getBoundingClientRect().height || 0) +
      (table.tFoot?.getBoundingClientRect().height || 0);
    const available = container.clientHeight - fixed;
    if (available < base) continue;
    let visible = Math.max(1, Math.round(available / base)),
      height = available / visible;
    if (
      height <
        (table.classList.contains('devices-table')
          ? 44
          : table.classList.contains('trial-table')
            ? 53
            : 57) ||
      height > base + 4
    ) {
      visible = Math.max(1, Math.floor(available / base));
      height = base;
      container.style.height = fixed + visible * height + 2 + 'px';
    }
    container.style.setProperty('--station-row-height', height + 'px');
  }
}

function pageHeader() {
  let title = 'Выбор работы',
    actions = '';
  const locked = state.scanning || state.processing;
  if (page === 'scanning') {
    title = 'Сканирование материалов';
    const lowMemory = state.memoryAvailable !== undefined && state.memoryAvailable < 384 * 1024 * 1024;
    actions = `<div class="actions scan-actions">${button('Сбросить', 'reset', '', locked || !state.scan.pages.length)}${button('Спорные', 'disputes', '', locked || !state.scan.disputes)}${button(state.scanning ? 'Остановить' : 'Сканировать 300 dpi', state.scanning ? 'stopScan' : 'scan', '', state.scanning ? state.stopping : locked || lowMemory)}${button('Сканировать 600 dpi', 'scan600', '', locked || lowMemory || !state.scan.retry600 || !state.equipment.scanner?.supports600)}${button('Отправить', 'submit', '', locked || !state.scan.pages.length)}</div>`;
  }
  if (page === 'printing') {
    title = 'Печать бланков';
    actions = state.printing?.key === 'extra' ? button('Остановить', 'cancelPrint', 'extra-action red') : button('Дополнительные бланки', 'extra', 'extra-action');
  }
  if (page === 'works') actions = button('Обновить', 'refresh-works', '', refreshing.has('refresh-works'));
  if (page === 'protocol') {
    title = 'Протокол проведения работы';
    actions = button('Обновить', 'refresh-protocol', '', refreshing.has('refresh-protocol'));
  }
  if (page === 'trials') title = 'Апробация оборудования';
  if (page === 'banks') { title = 'Разработка заданий'; actions = button('Создать банк', 'new-bank', '', !availableTokens().length); }
  if (page === 'bank-create') { title = 'Создание защищенного банка задач'; actions = button('Создать банк', 'create-bank', '', !validBankDraft() || vaultBusy.has('bank')); }
  if (page === 'tokens') { title = 'Управление токенами'; actions = button('Создать токен', 'new-token'); }
  if (page === 'token-create') { title = 'Создание токена'; actions = button('Создать токен', 'create-token', '', !validTokenDraft() || vaultBusy.has('token')); }
  if (page === 'history') {
    title = 'Логи событий';
    actions = button('Скачать', 'exportHistory');
  }
  return `<header class="page-header"><div class="page-header-title"><h1>${title}</h1></div><div class="page-header-actions">${actions}</div></header>`;
}
function pagination(count, server = false) {
  return server && !worksRefreshed && nextWorks !== null
    ? '<footer class="pagination">' +
        button('Показать ещё', 'more-works', 'white', loadingWorks) +
        '</footer>'
    : '';
}

function deviceMessage(kind) {
  return kind === 'scanner'
    ? 'Подключите двусторонний сканер с поддержкой 300 dpi'
    : 'Подключите принтер с двусторонней печатью';
}
async function loadProtocol() {
  if (protocolLoading || !state.selected) return;
  protocolLoading = true;
  render();
  try {
    await call('protocol');
    protocolAt = Date.now();
  } finally {
    protocolLoading = false;
    render();
  }
}
setInterval(() => {
  if (state.authenticated && state.selected)
    loadProtocol().catch((error) => {
      if (page === 'protocol') toast(error.message, true);
    });
}, 60000);
function protocolContent() {
  const rows = state.protocol?.rows || [];
  const metrics = ['received', 'declared', 'blanks', 'registration', 'extra', 'materials'];
  const sums = Object.fromEntries(
    metrics.map((key) => [key, rows.reduce((sum, row) => sum + (Number(row[key]) || 0), 0)]),
  );
  return (
    '<section class="surface"><div class="table-scroll"><table class="table protocol-table"><thead class="bg-table-head"><tr><th>' +
    (rows.some((row) => row.kind === 'room') ? 'Аудитория' : 'Класс') +
    '</th><th>Получено</th><th>Заявлено</th><th>Бланков</th><th>Загрузивший</th><th title="Москва, UTC+3">Обновлено</th><th>Рег</th><th>Доп</th><th>Мат</th><th></th></tr></thead><tbody>' +
    (rows
      .map(
        (row) =>
          '<tr><td>' +
          esc(row.label) +
          '</td><td>' +
          row.received +
          '</td><td>' +
          row.declared +
          '</td><td>' +
          row.blanks +
          '</td><td>' +
          esc(row.uploader || 'Нет загрузок') +
          '</td><td class="date-cell">' +
          esc(row.updated_at ? date(row.updated_at) : 'Нет данных') +
          '</td><td>' +
          row.registration +
          '</td><td>' +
          row.extra +
          '</td><td>' +
          row.materials +
          '</td><td><div class="row-actions">' +
          button('Протокол', 'protocol-file', '', !row.has_protocol, 'data-id="' + row.id + '"') +
          button(
            '<img src="assets/trash.svg" alt="">',
            'clear-group',
            'trash-button',
            !(row.has_uploads ?? (row.received > 0 || row.blanks > 0 || row.has_protocol)) || state.scanning || state.processing,
            'aria-label="Удалить бланки группы ' + esc(row.label) + '" data-id="' + row.id + '"',
          ) +
          '</div></td></tr>',
      )
      .join('') ||
      '<tr><td colspan="10" class="loading-row">' +
        (protocolLoading ? 'Загрузка протокола...' : 'Нет групп в работе') +
        '</td></tr>') +
    '</tbody><tfoot><tr><td>Итого</td><td>' +
    sums.received +
    '</td><td>' +
    sums.declared +
    '</td><td>' +
    sums.blanks +
    '</td><td></td><td></td><td>' +
    sums.registration +
    '</td><td>' +
    sums.extra +
    '</td><td>' +
    sums.materials +
    '</td><td></td></tr></tfoot></table></div></section>'
  );
}
function trialsContent() {
  return (
    '<section class="trial-surface"><section><h2>Апробация печати</h2><div class="table-scroll"><table class="table trial-table"><thead class="bg-table-head"><tr><th>Наименование</th><th>Размер</th><th></th></tr></thead><tbody>' +
    (state.trials || [])
      .map(
        (row) =>
          '<tr><td>' +
          esc(row.name) +
          '</td><td>' +
          (!row.ready
            ? 'Подготовка...'
            : row.size / 1024 < 1024
              ? (row.size / 1024).toFixed(0) + ' КБ'
              : (row.size / 1048576).toFixed(1) + ' МБ') +
          '</td><td class="actions-cell"><div class="row-actions">' +
          printButton(
            'Скачать',
            'trial-download',
            'white',
            !row.ready,
            'data-id="' + row.id + '"',
          ) +
          printButton(
            'Печать',
            'trial-print',
            '',
            !row.ready,
            'data-id="' + row.id + '"',
          ) +
          '</div></td></tr>',
      )
      .join('') +
    '</tbody></table></div></section><section class="trial-scan-section"><h2>Апробация сканирования</h2><div class="trial-scanner"><div><p>Для проверки сканера выполните тестовую печать (подойдёт и любой другой бланк), далее положите его в сканер, выполните сканирование. Далее станция автоматически проверит корректность центровки и распознавания.</p></div>' +
    button(
      'Сканировать',
      'trial-scan',
      '',
      state.processing || state.scanning || Boolean(state.printing),
    ) +
    '</div></section><section class="trial-devices"><h2>Подключенные устройства</h2><div class="table-scroll"><table class="table devices-table"><thead class="bg-table-head"><tr><th>Наименование</th><th>Подключено</th><th>Тип</th></tr></thead><tbody>' +
    ((state.devices || [])
      .map(
        (device) =>
          '<tr><td title="' +
          esc(device.name) +
          '">' +
          esc(device.name) +
          '</td><td>' +
          esc(date(device.connected_at)) +
          '</td><td>' +
          esc(device.type) +
          '</td></tr>',
      )
      .join('') || '<tr><td colspan="3" class="no-devices">Нет подключенных устройств</td></tr>') +
    '</tbody></table></div></section></section>'
  );
}

function scannerName() {
  const scanner = state.equipment.scanner;
  return scanner?.available?.find((device) => device.name === scanner.selected)?.model || scanner?.selected || 'не подключён';
}
function content() {
  if (['banks', 'bank-create', 'tokens', 'token-create'].includes(page)) return vaultContent();
  if (page === 'protocol') return protocolContent();
  if (page === 'trials') return trialsContent();
  if (page === 'works')
    return `<section class="surface"><div class="table-scroll"><table class="table works-table"><thead class="bg-table-head"><tr><th>Название</th><th>Предмет</th><th>Создал</th><th>Параллель</th><th></th></tr></thead><tbody>${loadingWorks && !works.length ? '<tr><td colspan="5" class="loading-row">Загрузка работ...</td></tr>' : works.length ? works.map((work) => `<tr class="${state.selected?.id === work.id ? 'chosen' : ''}"><td class="name" title="${esc(work.title)}">${esc(work.title)}</td><td><span class="subject">${esc(work.subject_name || 'Не указан')}</span></td><td>${esc(work.creator_name || 'Не указан')}</td><td>${esc(work.parallel_name || 'Не указана')}</td><td class="actions-cell">${state.selected?.id === work.id ? button('Выбрана', '', 'selected', true) : button(state.selected ? 'Переключить' : 'Выбрать', 'select', '', state.scanning || state.processing || Boolean(state.printing) || Boolean(state.printQueue?.length), `data-id="${work.id}"`)}</td></tr>`).join('') : '<tr><td colspan="5" class="loading-row">Нет доступных работ</td></tr>'}</tbody></table></div>${pagination(works.length, true)}</section>`;
  if (page === 'scanning')
    return `<section class="surface scan-surface">${state.scan.recovery || state.scan.notice ? `<div class="notice">${esc(state.scan.recovery || state.scan.notice)}</div>` : ''}${state.scan.pages.length ? `<div class="scan-grid">${state.scan.pages.map((p) => `<article data-stem="${esc(p.stem)}" class="scan-card ${p.disputed ? 'disputed' : ''}"><div class="scan-image">${p.demo && !p.demoImage ? demoSheet() : `<img src="${p.demoImage || p.image}" alt="Бланк ${esc(p.code)}" loading="lazy" decoding="async">`}</div><div class="scan-code">${esc(p.code || 'Номер не прочитан')}</div></article>`).join('')}</div>` : `<div class="empty"><h2>Нет изображений</h2></div>`}<footer class="scan-footer"><span>Бланков: ${state.scan.pages.length}</span><span>Спорных: ${state.scan.disputes}</span><span>Испорченных: ${state.scan.damaged || 0}</span><span class="running">${state.scanning ? '<span class="spinner-border spinner-border-sm text-primary"></span> Сканирование' : state.processing ? 'Обработка материалов...' : ''}</span><span class="scanner-name" title="${esc(scannerName())}">Сканер: ${esc(scannerName())}</span></footer></section>`;
  if (page === 'printing')
    return `<section class="surface"><div class="table-scroll"><table class="table print-table"><thead class="bg-table-head"><tr><th>${state.groups.some((g) => g.kind === 'room') ? 'Аудитория' : 'Класс'}</th><th>Человек</th><th>Последняя печать</th><th>Напечатал</th><th>Рег</th><th>Доп</th><th>Мат</th><th>Всего</th><th></th></tr></thead><tbody>${
      state.groups.length
        ? state.groups

            .map((group) => {
              return `<tr><td class="name">${esc(group.label)}</td><td>${group.people_count ?? 0}</td><td class="${group.last_printed_at ? '' : 'muted'}">${date(group.last_printed_at)}</td><td title="${esc(group.printed_by || 'Не печатали')}">${esc(group.printed_by || 'Не печатали')}</td><td>${group.registration ?? 0}</td><td>${group.extra ?? 0}</td><td>${group.materials ?? 0}</td><td>${group.total ?? 0}</td><td class="actions-cell"><div class="row-actions">${printButton('Скачать', 'download', 'white', false, `data-id="${group.id}"`)}${printButton('Печать', 'print', '', group.status !== 'ready', `data-id="${group.id}"`)}</div></td></tr>`;
            })
            .join('')
        : '<tr><td colspan="9" class="loading-row">В этой работе нет комплектов</td></tr>'
    }</tbody></table></div>${pagination(state.groups.length)}</section>`;
  if (page === 'history')
    return `<section class="surface"><div class="table-scroll"><table class="table history-table"><thead class="bg-table-head"><tr><th>Событие</th><th>Дата-время</th></tr></thead><tbody>${
      state.history

        .map(
          (event) =>
            `<tr data-row-key="${esc(event.id || event.time + event.event)}"><td><span class="history-event" title="${esc(event.event + (event.details ? ': ' + event.details : ''))}">${esc(event.event + (event.details ? ': ' + (event.details.length > 240 ? event.details.slice(0, 237) + '...' : event.details) : ''))}</span></td><td class="history-time">${date(event.time)}</td></tr>`,
        )
        .join('') || '<tr><td colspan="2" class="loading-row">Событий пока нет</td></tr>'
    }</tbody></table></div>${pagination(state.history.length)}</section>`;
  return '';
}
function demoSheet() {
  return '<div class="demo-sheet"><div class="sheet-qr"></div><h4>ШКОЛА № 1580</h4><h4>БЛАНК РЕШЕНИЙ</h4><div class="sheet-line"></div><div class="sheet-bar"></div><div class="sheet-grid"></div></div>';
}
function modal(title, body, footer, wide = false) {
  modalRoot.innerHTML = `<div class="modal-overlay"><section class="station-dialog modal-content ${wide ? 'wide' : ''}" role="dialog" aria-modal="true" aria-labelledby="modal-title"><header class="modal-header"><h2 class="modal-title" id="modal-title">${title}</h2><button data-action="dismiss" aria-label="Закрыть">${icon('close')}</button></header><div class="modal-body">${body}<div class="error" id="modal-error" role="alert"></div></div><footer class="modal-footer">${footer}</footer></section></div>`;
  setTimeout(() => (modalRoot.querySelector('input,select') || modalRoot.querySelector('.modal-footer button:not(:disabled)') || modalRoot.querySelector('button'))?.focus(), 0);
}
function showExtra() {
  modal(
    'Дополнительные бланки',
    '<div class="extra-form"><label for="extra-count">Количество доп. бланков <span class="required-mark">*</span></label><div class="extra-presets">' +
      [25, 50, 75, 100, 125, 150, 175, 200]
        .map((count) =>
          button(
            String(count),
            'extra-preset',
            count === 25 ? '' : 'white',
            false,
            'data-count="' + count + '"',
          ),
        )
        .join('') +
      '</div><input class="form-control" id="extra-count" type="number" min="1" max="200" placeholder="Своё количество" autocomplete="off"></div>',
    button('Отменить', 'dismiss') +
      button('Печать', 'extra-print') +
      button('Скачать', 'extra-download'),
  );
  const dialog = modalRoot.querySelector('.station-dialog');
  dialog.classList.add('extra-dialog');
  dialog.dataset.count = '25';
}

let verifyPage;
function showVerification() {
  verifyPage = state.scan.pages.find((p) => p.disputed);
  if (!verifyPage) {
    modalRoot.innerHTML = '';
    toast('Все спорные бланки обработаны');
    return;
  }
  const fields = Object.entries(verifyPage.fields || {}).filter(
    ([name, cells]) =>
      cells.length && ['next', 'last', 'reserve', 'registration'].includes(name.split('.')[0]),
  );
  modal(
    'Проверьте распознавание (осталось: ' + state.scan.disputes + ')',
    fields.length
      ? fields
          .map(([name, cells]) => {
            const values = cells.map((cell) =>
              cell.empty
                ? ['', 0]
                : Object.entries(cell.probs || {}).sort((a, b) => b[1] - a[1])[0] || ['?', 0],
            );
            return (
              '<section class="review-field"><h3>' +
              esc(fieldName(name)) +
              '</h3>' +
              (verifyPage.crops?.[name]
                ? '<img class="field-crop" src="' +
                  esc(verifyPage.crops[name].url) +
                  '" alt="Исходное рукописное поле">'
                : '<p>Фрагмент поля недоступен</p>') +
              '<div class="cell-confidence">' +
              values
                .map(
                  ([value, chance]) =>
                    '<div class="confidence ' +
                    (chance >= 0.85 ? 'high' : chance >= 0.65 ? 'medium' : 'low') +
                    '"><strong>' +
                    esc(value) +
                    '</strong><small>' +
                    Math.round(chance * 100) +
                    '%</small></div>',
                )
                .join('') +
              '</div>' +
              '<label>Исправьте при необходимости (' +
              cells.length +
              ' цифр)<input class="form-control review-value" data-field="' +
              esc(name) +
              '" inputmode="numeric" maxlength="' +
              cells.length +
              '" value="' +
              esc(values.every((v) => !v[0]) ? '' : values.map((v) => v[0] || '?').join('')) +
              '"></label></section>'
            );
          })
          .join('')
      : identityInputs(),
    button('Закрыть', 'dismiss', 'white') + button('Подтвердить', 'confirm-verify'),
    true,
  );
}

function fieldName(name) {
  const names = {
    next: 'Номер следующего бланка',
    page: 'Номер печати',
    reserve: 'Резерв',
    checker: 'Код проверяющего',
    count: 'Количество бланков',
    last: 'Последний бланк',
    variant: 'Вариант',
    verdict: 'Оценка',
    participant_num: 'Номер участника',
    registration: 'Номер регистрационного листа',
    attended: 'Явка',
    removed: 'Удаление',
  };
  const parts = name.split('.');
  return parts
    .map((part) => names[part] || (/^\d+$/.test(part) ? String(Number(part) + 1) : 'Значение'))
    .join(', ');
}
function identityInputs() {
  return `<div class="field"><label for="verify-code">Номер бланка</label><input class="form-control" id="verify-code" value="${esc(verifyPage.code)}" inputmode="numeric" maxlength="13"></div><div class="field"><label for="verify-type">Тип бланка</label><input class="form-control" id="verify-type" value="${esc(verifyPage.type || 'blan1')}" maxlength="5"></div>`;
}
async function loadWorks(append = false) {
  if (loadingWorks) return;
  if (!append) workOffset = 0;
  loadingWorks = true;
  render();
  try {
    const result = await call('works', { offset: workOffset, recent: !append });
    if (!append && worksRefreshed) {
      let offset = result.next;
      const refreshed = [...result.items];
      while (offset !== null && offset !== undefined) {
        const next = await call('works', { offset });
        if (!next.items.length || next.next === offset) break;
        refreshed.push(...next.items);
        offset = next.next;
      }
      result.items = [...new Map(refreshed.map((work) => [work.id, work])).values()];
      result.next = null;
    }
    worksLoaded = true;
    worksAt = Date.now();
    works = append
      ? [...new Map([...works, ...result.items].map((work) => [work.id, work])).values()]
      : result.items;
    nextWorks = result.next;
  } catch (error) {
    toast(error.message, true);
  } finally {
    loadingWorks = false;
    render();
  }
}
async function performPrint(data) {
  modalRoot.innerHTML = '';
  try {
    const result = await call('print', data);
    toast(result.message);
  } catch (error) {
    toast(error.message, true);
  }
  render();
}
async function handle(action, target) {
  if (action === 'minimize' || action === 'close') return window.station.window(action);
  if (action.startsWith('vault-') || ['new-bank', 'new-token', 'create-bank', 'create-token', 'delete-bank', 'confirm-delete-bank', 'manage-token', 'confirm-manage-token', 'lock-token'].includes(action)) return handleVault(action, target);
  if (action === 'dismiss') {
    if (tokenDialog) return;
    modalRoot.innerHTML = '';
    return;
  }
  if (action === 'nav') {
    page = target.dataset.page;
    tablePage = 0;
    render();
    if (page === 'tokens') await call('vaultRegistry');
    if (page === 'works' && !worksLoaded) await loadWorks();
    if (page === 'printing') {
      await call('printGroups');
      render();
    }
    if (page === 'protocol' && (!protocolAt || state.protocol?.work_id !== state.selected?.id))
      await loadProtocol();
    if (page === 'trials' && !state.trials?.length) {
      await call('trials');
      render();
    }

    return;
  }
  if (action === 'refresh-works' || action === 'refresh-protocol') {
    if (refreshing.has(action)) return;
    if (action === 'refresh-works') worksRefreshed = true;
    refreshing.add(action);
    render();
    const cooldown = new Promise((resolve) => setTimeout(resolve, 2000));
    try {
      await (action === 'refresh-works' ? loadWorks() : loadProtocol());
    } finally {
      await cooldown;
      refreshing.delete(action);
      render();
    }
    return;
  }
  if (action === 'protocol-file') {
    const result = await call('protocolFile', { group: Number(target.dataset.id) });
    toast(result.message);
    return;
  }
  if (action === 'clear-group') {
    const row = state.protocol.rows.find((row) => row.id === Number(target.dataset.id));
    return modal(
      'Удалить бланки группы',
      '<p>Удалить загруженные бланки группы «' +
        esc(row.label) +
        '»? Распознавание и результаты этой группы будут сброшены.</p>',
      button('Отмена', 'dismiss', 'white') +
        button('Удалить', 'confirmed-clear-group', 'red', false, 'data-id="' + row.id + '"'),
    );
  }
  if (action === 'confirmed-clear-group') {
    target.disabled = true;
    await call('clearGroup', { group: Number(target.dataset.id) });
    modalRoot.innerHTML = '';
    toast('Бланки группы удалены');
    render();
    return;
  }
  if (action === 'trial-download' || action === 'trial-print') {
    if (action === 'trial-print' && !state.equipment.printer?.selected)
      return toast(deviceMessage('printer'), true);
    return performPrint({
      trial: Number(target.dataset.id),
      download: action === 'trial-download',
    });
  }
  if (action === 'trial-scan') {
    if (unavailable('scanner') && !state.equipment.scanner?.selected)
      return toast(deviceMessage('scanner'), true);
    const result = await call('trialScan');
    toast(result.message, result.warning);
    render();
    return;
  }
  if (
    ['scan', 'scan600', 'print', 'extra-print', 'confirmed-print', 'confirmed-extra-print'].includes(action)
  ) {
    const kind = action === 'scan' || action === 'scan600' ? 'scanner' : 'printer';
    if (!state.equipment[kind]?.selected) return toast(deviceMessage(kind), true);
  }
  if (action === 'more-works') {
    workOffset = nextWorks;
    await loadWorks(true);
    return;
  }
  if (action === 'next' || action === 'prev') {
    const delta = action === 'next' ? 1 : -1;
    if (page === 'works') {
      workOffset += delta * 12;
      await loadWorks();
    } else {
      tablePage += delta;
      render();
    }
    return;
  }
  if (action === 'select') {
    target.disabled = true;
    try {
      await call('select', { work: works.find((w) => w.id === target.dataset.id) });
    } finally {
      target.disabled = false;
      render();
    }
    return;
  }
  if (action === 'extra') return showExtra();
  if (action === 'extra-preset') {
    const dialog = modalRoot.querySelector('.extra-dialog');
    dialog.dataset.count = target.dataset.count;
    dialog.querySelector('#extra-count').value = '';
    dialog.querySelectorAll('.extra-presets .btn').forEach((button) => {
      button.classList.toggle('btn-primary', button === target);
      button.classList.toggle('btn-outline-primary', button !== target);
    });
    return;
  }
  if (action === 'increment' || action === 'decrement') {
    const input = document.querySelector('#extra-count');
    input.value = Math.max(
      1,
      Math.min(200, Number(input.value) + (action === 'increment' ? 1 : -1)),
    );
    return;
  }
  if (action === 'extra-download' || action === 'extra-print') {
    const extra = Number(
      document.querySelector('#extra-count').value.trim() ||
        modalRoot.querySelector('.extra-dialog').dataset.count,
    );
    if (!Number.isInteger(extra) || extra < 1 || extra > 200) {
      document.querySelector('#modal-error').textContent = 'Допустимо от 1 до 200 бланков';
      return;
    }
    if (action === 'extra-print')
      return modal(
        'Печать дополнительных бланков',
        `<p>Напечатать ${extra} двусторонних бланков решений?<br>Формат A4, чёрно-белая печать, масштаб 100%.</p>`,
        button('Отмена', 'dismiss', 'white') +
          button('Напечатать', 'confirmed-extra', '', false, `data-count="${extra}"`),
      );
    return performPrint({ extra, download: true });
  }
  if (action === 'confirmed-extra') return performPrint({ extra: Number(target.dataset.count), download: false });
  if (action === 'download')
    return performPrint({ group: Number(target.dataset.id), download: true });
  if (action === 'print') {
    const group = state.groups.find((g) => g.id === Number(target.dataset.id));
    return modal(
      'Печать комплекта',
      `<p>Напечатать комплект «${esc(group.label)}»?<br>Участников: ${group.people_count}. Формат A4, двусторонняя чёрно-белая печать без масштабирования.</p>`,
      button('Отмена', 'dismiss', 'white') +
        button('Напечатать', 'confirmed-print', '', false, `data-id="${group.id}"`),
    );
  }
  if (action === 'confirmed-print') return performPrint({ group: Number(target.dataset.id), download: false });
  if (action === 'reset')
    return modal(
      'Сбросить сканирование',
      '<p>Удалить из очереди все отсканированные и неотправленные материалы этой работы?</p>',
      button('Отмена', 'dismiss', 'white') + button('Сбросить', 'confirmed-reset', 'red'),
    );
  if (action === 'confirmed-reset') {
    await call('reset');
    modalRoot.innerHTML = '';
    render();
    return;
  }
  if (action === 'disputes') return showVerification();
  if (action === 'confirm-verify') {
    target.disabled = true;
    try {
      const entries = [...document.querySelectorAll('.review-value')];
      const data = entries.length
        ? { edits: entries.map((input) => ({ field: input.dataset.field, value: input.value })) }
        : {
            type: document.querySelector('#verify-type').value,
            code: document.querySelector('#verify-code').value,
          };
      await call('verify', { stem: verifyPage.stem, ...data });
      showVerification();
      render();
    } catch (error) {
      document.querySelector('#modal-error').textContent = error.message;
      target.disabled = false;
    }
    return;
  }
  if (['scan', 'scan600', 'stopScan', 'submit', 'cancelPrint', 'exportHistory'].includes(action)) {
    target.disabled = true;
    const result = await call(action === 'scan600' ? 'scan' : action, action === 'scan600' ? { dpi: 600 } : {});
    if (result?.message) toast(result.message);
    render();
  }
}
document.addEventListener('click', (event) => {
  const target = event.target.closest('[data-action]');
  if (!target || target.disabled || target.dataset.action === 'login') return;
  handle(target.dataset.action, target).catch((error) => {
    target.disabled = false;
    toast(error.message, true);
    render();
  });
});
document.addEventListener('submit', async (event) => {
  if (event.target.id !== 'login') return;
  event.preventDefault();
  const form = event.target,
    data = new FormData(form);
  form.querySelector('button').disabled = true;
  try {
    await call('login', { login: data.get('login'), password: data.get('password') });
    render();
    await loadWorks();
  } catch (error) {
    document.querySelector('#login-error').textContent = error.message;
    form.querySelector('button').disabled = false;
  }
});
document.addEventListener('input', (event) => {
  if (event.target.id !== 'extra-count') return;
  const dialog = modalRoot.querySelector('.extra-dialog');
  dialog.querySelectorAll('.extra-presets .btn').forEach((button) => {
    const selected = !event.target.value.trim() && button.dataset.count === dialog.dataset.count;
    button.classList.toggle('btn-primary', selected);
    button.classList.toggle('btn-outline-primary', !selected);
  });
});
document.addEventListener('keydown', (event) => {
  if (event.key === 'Escape' && !tokenDialog) modalRoot.innerHTML = '';
  if (event.key !== 'Tab' || !modalRoot.firstChild) return;
  const controls = [...modalRoot.querySelectorAll('button:not(:disabled),input,select')];
  const first = controls[0],
    last = controls.at(-1);
  if (event.shiftKey && document.activeElement === first) {
    event.preventDefault();
    last.focus();
  }
  if (!event.shiftKey && document.activeElement === last) {
    event.preventDefault();
    first.focus();
  }
});
window.station.subscribe((value) => {
  if (state.authenticated && !value.authenticated) modalRoot.innerHTML = '';
  if (state.authenticated && !value.authenticated) {
    works = [];
    worksLoaded = false;
    worksAt = 0;
    protocolAt = 0;
  }
  state = value;
  if (page === 'bank-create' && !availableTokens().length) { page = 'banks'; Object.keys(bankDraft).forEach((key) => bankDraft[key] = ''); }
  if (['tokens', 'token-create'].includes(page) && !state.vault?.operator) page = 'banks';
  render();
});
window.showPreview = async (screen) => {
  const response = await call('initialize');
  state = response;
  tablePage = 0;
  works = (await call('works')).items;
  page = ['verify', 'extra'].includes(screen)
    ? screen === 'verify'
      ? 'scanning'
      : 'printing'
    : screen;
  modalRoot.innerHTML = '';
  render();
  if (screen === 'verify') {
    showVerification();
  }
  if (screen === 'extra') showExtra();
};
app.innerHTML = `${titlebar()}<div class="startup"><div class="spinner-border text-primary"></div><h2>Запуск программы...</h2></div>`;
call('initialize')
  .then(async () => {
    render();
    if (state.authenticated) await loadWorks();
  })
  .catch((error) => {
    app.innerHTML = `${titlebar()}<div class="startup"><h2>Не удалось запустить программу</h2><p>${esc(error.message)}</p></div>`;
  });

function availableTokens() {
  return (state.vault?.tokens || []).filter((token) => token.unlocked && !token.error);
}
function validBankDraft() {
  const tokens = availableTokens();
  return bankDraft.name.trim() && bankDraft.subject_id && Number(bankDraft.parallel) >= 1 && Number(bankDraft.parallel) <= 11 && Number.isInteger(Number(bankDraft.positions)) && Number(bankDraft.positions) >= 1 && Number(bankDraft.positions) <= 1000 && (tokens.length === 1 || tokens.some((token) => token.id === bankDraft.token_id));
}
function validTokenDraft() {
  return state.vault?.operator && tokenDraft.owner_id && state.vault.drives.some((drive) => drive.id === tokenDraft.drive_id && !drive.initialized);
}
function options(rows, selected, title = 'Выберите') {
  return '<option value="">' + title + '</option>' + rows.map((row) => '<option value="' + esc(row.id) + '" ' + (String(row.id) === String(selected) ? 'selected' : '') + '>' + esc(row.name) + '</option>').join('');
}
function vaultContent() {
  const vault = state.vault || { tokens: [], banks: [], registry: [], drives: [], employees: [], subjects: [] };
  if (page === 'bank-create') {
    const tokens = availableTokens();
    return `<section class="surface vault-form" id="bank-form"><div class="field"><label for="bank-name">Название банка</label><input id="bank-name" data-draft="name" class="form-control" maxlength="255" value="${esc(bankDraft.name)}" required></div><div class="field"><label for="bank-subject">Предмет</label><select class="form-control" id="bank-subject" data-draft="subject_id" required>${options(vault.subjects, bankDraft.subject_id)}</select></div><div class="field"><label for="bank-parallel">Параллель</label><select class="form-control" id="bank-parallel" data-draft="parallel" required>${options(Array.from({ length: 11 }, (_, i) => ({ id: i + 1, name: (i + 1) + ' класс' })), bankDraft.parallel)}</select></div><div class="field"><label for="bank-positions">Позиций в банке</label><input id="bank-positions" data-draft="positions" class="form-control" type="number" min="1" max="1000" step="1" value="${esc(bankDraft.positions)}" required></div>${tokens.length > 1 ? `<div class="field"><label for="bank-token">Токен</label><select class="form-control" id="bank-token" data-draft="token_id">${options(tokens.map((token) => ({ id: token.id, name: token.id })), bankDraft.token_id)}</select></div>` : ''}<p class="notice">Восстановление доступа пока не реализовано. При потере или повреждении токена доступ к банкам может быть утрачен навсегда.</p></section>`;
  }
  if (page === 'token-create') return `<section class="surface vault-form" id="token-form"><div class="field"><label for="token-drive">USB-флешка</label><select class="form-control" id="token-drive" data-token-draft="drive_id">${options(vault.drives.filter((drive) => !drive.initialized), tokenDraft.drive_id)}</select></div><div class="field"><label for="token-owner">Сотрудник</label><select class="form-control" id="token-owner" data-token-draft="owner_id">${options(vault.employees, tokenDraft.owner_id)}</select></div></section>`;
  if (page === 'tokens') {
    const statuses = { created: 'Создан', issued: 'Выдан', activated: 'Активирован', revoked: 'Отозван' };
    return `<section class="surface"><div class="table-scroll"><table class="table tokens-table"><thead class="bg-table-head"><tr><th>Идентификатор</th><th>Владелец</th><th>Создан</th><th>Создал</th><th>Активирован</th><th>Статус</th><th></th></tr></thead><tbody>${vault.registry.map((token) => `<tr><td class="token-identifier">${esc(token.id)}</td><td>${esc(token.owner)}</td><td>${date(token.created_at)}</td><td>${esc(token.creator)}</td><td>${token.activated_at ? date(token.activated_at) : '—'}</td><td>${esc(statuses[token.status] || token.status)}</td><td class="actions-cell"><div class="row-actions">${token.status === 'created' ? button('Выдан', 'manage-token', '', false, `data-id="${esc(token.id)}" data-operation="issued"`) : ''}${token.status !== 'revoked' ? button('Отозвать', 'manage-token', 'red', false, `data-id="${esc(token.id)}" data-operation="revoke"`) : ''}</div></td></tr>`).join('') || '<tr><td colspan="7" class="loading-row">Токенов пока нет</td></tr>'}</tbody></table></div></section>`;
  }
  if (!availableTokens().length) return '<section class="surface scan-surface"><div class="empty"><h2>Токен не подключён</h2></div></section>';
  const banks = [...new Map(vault.banks.map((bank) => [bank.id, bank])).values()];
  return `<section class="surface vault-enter"><div class="table-scroll"><table class="table banks-table"><thead class="bg-table-head"><tr><th>Название</th><th>Обновлено</th><th>Предмет</th><th>Параллель</th><th></th></tr></thead><tbody>${banks.map((bank) => `<tr><td class="name">${esc(bank.name)}</td><td>${date(bank.updated_at || bank.created_at)}</td><td>${esc(bank.subject)}</td><td>${esc(bank.parallel)} класс</td><td class="actions-cell">${button('Удалить', 'delete-bank', 'red', false, `data-id="${esc(bank.id)}"`)}</td></tr>`).join('') || '<tr><td colspan="5" class="loading-row">Банков пока нет</td></tr>'}</tbody></table></div><footer class="vault-token-actions">${availableTokens().map((token) => button('Заблокировать токен ' + token.id.slice(0, 8), 'lock-token', 'white', false, `data-id="${esc(token.id)}"`)).join('')}</footer></section>`;
}
function syncTokenDialog() {
  const vault = state.vault;
  if (vault?.mountError && !tokenNotices.has('mount:' + vault.mountError)) { tokenNotices.add('mount:' + vault.mountError); toast(vault.mountError, true); }
  for (const token of vault?.tokens || []) {
    const key = token.id + ':' + token.error;
    if (token.error && !tokenNotices.has(key)) { tokenNotices.add(key); toast(token.error, true); }
  }
  const pending = vault?.pending;
  if (!pending) {
    if (tokenDialog) modalRoot.innerHTML = '';
    tokenDialog = '';
    return;
  }
  if (tokenDialog === pending && modalRoot.querySelector('.token-dialog')) return;
  tokenDialog = pending;
  const token = vault.tokens.find((item) => item.id === pending);
  const first = token.status !== 'activated';
  const auth = !state.authenticated;
  const fields = auth
    ? '<div class="field"><label for="token-login">Логин сотрудника</label><input class="form-control" id="token-login" autocomplete="username"></div><div class="field"><label for="token-login-password">Пароль сотрудника</label><input class="form-control" id="token-login-password" type="password" autocomplete="current-password"></div>'
    : `<div class="field"><label for="token-password">${first ? 'Установите пароль токена' : 'Пароль токена'}</label><input class="form-control" id="token-password" type="password" maxlength="1024" autocomplete="${first ? 'new-password' : 'off'}"></div>${first ? '<div class="field"><label for="token-repeat">Повторите пароль</label><input class="form-control" id="token-repeat" type="password" maxlength="1024" autocomplete="new-password"></div><p class="password-rules">Не менее 8 символов, буквы и цифры. Специальные символы необязательны. Используйте длинный пароль или фразу; распространённые пароли не принимаются.</p><p class="notice">При потере токена восстановление доступа к банкам пока невозможно.</p>' : ''}`;
  modalRoot.innerHTML = `<div class="modal-overlay"><section class="station-dialog modal-content token-dialog" role="dialog" aria-modal="true" aria-labelledby="modal-title"><header class="modal-header"><h2 class="modal-title" id="modal-title">${auth ? 'Авторизация владельца токена' : first ? 'Активация токена' : 'Разблокировка токена'}</h2></header><div class="modal-body">${fields}<div class="error" id="modal-error" role="alert"></div></div><footer class="modal-footer">${button(auth ? 'Войти' : first ? 'Активировать' : 'Разблокировать', auth ? 'vault-login' : 'vault-unlock', '', !auth, `data-id="${esc(pending)}"`)}</footer></section></div>`;
  setTimeout(() => modalRoot.querySelector('input')?.focus(), 0);
}
async function handleVault(action, target) {
  if (action === 'new-bank') { page = 'bank-create'; Object.keys(bankDraft).forEach((key) => bankDraft[key] = ''); render(); return; }
  if (action === 'new-token') { page = 'token-create'; tokenDraft.drive_id = ''; tokenDraft.owner_id = ''; render(); return; }
  if (action === 'vault-login') {
    target.disabled = true;
    try {
      await call('login', { login: document.querySelector('#token-login').value, password: document.querySelector('#token-login-password').value });
      tokenDialog = ''; render();
    } catch (error) { document.querySelector('#modal-error').textContent = error.message; target.disabled = false; }
    return;
  }
  if (action === 'vault-unlock') {
    if (vaultBusy.has('unlock:' + target.dataset.id)) return;
    vaultBusy.add('unlock:' + target.dataset.id);
    target.disabled = true;
    const password = document.querySelector('#token-password').value;
    const repeat = document.querySelector('#token-repeat')?.value;
    try { await call('vaultUnlock', { token_id: target.dataset.id, password, repeat }); render(); }
    catch (error) { const field = document.querySelector('#modal-error'); if (field) field.textContent = error.message; target.disabled = false; }
    finally { vaultBusy.delete('unlock:' + target.dataset.id); }
    return;
  }
  if (action === 'create-bank' || action === 'create-token') {
    const key = action === 'create-bank' ? 'bank' : 'token';
    vaultBusy.add(key); render();
    try {
      let result;
      if (key === 'bank') result = await call('vaultCreateBank', { ...bankDraft, token_id: availableTokens().length === 1 ? availableTokens()[0].id : bankDraft.token_id, subject_id: Number(bankDraft.subject_id), parallel: Number(bankDraft.parallel), positions: Number(bankDraft.positions) });
      else await call('vaultCreateToken', { drive_id: tokenDraft.drive_id, owner_id: Number(tokenDraft.owner_id) });
      page = key === 'bank' ? 'banks' : 'tokens';
      toast(result?.queued ? result.message : key === 'bank' ? 'Банк создан' : 'Токен создан');
    } finally { vaultBusy.delete(key); render(); }
    return;
  }
  if (action === 'delete-bank') {
    const bank = state.vault.banks.find((item) => item.id === target.dataset.id);
    return modal('Удалить банк', '<p>Удалить банк «' + esc(bank.name) + '»?</p>', button('Отмена', 'dismiss', 'white') + button('Удалить', 'confirm-delete-bank', 'red', false, `data-id="${esc(bank.id)}"`));
  }
  if (action === 'manage-token') {
    const operation = target.dataset.operation;
    return modal(operation === 'revoke' ? 'Отозвать токен' : 'Выдать токен', '<p>' + (operation === 'revoke' ? 'Отозвать токен? Его банки останутся на сервере, работа с ними будет запрещена.' : 'Отметить токен выданным сотруднику?') + '</p>', button('Отмена', 'dismiss', 'white') + button(operation === 'revoke' ? 'Отозвать' : 'Выдан', 'confirm-manage-token', operation === 'revoke' ? 'red' : '', false, `data-id="${esc(target.dataset.id)}" data-operation="${operation}"`));
  }
  target.disabled = true;
  if (action === 'confirm-delete-bank') await call('vaultDeleteBank', { bank_id: target.dataset.id });
  if (action === 'confirm-manage-token') await call('vaultManage', { token_id: target.dataset.id, operation: target.dataset.operation });
  if (action === 'lock-token') await call('vaultLock', { token_id: target.dataset.id });
  if (!tokenDialog) modalRoot.innerHTML = '';
  render();
}
document.addEventListener('input', (event) => {
  if (event.target.dataset.draft) bankDraft[event.target.dataset.draft] = event.target.value;
  if (event.target.dataset.tokenDraft) tokenDraft[event.target.dataset.tokenDraft] = event.target.value;
  const createBank = document.querySelector('[data-action="create-bank"]');
  if (createBank) createBank.disabled = !validBankDraft() || vaultBusy.has('bank');
  const createToken = document.querySelector('[data-action="create-token"]');
  if (createToken) createToken.disabled = !validTokenDraft() || vaultBusy.has('token');
  const unlock = document.querySelector('[data-action="vault-unlock"]');
  if (unlock) {
    const password = document.querySelector('#token-password').value;
    const repeat = document.querySelector('#token-repeat');
    unlock.disabled = vaultBusy.has('unlock:' + unlock.dataset.id) || (repeat ? [...password].length < 8 || !/\p{L}/u.test(password) || !/[0-9]/.test(password) || password !== repeat.value : !password);
  }
});
