const { test } = require('node:test');
const assert = require('node:assert/strict');
const { Vault } = require('../vault.cjs');
function setup() {
  const c = { state: { authenticated: true }, emit() {}, log: async () => {} };
  const vault = new Vault(c);
  vault.user = { user_id: 17, operator: false };
  const token = { id: 'drive', token_id: 'a'.repeat(32), descriptor: {}, owner_id: 17, unlocked: true, header: { card: { identity: { token_id: 'a'.repeat(32) } } } };
  vault.connected.set(token.id, token);
  vault.view.banks = [{ id: 'bank', token_id: token.token_id }];
  return { c, vault, token };
}
test('локальное состояние интерфейса не заменяет владельца и полномочия', async () => {
  const { c, vault, token } = setup();
  vault.view.operator = true;
  await assert.rejects(vault.registry(), /операторам/);
  token.owner_id = 18;
  await assert.rejects(vault.ready(token.token_id), /свой токен/);
  await assert.rejects(vault.unlock({ token_id: token.token_id, password: 'anything' }), /другому сотруднику/);
  token.owner_id = 17;
  c.state.authenticated = false;
  await assert.rejects(vault.ready(token.token_id), /свой токен/);
});
test('серверная недоступность и отзыв закрывают сохранённый доступ', async () => {
  const { vault, token } = setup();
  vault.api = async () => { throw new Error('Токен отозван'); };
  vault.rpc = async () => ({});
  await vault.verify();
  assert.equal(token.unlocked, false);
  assert.equal(token.hardError, true);
  assert.deepEqual(vault.view.banks, []);
  assert.equal(vault.view.pending, null);
});
test('перед действием проверяются реестр и физическое подключение', async () => {
  const { vault, token } = setup();
  vault.api = async () => ({ status: 'activated', card: token.header.card });
  assert.equal(await vault.ready(token.token_id), token);
  vault.connected.clear();
  await assert.rejects(vault.ready(token.token_id), /свой токен/);
  vault.connected.set(token.id, token);
  vault.api = async () => { throw new Error('Нет сети'); };
  await assert.rejects(vault.ready(token.token_id), /Нет сети/);
});
test('блокировка сеанса очищает экран до ответа компонента', async () => {
  const { vault, token } = setup();
  let release;
  vault.rpc = () => new Promise((resolve) => release = resolve);
  const resetting = vault.reset(true);
  assert.deepEqual(vault.view.banks, []);
  assert.equal(token.unlocked, false);
  assert.equal(vault.user.user_id, 17);
  release(); await resetting;
});
test('зашифрованная очередь переживает потерю ответа и проверяет квитанцию', async () => {
  const fs = require('node:fs/promises');
  const os = require('node:os');
  const path = require('node:path');
  const { createHash } = require('node:crypto');
  const { sort } = require('../vault.cjs');
  const { c, vault, token } = setup();
  c.root = await fs.mkdtemp(path.join(os.tmpdir(), 'vault-outbox-'));
  try {
    const envelope = { payload: { author: token.token_id, cipher: { ciphertext: 'encrypted' } }, signature: 'signed' };
    const digest = createHash('sha256').update(JSON.stringify(sort(envelope))).digest('hex');
    const directory = path.join(c.root, 'vault-outbox');
    await fs.mkdir(directory);
    const file = path.join(directory, digest + '.json');
    await fs.writeFile(file, JSON.stringify(envelope));
    vault.ready = async () => token;
    vault.rpc = async () => ({});
    vault.api = async () => { throw new Error('Ответ потерян'); };
    await assert.rejects(vault.flush(token), /Ответ потерян/);
    assert.equal((await fs.stat(file)).isFile(), true);
    vault.api = async () => ({ hash: '0'.repeat(64) });
    await assert.rejects(vault.flush(token), /не подтвердил/);
    assert.equal((await fs.stat(file)).isFile(), true);
    vault.api = async () => ({ hash: digest });
    await Promise.all([vault.flush(token), vault.flush(token)]);
    assert.deepEqual(await fs.readdir(directory), []);
  } finally { await fs.rm(c.root, { recursive: true, force: true }); }
});
test('смена сотрудника связывается с компонентом даже без USB', async () => {
  const { vault } = setup();
  vault.connected.clear();
  vault.user = null;
  const operations = [];
  vault.api = async () => ({ user_id: 18, operator: false, subjects: [] });
  vault.rpc = async (operation) => { operations.push([operation, vault.user.user_id]); return {}; };
  await vault.context();
  assert.deepEqual(operations, [['bind', 18]]);
});
test('после потери компонента сохранённая разблокировка принудительно сбрасывается', async () => {
  const fs = require('node:fs/promises');
  const os = require('node:os');
  const path = require('node:path');
  const { c, vault, token } = setup();
  const root = await fs.mkdtemp(path.join(os.tmpdir(), 'vault-fence-'));
  c.settings = {};
  c.settingsPath = path.join(root, 'settings.json');
  vault.session = 'missing-test-session';
  try {
    await assert.rejects(vault.rpc('status', token), /недоступен/);
    assert.equal(JSON.parse(await fs.readFile(c.settingsPath, 'utf8')).vaultResetRequired, true);
    const operations = [];
    vault.transport = async (operation) => { operations.push(operation); return {}; };
    await vault.rpc('status', token);
    assert.deepEqual(operations, ['reset', 'status']);
    assert.equal(c.settings.vaultResetRequired, false);
  } finally { await fs.rm(root, { recursive: true, force: true }); }
});
test('строка таблицы использует подписанный идентификатор банка', async () => {
  const { vault, token } = setup();
  vault.api = async () => ({ items: [{ id: 'one', envelope: { payload: { bank_id: 'two' } } }] });
  vault.rpc = async () => { throw new Error('Не должен вызываться'); };
  await assert.rejects(vault.loadBanks(token), /Идентификатор банка изменён/);
});
test('автомонтирование выбирает только файловые системы USB', () => {
  const { unmountedUSB } = require('../vault.cjs');
  const rows = [
    { name: '/dev/sda', tran: 'sata', type: 'disk', fstype: 'ext4', mountpoints: [null] },
    { name: '/dev/sdb', tran: 'usb', type: 'disk', children: [
      { name: '/dev/sdb1', type: 'part', fstype: 'vfat', mountpoints: [null] },
      { name: '/dev/sdb2', type: 'part', fstype: 'ext4', mountpoints: ['/media/ready'] },
      { name: '/dev/sdb3', type: 'part', fstype: 'crypto_LUKS', mountpoints: [null] },
    ] },
    { name: '/dev/sdc', tran: 'usb', type: 'disk', fstype: 'exfat', mountpoints: [] },
  ];
  assert.deepEqual(unmountedUSB(rows), ['/dev/sdb1', '/dev/sdc']);
});
