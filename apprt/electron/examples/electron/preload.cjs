const { contextBridge, ipcRenderer } = require('electron');
contextBridge.exposeInMainWorld('purplish', { url: () => ipcRenderer.invoke('purplish:url') });
