const { test } = require('node:test');
const assert = require('node:assert/strict');
const { scanView, shortName, allowedWork } = require('../model.cjs');
const { qrHex, eanCode } = require('../pdf.cjs');

test('распознавание исключает посторонние листы и блокирует спорные', () => {
  const manifest = {
    ready: false,
    pages: [
      { stem: 'blank', blank: true },
      { stem: 'photo', identity: { type: '' } },
      { stem: 'known', identity: { type: 'blan1', code: '1234567890128' } },
      {
        stem: 'uncertain',
        identity: {},
        alignment: { matched: 4 },
        problem: 'unreadable_identity',
      },
    ],
  };
  const view = scanView(manifest);
  assert.deepEqual(
    view.pages.map((p) => p.stem),
    ['known', 'uncertain'],
  );
  assert.equal(view.disputes, 1);
  assert.equal(view.ready, false);
});
test('проблемы связывания подсвечивают соответствующие страницы', () => {
  const view = scanView({
    ready: false,
    pages: [
      { stem: 'one', identity: { type: 'blan1', code: '123' } },
      { stem: 'two', identity: { type: 'blan2', code: '456' } },
    ],
    linking: { problems: [{ code: '456', reason: 'chain_incomplete' }] },
  });
  assert.equal(view.disputes, 1);
  assert.equal(view.pages[1].disputed, true);
});
test('пустая очередь не готова к отправке', () =>
  assert.equal(scanView({ ready: true }).ready, false));
test('600 dpi предлагается при повреждении кодов и нецентрованных листах', () => {
  const page = { stem: 'good', image: '/scan.png', identity: { type: 'blan1', code: '1234567890128', work: 'work', source: 'qr', barcodes: ['1234567890128'] } };
  assert.equal(scanView({ ready: true, pages: [page] }).retry600, false);
  assert.equal(scanView({ ready: true, pages: [{ ...page, identity: { ...page.identity, source: 'barcode+backend' } }] }).damaged, 1);
  assert.equal(scanView({ unrecognized_pages: 2 }).retry600, true);
  const unknown = scanView({ pages: [{ stem: 'unknown', not_form: true, problem: 'unreadable_identity', identity: {} }] });
  assert.equal(unknown.pages.length, 1);
  assert.equal(unknown.retry600, true);
  assert.equal(scanView({ pages: [{ ...page, superseded_by: 'new' }, { ...page, stem: 'new' }] }).pages.length, 1);
});

test('частичная отправка учитывает только подтверждённые страницы и выключает 600 dpi', async () => {
  const fs = require('node:fs/promises');
  const path = require('node:path');
  const os = require('node:os');
  const { Controller } = require('../controller.cjs');
  const { atomicJson } = require('../model.cjs');
  const root = await fs.mkdtemp(path.join(os.tmpdir(), 'de-partial-'));
  const controller = new Controller(root, root, () => {});
  const id = '12345678-1234-4234-8234-123456789abc';
  controller.state.selected = { id, title: 'Проверка' };
  controller.session = root;
  controller.settings.retry600Used = { [id]: true };
  const sent = { stem: 'sent', identity: { type: 'blan1', code: '123' } };
  const kept = { stem: 'kept', identity: { type: 'blan1', code: '456' }, problem: 'unreadable_identity' };
  const manifest = { pages: [sent, kept], linking: { chains: [{ title: '123' }, { title: '456' }] } };
  await atomicJson(path.join(root, 'output/session.json'), manifest);
  controller.state.scan = { pages: [sent, kept], ready: false, disputes: 1, retry600: true };
  let recorded;
  controller.rememberSubmission = async (value) => { recorded = value; };
  controller.run = async () => {
    await atomicJson(path.join(root, 'output/session.json'), { pages: [kept] });
    return { status: 'partial' };
  };
  try {
    await controller.submit();
    assert.deepEqual(recorded.pages.map((page) => page.stem), ['sent']);
    assert.deepEqual(recorded.linking.chains, [{ title: '123' }]);
    assert.equal(controller.state.scan.pages[0].stem, 'kept');
    assert.equal(controller.state.scan.retry600, false);
    assert.equal(controller.state.processing, false);
    controller.state.authenticated = true;
    controller.state.equipment.scanner = { selected: 'test', supports600: false };
    await assert.rejects(controller.scan({ dpi: 600 }), /недоступно/);
  } finally {
    await controller.close();
    await fs.rm(root, { recursive: true, force: true });
  }
});
test('ФИО и идентификатор работы', () => {
  assert.equal(
    shortName({ last_name: 'Иванов', first_name: 'Иван', middle_name: 'Иванович' }),
    'Иванов И. И.',
  );
  assert.throws(() => allowedWork('../auth.json'));
  assert.equal(
    allowedWork('12345678-1234-4234-8234-123456789abc'),
    '12345678-1234-4234-8234-123456789abc',
  );
});
test('QR точно повторяет бинарный протокол сервера', () => {
  const hex = qrHex('12345678-1234-4234-8234-123456789abc', '1234567890128', 'blan1');
  const bytes = Buffer.from(hex, 'hex');
  assert.equal(bytes.length, 32);
  assert.equal(bytes[0], 1);
  assert.equal(bytes.subarray(1, 6).toString(), 'blan1');
  assert.equal(bytes.readBigUInt64BE(6), 1234567890128n);
  assert.equal(bytes.subarray(14, 30).toString('hex'), '12345678123442348234123456789abc');
  assert.equal(eanCode('1234567890128'), '1234567890128');
});

