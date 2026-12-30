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
let page = 'works',
  works = [],
  nextWorks = null,
  workOffset = 0,
  tablePage = 0,
  loadingWorks = false,
  busy = false;
const icons = {
  works:
    '<rect x="4" y="6" width="16" height="15" rx="2"/><path d="M9 6V3h6v3M4 11h16M9 11v3h6v-3"/>',
  scan: '<path d="M5 10 7 3h10l2 7M7 10V6h10v4"/><rect x="3" y="10" width="18" height="10" rx="2"/><path d="M6 17h1M10 17h8"/>',
  print: '<path d="M7 8V3h10v5M7 17H4V9h16v8h-3"/><path d="M7 14h10v7H7zM17 11h.01"/>',
  history: '<path d="M4 10a8 8 0 1 1 1 8M4 4v6h6M12 7v5l3 2"/>',
  close: '<path d="m6 6 12 12M6 18 18 6"/>',
  minimize: '<path d="M5 12h14"/>',
  logout: '<path d="M10 4H4v16h6M13 8l4 4-4 4M8 12h12"/>',
  right: '<path d="m9 6 6 6-6 6"/>',
  left: '<path d="m15 6-6 6 6 6"/>',
  empty:
    '<rect x="6" y="3" width="14" height="18" rx="2"/><path d="M6 7H3v14a2 2 0 0 0 2 2h11M10 8h6M10 12h6M10 16h4"/>',
  download: '<path d="M12 3v12m-5-5 5 5 5-5M4 17v4h16v-4"/>',
  check: '<path d="m5 12 4 4L19 6"/>',
  warning: '<path d="m12 3 10 18H2zM12 9v5M12 17v.1"/>',
  reset: '<path d="M4 10a8 8 0 1 1 1 8M4 4v6h6"/>',
  plus: '<path d="M12 5v14M5 12h14"/>',
};
const icon = (name) =>
  `<svg viewBox="0 0 24 24" aria-hidden="true">${icons[name] || icons.works}</svg>`;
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
        hour: '2-digit',
        minute: '2-digit',
      })
    : 'Не печатали';
const button = (text, action, style = '', disabled = false, extra = '') =>
  `<button class="btn ${style}" data-action="${action}" ${disabled ? 'disabled' : ''} ${extra}>${text}</button>`;

