const { contextBridge, ipcRenderer } = require('electron');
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
contextBridge.exposeInMainWorld('station', {
  call(action, data = {}) {
    if (!actions.has(action)) return Promise.reject(new Error('Неизвестная команда'));
    return ipcRenderer.invoke('station', action, data);
  },
  subscribe(listener) {
    const receive = (_event, data) => listener(data);
    ipcRenderer.on('state', receive);
    return () => ipcRenderer.removeListener('state', receive);
  },
  window(action) {
    if (['minimize', 'close'].includes(action)) ipcRenderer.send('window', action);
  },
});