test('выбор работы сохраняется атомарно при параллельных записях', async () => {
  const fs = require('node:fs/promises');
  const os = require('node:os');
  const path = require('node:path');
  const { atomicJson, readJson } = require('../model.cjs');
  const folder = await fs.mkdtemp(path.join(os.tmpdir(), 'de-station-test-'));
  try {
    const file = path.join(folder, 'settings.json');
    await Promise.all([
      atomicJson(file, { selected: 'first' }),
      atomicJson(file, { selected: 'second' }),
    ]);
    assert.deepEqual(await readJson(file), { selected: 'second' });
    assert.equal((await fs.stat(file)).mode & 0o777, 0o600);
    assert.deepEqual(await fs.readdir(folder), ['settings.json']);
  } finally {
    await fs.rm(folder, { recursive: true, force: true });
  }
});

test('повторный запуск и отмена во время подготовки сканирования', async () => {
  const fs = require('node:fs/promises');
  const os = require('node:os');
  const path = require('node:path');
  const { Controller } = require('../controller.cjs');
  const folder = await fs.mkdtemp(path.join(os.tmpdir(), 'de-station-test-'));
  const controller = new Controller(folder, folder, () => {});
  let release;
  controller.refresh = () =>
    new Promise((resolve) => {
      release = resolve;
    });
  controller.run = async () => ({});
  controller.state.authenticated = true;
  controller.state.selected = { id: '12345678-1234-4234-8234-123456789abc', title: 'Проверка' };
  controller.state.equipment.scanner = { selected: 'test' };
  try {
    const starting = controller.scan();
    await assert.rejects(controller.scan(), /уже выполняется/);
    await controller.stopScan();
    release({});
    await starting;
    assert.equal(controller.state.scanning, false);
    assert.equal(controller.scanningTask, undefined);
  } finally {
    await controller.close();
    await fs.rm(folder, { recursive: true, force: true });
  }
});

test('перезапуск после квитанции открывает новую очередь', async () => {
  const fs = require('node:fs/promises');
  const os = require('node:os');
  const path = require('node:path');
  const { Controller } = require('../controller.cjs');
  const { atomicJson } = require('../model.cjs');
  const folder = await fs.mkdtemp(path.join(os.tmpdir(), 'de-station-test-'));
  const controller = new Controller(folder, folder, () => {});
  const id = '12345678-1234-4234-8234-123456789abc';
  const previous = path.join(folder, 'previous');
  try {
    await atomicJson(path.join(previous, 'output/attempt.json'), { status: 'delivered' });
    controller.state.selected = { id };
    controller.settings.sessions = { [id]: previous };
    await controller.restoreScan();
    assert.equal(controller.session, null);
    assert.equal(controller.settings.sessions[id], undefined);
    assert.equal(controller.state.selected.id, id);
  } finally {
    await controller.close();
    await fs.rm(folder, { recursive: true, force: true });
  }
});

