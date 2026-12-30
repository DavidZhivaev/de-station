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
