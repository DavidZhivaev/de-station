const {
  app,
  BrowserWindow,
  ipcMain,
  protocol,
  net,
  nativeImage,
  screen,
} = require('electron');
const path = require('node:path');
const fs = require('node:fs/promises');
const { pathToFileURL } = require('node:url');
const { Controller } = require('./controller.cjs');

protocol.registerSchemesAsPrivileged([
  { scheme: 'station', privileges: { standard: true, secure: true, supportFetchAPI: true } },
]);
if (!app.commandLine.hasSwitch('user-data-dir'))
  app.setPath('userData', path.join(app.getPath('appData'), 'DE Станция'));
app.setName('Станция обработки');
if (process.platform === 'linux') app.setDesktopName('station-processing.desktop');
const preview = process.argv.includes('--preview');
if (!app.requestSingleInstanceLock()) app.quit();
let window, controller;
app.on('second-instance', () => {
  if (window) {
    window.restore();
    window.maximize();
    window.focus();
  }
});
app.whenReady().then(async () => {
  const icon = nativeImage.createFromPath(path.join(__dirname, 'assets/icon.png'));
  window = new BrowserWindow({
    title: 'Станция обработки',
    width: 1920,
    height: 1080,
    show: false,
    frame: false,
    movable: false,
    roundedCorners: false,
    thickFrame: false,
    resizable: false,
    fullscreenable: false,
    backgroundColor: '#f4f6f8',
    icon,
    webPreferences: {
      preload: path.join(__dirname, 'preload.cjs'),
      contextIsolation: true,
      nodeIntegration: false,
      sandbox: true,
      partition: 'station-memory',
    },
  });
  window.setMenu(null);
  const lockWindow = () => {
    if (window.isDestroyed() || !window.isVisible() || window.isMinimized()) return;
    const area = screen.getPrimaryDisplay().workArea;
    const bounds = window.getBounds();
    if (['x', 'y', 'width', 'height'].some((key) => bounds[key] !== area[key]))
      window.setBounds(area);
  };
  window.on('will-move', (event) => event.preventDefault());
  window.on('move', lockWindow);
  window.on('resize', lockWindow);
  window.on('restore', lockWindow);
  window.on('unmaximize', () => setTimeout(lockWindow, 0));
  screen.on('display-metrics-changed', lockWindow);
  window.maximize();
  window.on('unmaximize', () => window.maximize());
  window.webContents.setWindowOpenHandler(() => ({ action: 'deny' }));
  window.webContents.on('will-navigate', (event) => event.preventDefault());
  window.webContents.session.setPermissionRequestHandler((_contents, _permission, callback) =>
    callback(false),
  );
  controller = new Controller(
    path.join(app.getPath('userData'), preview ? 'preview' : 'station'),
    app.getPath('downloads'),
    (state) => {
      if (!window.isDestroyed()) window.webContents.send('state', state);
    },
  );
  const actions = new Set([
    'vaultRegistry', 'vaultUnlock', 'vaultCreateToken', 'vaultManage', 'vaultLock', 'vaultCreateBank', 'vaultDeleteBank',
    'initialize',
    'login',
    'works',
    'select',
    'scan',
    'stopScan',
    'reset',
    'submit',
    'verify',
    'print',
    'cancelPrint',
    'history',
    'exportHistory',
    'printGroups',
    'protocol',
    'protocolFile',
    'clearGroup',
    'trials',
    'trialScan',
  ]);
  require('electron').powerMonitor.on('lock-screen', () => controller.vault.reset(true).catch(() => {}));
  ipcMain.handle('station', async (event, action, data) => {
    if (
      event.sender !== window.webContents ||
      event.senderFrame !== window.webContents.mainFrame ||
      !actions.has(action)
    )
      throw new Error('Недопустимый запрос');
    if (preview) return require('./preview.cjs').call(action, data);
    try {
      if (action !== 'initialize' && action !== 'login' && !controller.state.authenticated)
        throw new Error('Войдите в программу');
      const result = await controller[action](data);
      return { ok: true, result };
    } catch (error) {
      if (controller.state.initialized && !action.startsWith('vault'))
        await controller.log('Ошибка', `${action}: ${error.message}`);
      if (controller.state.initialized && action.startsWith('vault'))
        await controller.log('Операция с токеном отклонена', JSON.stringify({ operation: action, token_id: /^[0-9a-f]{32}$/.test(data?.token_id) ? data.token_id : null, owner_id: [...controller.vault.connected.values()].find((token) => token.token_id === data?.token_id)?.owner_id || null, actor_id: controller.vault.user?.user_id || null, station: controller.vault.station }));
      return { ok: false, error: error.message };
    }
  });
  ipcMain.on('window', (event, action) => {
    if (event.sender !== window.webContents) return;
    if (action === 'minimize') window.minimize();
    if (action === 'close') window.close();
  });
  window.webContents.session.protocol.handle('station', async (request) => {
    const url = new URL(request.url);
    const stem = url.pathname.slice(1);
    if (!/^[a-f0-9]{64}$/.test(stem) || !controller.state.authenticated)
      return new Response('', { status: 404 });
    const record = controller.images.get(stem);
    if (!record) return new Response('', { status: 404 });
    const file = ['original', 'field'].includes(url.hostname)
      ? record.original
      : record.preview || record.image || record.original;
    if (!file || !path.resolve(file).startsWith(path.resolve(controller.session) + path.sep))
      return new Response('', { status: 403 });
    if (url.hostname === 'field') {
      const page = controller.state.scan.pages.find((p) => p.stem === stem);
      const crop = page?.crops?.[url.searchParams.get('field')];
      if (
        !crop ||
        !record.image ||
        !path.resolve(record.image).startsWith(path.resolve(controller.session) + path.sep)
      )
        return new Response('', { status: 404 });
      const image = nativeImage.createFromPath(record.image);
      const size = image.getSize();
      const b = crop.bounds;
      if (b.x + b.width > size.width || b.y + b.height > size.height)
        return new Response('', { status: 404 });
      return new Response(image.crop(b).toPNG(), {
        headers: { 'Content-Type': 'image/png', 'Cache-Control': 'no-store' },
      });
    }
    return net.fetch(pathToFileURL(file).href);
  });
  window.once('ready-to-show', () => {
    window.maximize();
    window.show();
    lockWindow();
  });
  await window.loadFile(path.join(__dirname, 'index.html'), {
    query: preview ? { preview: '1' } : {},
  });
  if (process.env.DE_SCREENSHOT_DIR && preview) {
    await fs.mkdir(process.env.DE_SCREENSHOT_DIR, { recursive: true });
    for (const screen of ['works', 'scanning', 'printing', 'history', 'verify', 'extra']) {
      await window.webContents.executeJavaScript(`window.showPreview(${JSON.stringify(screen)})`);
      await new Promise((resolve) => setTimeout(resolve, 600));
      const image = await window.webContents.capturePage();
      await fs.writeFile(path.join(process.env.DE_SCREENSHOT_DIR, `${screen}.png`), image.toPNG());
    }
    await window.webContents.executeJavaScript("window.showPreview('works')");
  }
});
app.on('window-all-closed', () => app.quit());
let quitting = false;
app.on('before-quit', (event) => {
  if (!controller || quitting) return;
  event.preventDefault();
  quitting = true;
  controller.close().finally(() => app.quit());
});
