const fs = require('node:fs/promises');
const path = require('node:path');
const os = require('node:os');
const { spawn } = require('node:child_process');
const { randomUUID, createHash } = require('node:crypto');
const { Worker } = require('node:worker_threads');
const { Vault } = require('./vault.cjs');
const {
  shortName,
  scanView,
  fieldBounds,
  atomicJson,
  readJson,
  allowedWork,
} = require('./model.cjs');

class Controller {
  constructor(root, downloads, publish) {
    this.root = root;
    this.downloads = downloads;
    this.publish = publish;
    this.authPath = path.join(root, 'auth.json');
    this.settingsPath = path.join(root, 'settings.json');
    this.binary = process.env.DE_CORE || path.join(os.homedir(), '.local/bin/de-station');
    this.base = process.env.DE_BACKEND || 'https://ex.1580.ru/api';
    if (!this.base.startsWith('https://')) throw new Error('Для API нужен HTTPS');
    this.state = {
      initialized: false,
      authenticated: false,
      selected: null,
      equipment: {},
      scan: { pages: [], disputes: 0, ready: false },
      scanning: false,
      processing: false,
      printing: null,
      groups: [],
      history: [],
      protocol: { rows: [] },
      trials: [
        'Анонимный с тестовой частью',
        'Неанонимный с тестовой частью',
        'Анонимный без тестовой части',
        'Неанонимный без тестовой части',
        'Дополнительный бланк решений',
      ].map((name, id) => ({ id, name, ready: false, size: null })),
      devices: [],
    };
    this.children = new Set();
    this.images = new Map();
    this.refreshing = null;
    this.settings = {};
    this.closed = false;
    this.vault = new Vault(this);
  }

  emit() {
    if (!this.closed) this.publish(structuredClone(this.state));
  }

  async log(event, details = '') {
    if (this.state.selected && /^(Сканирование|Отправка материалов)/.test(event))
      details = 'Работа «' + this.state.selected.title + '». ' + details;
    const record = { id: randomUUID(), event, details, time: new Date().toISOString() };
    await fs.appendFile(path.join(this.root, 'events.jsonl'), JSON.stringify(record) + '\n', {
      mode: 0o600,
    });
    this.state.history.unshift(record);

    this.emit();
  }

  run(args, extra = {}) {
    return new Promise((resolve, reject) => {
      const child = spawn(this.binary, args.map(String), {
        env: { ...process.env, DE_AUTH: this.authPath, ...extra },
        stdio: ['ignore', 'pipe', 'pipe'],
      });
      this.children.add(child);
      let out = '',
        err = '';
      const timeout =
        args[0] === 'scan' || args[0].startsWith('process')
          ? 0
          : args[0] === 'equipment'
            ? 30000
            : 15 * 60 * 1000;
      const timer = timeout ? setTimeout(() => child.kill('SIGTERM'), timeout) : null;
      child.stdout.on('data', (data) => {
        out += data;
        if (out.length > 32 * 1024 * 1024) child.kill();
      });
      child.stderr.on('data', (data) => {
        err = (err + data).slice(-20000);
      });
      child.on('error', reject);
      child.on('close', (code) => {
        clearTimeout(timer);
        this.children.delete(child);
        let result;
        try {
          result = JSON.parse(out);
        } catch {}
        if ((code === 0 || code === 3) && result) return resolve(result);
        let message = err.trim();
        try {
          message = JSON.parse(message.split('\n').at(-1)).error;
        } catch {}
        reject(new Error(message || `Ядро завершило задачу (${code})`));
      });
    });
  }

  async refresh() {
    if (!this.refreshing)
      this.refreshing = this.run(['refresh']).finally(() => {
        this.refreshing = null;
      });
    await this.refreshing;
    const auth = await readJson(this.authPath, null);
    if (!auth || Date.parse(auth.session_expires_at) <= Date.now()) {
      await this.expire();
      throw new Error('Срок авторизации истёк. Войдите снова');
    }
    return auth;
  }

  async expire() {
    await this.vault.reset();
    if (this.state.scanning) await this.stopScan();
    await fs.rm(this.authPath, { force: true });
    this.state.authenticated = false;
    this.state.selected = null;
    this.state.groups = [];
    this.settings.selected = null;
    this.templates = null;
    this.trialEpoch = (this.trialEpoch || 0) + 1;
    this.trialCatalog = null;
    this.trialsTask = null;
    this.trialFiles = new Map();
    this.state.trials = this.state.trials.map((row) => ({ ...row, ready: false }));
    await fs.rm(path.join(this.root, 'trial-cache'), { recursive: true, force: true });
    await atomicJson(this.settingsPath, this.settings);
    this.emit();
  }

  async request(route, { method = 'GET', body, binary = false, signal, headers = {} } = {}) {
    const auth = await this.refresh();
    const response = await fetch(this.base + route, {
      method,
      signal: signal || AbortSignal.timeout(120000),
      redirect: 'error',
      headers: { ...headers, Authorization: `Bearer ${auth.access_token}`, 'Content-Type': 'application/json' },
      body: body === undefined ? undefined : JSON.stringify(body),
    });
    if (!response.ok) {
      if (response.status === 401 || response.status === 403) await this.expire();
      const data = await response.json().catch(() => ({}));
      throw new Error(
        typeof data.detail === 'string' ? data.detail : `Ошибка сервера (${response.status})`,
      );
    }
    if (binary) {
      if (!response.headers.get('content-type')?.startsWith('application/pdf'))
        throw new Error('Сервер не вернул PDF');
      const length = Number(response.headers.get('content-length'));
      if (length > 512 * 1024 * 1024) throw new Error('PDF превышает 512 МБ');
      const chunks = [];
      let size = 0;
      for await (const chunk of response.body) {
        size += chunk.length;
        if (size > 512 * 1024 * 1024) throw new Error('PDF превышает 512 МБ');
        chunks.push(chunk);
      }
      return Buffer.concat(chunks);
    }
    return response.json();
  }