async function call(action, data = {}) {
  const response = await window.station.call(action, data);
  if (!response.ok) throw new Error(response.error);
  if (response.result?.initialized !== undefined) state = response.result;
  return response.result;
}
function toast(message, error = false) {
  const element = document.createElement('div');
  element.className = `toast${error ? ' failure' : ''}`;
  element.textContent = message;
  document.querySelector('#toasts').append(element);
  setTimeout(() => element.remove(), 6500);
}
function unavailable(kind) {
  if (state.selected && !state.equipment[kind]) return 'Проверяется подключение оборудования';
  if (!state.selected) return 'Сначала выберите работу';
  if (!state.equipment[kind]?.selected)
    return state.equipment[kind]?.status === 'multiple'
      ? 'Подключите одно подходящее устройство'
      : kind === 'scanner'
        ? 'Совместимый сканер не найден'
        : 'Принтер не найден';
  return '';
}
function titlebar() {
  return `<div class="titlebar"><img src="assets/icon.svg" alt=""><span>DE Станция</span><div class="window-actions"><button data-action="minimize" aria-label="Свернуть">${icon('minimize')}</button><button data-action="close" aria-label="Закрыть">${icon('close')}</button></div></div>`;
}
function navItem(id, title, symbol, reason = '') {
  return `<div class="nav-wrap"><button data-action="nav" data-page="${id}" class="${page === id ? 'active' : ''}" ${reason ? 'disabled' : ''}>${icon(symbol)}<span>${title}</span>${reason ? '<span class="nav-alert">!</span>' : ''}</button>${reason ? `<span class="tooltip" role="tooltip">${reason}</span>` : ''}</div>`;
}
let renderedPage = '';
function render() {
  const preserve = renderedPage === page;
  const gridScroll = preserve ? document.querySelector('.scan-grid')?.scrollTop || 0 : 0;
  const tableScroll = preserve ? document.querySelector('.table-scroll')?.scrollTop || 0 : 0;
  if (!state.initialized) return;
  if (!state.authenticated) {
    app.innerHTML = `${titlebar()}<main class="login-page"><form class="login-card" id="login"><div class="login-brand"><img src="assets/icon.svg" alt=""><div><h1>DE Станция</h1><small>Работа с экзаменационными бланками</small></div></div><div class="field"><label for="login-name">Логин</label><input id="login-name" name="login" autocomplete="username" required autofocus></div><div class="field"><label for="login-password">Пароль</label><input id="login-password" name="password" type="password" autocomplete="current-password" required></div><div class="error" id="login-error" role="alert"></div>${button('Войти', 'login', '', busy)}<div class="login-note">Учётная запись Digital Examen<br>Авторизация действует 14 дней</div></form></main>`;
    return;
  }
  if (!state.selected && ['scanning', 'printing'].includes(page)) page = 'works';
  const scanner = state.equipment.scanner,
    printer = state.equipment.printer;
  app.innerHTML = `${titlebar()}<div class="layout"><aside class="sidebar"><div class="brand"><img src="assets/icon.svg" alt=""><div><strong>DE Станция</strong><small>Экзаменационные материалы</small></div></div><div class="nav-label">РАБОЧЕЕ МЕСТО</div><nav class="nav">${navItem('works', 'Работа', 'works')}${navItem('scanning', 'Сканирование', 'scan', unavailable('scanner'))}${navItem('printing', 'Печать', 'print', unavailable('printer'))}${navItem('history', 'История', 'history')}</nav><div class="sidebar-bottom"><div class="equipment"><div class="equipment-title">ОБОРУДОВАНИЕ</div><div class="device" title="${esc(scanner?.selected || '')}">${icon('scan')}<span>${scanner?.selected ? 'Сканер подключён' : scanner ? 'Сканер не найден' : 'Поиск сканера...'}</span><span class="dot ${scanner?.selected ? 'ready' : ''}"></span></div><div class="device" title="${esc(printer?.selected || '')}">${icon('print')}<span>${printer?.selected ? 'Принтер подключён' : printer ? 'Принтер не найден' : 'Поиск принтера...'}</span><span class="dot ${printer?.selected ? 'ready' : ''}"></span></div></div><div class="user"><span class="avatar">${esc((state.user || 'ОП').slice(0, 2).toUpperCase())}</span><div><strong>${esc(state.user || 'Оператор')}</strong><small>Digital Examen</small></div><button data-action="logout" title="Выйти" aria-label="Выйти">${icon('logout')}</button></div></div></aside><main class="main"><div class="topbar"><span class="eyebrow">ТЕКУЩАЯ РАБОТА</span><span class="current-work">${state.selected ? icon('works') + esc(state.selected.title) : 'Не выбрана'}</span>${preview ? '<span class="preview-label">Пример интерфейса</span>' : ''}<span class="clock">${new Date().toLocaleDateString('ru-RU', { day: 'numeric', month: 'long', year: 'numeric' })}</span></div>${pageHeader()}<div class="page-body">${content()}</div></main></div>`;
  const grid = document.querySelector('.scan-grid');
  const table = document.querySelector('.table-scroll');
  if (grid) grid.scrollTop = gridScroll;
  if (table) table.scrollTop = tableScroll;
  renderedPage = page;
}
function pageHeader() {
  let title = 'Выбор работы',
    actions = '';
  const locked = state.scanning || state.processing;
  if (page === 'scanning') {
    title = 'Сканирование материалов';
    actions = `<div class="actions scan-actions">${button('Сбросить', 'reset', 'white', locked || !state.scan.pages.length)}${button(`Спорные (${state.scan.disputes})`, 'disputes', '', locked || !state.scan.disputes)}${button(state.scanning ? 'Отменить' : 'Сканировать', state.scanning ? 'stopScan' : 'scan', state.scanning ? 'red' : '', state.processing || (!state.scanning && Boolean(unavailable('scanner'))) || (!state.scanning && state.memoryAvailable !== undefined && state.memoryAvailable < 384 * 1024 * 1024))}${button('Отправить', 'submit', 'green', locked || !state.scan.ready || state.scan.disputes > 0)}</div>`;
  }
  if (page === 'printing') {
    title = 'Печать бланков';
    actions =
      state.printing?.key === 'extra'
        ? button('Отменить', 'cancelPrint', 'red extra-action')
        : button(
            'Дополнительные бланки',
            'extra',
            'extra-action',
            Boolean(state.printing) || Boolean(unavailable('printer')),
          );
  }
  if (page === 'history') {
    title = 'Логи событий';
    actions = button(icon('download') + 'Скачать', 'exportHistory');
  }
  return `<header class="page-header"><h1>${title}</h1>${actions}</header>`;
}
function pagination(count, server = false) {
  const current = server ? workOffset / 12 : tablePage,
    hasNext = server ? nextWorks !== null : (tablePage + 1) * 9 < count;
  return `<footer class="pagination"><span class="page-info">${count ? `${current * (server ? 12 : 9) + 1}–${server ? workOffset + works.length : Math.min(count, (current + 1) * 9)}` : '0'}${server ? '' : ` из ${count}`}</span><button data-action="prev" aria-label="Предыдущая страница" ${current === 0 ? 'disabled' : ''}>${icon('left')}</button><button class="current" aria-current="page">${current + 1}</button><button data-action="next" aria-label="Следующая страница" ${hasNext ? '' : 'disabled'}>${icon('right')}</button></footer>`;
}
function content() {
  if (page === 'works')
    return `<section class="surface"><div class="table-scroll"><table><thead><tr><th>Название</th><th>Предмет</th><th>Создал</th><th></th></tr></thead><tbody>${loadingWorks ? '<tr><td colspan="4" class="loading-row">Загрузка работ...</td></tr>' : works.length ? works.map((work) => `<tr class="${state.selected?.id === work.id ? 'chosen' : ''}"><td class="name">${esc(work.title)}</td><td><span class="subject">${esc(work.subject_name || 'Не указан')}</span></td><td>${esc(work.creator_name || 'Не указан')}</td><td class="actions-cell">${state.selected?.id === work.id ? button(icon('check') + 'Выбрана', '', 'selected', true) : button(state.selected ? 'Переключить' : 'Выбрать', 'select', '', busy || state.scanning || state.processing || Boolean(state.printing), `data-id="${work.id}"`)}</td></tr>`).join('') : '<tr><td colspan="4" class="loading-row">Нет доступных работ</td></tr>'}</tbody></table></div>${pagination(works.length, true)}</section>`;
  if (page === 'scanning')
    return `<section class="surface scan-surface">${state.scan.recovery || state.scan.notice ? `<div class="notice">${esc(state.scan.recovery || state.scan.notice)}</div>` : ''}${state.scan.pages.length ? `<div class="scan-grid">${state.scan.pages.map((p) => `<article class="scan-card ${p.disputed ? 'disputed' : ''}"><div class="scan-image">${p.demo && !p.demoImage ? demoSheet() : `<img src="${p.demoImage || p.image}" alt="Бланк ${esc(p.code)}" loading="lazy" decoding="async">`}</div>${p.disputed ? '<span class="scan-tag">Проверить</span>' : ''}<div class="scan-code">${esc(p.code || 'Номер не прочитан')}</div></article>`).join('')}</div>` : `<div class="empty">${icon('empty')}<h2>Нет изображений</h2><p>Поместите бланки в податчик и нажмите «Сканировать»</p></div>`}<footer class="scan-footer"><span>Бланков: ${state.scan.pages.length}</span><span>Спорных: ${state.scan.disputes}</span><span class="running">${state.scanning ? '<span class="spinner small"></span> Сканирование' : state.processing ? 'Обработка материалов...' : 'Duplex, 300 DPI'}</span></footer></section>`;
  if (page === 'printing')
    return `<section class="surface"><div class="table-scroll"><table><thead><tr><th>${state.groups.some((g) => g.kind === 'room') ? 'Аудитория' : 'Класс'}</th><th>Человек</th><th>Последняя печать</th><th></th></tr></thead><tbody>${
      state.groups.length
        ? state.groups
            .slice(tablePage * 9, (tablePage + 1) * 9)
            .map((group) => {
              const active = state.printing?.key === String(group.id);
              return `<tr><td class="name">${esc(group.label)}</td><td>${group.people_count ?? 0}</td><td class="${group.last_printed_at ? '' : 'muted'}">${date(group.last_printed_at)}</td><td class="actions-cell"><div class="row-actions">${button('Скачать', 'download', 'white', Boolean(state.printing), `data-id="${group.id}"`)}${active ? button('Отменить', 'cancelPrint', 'red') : button('Печать', 'print', '', Boolean(state.printing) || group.status !== 'ready', `data-id="${group.id}"`)}</div></td></tr>`;
            })
            .join('')
        : '<tr><td colspan="4" class="loading-row">В этой работе нет комплектов</td></tr>'
    }</tbody></table></div>${pagination(state.groups.length)}</section>`;
  if (page === 'history')
    return `<section class="surface"><div class="table-scroll"><table><thead><tr><th>Событие</th><th>Дата-время</th></tr></thead><tbody>${
      state.history
        .slice(tablePage * 9, (tablePage + 1) * 9)
        .map(
          (event) =>
            `<tr><td><span class="history-event"><span class="event-icon ${event.event.includes('Ошибка') ? 'error-icon' : ''}">${icon(event.event.includes('Ошибка') ? 'warning' : event.event.includes('Печат') ? 'print' : event.event.includes('Скан') ? 'scan' : 'history')}</span>${esc(event.event === 'Ошибка' ? 'Ошибка: ' + event.details.replace(/^\w+: /, '') : event.event)}</span></td><td class="history-time">${date(event.time)}</td></tr>`,
        )
        .join('') || '<tr><td colspan="2" class="loading-row">Событий пока нет</td></tr>'
    }</tbody></table></div>${pagination(state.history.length)}</section>`;
  return '';
}
function demoSheet() {
  return '<div class="demo-sheet"><div class="sheet-qr"></div><h4>ШКОЛА № 1580</h4><h4>БЛАНК РЕШЕНИЙ</h4><div class="sheet-line"></div><div class="sheet-bar"></div><div class="sheet-grid"></div></div>';
}
function modal(title, body, footer, wide = false) {
  modalRoot.innerHTML = `<div class="modal-overlay"><section class="modal ${wide ? 'wide' : ''}" role="dialog" aria-modal="true" aria-labelledby="modal-title"><header class="modal-head"><h2 id="modal-title">${title}</h2><button data-action="dismiss" aria-label="Закрыть">${icon('close')}</button></header><div class="modal-body">${body}<div class="error" id="modal-error" role="alert"></div></div><footer class="modal-footer">${footer}</footer></section></div>`;
  setTimeout(() => modalRoot.querySelector('input,select,button')?.focus(), 0);
}
function showExtra() {
  modal(
    'Дополнительные бланки',
    '<p>Укажите количество двусторонних бланков решений. Для каждого будет выдан новый номер.</p><div class="count-control"><button data-action="decrement" aria-label="Уменьшить">−</button><input id="extra-count" type="number" min="1" max="200" value="5" aria-label="Количество бланков"><button data-action="increment" aria-label="Увеличить">+</button></div><p class="verify-help">От 1 до 200 бланков</p>',
    button('Отмена', 'dismiss', 'white') +
      button('Скачать', 'extra-download', 'white') +
      button('Печать', 'extra-print'),
  );
}
let verifyPage;
function showVerification() {
  verifyPage = state.scan.pages.find((p) => p.disputed);
  if (!verifyPage) {
    modalRoot.innerHTML = '';
    toast('Все спорные бланки обработаны');
    return;
  }
  const fields = Object.entries(verifyPage.fields || {})
    .flatMap(([name, cells]) => cells.map((cell, index) => ({ name, index, cell })))
    .filter(
      ({ cell }) =>
        cell.disagreement ||
        (Math.max(0, ...Object.values(cell.probs || {})) < 0.98 && !cell.empty),
    );
  const fieldOptions = fields
    .map(
      (f) =>
        `<option value="${esc(JSON.stringify({ field: f.name, index: f.index }))}">${esc(fieldName(f.name))}: ячейка ${f.index + 1}</option>`,
    )
    .join('');
  modal(
    'Проверка спорных бланков',
    `<div class="verify-layout"><div><div class="section-caption">ИСХОДНОЕ ИЗОБРАЖЕНИЕ</div><div class="original">${verifyPage.demo && !verifyPage.demoImage ? demoSheet() : `<img src="${verifyPage.demoImage || verifyPage.original}" alt="Исходный скан">`}</div></div><div><div class="section-caption">РАСПОЗНАВАНИЕ</div><div class="verify-counter">Осталось проверить: ${state.scan.disputes}</div><div class="field"><label for="verify-field">Поле</label><select id="verify-field"><option value="identity">Номер и тип бланка</option>${fieldOptions}</select></div><div id="verify-inputs">${identityInputs()}</div><div id="probabilities"></div><p class="verify-help">Исправьте значение по исходному изображению и подтвердите. Номер проверяется по списку бланков работы.</p></div></div>`,
    button('Закрыть', 'dismiss', 'white') + button('Подтвердить', 'confirm-verify'),
    true,
  );
  updateProbabilities();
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
  return `<div class="field"><label for="verify-code">Номер бланка</label><input id="verify-code" value="${esc(verifyPage.code)}" inputmode="numeric" maxlength="13"></div><div class="field"><label for="verify-type">Тип бланка</label><input id="verify-type" value="${esc(verifyPage.type || 'blan1')}" maxlength="5"></div>`;
}
function updateProbabilities() {
  const select = document.querySelector('#verify-field');
  if (!select) return;
  let probs = {};
  if (select.value !== 'identity') {
    const { field, index } = JSON.parse(select.value);
    probs = verifyPage.fields[field][index].probs || {};
  }
  document.querySelector('#probabilities').innerHTML = `<div class="probabilities">${Object.entries(
    probs,
  )
    .sort((a, b) => b[1] - a[1])
    .slice(0, 5)
    .map(
      ([value, chance], i) =>
        `<div class="probability ${i === 0 ? 'first' : ''}"><strong>${esc(value)}</strong><small>${(chance * 100).toFixed(1)}%</small></div>`,
    )
    .join('')}</div>`;
}
async function loadWorks() {
  loadingWorks = true;
  render();
  try {
    const result = await call('works', { offset: workOffset });
    works = result.items;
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
  if (action === 'dismiss') {
    modalRoot.innerHTML = '';
    return;
  }
  if (action === 'nav') {
    page = target.dataset.page;
    tablePage = 0;
    render();
    if (page === 'works') await loadWorks();
    if (page === 'printing') {
      try {
        await call('select', { work: state.selected });
        render();
      } catch (error) {
        toast(error.message, true);
      }
    }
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
    busy = true;
    render();
    try {
      await call('select', { work: works.find((w) => w.id === target.dataset.id) });
    } finally {
      busy = false;
      render();
    }
    return;
  }
  if (action === 'extra') return showExtra();
  if (action === 'increment' || action === 'decrement') {
    const input = document.querySelector('#extra-count');
    input.value = Math.max(
      1,
      Math.min(200, Number(input.value) + (action === 'increment' ? 1 : -1)),
    );
    return;
  }
  if (action === 'extra-download' || action === 'extra-print') {
    const extra = Number(document.querySelector('#extra-count').value);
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
  if (action === 'confirmed-extra') return performPrint({ extra: Number(target.dataset.count) });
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
  if (action === 'confirmed-print') return performPrint({ group: Number(target.dataset.id) });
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
      const field = document.querySelector('#verify-field').value;
      const data =
        field === 'identity'
          ? {
              type: document.querySelector('#verify-type').value,
              code: document.querySelector('#verify-code').value,
            }
          : { ...JSON.parse(field), value: document.querySelector('#verify-value').value };
      await call('verify', { stem: verifyPage.stem, ...data });
      showVerification();
      render();
    } catch (error) {
      document.querySelector('#modal-error').textContent = error.message;
      target.disabled = false;
    }
    return;
  }
  if (action === 'logout')
    return modal(
      'Выйти из программы',
      '<p>Авторизация и выбор работы будут сброшены. Неотправленные сканы сохранятся на компьютере.</p>',
      button('Отмена', 'dismiss', 'white') + button('Выйти', 'confirmed-logout'),
    );
  if (action === 'confirmed-logout') {
    await call('logout');
    modalRoot.innerHTML = '';
    render();
    return;
  }
  if (['scan', 'stopScan', 'submit', 'cancelPrint', 'exportHistory'].includes(action)) {
    target.disabled = true;
    const result = await call(action);
    if (result?.message) toast(result.message);
    render();
  }
}
document.addEventListener('click', (event) => {
  const target = event.target.closest('[data-action]');
  if (!target || target.disabled || target.dataset.action === 'login') return;
  handle(target.dataset.action, target).catch((error) => {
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
document.addEventListener('change', (event) => {
  if (event.target.id !== 'verify-field') return;
  document.querySelector('#verify-inputs').innerHTML =
    event.target.value === 'identity'
      ? identityInputs()
      : '<div class="field"><label for="verify-value">Верное значение</label><input id="verify-value" maxlength="1" autocomplete="off"></div>';
  updateProbabilities();
});
document.addEventListener('keydown', (event) => {
  if (event.key === 'Escape') modalRoot.innerHTML = '';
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
  state = value;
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
    document.querySelector('#verify-field').selectedIndex = 1;
    document.querySelector('#verify-field').dispatchEvent(new Event('change', { bubbles: true }));
  }
  if (screen === 'extra') showExtra();
};
app.innerHTML = `${titlebar()}<div class="startup"><div class="spinner"></div><h2>Запуск программы...</h2></div>`;
call('initialize')
  .then(async () => {
    render();
    if (state.authenticated) await loadWorks();
  })
  .catch((error) => {
    app.innerHTML = `${titlebar()}<div class="startup"><h2>Не удалось запустить программу</h2><p>${esc(error.message)}</p></div>`;
  });
