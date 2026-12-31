const fs = require('node:fs/promises');
const path = require('node:path');
const os = require('node:os');
const net = require('node:net');
const { createHash, randomBytes } = require('node:crypto');
const { execFile } = require('node:child_process');
const { promisify } = require('node:util');
const { atomicJson } = require('./model.cjs');
const exec = promisify(execFile);
const hash = (value) => createHash('sha256').update(value).digest('hex');
const id = () => randomBytes(16).toString('hex');
const decodeMount = (value) => value.replace(/\\([0-7]{3})/g, (_, octal) => String.fromCharCode(parseInt(octal, 8)));

async function usbMounts() {
  const mounts = await fs.readFile('/proc/self/mountinfo', 'utf8');
  const result = [];
  for (const line of mounts.trim().split('\n')) {
    const fields = line.split(' ');
    if (!/^\d+:\d+$/.test(fields[2])) continue;
    const device = await fs.realpath('/sys/dev/block/' + fields[2]).catch(() => '');
    if (!device.includes('/usb')) continue;
    const root = decodeMount(fields[4]);
    if (result.some((item) => item.device === fields[2])) continue;
    result.push({ id: hash(fields[2] + root).slice(0, 32), device: fields[2], root, name: path.basename(root) });
  }
  return result;
}

function unmountedUSB(rows, usb = false) {
  const filesystems = new Set(['vfat', 'exfat', 'ntfs', 'ntfs3', 'ext2', 'ext3', 'ext4', 'btrfs', 'xfs']);
  return rows.flatMap((row) => {
    const connected = usb || row.tran === 'usb';
    const own = connected && ['disk', 'part'].includes(row.type) && filesystems.has(row.fstype) && !(row.mountpoints || []).some(Boolean) && /^\/dev\/[a-zA-Z0-9_-]+$/.test(row.name) ? [row.name] : [];
    return [...own, ...unmountedUSB(row.children || [], connected)];
  });
}

async function jsonFile(file) {
  const handle = await fs.open(file, fs.constants.O_RDONLY | fs.constants.O_NOFOLLOW);
  try {
    const stat = await handle.stat();
    if (!stat.isFile() || stat.size > 1024 * 1024) throw new Error('Повреждены данные токена');
    return JSON.parse(await handle.readFile('utf8'));
  } finally { await handle.close(); }
}