  async initialize() {
    await fs.mkdir(this.root, { recursive: true, mode: 0o700 });
    await fs.chmod(this.root, 0o700);
    this.settings = await readJson(this.settingsPath, {});
    const journal = await fs.readFile(path.join(this.root, 'events.jsonl'), 'utf8').catch(() => '');
    this.state.history = journal
      .trim()
      .split('\n')
      .filter(Boolean)
      .flatMap((line) => {
        try {
          return [JSON.parse(line)];
        } catch {
          return [];
        }
      })
      .reverse();
    const auth = await readJson(this.authPath, null);
    if (auth && Date.parse(auth.session_expires_at) > Date.now()) {
      this.state.authenticated = true;
      this.state.user = this.settings.user || '';
      this.state.selected = this.settings.selected || null;
      await this.restoreScan();
    } else await this.expire();
    this.state.initialized = true;
    await this.vault.start();
    this.emit();
    await this.log('Программа запущена');
    if (this.state.authenticated)
      this.trials().catch((error) => this.log('Ошибка подготовки апробации', error.message));
    this.pollEquipment();
    this.equipmentTimer = setInterval(() => this.pollEquipment(), 12000);
    this.deadlineTimer = setInterval(async () => {
      const auth = await readJson(this.authPath, null).catch(() => null);
      if (this.state.authenticated && (!auth || Date.parse(auth.session_expires_at) <= Date.now()))
        await this.expire();
    }, 10000);
    if (this.state.authenticated) this.warmTemplates();
    return this.state;
  }

  async pollEquipment() {
    if (this.polling || this.closed || this.state.scanning || this.state.trialScanning) return;
    this.polling = true;
    try {
      this.equipmentTask = this.run(['equipment']);
      const equipment = await this.equipmentTask;
      this.state.devices = Object.entries(equipment).flatMap(([kind, report]) =>
        (
          report.available ||
          (report.selected ? [{ id: report.selected, name: report.selected }] : [])
        ).map((device) => {
          const event = [...(report.events || [])]
            .reverse()
            .find((event) => event.id === device.id && event.event === 'connected');
          const existing = this.state.devices.find((row) => row.id === kind + ':' + device.id);
          return {
            id: kind + ':' + device.id,
            name: device.model?.trim() || device.name || device.id,
            type: kind === 'printer' ? 'Принтер' : 'Сканер',
            connected_at: event?.time
              ? new Date(event.time * 1000).toISOString()
              : existing?.connected_at ||
                this.settings.deviceConnections?.[kind + ':' + device.id] ||
                new Date().toISOString(),
          };
        }),
      );
      const connections = Object.fromEntries(
        this.state.devices.map((row) => [row.id, row.connected_at]),
      );
      if (JSON.stringify(connections) !== JSON.stringify(this.settings.deviceConnections || {})) {
        this.settings.deviceConnections = connections;
        await atomicJson(this.settingsPath, this.settings);
      }
      if (JSON.stringify(equipment) !== JSON.stringify(this.state.equipment)) {
        this.state.equipment = equipment;
        await this.log('Обновлено оборудование', JSON.stringify(equipment));
      }
      const resources = await this.run(['resources']);
      this.state.memoryAvailable = resources.memory_available;
      this.emit();
    } catch (error) {
      this.state.deviceError = error.message;
      this.emit();
    } finally {
      this.polling = false;
    }
  }

  async login({ login, password }) {
    if (typeof login !== 'string' || typeof password !== 'string' || !login.trim() || !password)
      throw new Error('Введите логин и пароль');
    await this.run(['login', this.authPath], { DE_LOGIN: login.trim(), DE_PASSWORD: password });
    this.state.authenticated = true;
    this.state.user = shortName(await this.request('/auth/station/me')) || login;
    await this.vault.context();
    this.settings.user = this.state.user;
    this.state.selected = null;
    this.settings.selected = null;
    await atomicJson(this.settingsPath, this.settings);
    await this.log('Выполнен вход', this.state.user);
    this.warmTemplates();
    this.trials().catch((error) => this.log('Ошибка подготовки апробации', error.message));
    return this.state;
  }

  async warmTemplates() {
    try {
      this.templates = await this.request('/works/station/templates');
    } catch (error) {
      await this.log('Ошибка получения шаблонов', error.message);
    }
  }

  async logout() {
    if (this.state.scanning || this.state.processing || this.state.printing || this.state.printQueue?.length)
      throw new Error('Сначала завершите текущую задачу');
    try {
      await this.run(['logout']);
    } catch (error) {
      await this.log('Сервер не подтвердил выход', error.message);
    }
    await this.expire();
    await this.log('Выполнен выход');
    return this.state;
  }