test('фрагмент поля использует геометрию выровненного скана', () => {
  const { fieldBounds } = require('../model.cjs');
  const geometry = {
    ref_width: 100,
    ref_height: 100,
    cell_width: 20,
    cell_height: 10,
    cell_margin_fraction: 0,
    blan1: {
      next: [
        [20, 30],
        [40, 30],
      ],
    },
  };
  assert.deepEqual(fieldBounds(geometry, 'blan1', 'next'), { x: 6, y: 21, width: 48, height: 18 });
  assert.equal(fieldBounds(geometry, 'missing', 'next'), null);
  assert.equal(fieldBounds(geometry, 'blan1', 'absent'), null);
  assert.equal(fieldBounds({ ...geometry, blan1: { next: [[NaN, 30]] } }, 'blan1', 'next'), null);
});

test('проверка полей отклоняет весь неверный набор до исправлений', async () => {
  const { Controller } = require('../controller.cjs');
  const controller = new Controller('/tmp/station-review-test', '/tmp', () => {});
  controller.session = '/tmp/station-review-test/session';
  controller.images.set('page', { fields: { next: Array(13).fill({}) } });
  let calls = 0;
  controller.run = async () => {
    calls++;
  };
  await assert.rejects(
    controller.verify({
      stem: 'page',
      edits: [
        { field: 'next', value: '1234567890123' },
        { field: 'next', value: 'bad' },
      ],
    }),
    /количество цифр/,
  );
  assert.equal(calls, 0);
  await assert.rejects(controller.verify({ stem: 'page', edits: [{ field: 'next', value: '0000000000000' }] }), /ids.json/);
  assert.equal(calls, 0);
  controller.loadScan = async () => {};
  controller.log = async () => {};
  await controller.verify({ stem: 'page', edits: [{ field: 'next', value: '' }] });
  assert.equal(calls, 1);
  assert.equal(controller.state.processing, false);
});

test('скачивание тестового комплекта доступно без работы и принтера', async () => {
  const fs = require('node:fs/promises');
  const os = require('node:os');
  const path = require('node:path');
  const { Controller } = require('../controller.cjs');
  const folder = await fs.mkdtemp(path.join(os.tmpdir(), 'station-trial-'));
  try {
    const controller = new Controller(folder, path.join(folder, 'downloads'), () => {});
    const cached = path.join(folder, 'ready.pdf');
    await fs.writeFile(cached, Buffer.from('%PDF-test'));
    controller.state.trials[0].ready = true;
    controller.trialFiles = new Map([[0, cached]]);
    controller.request = async () => {
      throw new Error('Готовый бланк должен браться из локального кеша');
    };
    controller.run = async () => {
      throw new Error('Печать вызываться не должна');
    };
    const result = await controller.print({ trial: 0, download: true });
    assert.match(result.message, /Загрузки/);
    assert.equal((await fs.readdir(path.join(folder, 'downloads'))).length, 1);
    await assert.rejects(controller.print({ trial: 0 }), /Подключите принтер/);
  } finally {
    await fs.rm(folder, { recursive: true, force: true });
  }
});

test('локальный протокол объединяет подтверждения без двойного подсчёта', () => {
  const { Controller } = require('../controller.cjs');
  const controller = new Controller('/tmp', '/tmp', () => {});
  controller.settings.protocolReceipts = {
    work: [{ rows: [{ id: 1, titles: ['title'], codes: { title: 'tit3a', blank: 'blan1' } }] }],
  };
  const result = {
    work_id: 'work',
    rows: [
      {
        id: 1,
        received: 0,
        received_codes: [],
        scanned_codes: [],
        blanks: 0,
        registration: 0,
        extra: 0,
        materials: 0,
      },
    ],
  };
  assert.deepEqual(
    Object.fromEntries(
      ['received', 'blanks', 'registration', 'extra'].map((key) => [
        key,
        controller.mergeProtocol(result).rows[0][key],
      ]),
    ),
    { received: 1, blanks: 2, registration: 1, extra: 1 },
  );
  result.rows[0] = {
    ...result.rows[0],
    received: 1,
    received_codes: ['title'],
    scanned_codes: ['title', 'blank'],
    blanks: 2,
    registration: 1,
    extra: 1,
  };
  assert.equal(controller.mergeProtocol(result).rows[0].blanks, 2);
  assert.equal(controller.mergeProtocol(result).rows[0].extra, 1);
});

