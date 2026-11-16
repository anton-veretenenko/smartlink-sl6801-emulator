/**
 * SL6801 standalone desktop shell.
 *
 * The UI is served by the Python/PyInstaller backend (sl6801-gui), which also
 * drives QEMU.  This Electron process owns the window (Chromium is bundled
 * with Electron, so no system browser is ever involved), starts the backend
 * as a child process, waits for its "GUI URL" line, and shows the UI.
 *
 * Everything writable lives outside the AppImage:
 *   $XDG_DATA_HOME/sl6801/   (default ~/.local/share/sl6801)
 *     run/                   flash-nv.bin, QMP socket, QEMU/GDB logs
 *     emulator/              writable EMU root (screenshots, tools output)
 *     logs/                  backend stdout/stderr
 *     downloads/             files exported from the UI
 */

'use strict';

const { app, BrowserWindow, Menu, dialog, ipcMain, session } = require('electron');
const { spawn } = require('node:child_process');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');

const APP_TITLE = 'SL6801 Station';
const START_TIMEOUT_MS = 45000;

// Stable WM_CLASS so the .desktop file / window manager can associate the icon.
app.setName('smartlink-sl6801');
const STOP_TIMEOUT_MS = 8000;

const DATA_DIR = path.join(
  process.env.XDG_DATA_HOME || path.join(os.homedir(), '.local', 'share'),
  'sl6801',
);
const RUN_DIR = path.join(DATA_DIR, 'run');
const EMU_DIR = path.join(DATA_DIR, 'emulator');
const LOG_DIR = path.join(DATA_DIR, 'logs');
const DOWNLOAD_DIR = path.join(DATA_DIR, 'downloads');
const STATE_FILE = path.join(DATA_DIR, 'window.json');

let mainWindow = null;
let backend = null;             // node:child_process.ChildProcess
let backendExited = false;
let backendUrl = null;
let quitting = false;
let stopPromise = null;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

function backendExecutable() {
  const candidates = [
    path.join(process.resourcesPath, 'backend', 'sl6801-gui'),
    path.join(__dirname, '..', 'dist', 'sl6801-gui', 'sl6801-gui'),
    path.join(__dirname, '..', '..', 'dist', 'sl6801-gui', 'sl6801-gui'),
  ];
  for (const candidate of candidates) {
    if (fs.existsSync(candidate)) return candidate;
  }
  return candidates[0];
}

function iconPath() {
  const appdir = process.env.SL6801_APPDIR || process.env.APPDIR;
  if (!appdir) return undefined;
  const candidate = path.join(appdir, 'smartlink-sl6801.png');
  return fs.existsSync(candidate) ? candidate : undefined;
}

function ensureDirs() {
  const dirs = [
    DATA_DIR,
    RUN_DIR,
    EMU_DIR,
    path.join(EMU_DIR, 'screenshots'),
    LOG_DIR,
    DOWNLOAD_DIR,
  ];
  for (const dir of dirs) fs.mkdirSync(dir, { recursive: true });
}

function newLogPath() {
  const stamp = new Date().toISOString().replace(/[:.]/g, '-');
  return path.join(LOG_DIR, `backend-${stamp}.log`);
}

function shellLog(message) {
  try {
    fs.appendFileSync(
      path.join(LOG_DIR, 'shell.log'),
      `${new Date().toISOString()} ${message}\n`,
    );
  } catch (_) {
    /* logging must never break the app */
  }
}