  mergeProtocol(result) {
    const receipts = this.settings.protocolReceipts?.[result.work_id] || [];
    return {
      ...result,
      rows: result.rows.map((row) => {
        const received = new Set(row.received_codes || []);
        const codes = new Set(row.scanned_codes || []);
        let registration = row.registration,
          extra = row.extra,
          materials = row.materials;
        for (const receipt of receipts) {
          const local = receipt.rows.find((item) => item.id === row.id);
          if (!local) continue;
          for (const title of local.titles) received.add(title);
          for (const [code, type] of Object.entries(local.codes))
            if (!codes.has(code)) {
              codes.add(code);
              if (type.startsWith('tit') || type.startsWith('t3')) registration++;
              else if (type === 'blan1' || type === 'blan2') extra++;
            }
        }
        return {
          ...row,
          received: Math.max(row.received, received.size),
          blanks: Math.max(row.blanks, codes.size),
          registration,
          extra,
          materials:
            materials +
            (this.settings.pendingPrintEvents || [])
              .filter(
                (event) =>
                  event.work === result.work_id &&
                  event.group === row.id &&
                  event.body.action === 'print' &&
                  !row.print_requests?.includes(event.body.request_id),
              )
              .reduce((sum, event) => sum + Math.ceil(event.body.pages / 2), 0),
          updated_at:
            [
              row.updated_at,
              ...receipts
                .filter((receipt) => receipt.rows.some((item) => item.id === row.id))
                .map((receipt) => receipt.updated_at),
              ...(this.settings.pendingPrintEvents || [])
                .filter((event) => event.work === result.work_id && event.group === row.id)
                .map((event) => event.updated_at),
            ]
              .filter(Boolean)
              .sort()
              .at(-1) || null,
          uploader: receipts.some((receipt) => receipt.rows.some((item) => item.id === row.id))
            ? this.state.user || row.uploader
            : row.uploader,
        };
      }),
    };
  }

  async rememberSubmission(manifest, receiptId) {
    const work = this.state.selected.id;
    const rows = (
      this.serverProtocol?.work_id === work ? this.serverProtocol.rows : this.state.protocol.rows
    ).map((row) => ({ id: row.id, titles: [], codes: {} }));
    const lookup =
      this.serverProtocol?.work_id === work ? this.serverProtocol.rows : this.state.protocol.rows;
    const owners = new Map();
    for (const chain of manifest.linking?.chains || []) {
      const row = lookup.find((row) => row.issued_codes?.includes(chain.title));
      if (!row) continue;
      const local = rows.find((item) => item.id === row.id);
      local.titles.push(chain.title);
      for (const code of [
        chain.title,
        ...(chain.blanks || []).map((blank) => (typeof blank === 'string' ? blank : blank.code)),
      ])
        if (code) owners.set(code, local);
    }
    for (const page of manifest.pages || []) {
      const code = page.identity?.code,
        type = page.identity?.type;
      const direct = lookup.find((row) => row.issued_codes?.includes(code));
      const owner = owners.get(code) || (direct && rows.find((row) => row.id === direct.id));
      if (owner && code && type && (type !== 'blan2' || !owner.codes[code]))
        owner.codes[code] = type;
    }
    this.settings.protocolReceipts ||= {};
    const receipts = (this.settings.protocolReceipts[work] ||= []);
    if (!receipts.some((receipt) => receipt.id === receiptId))
      receipts.push({
        id: receiptId,
        updated_at: new Date().toISOString(),
        rows: rows.filter((row) => row.titles.length || Object.keys(row.codes).length),
      });
    await atomicJson(this.settingsPath, this.settings);
    this.state.protocol = this.mergeProtocol(
      this.serverProtocol?.work_id === work ? this.serverProtocol : this.state.protocol,
    );
    this.emit();
  }

  async protocol() {
    if (!this.state.selected) throw new Error('Не выбрана работа');
    const id = this.state.selected.id;
    await this.flushPrintEvents();
    const result = await this.request('/works/' + id + '/station/protocol');
    if (this.state.selected?.id !== id) return this.state;
    const receipts = this.settings.protocolReceipts?.[id] || [];
    let changed = false;
    for (const receipt of receipts) {
      const before = receipt.rows.length;
      receipt.rows = receipt.rows.filter((local) => {
        const row = result.rows.find((row) => row.id === local.id);
        return (
          !row ||
          !Object.keys(local.codes).every((code) => row.scanned_codes?.includes(code)) ||
          !local.titles.every((code) => row.received_codes?.includes(code))
        );
      });
      changed ||= before !== receipt.rows.length;
    }
    if (changed) {
      this.settings.protocolReceipts[id] = receipts.filter((receipt) => receipt.rows.length);
      await atomicJson(this.settingsPath, this.settings);
    }
    this.serverProtocol = structuredClone(result);
    this.state.protocol = this.mergeProtocol(result);
    this.emit();
    return this.state;
  }

  async protocolFile({ group }) {
    const row = this.state.protocol.rows.find((row) => row.id === group);
    if (!row || !this.state.selected) throw new Error('Группа не найдена');
    const data = await this.request(
      '/works/' + this.state.selected.id + '/station/protocol/' + row.group_id,
      { binary: true },
    );
    const file = path.join(
      this.downloads,
      'Протокол-' + row.label.replace(/[^а-яА-ЯёЁa-zA-Z0-9 -]/g, '') + '-' + Date.now() + '.pdf',
    );
    await fs.mkdir(this.downloads, { recursive: true });
    await fs.writeFile(file, data, { mode: 0o600, flag: 'wx' });
    await this.log('Протокол сохранён в Загрузки', this.state.selected.title + ', ' + row.label);
    return { message: 'Протокол сохранён в папку «Загрузки»' };
  }

  async clearGroup({ group }) {
    const row = this.state.protocol.rows.find((row) => row.id === group);
    if (!row || !this.state.selected) throw new Error('Группа не найдена');
    if (this.state.scanning || this.state.processing) throw new Error('Завершите текущую задачу');
    await this.request('/works/' + this.state.selected.id + '/station/protocol/' + row.group_id, {
      method: 'DELETE',
    });
    for (const receipt of this.settings.protocolReceipts?.[this.state.selected.id] || [])
      receipt.rows = receipt.rows.filter((item) => item.id !== group);
    await atomicJson(this.settingsPath, this.settings);
    await this.log('Удалены сканы группы', this.state.selected.title + ', ' + row.label);
    return this.protocol();
  }