test('обновление комплектов не сбрасывает очередь сканирования', async () => {
  const fs = require('node:fs/promises');
  const os = require('node:os');
  const path = require('node:path');
  const { Controller } = require('../controller.cjs');
  const folder = await fs.mkdtemp(path.join(os.tmpdir(), 'station-groups-'));
  try {
    const controller = new Controller(folder, folder, () => {});
    controller.state.selected = { id: 'work', title: 'Работа' };
    controller.state.scan.pages = [{ stem: 'unsent' }];
    controller.session = '/private/current-session';
    controller.request = async () => ({ groups: [{ id: 1, status: 'ready' }] });
    await controller.printGroups();
    assert.equal(controller.state.groups[0].status, 'ready');
    assert.equal(controller.state.scan.pages[0].stem, 'unsent');
    assert.equal(controller.session, '/private/current-session');
    assert.equal(controller.state.history.length, 0);
  } finally {
    await fs.rm(folder, { recursive: true, force: true });
  }
});

test('апробация собирается один раз и использует кеш после перезапуска', async () => {
  const fs = require('node:fs/promises');
  const os = require('node:os');
  const path = require('node:path');
  const { Controller } = require('../controller.cjs');
  const folder = await fs.mkdtemp(path.join(os.tmpdir(), 'station-cache-'));
  try {
    const controller = new Controller(folder, path.join(folder, 'downloads'), () => {});
    controller.state.authenticated = true;
    let requests = 0,
      renders = 0;
    const catalog = {
      version: 'a'.repeat(64),
      items: controller.state.trials.map((row) => ({ ...row })),
      plans: Array(5).fill({}),
      templates: {},
    };
    controller.request = async () => {
      requests++;
      return catalog;
    };
    controller.compose = async () => {
      renders++;
      return Buffer.from('%PDF-cache\n%%EOF');
    };
    await Promise.all([controller.trials(), controller.trials()]);
    assert.equal(requests, 1);
    assert.equal(renders, 5);
    assert.ok(controller.state.trials.every((row) => row.ready));
    await controller.print({ trial: 0, download: true });
    await controller.trials();
    assert.equal(requests, 1);
    assert.equal(renders, 5);
    const next = new Controller(folder, folder, () => {});
    next.state.authenticated = true;
    next.request = async () => catalog;
    next.compose = async () => {
      throw new Error('Кеш не должен перерисовываться');
    };
    await next.trials();
    assert.equal(next.trialFiles.size, 5);
  } finally {
    await fs.rm(folder, { recursive: true, force: true });
  }
});

test('устройство сохраняет время подключения и обновляет его после переподключения', async () => {
  const fs = require('node:fs/promises');
  const os = require('node:os');
  const path = require('node:path');
  const { Controller } = require('../controller.cjs');
  const folder = await fs.mkdtemp(path.join(os.tmpdir(), 'station-devices-'));
  try {
    const controller = new Controller(folder, folder, () => {});
    let report = {
      scanner: {
        available: [{ id: 'one', name: 'device', model: 'Сканер' }],
        events: [{ event: 'connected', id: 'one', time: 1700000000 }],
      },
    };
    controller.run = async (args) =>
      args[0] === 'equipment' ? report : { memory_available: 1000000000 };
    await controller.pollEquipment();
    const first = controller.state.devices[0].connected_at;
    await controller.pollEquipment();
    assert.equal(controller.state.devices[0].connected_at, first);
    report = { scanner: { available: [], events: [] } };
    await controller.pollEquipment();
    assert.equal(controller.state.devices.length, 0);
    report = {
      scanner: {
        available: [{ id: 'one', name: 'device' }],
        events: [{ event: 'connected', id: 'one', time: 1700001000 }],
      },
    };
    await controller.pollEquipment();
    assert.notEqual(controller.state.devices[0].connected_at, first);
  } finally {
    await fs.rm(folder, { recursive: true, force: true });
  }
});

