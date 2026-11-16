'use strict';

// Minimal, sandbox-friendly bridge for the embedded UI.  Only the save
// channel is exposed; the renderer never gets Node.js or the filesystem.
const { contextBridge, ipcRenderer } = require('electron');

contextBridge.exposeInMainWorld('slShell', {
  saveFile: (opts) => ipcRenderer.invoke('sl-save-file', opts),
});