  async trials() {
    if (!this.state.authenticated) throw new Error('Войдите в программу');
    if (this.trialsTask) return this.trialsTask;
    if (this.state.trials.every((row) => row.ready) && this.trialFiles?.size === 5)
      return this.state;
    const epoch = this.trialEpoch || 0;
    const task = (async () => {
      const catalog = this.trialCatalog || (await this.request('/works/station/trials'));
      if (this.closed || !this.state.authenticated || epoch !== (this.trialEpoch || 0))
        return this.state;
      this.trialCatalog = catalog;
      if (
        !/^[a-f0-9]{64}$/.test(catalog.version) ||
        catalog.items.length !== 5 ||
        catalog.plans.length !== 5
      )
        throw new Error('Неверные шаблоны апробации');
      const auth = await readJson(this.authPath, {});
      const sessionKey = createHash('sha256')
        .update(auth.session_expires_at || 'local')
        .digest('hex')
        .slice(0, 16);
      const folder = path.join(this.root, 'trial-cache', catalog.version, sessionKey);
      await fs.mkdir(folder, { recursive: true, mode: 0o700 });
      this.trialFiles ||= new Map();
      for (const item of catalog.items) {
        if (!Number.isInteger(item.id) || item.id < 0 || item.id > 4)
          throw new Error('Неверный тестовый комплект');
        const file = path.join(folder, item.id + '.pdf');
        let data = await fs.readFile(file).catch(() => null);
        if (
          !data ||
          data.subarray(0, 5).toString() !== '%PDF-' ||
          !data.subarray(-128).includes(Buffer.from('%%EOF'))
        )
          data = await this.compose(
            {
              templates: catalog.templates,
              plan: catalog.plans[item.id],
              work: '11111111-1111-4111-8111-111111111111',
            },
            false,
          );
        if (this.closed || !this.state.authenticated || epoch !== (this.trialEpoch || 0))
          return this.state;
        const temporary = file + '.part-' + randomUUID();
        await fs.writeFile(temporary, data, { mode: 0o600 });
        await fs.rename(temporary, file);
        if (this.closed || !this.state.authenticated || epoch !== (this.trialEpoch || 0))
          return this.state;
        this.trialFiles.set(item.id, file);
        this.state.trials[item.id] = { ...item, size: data.length, ready: true };
        this.emit();
      }
      return this.state;
    })();
    this.trialsTask = task;
    try {
      return await task;
    } finally {
      if (this.trialsTask === task) this.trialsTask = null;
    }
  }

  async flushPrintEvents() {
    if (this.flushingPrints) return this.flushingPrints;
    const task = (async () => {
      for (const event of [...(this.settings.pendingPrintEvents || [])]) {
        try {
          await this.request(
            '/works/' + event.work + '/station/materials/' + event.group + '/printed',
            { method: 'POST', body: event.body },
          );
          this.settings.pendingPrintEvents = this.settings.pendingPrintEvents.filter(
            (item) => item.body.request_id !== event.body.request_id,
          );
          await atomicJson(this.settingsPath, this.settings);
        } catch (error) {
          await this.log('Подтверждение печати ожидает связи', error.message);
          break;
        }
      }
    })();
    this.flushingPrints = task;
    try {
      return await task;
    } finally {
      if (this.flushingPrints === task) this.flushingPrints = null;
    }
  }

  async trialScan() {
    const scanner = this.requireDevice('scanner');
    if (this.state.scanning || this.state.processing || this.state.printing)
      throw new Error('Завершите текущую задачу');
    this.state.processing = true;
    this.state.trialScanning = true;
    this.emit();
    const folder = path.join(this.root, 'trial-' + randomUUID());
    try {
      await fs.mkdir(path.join(folder, 'input'), { recursive: true, mode: 0o700 });
      await this.run(['scan', scanner, path.join(folder, 'input'), 2]);
      const result = await this.run([
        'trial',
        path.join(folder, 'input'),
        path.join(folder, 'output'),
      ]);
      await fs.mkdir(this.downloads, { recursive: true });
      const file = path.join(this.downloads, 'Апробация-сканирования-' + Date.now() + '.pdf');
      await fs.copyFile(result.pdf, file, fs.constants.COPYFILE_EXCL);
      const message = 'PDF сохранён в папку «Загрузки». ' + result.message;
      await this.log('Апробация сканирования', message);
      return { message, warning: !result.success };
    } finally {
      await fs.rm(folder, { recursive: true, force: true });
      this.state.processing = false;
      this.state.trialScanning = false;
      this.emit();
    }
  }

  async works({ offset = 0, recent = false } = {}) {
    if (!Number.isInteger(offset) || offset < 0) throw new Error('Неверная страница');
    return this.request(
      `/works/station/catalog?offset=${offset}&limit=50&recent=${recent ? 'true' : 'false'}`,
    );
  }

  async printGroups() {
    if (!this.state.selected) throw new Error('Не выбрана работа');
    const id = this.state.selected.id;
    const card = await this.request('/works/' + id + '/station/print');
    if (this.state.selected?.id !== id) return this.state;
    this.state.groups = card.groups;
    this.settings.groups ||= {};
    this.settings.groups[id] = card.groups;
    await atomicJson(this.settingsPath, this.settings);
    this.emit();
    return this.state;
  }

  async select({ work }) {
    allowedWork(work?.id);
    if (this.state.scanning || this.state.processing || this.state.printing || this.state.printQueue?.length)
      throw new Error('Сначала завершите текущую задачу');
    const selection = this.selection = Symbol();
    const card = await this.request(`/works/${work.id}/station/print`);
    if (this.selection !== selection) return this.state;
    if (this.state.scanning || this.state.processing || this.state.printing || this.state.printQueue?.length)
      throw new Error('Сначала завершите текущую задачу');
    await this.selectionChange?.catch(() => {});
    if (this.selection !== selection) return this.state;
    if (this.state.scanning || this.state.processing || this.state.printing || this.state.printQueue?.length)
      throw new Error('Сначала завершите текущую задачу');
    this.selectionChange = (async () => {
      this.state.selected = { id: card.id, title: card.title };
      this.settings.selected = this.state.selected;
      this.settings.groups ||= {};
      this.settings.groups[card.id] = card.groups;
      await atomicJson(this.settingsPath, this.settings);
      this.state.groups = card.groups;
      await this.restoreScan();
      this.state.protocol = { rows: [] };
      await this.log('Выбрана работа', card.title);
      this.protocol().catch((error) => this.log('Ошибка загрузки протокола', error.message));
      return this.state;
    })();
    return this.selectionChange;
  }

