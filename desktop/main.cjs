const { app, BrowserWindow, ipcMain, protocol, net, session, nativeImage } = require('electron');
const path = require('node:path');
const fs = require('node:fs/promises');
const { pathToFileURL } = require('node:url');
const { Controller } = require('./controller.cjs');

protocol.registerSchemesAsPrivileged([
  { scheme: 'station', privileges: { standard: true, secure: true, supportFetchAPI: true } },
]);
app.setName('DE Станция');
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
    title: 'DE Станция',
    width: 1920,
    height: 1080,
    show: false,
    frame: false,
    resizable: false,
    fullscreenable: false,
    backgroundColor: '#f4f6f8',
    icon,
    webPreferences: {
      preload: path.join(__dirname, 'preload.cjs'),
      contextIsolation: true,
      nodeIntegration: false,
      sandbox: true,
    },
  });
  window.setMenu(null);
  window.maximize();
  window.on('unmaximize', () => window.maximize());
  window.webContents.setWindowOpenHandler(() => ({ action: 'deny' }));
  window.webContents.on('will-navigate', (event) => event.preventDefault());
  session.defaultSession.setPermissionRequestHandler((_contents, _permission, callback) =>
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
    'initialize',
    'login',
    'logout',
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
  ]);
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
      if (controller.state.initialized)
        await controller.log('Ошибка', `${action}: ${error.message}`);
      return { ok: false, error: error.message };
    }
  });
  ipcMain.on('window', (event, action) => {
    if (event.sender !== window.webContents) return;
    if (action === 'minimize') window.minimize();
    if (action === 'close') window.close();
  });
  protocol.handle('station', async (request) => {
    const url = new URL(request.url);
    const stem = url.pathname.slice(1);
    if (!/^[a-f0-9]{64}$/.test(stem) || !controller.state.authenticated)
      return new Response('', { status: 404 });
    const record = controller.images.get(stem);
    if (!record) return new Response('', { status: 404 });
    const file =
      url.hostname === 'original'
        ? record.original
        : record.preview || record.image || record.original;
    if (!file || !path.resolve(file).startsWith(path.resolve(controller.session) + path.sep))
      return new Response('', { status: 403 });
    return net.fetch(pathToFileURL(file).href);
  });
  window.once('ready-to-show', () => {
    window.maximize();
    window.show();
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