class Vault {
  constructor(controller) {
    this.c = controller;
    this.connected = new Map();
    this.provisioning = new Set();
    this.user = null;
    this.session = process.env.XDG_SESSION_ID || '';
    this.station = hash(os.hostname()).slice(0, 32);
    this.view = { tokens: [], drives: [], banks: [], registry: [], employees: [], subjects: [], operator: false, pending: null, component: false };
    controller.state.vault = this.view;
  }
  emit() {
    this.view.tokens = [...this.connected.values()].map(({ id, token_id, owner_id, name, unlocked, status, error }) => ({ id: token_id || id, owner_id, name, unlocked: Boolean(unlocked), status, error }));
    this.view.pending = [...this.connected.values()].find((token) => !token.hardError && token.descriptor && (!this.c.state.authenticated || (this.user && token.needsPassword === true)))?.token_id || null;
    this.c.emit();
  }
  async start() {
    if (this.session && /^[a-zA-Z0-9_-]+$/.test(this.session)) {
      await exec('systemctl', ['--user', 'daemon-reload'], { timeout: 10000 }).catch(() => {});
      await exec('systemctl', ['--user', 'start', 'de-station-vault@' + this.session + '.service'], { timeout: 10000 }).catch(() => {});
    }
    this.mountTimer = setInterval(() => this.autoMount().catch(() => {}), 200);
    this.discovery = setInterval(() => this.discover().catch(() => {}), 200);
    this.verification = setInterval(() => {
      if (!this.user && this.c.state.authenticated) {
        if (!this.contextLoading) {
          this.contextLoading = true;
          this.context().catch(() => {}).finally(() => this.contextLoading = false);
        }
      } else this.verify().catch(() => {});
    }, 1000);
    await this.discover();
    if (this.c.state.authenticated) await this.context().catch(() => {});
  }
  async rpc(operation, token, data = {}) {
    if (operation !== 'reset' && this.c.settings?.vaultResetRequired) {
      await this.transport('reset');
      this.c.settings.vaultResetRequired = false;
      await atomicJson(this.c.settingsPath, this.c.settings);
    }
    const result = await this.transport(operation, token, data);
    if (operation === 'reset' && this.c.settings?.vaultResetRequired) {
      this.c.settings.vaultResetRequired = false;
      await atomicJson(this.c.settingsPath, this.c.settings);
    }
    return result;
  }
  async transport(operation, token, data = {}) {
    if (!this.session || !/^[a-zA-Z0-9_-]+$/.test(this.session)) throw new Error('Защищённый компонент сеанса недоступен');
    const socket = path.join('/run/user', String(process.getuid()), 'de-station-vault-' + this.session + '.sock');
    const request = { operation, user_id: this.user ? String(this.user.user_id) : '', root: token?.root, token_id: token?.token_id, ...data };
    return new Promise((resolve, reject) => {
      const client = net.createConnection(socket);
      let text = '';
      client.setTimeout(180000, () => client.destroy(new Error('Защищённый компонент не отвечает')));
      client.on('connect', () => client.write(JSON.stringify(request) + '\n'));
      client.on('data', (data) => {
        text += data;
        if (text.length > 96 * 1024 * 1024) client.destroy(new Error('Превышен размер пакета'));
      });
      const failed = async () => {
        if (this.c.settings && this.c.settingsPath) {
          this.c.settings.vaultResetRequired = true;
          await atomicJson(this.c.settingsPath, this.c.settings).catch(() => {});
        }
        reject(new Error('Защищённый компонент сеанса недоступен'));
      };
      client.on('error', failed);
      client.on('end', () => {
        let response;
        try { response = JSON.parse(text); } catch { failed(); return; }
        if (!response || typeof response.ok !== 'boolean') { failed(); return; }
        if (!response.ok) { reject(new Error(response.error)); return; }
        this.view.component = true;
        resolve(response.result);
      });
    });
  }
  api(route, options = {}) {
    return this.c.request('/protected-banks' + route, { ...options, signal: AbortSignal.timeout(8000), headers: { 'X-Station-Id': this.station } });
  }
  async context() {
    const next = await this.api('/context');
    if (this.user && this.user.user_id !== next.user_id) await this.reset();
    this.user = next;
    await this.rpc('bind').catch(() => {});
    this.view.operator = next.operator;
    this.view.subjects = next.subjects;
    for (const token of this.connected.values()) { token.checked = 0; token.error = null; token.hardError = false; }
    await this.verify();
  }
  async reset(keepIdentity = false) {
    const identity = keepIdentity ? this.user : null;
    const reset = this.rpc('reset').catch(() => {});
    this.user = identity;
    this.view.operator = Boolean(identity?.operator);
    this.view.registry = [];
    this.view.employees = [];
    this.view.banks = [];
    for (const token of this.connected.values()) { token.unlocked = false; token.needsPassword = true; token.checked = 0; token.error = null; }
    this.emit();
    await reset;
  }
  async autoMount() {
    if (this.mounting || this.c.closed) return;
    this.mounting = true;
    try {
      const devices = [];
      for (const name of (await fs.readdir('/sys/class/block')).sort()) {
        const source = '/sys/class/block/' + name;
        const physical = await fs.realpath(source).catch(() => '');
        if (physical.includes('/usb')) devices.push(physical + ':' + (await fs.lstat(source)).ino);
      }
      const stamp = devices.join('|');
      const now = Date.now();
      if (stamp === this.blockStamp && (now > (this.probeUntil || 0) || now - (this.lastProbe || 0) < 1000)) return;
      if (stamp !== this.blockStamp) { this.blockStamp = stamp; this.probeUntil = now + 10000; }
      this.lastProbe = now;
      this.view.mountError = '';
      if (!devices.length) return;
      const result = await exec('lsblk', ['--json', '--paths', '--output', 'NAME,TRAN,TYPE,FSTYPE,MOUNTPOINTS'], { timeout: 5000, maxBuffer: 1024 * 1024 });
      for (const device of unmountedUSB(JSON.parse(result.stdout).blockdevices || [])) {
        try { await exec('udisksctl', ['mount', '--block-device', device, '--no-user-interaction'], { timeout: 10000 }); }
        catch { this.view.mountError = 'Не удалось подключить USB-флешку. Проверьте подключение и разрешения системы.'; this.emit(); }
      }
    } catch { this.view.mountError = 'Не удалось проверить USB-носители. Проверьте наличие lsblk и UDisks2.'; this.emit(); }
    finally { this.mounting = false; }
  }
  async discover() {
    if (this.discovering || this.c.closed) return;
    this.discovering = true;
    try {
      const drives = await usbMounts();
      for (const token of this.connected.values()) {
        if (token.unlocked && Date.now() - token.checked > 2500) {
          token.unlocked = false; token.loaded = false;
          this.view.banks = this.view.banks.filter((bank) => bank.token_id !== token.token_id);
          this.emit();
        }
      }
      const active = new Set(drives.map((drive) => drive.id));
      for (const [key, token] of this.connected) {
        if (!active.has(key)) {
          this.connected.delete(key);
          this.view.banks = this.view.banks.filter((bank) => bank.token_id !== token.token_id);
          this.emit();
          this.c.log('Токен отключён', JSON.stringify({ token_id: token.token_id, owner_id: token.owner_id, actor_id: this.user?.user_id || null, station: this.station })).catch(() => {});
        }
      }
      for (const drive of drives) {
        const existing = this.connected.get(drive.id);
        if (this.provisioning.has(drive.id) || existing?.descriptor || existing?.retryAt > Date.now()) continue;
        const directory = path.join(drive.root, '.digital-examen-token');
        const stat = await fs.lstat(directory).catch(() => null);
        if (!stat) continue;
        let token = { ...drive, token_id: null, unlocked: false };
        try {
          if (stat.isSymbolicLink() || !stat.isDirectory()) throw new Error('Повреждены данные токена');
          const descriptor = await jsonFile(path.join(directory, 'descriptor.json'));
          if (descriptor.format !== 2 || !/^[0-9a-f]{32}$/.test(descriptor.token_id) || !/^[1-9][0-9]*$/.test(descriptor.user_id)) throw new Error('Отсутствуют необходимые данные токена');
          const header = await jsonFile(path.join(directory, 'token.json')).catch((error) => { if (error.code === 'ENOENT') return null; throw error; });
          if (header) {
            if (header.format !== 2 || header.card?.identity?.token_id !== descriptor.token_id || header.card.identity.user_id !== descriptor.user_id || !/^[0-9a-f]{48}$/.test(header.blob)) throw new Error('Повреждены данные токена');
            const blob = await jsonFile(path.join(directory, header.blob));
            const integrity = await jsonFile(path.join(directory, 'integrity.json'));
            if (integrity.digest !== hash(JSON.stringify(sort(header)) + JSON.stringify(sort(blob)))) throw new Error('Повреждены данные токена');
          }
          token = { ...token, token_id: descriptor.token_id, owner_id: Number(descriptor.user_id), descriptor, header, stamp: header ? hash(JSON.stringify(header)) : '' };
        } catch (error) { token.error = error.code === 'ENOENT' ? 'Отсутствуют необходимые данные токена' : 'Токен повреждён. Передайте его ответственному сотруднику'; token.hardError = true; token.retryAt = Date.now() + 1000; }
        if (this.provisioning.has(drive.id)) continue;
        this.connected.set(drive.id, token);
        this.emit();
        if (!existing || existing.token_id !== token.token_id) this.c.log('Токен подключён', JSON.stringify({ token_id: token.token_id, drive_id: token.id, owner_id: token.owner_id || null, actor_id: this.user?.user_id || null, station: this.station })).catch(() => {});
      }
      this.view.drives = drives.map((drive) => ({ id: drive.id, name: drive.name, initialized: this.connected.has(drive.id) && !this.view.registry.some((row) => row.id === this.connected.get(drive.id).token_id && row.status === 'revoked') }));
      this.emit();
    } finally { this.discovering = false; }
  }
  async verify() {
    if (this.verifying || !this.user || this.c.closed) return;
    this.verifying = true;
    try {
      for (const token of [...this.connected.values()]) {
        if (!token.descriptor) continue;
        try {
          if (token.owner_id !== this.user.user_id) throw new Error('Токен принадлежит другому сотруднику');
          const remote = await this.api('/tokens/' + token.token_id);
          if (![...this.connected.values()].includes(token)) continue;
          if (remote.owner_id !== token.owner_id) throw new Error('Токен принадлежит другому сотруднику');
          if (remote.card && (!token.header || hash(JSON.stringify(sort(remote.card))) !== hash(JSON.stringify(sort(token.header.card))))) throw new Error('Криптографические данные токена изменились');
          token.status = remote.status;
          const component = await this.rpc('status', token);
          if (![...this.connected.values()].includes(token)) continue;
          token.needsPassword = !component.unlocked || remote.status !== 'activated';
          const wasUnlocked = token.unlocked;
          token.unlocked = component.unlocked && remote.status === 'activated';
          if (token.unlocked && !wasUnlocked) this.c.log('Разблокировка токена восстановлена', JSON.stringify({ token_id: token.token_id, owner_id: token.owner_id, actor_id: this.user.user_id, station: this.station })).catch(() => {});
          token.checked = Date.now();
          token.error = null;
          token.hardError = false;
          if (token.unlocked) await this.flush(token);
          if (token.unlocked && !token.loaded) await this.loadBanks(token);
        } catch (error) {
          token.unlocked = false;
          token.loaded = false;
          token.checked = Date.now();
          token.error = error.message;
          if (/компонент/.test(error.message)) token.needsPassword = true;
          token.hardError = /отозван|поврежд|изменились|другому|Отсутствуют/.test(error.message);
          this.view.banks = this.view.banks.filter((bank) => bank.token_id !== token.token_id);
          if (/отозван|изменились|другому/.test(error.message)) await this.rpc('lock', token).catch(() => {});
        }
      }
      this.emit();
    } finally { this.verifying = false; }
  }
  async ready(token_id) {
    const token = [...this.connected.values()].find((item) => item.token_id === token_id);
    if (!this.c.state.authenticated || !this.user || !token || !token.unlocked || token.owner_id !== this.user.user_id) throw new Error('Подключите и разблокируйте свой токен');
    const remote = await this.api('/tokens/' + token_id);
    if (remote.status !== 'activated' || hash(JSON.stringify(sort(remote.card))) !== hash(JSON.stringify(sort(token.header.card)))) throw new Error('Токен недействителен или ключи изменились');
    if (!this.connected.has(token.id)) throw new Error('Токен отключён');
    return token;
  }
  async loadBanks(token) {
    const response = await this.api('/banks?token_id=' + token.token_id);
    const banks = [];
    for (const bank of response.items) {
      if (bank.id !== bank.envelope?.payload?.bank_id) throw new Error('Идентификатор банка изменён');
      const contents = await this.rpc('metadata', token, { revision: bank.envelope });
      banks.push({ id: bank.id, token_id: token.token_id, head: hash(JSON.stringify(sort(bank.envelope))), created_at: bank.created_at, updated_at: bank.updated_at, ...contents });
    }
    if (!this.connected.has(token.id)) return;
    this.view.banks = [...this.view.banks.filter((bank) => bank.token_id !== token.token_id), ...banks];
    token.loaded = true;
  }
  async unlock({ token_id, password, repeat }) {
    const token = [...this.connected.values()].find((item) => item.token_id === token_id);
    if (!token || !this.user) throw new Error('Сначала авторизуйтесь на станции');
    if (token.owner_id !== this.user.user_id) throw new Error('Токен принадлежит другому сотруднику');
    const remote = await this.api('/tokens/' + token_id);
    if (!token.header && password !== repeat) throw new Error('Пароли не совпадают');
    const result = await this.rpc(token.header ? 'unlock' : 'activate', token, { password }).catch((error) => {
      if (error.message === 'Пароль неверен или данные подменены') throw new Error('Неправильный пароль токена');
      throw error;
    });
    token.header = await jsonFile(path.join(token.root, '.digital-examen-token/token.json'));
    if (remote.status !== 'activated') {
      const challenge = await this.api('/tokens/' + token_id + '/challenge', { method: 'POST', body: result.card });
      const proof = await this.rpc('prove', token, { challenge });
      await this.api('/tokens/' + token_id + '/activate', { method: 'POST', body: proof });
    }
    token.status = 'activated';
    token.unlocked = true;
    token.needsPassword = false;
    token.error = null;
    token.loaded = false;
    const signed = await this.rpc('sign', token, { payload: { operation: 'unlocked', token_id, event_id: id() } });
    await this.api('/tokens/' + token_id + '/events', { method: 'POST', body: signed });
    await this.loadBanks(token);
    this.emit();
    return this.c.state;
  }
  async registry() {
    if (!this.user?.operator) throw new Error('Управление токенами доступно только операторам');
    const [registry, employees] = await Promise.all([this.api('/tokens'), this.api('/employees')]);
    this.view.registry = registry.items;
    this.view.employees = employees.items;
    this.emit();
    return this.c.state;
  }
  async createToken({ drive_id, owner_id }) {
    if (!this.user?.operator) throw new Error('Управление токенами доступно только операторам');
    const drive = (await usbMounts()).find((item) => item.id === drive_id);
    if (!drive) throw new Error('USB-флешка отключена');
    let retired_id = '';
    if (await fs.lstat(path.join(drive.root, '.digital-examen-token')).catch(() => null)) {
      const descriptor = await jsonFile(path.join(drive.root, '.digital-examen-token/descriptor.json'));
      const registry = await this.api('/tokens');
      if (!registry.items.some((row) => row.id === descriptor.token_id && row.status === 'revoked')) throw new Error('На носителе уже есть действующий токен');
      retired_id = descriptor.token_id;
    }
    if (!Number.isSafeInteger(owner_id) || !this.view.employees.some((item) => item.id === owner_id)) throw new Error('Выберите сотрудника');
    const token_id = id();
    this.provisioning.add(drive.id);
    try {
      await this.api('/tokens', { method: 'POST', body: { token_id, owner_id } });
      try { await this.rpc('provision', { ...drive, token_id }, { owner_id: String(owner_id), retired_id }); }
      catch (error) { await this.api('/tokens/' + token_id + '/revoke', { method: 'POST' }).catch(() => {}); throw error; }
    } finally { this.provisioning.delete(drive.id); }
    this.connected.delete(drive.id);
    await this.discover();
    return this.registry();
  }
  async manage({ token_id, operation }) {
    if (!this.user?.operator || !['issued', 'revoke'].includes(operation)) throw new Error('Операция недоступна');
    await this.api('/tokens/' + token_id + '/' + operation, { method: 'POST' });
    await this.verify();
    return this.registry();
  }
  async lock({ token_id }) {
    const token = [...this.connected.values()].find((item) => item.token_id === token_id);
    if (!token) throw new Error('Токен отключён');
    const signed = await this.rpc('sign', token, { payload: { operation: 'locked', token_id, event_id: id() } });
    await this.rpc('lock', token);
    token.unlocked = false;
    token.needsPassword = true;
    token.loaded = false;
    this.view.banks = this.view.banks.filter((bank) => bank.token_id !== token_id);
    this.emit();
    await this.api('/tokens/' + token_id + '/events', { method: 'POST', body: signed });
    return this.c.state;
  }
  async createBank({ token_id, name, subject_id, parallel, positions }) {
    const token = await this.ready(token_id);
    const subject = this.view.subjects.find((row) => row.id === subject_id);
    if (typeof name !== 'string' || !name.trim() || name.trim().length > 255 || !subject || !Number.isInteger(parallel) || parallel < 1 || parallel > 11 || !Number.isInteger(positions) || positions < 1 || positions > 1000) throw new Error('Заполните все поля банка');
    const envelope = await this.rpc('create-bank', token, { contents: { name: name.trim(), subject: subject.name, subject_id, parallel, positions } });
    const queue = path.join(this.c.root, 'vault-outbox');
    await fs.mkdir(queue, { recursive: true, mode: 0o700 });
    await atomicJson(path.join(queue, hash(JSON.stringify(sort(envelope))) + '.json'), envelope);
    token.loaded = false;
    try { await this.flush(token); }
    catch (error) { return { queued: true, message: 'Банк сохранён в зашифрованной очереди. Он будет отправлен после восстановления связи.' }; }
    await this.loadBanks(token);
    this.emit();
    return this.c.state;
  }
  async flush(token) {
    const task = (this.flushTask || Promise.resolve()).catch(() => {}).then(() => this.flushOne(token));
    this.flushTask = task;
    try { await task; } finally { if (this.flushTask === task) this.flushTask = null; }
  }
  async flushOne(token) {
    const directory = path.join(this.c.root, 'vault-outbox');
    const files = await fs.readdir(directory).catch((error) => { if (error.code === 'ENOENT') return []; throw error; });
    for (const file of files) {
      if (!/^[0-9a-f]{64}\.json$/.test(file)) continue;
      const envelope = await jsonFile(path.join(directory, file));
      if (envelope.payload?.author !== token.token_id) continue;
      if (hash(JSON.stringify(sort(envelope))) + '.json' !== file) throw new Error('Повреждён зашифрованный пакет банка');
      await this.ready(token.token_id);
      await this.rpc('metadata', token, { revision: envelope });
      const receipt = await this.api('/revisions', { method: 'POST', body: envelope });
      if (receipt.hash !== file.slice(0, -5)) throw new Error('Сервер не подтвердил сохранение банка');
      await fs.rm(path.join(directory, file));
      token.loaded = false;
    }
  }
  async deleteBank({ bank_id }) {
    const bank = this.view.banks.find((row) => row.id === bank_id);
    if (!bank) throw new Error('Банк недоступен');
    const token = await this.ready(bank.token_id);
    const signed = await this.rpc('sign', token, { payload: { operation: 'delete', bank_id, head: bank.head } });
    await this.api('/banks/' + bank_id + '/delete', { method: 'POST', body: signed });
    this.view.banks = this.view.banks.filter((row) => row.id !== bank_id);
    this.emit();
    return this.c.state;
  }
  close() { clearInterval(this.mountTimer); clearInterval(this.discovery); clearInterval(this.verification); }
}
function sort(value) {
  if (Array.isArray(value)) return value.map(sort);
  if (value && typeof value === 'object') return Object.fromEntries(Object.keys(value).sort().map((key) => [key, sort(value[key])]));
  return value;
}
module.exports = { Vault, usbMounts, sort, unmountedUSB };