  async restoreScan() {
    const id = this.state.selected?.id;
    this.state.groups = id ? this.settings.groups?.[id] || [] : [];
    this.session = id ? this.settings.sessions?.[id] : null;
    this.state.scan = { pages: [], disputes: 0, ready: false };
    if (!this.session) return;
    const attempt = await readJson(path.join(this.session, 'output/attempt.json'), null);
    if (attempt?.status === 'delivered') {
      delete this.settings.sessions[id];
      await atomicJson(this.settingsPath, this.settings);
      this.session = null;
      this.images.clear();
      return;
    }
    await this.loadScan();
    const acquisition = await readJson(path.join(this.session, 'input/acquisition.json'), null);
    if (acquisition && !['complete'].includes(acquisition.status)) {
      this.state.scan.recovery =
        'Предыдущее сканирование было прервано. Проверьте податчик и продолжите';
    }
  }

  async loadScan() {
    if (!this.session) return;
    const manifest = await readJson(path.join(this.session, 'output/session.json'), {});
    this.images = new Map((manifest.pages || []).map((p) => [p.stem, p]));
    this.state.scan = scanView(manifest);
    if (this.settings.retry600Disabled?.[this.state.selected?.id]) this.state.scan.retry600 = false;
    const geometry = await readJson(
      path.join(
        process.env.DE_DATA ||
          path.join(os.homedir(), '.local/share/de-station/current/share/de-station'),
        'geometry.json',
      ),
      {},
    );
    for (const page of this.state.scan.pages) {
      const record = this.images.get(page.stem);
      page.crops = {};
      if (!record?.image) continue;
      for (const field of Object.keys(page.fields)) {
        const bounds = fieldBounds(geometry, page.type, field);
        if (bounds)
          page.crops[field] = {
            bounds,
            url: 'station://field/' + page.stem + '?field=' + encodeURIComponent(field),
          };
      }
    }
    this.emit();
  }

  requireWork(kind) {
    if (!this.state.authenticated || !this.state.selected) throw new Error('Не выбрана работа');
    return this.requireDevice(kind);
  }

  requireDevice(kind) {
    const device = this.state.equipment[kind];
    if (!device?.selected)
      throw new Error(
        device?.status === 'multiple'
          ? 'Подключите одно подходящее устройство'
          : kind === 'scanner'
            ? 'Подключите двусторонний сканер с поддержкой 300 dpi'
            : 'Подключите принтер с двусторонней печатью',
      );
    return device.selected;
  }

  async scan({ dpi = 300 } = {}) {
    this.requireWork('scanner');
    if (![300, 600].includes(dpi)) throw new Error('Допустимо 300 или 600 dpi');
    if (dpi === 600 && (!this.state.scan.retry600 || !this.state.equipment.scanner?.supports600))
      throw new Error('Повторное сканирование 600 dpi недоступно');
    if (this.state.scanning || this.state.processing) throw new Error('Обработка уже выполняется');
    if ((this.state.memoryAvailable ?? os.freemem()) < 384 * 1024 * 1024)
      throw new Error('Недостаточно свободной памяти');
    this.stopRequested = false;
    this.state.stopping = false;
    this.state.scanning = true;
    this.emit();
    try {
      await this.equipmentTask?.catch(() => {});
      await this.refresh();
      if (!this.session) {
        this.session = path.join(this.root, 'sessions', randomUUID());
        await fs.mkdir(path.join(this.session, 'input'), { recursive: true, mode: 0o700 });
        this.settings.sessions ||= {};
        this.settings.sessions[this.state.selected.id] = this.session;
        await atomicJson(this.settingsPath, this.settings);
      }
      await fs.rm(path.join(this.session, 'input/.cancel'), { force: true });
      await this.run(['state', this.state.selected.id, path.join(this.session, 'state.json')]);
      if (this.stopRequested) {
        this.state.scanning = false;
        this.state.stopping = false;
        await this.log('Сканирование отменено до запуска');
        return this.state;
      }
      this.state.stopping = false;
      this.state.scanning = true;
      this.emit();
      await this.log('Начато сканирование', this.state.selected.title);
      if (dpi === 300 && this.settings.retry600Used) {
        delete this.settings.retry600Used[this.state.selected.id];
        if (this.settings.retry600Disabled) delete this.settings.retry600Disabled[this.state.selected.id];
        await atomicJson(this.settingsPath, this.settings);
      }
      this.scanningTask = this.acquire(dpi);
      return this.state;
    } catch (error) {
      this.state.scanning = false;
      this.emit();
      throw error;
    }
  }