test('задание печати сохраняет исходное действие до завершения', async () => {
  const fs = require('node:fs/promises');
  const os = require('node:os');
  const path = require('node:path');
  const { Controller } = require('../controller.cjs');
  const folder = await fs.mkdtemp(path.join(os.tmpdir(), 'station-print-action-'));
  try {
    const controller = new Controller(folder, path.join(folder, 'downloads'), () => {});
    controller.state.selected = { id: 'work', title: 'Работа' };
    controller.state.groups = [{ id: 1 }];
    controller.state.equipment.printer = { selected: 'test' };
    controller.templates = { version: 'v' };
    controller.request = async () => ({ template_version: 'v', pages: [{}, {}] });
    controller.run = async (args) => args[0] === 'print' ? { job: 1 } : [{ id: 1, state: 9 }];
    controller.protocol = async () => {};
    controller.flushPrintEvents = async () => {};
    for (const download of [false, true]) {
      let release, entered;
      const started = new Promise((resolve) => { entered = resolve; });
      const waiting = new Promise((resolve) => { release = resolve; });
      controller.compose = async () => { entered(); await waiting; return Buffer.from('%PDF-test'); };
      const task = controller.print({ group: 1, download });
      await started;
      assert.equal(controller.state.printing.key, '1');
      assert.equal(controller.state.printing.action, download ? 'download' : 'print');
      assert.equal(controller.state.printing.download, download);
      await assert.rejects(controller.print({ group: 1, download }), /уже в очереди/);
      const queued = controller.print({ group: 1, download: !download });
      assert.equal(controller.state.printQueue.length, 2);
      release();
      await Promise.all([task, queued]);
      assert.equal(controller.state.printing, null);
      assert.equal(controller.state.printQueue.length, 0);
    }
  } finally {
    await fs.rm(folder, { recursive: true, force: true });
  }
});

test('последний выбор работы побеждает и не ждёт протокола', async () => {
  const fs = require('node:fs/promises');
  const path = require('node:path');
  const os = require('node:os');
  const { Controller } = require('../controller.cjs');
  const root = await fs.mkdtemp(path.join(os.tmpdir(), 'station-selection-'));
  try {
    const controller = new Controller(root, root, () => {});
    const ids = ['12345678-1234-4234-8234-123456789abc', '12345678-1234-4234-8234-123456789abd'];
    const replies = new Map();
    controller.request = (route) => new Promise((resolve) => replies.set(ids.find((id) => route.includes(id)), resolve));
    controller.restoreScan = async () => {};
    controller.protocol = () => new Promise(() => {});
    const first = controller.select({ work: { id: ids[0] } });
    const second = controller.select({ work: { id: ids[1] } });
    replies.get(ids[1])({ id: ids[1], title: 'Вторая', groups: [] });
    await second;
    replies.get(ids[0])({ id: ids[0], title: 'Первая', groups: [] });
    await first;
    assert.equal(controller.state.selected.id, ids[1]);
    const third = controller.select({ work: { id: ids[0] } });
    controller.state.scanning = true;
    replies.get(ids[0])({ id: ids[0], title: 'Первая', groups: [] });
    await assert.rejects(third, /завершите текущую задачу/);
    assert.equal(controller.state.selected.id, ids[1]);
  } finally { await fs.rm(root, { recursive: true, force: true }); }
});

test('запрет операции не завершает авторизацию сотрудника', async (t) => {
  const { Controller } = require('../controller.cjs');
  const controller = new Controller('/unused', '/unused', () => {});
  let expired = 0;
  controller.refresh = async () => ({ access_token: 'test' });
  controller.expire = async () => { expired++; };
  let status = 403;
  t.mock.method(global, 'fetch', async () => new Response(JSON.stringify({ detail: 'Токен отозван' }), { status, headers: { 'Content-Type': 'application/json' } }));
  await assert.rejects(controller.request('/protected-banks/tokens/' + 'a'.repeat(32)), /Токен отозван/);
  assert.equal(expired, 0);
  status = 401;
  await assert.rejects(controller.request('/protected-banks/context'), /Токен отозван/);
  assert.equal(expired, 1);
});