function safeFileName(name, fallback = 'file') {
  const base = path
    .basename(String(name || fallback))
    .replace(/[\u0000-\u001f<>:"/\\|?*]+/g, '_')
    .trim();
  if (!base || base === '.' || base === '..') return fallback;
  return base.slice(0, 180);
}

function uniquePathIn(dir, name) {
  let candidate = path.join(dir, name);
  if (!fs.existsSync(candidate)) return candidate;
  const ext = path.extname(name);
  const stem = path.basename(name, ext);
  for (let i = 2; i < 1000; i += 1) {
    candidate = path.join(dir, `${stem}-${i}${ext}`);
    if (!fs.existsSync(candidate)) return candidate;
  }
  return path.join(dir, `${stem}-${Date.now()}${ext}`);
}

function uniqueDownloadPath(name) {
  return uniquePathIn(DOWNLOAD_DIR, safeFileName(name, 'download'));
}

function requestDataToBuffer(data) {
  if (Buffer.isBuffer(data)) return data;
  if (data instanceof ArrayBuffer) return Buffer.from(new Uint8Array(data));
  if (ArrayBuffer.isView(data)) {
    return Buffer.from(data.buffer, data.byteOffset, data.byteLength);
  }
  if (Array.isArray(data)) return Buffer.from(data);
  throw new Error('saveFile: data must be an ArrayBuffer, Uint8Array or byte array');
}

// Renderer-triggered save with a native GTK dialog.  In headless test runs
// SL6801_SAVE_TEST=<dir> bypasses the dialog and writes into that directory.
function registerSaveHandler() {
  ipcMain.handle('sl-save-file', async (event, opts) => {
    if (!opts || typeof opts !== 'object') {
      throw new Error('invalid save request');
    }
    const name = safeFileName(opts.suggestedName, 'sl6801-file.bin');
    const buffer = requestDataToBuffer(opts.data);
    const testDir = process.env.SL6801_SAVE_TEST;

    if (testDir) {
      fs.mkdirSync(testDir, { recursive: true });
      const target = uniquePathIn(testDir, name);
      fs.writeFileSync(target, buffer);
      shellLog(`save(test): ${target} (${buffer.length} bytes)`);
      return { canceled: false, path: target, test: true };
    }

    const ext = String(opts.ext || path.extname(name).replace(/^\./, ''))
      .replace(/^\./, '');
    const filters = ext
      ? [{ name: opts.description || 'File', extensions: [ext] }]
      : [];
    const options = {
      title: opts.title || 'Save file',
      defaultPath: path.join(DOWNLOAD_DIR, name),
      filters,
    };

    const owner = BrowserWindow.fromWebContents(event.sender) || mainWindow;
    let result;
    if (owner && !owner.isDestroyed()) {
      result = await dialog.showSaveDialog(owner, options);
    } else {
      result = await dialog.showSaveDialog(options);
    }
    if (result.canceled || !result.filePath) {
      return { canceled: true };
    }
    fs.writeFileSync(result.filePath, buffer);
    shellLog(`save: ${result.filePath} (${buffer.length} bytes)`);
    return { canceled: false, path: result.filePath };
  });
}

function loadWindowState() {
  try {
    const state = JSON.parse(fs.readFileSync(STATE_FILE, 'utf8'));
    if (state && Number.isFinite(state.width) && Number.isFinite(state.height)) {
      return state;
    }
  } catch (_) {
    /* first run or corrupt state: use defaults */
  }
  return { width: 1500, height: 1000 };
}

function saveWindowState() {
  if (!mainWindow || mainWindow.isDestroyed()) return;
  try {
    const bounds = mainWindow.getBounds();
    fs.writeFileSync(STATE_FILE, JSON.stringify({
      x: bounds.x,
      y: bounds.y,
      width: bounds.width,
      height: bounds.height,
      maximized: mainWindow.isMaximized(),
    }));
  } catch (_) {
    /* best effort */
  }
}

// ---------------------------------------------------------------------------
// Backend
// ---------------------------------------------------------------------------

function startBackend() {
  const exe = backendExecutable();
  if (!fs.existsSync(exe)) {
    throw new Error(`backend executable missing: ${exe}`);
  }

  const logPath = newLogPath();
  const logStream = fs.createWriteStream(logPath, { flags: 'a' });
  const env = {
    ...process.env,
    // The AppImage is mounted read-only.  PyInstaller's entry point uses
    // os.environ.setdefault(), so these overrides win over bundled paths.
    GUI_RUN_DIR: RUN_DIR,
    SL6801_EMU: EMU_DIR,
    GUI_FPS: process.env.GUI_FPS || '30',
    PYTHONUNBUFFERED: '1',
  };
  delete env.ELECTRON_RUN_AS_NODE;

  const child = spawn(
    exe,
    ['--host', '127.0.0.1', '--port', '0', '--fps', env.GUI_FPS, '--no-open'],
    {
      cwd: DATA_DIR,
      env,
      detached: true,
      stdio: ['ignore', 'pipe', 'pipe'],
    },
  );
  backend = child;

  let buffer = '';
  let settled = false;
  let resolveReady;
  let rejectReady;
  const ready = new Promise((resolve, reject) => {
    resolveReady = resolve;
    rejectReady = reject;
  });

  const settle = (err, url) => {
    if (settled) return;
    settled = true;
    clearTimeout(timer);
    if (err) rejectReady(err);
    else resolveReady(url);
  };

  const timer = setTimeout(() => {
    settle(new Error(
      `backend did not report a URL within ${START_TIMEOUT_MS / 1000}s.\n` +
      `Log: ${logPath}`,
    ));
  }, START_TIMEOUT_MS);

  const onChunk = (chunk) => {
    logStream.write(chunk);
    if (settled) return;
    buffer += chunk;
    if (buffer.length > 128 * 1024) buffer = buffer.slice(-8192);
    const match = buffer.match(/GUI URL\s*:\s*(http:\/\/127\.0\.0\.1:\d+\/?)/);
    if (match) {
      backendUrl = match[1].endsWith('/') ? match[1] : `${match[1]}/`;
      settle(null, backendUrl);
    }
  };

  child.stdout.setEncoding('utf8');
  child.stderr.setEncoding('utf8');
  child.stdout.on('data', onChunk);
  child.stderr.on('data', onChunk);
  child.on('error', (err) => settle(err));
  child.on('exit', (code, signal) => {
    backendExited = true;
    shellLog(`backend exit code=${code} signal=${signal}`);
    try {
      logStream.end(`\n[shell] backend exited code=${code} signal=${signal}\n`);
    } catch (_) {
      /* ignore */
    }
    if (!settled) {
      settle(new Error(
        `backend exited during startup (code=${code}, signal=${signal}).\n` +
        `Log: ${logPath}`,
      ));
    } else if (!quitting) {
      dialog.showErrorBox(
        `${APP_TITLE} — backend stopped`,
        `The Python/QEMU backend exited unexpectedly.\n` +
        `code=${code} signal=${signal}\n\nLog: ${logPath}`,
      );
      quitCleanly(1);
    }
  });

  return { child, ready, logPath };
}

async function restartBackend() {
  if (quitting) return;
  shellLog('second-instance: restarting backend');
  try {
    await stopBackend();
  } catch (_) {
    /* already gone */
  }
  stopPromise = null;
  backendExited = false;
  backend = null;
  backendUrl = null;
  try {
    const started = startBackend();
    const url = await started.ready;
    if (!mainWindow || mainWindow.isDestroyed()) return;
    await mainWindow.loadURL(url);
    mainWindow.show();
    mainWindow.focus();
  } catch (err) {
    fatal(err);
  }
}

function waitExit(child, timeoutMs) {
  if (!child || backendExited) return Promise.resolve(true);
  return new Promise((resolve) => {
    let done = false;
    const finish = (ok) => {
      if (done) return;
      done = true;
      resolve(ok);
    };
    const timer = setTimeout(() => finish(false), timeoutMs);
    child.once('exit', () => {
      clearTimeout(timer);
      finish(true);
    });
  });
}

async function stopBackend() {
  if (!backend || backendExited) return;
  if (stopPromise) return stopPromise;
  stopPromise = (async () => {
    shellLog(`stopBackend: SIGTERM pid=${backend.pid}`);
    try {
      backend.kill('SIGTERM');
    } catch (_) {
      /* already gone */
    }
    const exited = await waitExit(backend, STOP_TIMEOUT_MS);
    shellLog(`stopBackend: exited=${exited}`);
    if (!exited) {
      // Kill the whole process group: QEMU and GDB are children of the
      // backend and must not outlive the window.
      try {
        process.kill(-backend.pid, 'SIGKILL');
      } catch (_) {
        try { backend.kill('SIGKILL'); } catch (_) { /* ignore */ }
      }
      await waitExit(backend, 3000);
    }
  })();
  return stopPromise;
}

function quitCleanly(code) {
  if (quitting) return;
  quitting = true;
  shellLog(`quit: stopping backend (code=${code})`);
  stopBackend().finally(() => {
    shellLog('quit: backend stopped');
    app.exit(code);
  });
}

function fatal(err) {
  const message = String((err && err.stack) || err);
  try {
    dialog.showErrorBox(`${APP_TITLE} — startup failed`, message);
  } catch (_) {
    /* dialog may be unavailable in headless mode */
  }
  process.stderr.write(`[shell] fatal: ${message}\n`);
  quitCleanly(1);
}

// ---------------------------------------------------------------------------
// Window
// ---------------------------------------------------------------------------

function wireSession() {
  const ses = session.defaultSession;
  ses.on('will-download', (_event, item) => {
    try {
      item.setSavePath(uniqueDownloadPath(item.getFilename()));
    } catch (_) {
      /* fall back to Electron's default download folder */
    }
  });
}

async function createWindow() {
  const state = loadWindowState();
  mainWindow = new BrowserWindow({
    x: state.x,
    y: state.y,
    width: state.width,
    height: state.height,
    minWidth: 1024,
    minHeight: 720,
    show: false,
    title: APP_TITLE,
    backgroundColor: '#07090d',
    autoHideMenuBar: true,
    icon: iconPath(),
    webPreferences: {
      preload: path.join(__dirname, 'preload.js'),
      contextIsolation: true,
      nodeIntegration: false,
      sandbox: true,
      spellcheck: false,
      backgroundThrottling: false,
    },
  });

  mainWindow.setMenuBarVisibility(false);
  mainWindow.on('close', () => {
    shellLog('window close');
    saveWindowState();
  });
  mainWindow.on('closed', () => {
    shellLog('window closed');
    mainWindow = null;
    if (!quitting) app.quit();
  });

  mainWindow.webContents.setWindowOpenHandler(({ url }) => {
    // Keep every window inside the embedded Chromium: allow same-origin
    // popups (screenshot preview) and deny anything that would need the
    // system browser.
    try {
      const origin = backendUrl ? new URL(backendUrl).origin : null;
      if (origin && new URL(url).origin === origin) {
        return {
          action: 'allow',
          overrideBrowserWindowOptions: {
            width: 960,
            height: 760,
            backgroundColor: '#07090d',
            autoHideMenuBar: true,
            webPreferences: {
              preload: path.join(__dirname, 'preload.js'),
              contextIsolation: true,
              nodeIntegration: false,
              sandbox: true,
            },
          },
        };
      }
    } catch (_) {
      /* malformed URL */
    }
    return { action: 'deny' };
  });

  mainWindow.webContents.on('will-navigate', (event, url) => {
    if (!backendUrl) return;
    try {
      if (new URL(url).origin !== new URL(backendUrl).origin) {
        event.preventDefault();
      }
    } catch (_) {
      event.preventDefault();
    }
  });

  await mainWindow.loadFile(path.join(__dirname, 'splash.html'));
  mainWindow.show();
  return mainWindow;
}

// ---------------------------------------------------------------------------
// Application
// ---------------------------------------------------------------------------

if (!app.requestSingleInstanceLock()) {
  app.quit();
} else {
  app.on('second-instance', () => {
    if (!mainWindow) return;
    if (mainWindow.isMinimized()) mainWindow.restore();
    mainWindow.show();
    mainWindow.focus();
    // Do not keep a stale backend/QEMU from the previous launch: a second
    // AppImage start means the user wants a fresh session.  The backend
    // binds a new ephemeral HTTP port, so it never reuses another process.
    restartBackend();
  });

  app.whenReady().then(async () => {
    Menu.setApplicationMenu(null);
    registerSaveHandler();
    try {
      ensureDirs();
      wireSession();
      await createWindow();
    } catch (err) {
      fatal(err);
      return;
    }

    let started;
    try {
      started = startBackend();
    } catch (err) {
      fatal(err);
      return;
    }

    try {
      const url = await started.ready;
      if (!mainWindow || mainWindow.isDestroyed()) return;
      await mainWindow.loadURL(url);
      mainWindow.setTitle('SL6801 // EMULATOR CONSOLE');
      mainWindow.show();
      mainWindow.focus();
    } catch (err) {
      fatal(err);
    }
  });

  app.on('window-all-closed', () => {
    shellLog('window-all-closed');
    if (!quitting) app.quit();
  });

  app.on('before-quit', (event) => {
    shellLog(`before-quit quitting=${quitting}`);
    // Never let Electron fall through and exit before the backend (and its
    // QEMU/GDB children) is reaped.  quitCleanly() finishes with app.exit().
    event.preventDefault();
    if (quitting) return;
    quitCleanly(0);
  });

  process.on('SIGINT', () => app.quit());
  process.on('SIGTERM', () => app.quit());

  process.on('uncaughtException', (err) => fatal(err));
}