  async acquire(dpi = 300) {
    const session = this.session;
    const output = path.join(session, 'output');
    let processing = false;
    let latest = '';
    const update = async (final = false) => {
      if (processing) return;
      processing = true;
      try {
        const files = (await fs.readdir(path.join(session, 'input'))).filter((f) =>
          f.endsWith('.png'),
        );
        const signature = files.join(',');
        if (!files.length || (!final && signature === latest)) return;
        latest = signature;
        await this.run([
          final ? 'process' : 'process-live',
          path.join(session, 'input'),
          output,
          this.state.selected.id,
          path.join(session, 'state.json'),
        ]);
        await this.loadScan();
      } catch (error) {
        await this.log('Ошибка обработки скана', error.message);
      } finally {
        processing = false;
      }
    };
    const timer = setInterval(() => update(), 1200);
    let checkingMemory = false;
    const memoryTimer = setInterval(async () => {
      if (checkingMemory) return;
      checkingMemory = true;
      try {
        this.state.memoryAvailable = (await this.run(['resources'])).memory_available;
        if (this.state.memoryAvailable < 256 * 1024 * 1024) await this.stopScan();
      } catch (error) {
        await this.log('Ошибка проверки памяти', error.message);
      } finally {
        checkingMemory = false;
      }
    }, 1500);
    try {
      await this.run(['scan', path.join(session, 'input'), '10000', '--dpi=' + dpi]);
    } catch (error) {
      await this.log('Сканирование остановлено', error.message);
    } finally {
      clearInterval(timer);
      clearInterval(memoryTimer);
      this.state.scanning = false;
      this.state.stopping = false;
      this.state.processing = true;
      this.emit();
      while (processing) await new Promise((resolve) => setTimeout(resolve, 100));
      await update(true);
      if (dpi === 600) {
        this.settings.retry600Used ||= {};
        this.settings.retry600Used[this.state.selected.id] = true;
        await atomicJson(this.settingsPath, this.settings);
      }
      this.state.processing = false;
      await this.log(
        'Сканирование завершено',
        `Бланков: ${this.state.scan.pages.length}. Спорных: ${this.state.scan.disputes}`,
      );
      this.emit();
    }
  }

  async stopScan() {
    if (this.state.scanning) {
      this.stopRequested = true;
      if (this.session)
        await fs.writeFile(path.join(this.session, 'input/.cancel'), '', { mode: 0o600 });
      this.state.stopping = true;
      this.emit();
    }
    return this.state;
  }

  async reset() {
    if (this.state.scanning || this.state.processing)
      throw new Error('Дождитесь остановки сканирования');
    if (!this.session) return this.state;
    if (await readJson(path.join(this.session, 'output/attempt.json'), null))
      throw new Error('Результат отправки требует проверки. Исходники сохранены');
    await fs.rm(this.session, { recursive: true, force: true });
    delete this.settings.sessions[this.state.selected.id];
    await atomicJson(this.settingsPath, this.settings);
    this.session = null;
    this.images.clear();
    this.state.scan = { pages: [], disputes: 0, ready: false };
    await this.log('Очередь сканирования сброшена');
    return this.state;
  }

  async verify({ stem, field, index, value, type, code, edits }) {
    if (this.state.scanning || this.state.processing || !this.images.has(stem))
      throw new Error('Дождитесь обработки сканов');
    const output = path.join(this.session, 'output');
    if (edits) {
      const fields = this.images.get(stem).fields || {};
      if (
        !Array.isArray(edits) ||
        edits.length > 2000 ||
        !edits.every(
          (edit) =>
            typeof edit.field === 'string' &&
            Array.isArray(fields[edit.field]) &&
            typeof edit.value === 'string' &&
            (edit.value === '' ||
              (edit.value.length === fields[edit.field].length && /^\d+$/.test(edit.value))),
        )
      )
        throw new Error('Проверьте количество цифр в каждом поле');
      const ids = new Set(await readJson(path.join(process.env.DE_DATA || path.join(os.homedir(), '.local/share/de-station/current/share/de-station'), 'ids.json'), []));
      if (edits.some((edit) => fields[edit.field].length === 13 && edit.value && !ids.has(edit.value)))
        throw new Error('Номер отсутствует в ids.json');
      this.state.processing = true;
      this.emit();
      try {
        for (const edit of edits)
          await this.run(['correct-field', output, stem, edit.field, edit.value]);
        await this.log('Подтверждён спорный бланк', stem);
      } finally {
        this.state.processing = false;
        await this.loadScan();
      }
      return this.state;
    }
    if (field) {
      if (
        typeof field !== 'string' ||
        !Number.isInteger(index) ||
        index < 0 ||
        typeof value !== 'string' ||
        value.length > 8
      )
        throw new Error('Неверное исправление');
      await this.run(['correct', output, stem, field, index, value]);
    } else {
      if (!/^[a-z0-9]{5}$/.test(type) || !/^\d{13}$/.test(code))
        throw new Error('Укажите тип и 13-значный номер');
      await this.run(['identify', output, stem, type, code]);
      await this.run([
        'process',
        path.join(this.session, 'input'),
        output,
        this.state.selected.id,
        path.join(this.session, 'state.json'),
      ]);
    }
    await this.loadScan();
    await this.log('Подтверждён спорный бланк', `${stem}: ${field || code}`);
    return this.state;
  }

  async submit() {
    if (
      this.state.scanning ||
      this.state.processing ||
      !this.state.scan.pages.length
    )
      throw new Error('Дождитесь окончания обработки сканирования');
    this.state.processing = true;
    this.emit();
    try {
      const receiptId = this.session;
      if (this.settings.retry600Used?.[this.state.selected.id]) {
        this.settings.retry600Disabled ||= {};
        this.settings.retry600Disabled[this.state.selected.id] = true;
        this.state.scan.retry600 = false;
        await atomicJson(this.settingsPath, this.settings);
      }
      const submittedManifest = await readJson(path.join(this.session, 'output/session.json'), {});
      const result = await this.run(['submit', path.join(this.session, 'output')]);
      if (result.status === 'delivered' || result.status === 'partial') {
        if (result.status === 'partial') {
          const remaining = await readJson(path.join(this.session, 'output/session.json'), {});
          const stems = new Set((remaining.pages || []).map((page) => page.stem));
          submittedManifest.pages = submittedManifest.pages.filter((page) => !stems.has(page.stem));
          const codes = new Set(submittedManifest.pages.map((page) => page.identity?.code));
          if (submittedManifest.linking?.chains)
            submittedManifest.linking.chains = submittedManifest.linking.chains.filter((chain) => codes.has(chain.title));
        }
        const digest = createHash('sha256').update(JSON.stringify(submittedManifest.pages.map((page) => page.stem).sort())).digest('hex');
        await this.rememberSubmission(submittedManifest, receiptId + ':' + digest);
      }
      await this.log('Отправка материалов', JSON.stringify(result));
      await this.loadScan();
      if (this.settings.retry600Used?.[this.state.selected.id]) this.state.scan.retry600 = false;
      if (result.status === 'delivered') {
        delete this.settings.sessions[this.state.selected.id];
        await atomicJson(this.settingsPath, this.settings);
        this.session = null;
        this.images.clear();
        this.state.scan = { pages: [], disputes: 0, ready: false };
        await this.protocol().catch((error) =>
          this.log('Ошибка обновления протокола', error.message),
        );
      } else if (result.status === 'partial') {
        this.state.scan.notice = 'Связанные цепочки отправлены. Остальные бланки сохранены в очереди';
      } else if (result.ready === false && !result.status) {
        this.state.scan.notice = 'Нет успешно связанных цепочек для отправки. Бланки сохранены';
      } else {
        const manifest = await readJson(path.join(this.session, 'output/session.json'), {});
        if (
          manifest.status !== 'committed' &&
          result.status !== 'committed' &&
          result.status !== 'cleaned'
        )
          this.state.scan.notice = 'Ответ сервера сохранён. Проверьте журнал отправки';
      }
      return this.state;
    } finally {
      this.state.processing = false;
      this.emit();
    }
  }

  async print(data) {
    const key = data.trial !== undefined ? 'trial-' + data.trial : data.extra === undefined ? String(data.group) : 'extra';
    const action = data.download ? 'download' : 'print';
    this.state.printQueue ||= [];
    if (this.state.printQueue.some((job) => job.key === key && job.action === action))
      throw new Error('Это задание уже в очереди');
    const job = { key, action };
    this.state.printQueue.push(job);
    this.emit();
    const previous = this.printTask || Promise.resolve();
    const task = previous.catch(() => {}).then(() => {
      if (this.closed) throw new Error('Программа закрывается');
      return this.printJob(data);
    });
    this.printTask = task;
    try { return await task; }
    finally {
      this.state.printQueue = this.state.printQueue.filter((item) => item !== job);
      if (this.printTask === task) this.printTask = null;
      this.emit();
    }
  }

  async printJob({ group, extra, trial, download = false }) {
    if (trial === undefined && !this.state.selected) throw new Error('Не выбрана работа');
    if (trial !== undefined && (!Number.isInteger(trial) || trial < 0 || trial > 4))
      throw new Error('Тестовый бланк не найден');
    const printer = download ? null : this.requireDevice('printer');
    const selected =
      trial === undefined
        ? { ...this.state.selected }
        : { title: this.state.trials.find((row) => row.id === trial)?.name || 'Тестовая печать' };
    if (this.state.printing) throw new Error('Дождитесь завершения печати');
    if (extra !== undefined && (!Number.isInteger(extra) || extra < 1 || extra > 200))
      throw new Error('Допустимо от 1 до 200 бланков');
    if (
      trial === undefined &&
      extra === undefined &&
      !this.state.groups.some((g) => g.id === group)
    )
      throw new Error('Группа не найдена');
    const key =
      trial !== undefined ? 'trial-' + trial : extra === undefined ? String(group) : 'extra';
    this.state.printing = { key, download, action: download ? 'download' : 'print', phase: 'preparing' };
    this.printAbort = new AbortController();
    this.emit();
    const file = path.join(this.root, `print-${randomUUID()}.pdf`);
    try {
      let pdf, printedPages;
      if (trial !== undefined) {
        if (!this.state.trials[trial]?.ready || !this.trialFiles?.has(trial))
          throw new Error('Дождитесь подготовки тестовых бланков');
        pdf = await fs.readFile(this.trialFiles.get(trial));
      } else if (extra !== undefined) {
        if (!this.templates) this.templates = await this.request('/works/station/templates');
        let pending = this.settings.pendingExtra;
        if (pending && (pending.work !== selected.id || pending.count !== extra))
          throw new Error(
            `Повторите выдачу ${pending.count} дополнительных бланков в прежней работе: результат предыдущего запроса ещё не подтверждён`,
          );
        if (!pending) {
          pending = { work: selected.id, count: extra, request_id: randomUUID() };
          this.settings.pendingExtra = pending;
          await atomicJson(this.settingsPath, this.settings);
          await this.log('Запрошены дополнительные номера', JSON.stringify(pending));
        }
        const issuance =
          pending.issuance ||
          (await this.request(`/works/${selected.id}/station/extra-numbers`, {
            method: 'POST',
            body: { count: extra, request_id: pending.request_id },
            signal: this.printAbort.signal,
          }));
        pending.issuance = issuance;
        await atomicJson(this.settingsPath, this.settings);
        await this.log('Выданы номера дополнительных бланков', JSON.stringify(issuance));
        pdf = await this.compose({ templates: this.templates, issuance, work: selected.id });
      } else {
        if (!this.templates) this.templates = await this.request('/works/station/templates');
        const plan = await this.request(`/works/${selected.id}/station/materials/${group}/plan`, {
          signal: this.printAbort.signal,
        });
        if (plan.template_version !== this.templates.version)
          this.templates = await this.request('/works/station/templates');
        if (plan.template_version !== this.templates.version)
          throw new Error('Версия шаблонов изменилась. Повторите получение комплекта');
        pdf = await this.compose({ templates: this.templates, plan, work: selected.id });
        printedPages = plan.pages.length;
      }
      if (this.printAbort.signal.aborted) throw new Error('Печать отменена');
      await fs.writeFile(file, pdf, { mode: 0o600 });
      if (extra !== undefined) {
        delete this.settings.pendingExtra;
        await atomicJson(this.settingsPath, this.settings);
      }
      if (download) {
        await fs.mkdir(this.downloads, { recursive: true });
        const destination = path.join(
          this.downloads,
          `${trial === undefined ? 'Бланки-' + key : 'Апробация-' + (trial + 1)}-${Date.now()}-${randomUUID().slice(0, 8)}.pdf`,
        );
        await fs.copyFile(file, destination, fs.constants.COPYFILE_EXCL);
        await this.log('PDF сохранён в Загрузки', destination);
      } else {
        const job = await this.run(['print', printer, file]);
        if (this.printAbort.signal.aborted) {
          await this.run(['cancel-print', printer, job.job]);
          throw new Error('Печать отменена');
        }
        await this.log(
          'Задание печати отправлено',
          JSON.stringify({ job: job.job, printer, work: selected.id, packet: key }),
        );
        this.state.printing = { ...this.state.printing, phase: 'printing', job: job.job, printer };
        this.emit();
        let done = false;
        for (let attempt = 0; attempt < 7200; attempt++) {
          const jobs = await this.run(['print-jobs', printer]);
          const current = jobs.find((j) => j.id === job.job);
          if (current?.state === 9) {
            done = true;
            break;
          }
          if (current?.state === 7) throw new Error('Печать отменена');
          if (current?.state === 8) throw new Error('Принтер прервал задание');
          if (!current)
            throw new Error('Принтер не подтвердил завершение. Проверьте очередь печати');
          await new Promise((resolve) => setTimeout(resolve, 1000));
        }
        if (!done) throw new Error('Истекло время ожидания принтера');
        await this.log('Печать завершена', `${selected.title}, комплект ${key}`);
      }
      if (trial === undefined && extra === undefined) {
        const updated_at = new Date().toISOString();
        this.settings.pendingPrintEvents ||= [];
        this.settings.pendingPrintEvents.push({
          work: selected.id,
          group,
          updated_at,
          body: {
            action: download ? 'download' : 'print',
            pages: printedPages,
            request_id: randomUUID(),
          },
        });
        await atomicJson(this.settingsPath, this.settings);
        if (this.serverProtocol?.work_id === selected.id) {
          this.state.protocol = this.mergeProtocol(this.serverProtocol);
          this.emit();
        }
        await this.flushPrintEvents();
        const row = this.state.groups.find((row) => row.id === group);
        if (row && !download) {
          row.last_printed_at = updated_at;
          row.printed_by = this.state.user;
        }
        await this.protocol().catch((error) =>
          this.log('Ошибка обновления протокола', error.message),
        );
      }
      return { message: download ? 'PDF сохранён в папку «Загрузки»' : 'Печать завершена' };
    } finally {
      await fs.rm(file, { force: true });
      this.state.printing = null;
      this.printAbort = null;
      this.emit();
    }
  }

  compose(data, tracked = true) {
    return new Promise((resolve, reject) => {
      const worker = new Worker(path.join(__dirname, 'pdf-worker.cjs'), { workerData: data });
      this.pdfWorkers ||= new Set();
      this.pdfWorkers.add(worker);
      if (tracked) this.pdfWorker = worker;
      worker.once('message', (data) => resolve(Buffer.from(data)));
      worker.once('error', reject);
      worker.once('exit', (code) => {
        this.pdfWorkers.delete(worker);
        if (this.pdfWorker === worker) this.pdfWorker = null;
        if (code !== 0) reject(new Error('Формирование PDF остановлено'));
      });
    });
  }

  async cancelPrint() {
    this.printAbort?.abort();
    if (this.pdfWorker) await this.pdfWorker.terminate();
    const job = this.state.printing;
    if (job?.job) await this.run(['cancel-print', job.printer, job.job]);
    await this.log('Запрошена отмена печати');
    return this.state;
  }

  async history() {
    return this.state.history;
  }

  async exportHistory() {
    const raw = await fs.readFile(path.join(this.root, 'events.jsonl'), 'utf8');
    const records = raw
      .trim()
      .split('\n')
      .filter(Boolean)
      .map((line) => {
        try {
          return JSON.parse(line);
        } catch {
          return { event: 'Повреждённая запись журнала', time: null, details: line };
        }
      });
    const text = records
      .map(
        (r) =>
          `${r.time ? new Date(r.time).toLocaleString('ru-RU') : 'Время не определено'}  ${r.event}\n${r.details}`,
      )
      .join('\n\n');
    const destination = path.join(this.downloads, `Станция-обработки-журнал-${Date.now()}.txt`);
    await fs.mkdir(this.downloads, { recursive: true });
    await fs.writeFile(destination, text, { mode: 0o600, flag: 'wx' });
    return { message: 'Журнал сохранён в папку «Загрузки»' };
  }

  async close() {
    this.closed = true;
    this.vault.close();
    clearInterval(this.equipmentTimer);
    clearInterval(this.deadlineTimer);
    await this.stopScan();
    await Promise.allSettled([...(this.pdfWorkers || [])].map((worker) => worker.terminate()));
  }
}

for (const [action, method] of Object.entries({ vaultRegistry: 'registry', vaultUnlock: 'unlock', vaultCreateToken: 'createToken', vaultManage: 'manage', vaultLock: 'lock', vaultCreateBank: 'createBank', vaultDeleteBank: 'deleteBank' })) {
  Controller.prototype[action] = function (data) { return this.vault[method](data); };
}

module.exports = { Controller };
