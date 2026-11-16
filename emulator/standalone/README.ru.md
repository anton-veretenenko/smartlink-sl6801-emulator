[English](README.md) · **Русский**

# Standalone GUI

Два уровня упаковки:

1. **PyInstaller onedir** — каталог `emulator/standalone/dist/sl6801-gui/` с Python-модулями,
   QEMU, образами и веб-ассетами (GDB опционально). Используется как backend.
2. **Один файл AppImage с встроенным браузером (Electron)** — рекомендуемый
   вариант для запуска двойным кликом без системного браузера и без Python
   на машине пользователя.

---

## 1. AppImage + встроенный Chromium (основной вариант)

### Почему Electron, а не pywebview/Tauri

| Вариант | Браузер | «Один файл» | Итог |
|---|---|---|---|
| **Electron** | Chromium внутри Electron | да, AppImage ~152 MiB | **выбран** |
| pywebview + PyInstaller | WebKitGTK (системный `libwebkit2gtk-4.1`) | только с `linuxdeploy-plugin-gtk`; тянет GTK/WebKit, сотни МБ, версии WebKit/GTK должны совпасть с системой | хрупко |
| Tauri 2 | системный WebKitGTK | нет: WebKitGTK не бандлится, на Linux всё равно нужен системный webview | не подходит под «всё в одном» |
| CEF / pycef | Chromium внутри | да, но биндинги старые, поддержка Python-версий отстаёт | не выбран |

Electron даёт предсказуемый Chromium (не зависит от системного браузера и
WebKitGTK), упаковывается в один AppImage и хорошо документирован.
Python/QEMU остаются sidecar-процессом — ровно тот же PyInstaller-bundle.

### Сборка

```bash
./emulator/standalone/appimage/build_appimage.sh
```

Что нужно на машине сборки:

- `curl`, `unzip`, `mksquashfs` (пакет `squashfs-tools`);
- рабочий `emulator/standalone/dist/sl6801-gui/sl6801-gui` (если его нет, скрипт
  вызовет `emulator/standalone/build.sh`);
- интернет для первого скачивания Electron и appimagetool (кладутся в
  `emulator/standalone/.cache/`, повторная сборка работает офлайн);
- для иконки: `inkscape` или ImageMagick (`convert`).

Переменные:

```bash
ELECTRON_VERSION=45.2.3   # версия Electron
SL6801_CACHE=...          # каталог кеша (по умолчанию emulator/standalone/.cache)
KEEP_APPDIR=1             # оставить staged AppDir для отладки
SKIP_BACKEND_BUILD=1      # не пересобирать PyInstaller-bundle
```

Результат:

```
emulator/standalone/dist/SL6801-Station-x86_64.AppImage   (~151 MiB)
```

Публичная сборка **не содержит** `rom.bin` / `dump.bin` /
`bank_00400000.bin`: при первом запуске GUI показывает окно
**Bring your own dump** (два файла + drag-n-drop). Для личной сборки с
дампами: `SL6801_BUNDLE_DUMPS=1 ./emulator/standalone/build.sh`; такой
AppImage не выкладывать в публичный релиз.

Состав AppImage (несжатый AppDir ~418 MiB):

| Компонент | Размер | Примечание |
|---|---:|---|
| Electron 45.2.3 (Chromium) | ~275 MiB | сам браузер + ICU, ffmpeg, SwiftShader |
| Python/Pillow backend (без QEMU) | ~41 MiB | Python runtime, Pillow, `server.py`, `runner.py`, hw-модули |
| `bin/qemu-system-arm` + `qemu-portable/` | ~85 MiB | portable-сборка (`emulator/qemu/portable`) + обёртка `LD_LIBRARY_PATH` |
| `bin/gdb` + ncurses | ~11 MiB | boot-патч ViewTask |
| образы/прошивка/веб-ассеты | ~3.5 MiB | rom.bin, bank_00400000.bin, dump.bin, rom_stub.bin, static |

Структура:

```
AppDir/
  AppRun
  smartlink-sl6801.desktop
  smartlink-sl6801.png
  .DirIcon
  usr/bin/smartlink-sl6801 -> ../lib/smartlink-sl6801/electron
  usr/lib/smartlink-sl6801/                 # Electron runtime
  usr/lib/smartlink-sl6801/resources/app/   # main.js, preload.js, splash.html, package.json
  usr/lib/smartlink-sl6801/resources/backend/  # PyInstaller onedir + QEMU
  usr/share/applications/...
  usr/share/icons/hicolor/256x256/apps/...
```

### Запуск

```bash
chmod +x SL6801-Station-x86_64.AppImage
./SL6801-Station-x86_64.AppImage          # или двойной клик
```

Если в системе нет FUSE (контейнер, минимальная установка):

```bash
./SL6801-Station-x86_64.AppImage --appimage-extract-and-run
```

`--appimage-extract-and-run` распаковывает AppImage в
`/tmp/appimage_extracted_*` (~409 MiB) и **не удаляет** каталог после выхода —
его можно удалить вручную. Обычный FUSE-запуск монтирует squashfs в
`/tmp/.mount_*` и размонтирует автоматически.

### Куда пишутся данные

AppImage монтируется read-only, поэтому все изменяемые пути уводятся в
пользовательский каталог:

```
$XDG_DATA_HOME/sl6801/            (по умолчанию ~/.local/share/sl6801)
  run/           flash-nv.bin, qmp.sock, qemu.log, patch.log, m2_tasks_local.gdb
  emulator/      writable EMU root; screenshots/gui_*.png
  logs/          backend-*.log (stdout/stderr backend), shell.log
  downloads/     файлы, сохранённые из UI
  window.json    размер/позиция окна
```

Переопределения, которые Electron-лаунчер выставляет backend:

- `GUI_RUN_DIR=$DATA_DIR/run`
- `SL6801_EMU=$DATA_DIR/emulator`

`entry.py` использует `os.environ.setdefault()`, поэтому эти значения
перекрывают пути внутри squashfs. QEMU, ROM, flash-образ и статика
читаются прямо из смонтированного AppImage.

### Поведение встроенного браузера

- UI открывается в `BrowserWindow` Electron (`http://127.0.0.1:<random>/`),
  системный браузер не запускается: backend стартует с `--no-open`,
  `window.open`/`will-navigate` ограничены origin backend'а.
- Backend поднимается с `--port 0`; Electron парсит строку `GUI URL : ...`
  из stdout и только затем загружает страницу.
- Скриншоты/записи из UI сохраняются через **нативный диалог Electron**
  (`preload.js` → `window.slShell.saveFile` → IPC `sl-save-file` →
  `dialog.showSaveDialog`), а не через `<a download>` и не через
  `showSaveFilePicker`. Диалог открывается с именем `sl6801-*.png/.webm`
  и фильтром по типу; отмена возвращает `{canceled:true}`. Если bridge
  недоступен (обычный браузер, `./gui`), используется прежний
  `showSaveFilePicker`, затем `<a download>`.
  Для автотестов без диалога: `SL6801_SAVE_TEST=/tmp/dir` — файлы пишутся
  туда напрямую, без показа окна.
- Остальные скачивания (`<a download>` в обычном браузере, экспорт логов)
  по-прежнему обрабатываются `will-download` и попадают в `downloads/`.
- Окно 1500×1000, позиция сохраняется в `window.json`.
- GPU по умолчанию отключён (`--disable-gpu`): UI — это DOM + кадр
  128×160, софтверный рендеринг стабильнее на VM/старых драйверах.
  Включить аппаратное ускорение:
  `SL6801_GPU=1 ./SL6801-Station-x86_64.AppImage`.
- Закрытие окна завершает backend и QEMU; при зависании через 8 с
  посылается `SIGKILL` всей группе процессов.

### Проверка (эта машина, 2026-11-08)

Проверялось из `/tmp` с чистым `HOME`, без доступа к репозиторию:

- AppImage собран, размер **152 MiB** (159 357 432 байта).
- Запуск: окно открылось, UI отрисован, `/api/status` → `running`,
  **30.0 fps**, `frame_seq` растёт.
- Кнопки через реальные клики в окне: **STOP** → `stopped`; **START** →
  `running`, 30 fps; **RESTART** → `running`, 30 fps.
- В renderer присутствует `typeof window.slShell.saveFile === "function"`
  (проверено через CDP).
- IPC-проверка: `saveBlobAs(new Blob(...), ...)` вернул `"saved"`, файл
  появился в `SL6801_SAVE_TEST=/tmp/sl-save-test`; запись в `shell.log`
  `save(test): ...`.
- **SCREENSHOT** с `SL6801_SAVE_TEST=/tmp/sl-save-test` →
  `/tmp/sl-save-test/sl6801-*.png` (валидный PNG 128×160); без env
  открывается **нативный GTK-диалог «Save file»**, сохранение пишет файл
  в `$XDG_DATA_HOME/sl6801/downloads/` (проверено).
- Серверная копия кадра по-прежнему пишется в
  `$XDG_DATA_HOME/sl6801/emulator/screenshots/gui_*.png`.
- Логи: `$XDG_DATA_HOME/sl6801/logs/backend-*.log`, `shell.log`;
  QEMU-логи в `run/`.
- Системный браузер не запускался (в дереве процессов только
  `electron`/`sl6801-gui`/`qemu-system-arm`).
- Обычный браузерный режим: `window.slShell === undefined`,
  `showSaveFilePicker` есть; вызов `saveBlobAs` ушёл в picker
  (`suggestedName`/`types` переданы), при отмене — `"canceled"`;
  без picker — ветка `<a download>` (`"downloaded"`).
- Закрытие окна: `backend exit code=0`, `electron`/`sl6801-gui`/QEMU
  завершились, «висящих» процессов нет.
- Симуляция read-only squashfs: дерево AppDir переведено в `chmod -R a-w`;
  приложение стартовало, QEMU работал 30 fps, скриншот записался в
  пользовательский каталог — попыток записи внутрь AppDir нет.
- GDB отсутствует в бандле (`bin/gdb` нет), boot-патч выполняется
  QEMU-side (`VIEWTASK patched (qemu-side)`), backend 126 MiB вместо 137.

### Ограничения и что осталось

- **QEMU**: `emulator/standalone/build.sh` автоматически берёт portable-сборку из
  `emulator/qemu/portable`, если она поддерживает текущую машину
  (`viewtask-local=` присутствует в `-M smartlink-sl6801,help`), и
  заворачивает её в `bin/qemu-system-arm` с `LD_LIBRARY_PATH` на
  `bin/qemu-portable/lib`. Текущий AppImage использует именно portable:
  системными остаются glibc/libm/динамический загрузчик, а glib/gio/gobject,
  libselinux, libmount, libffi, pcre2, z и `share/qemu` лежат внутри.
  Если portable устарел/не собран, скрипт откатывается на in-tree QEMU из
  `emulator/qemu/work` (тогда снова нужны системные glib/curl/gnutls/alsa
  и т.д.). Звук в QEMU идёт через `-chardev socket` в GUI, поэтому
  отсутствие ALSA-драйвера в portable QEMU не мешает записи/спектру.
- **glibc**: бинарники собраны на Ubuntu 24.04 x86_64. На системах со
  старой glibc (< 2.39) возможен отказ; собирать AppImage нужно на самой
  старой целевой ОС.
- **GDB** больше не входит в бандл: ViewTask патчится внутри QEMU
  (`viewtask-local=on`), backend уменьшился на ~11 MiB. Для старого
  fallback-режима соберите backend с `INCLUDE_GDB=1` и запускайте с
  `SL6801_GDB_PATCH=1`; тогда `arm-none-eabi-gdb` + ncurses вернутся в
  `bin/gdb/`.
- **FUSE**: обычный AppImage-запуск требует `libfuse.so.2`/FUSE. В
  контейнере/минимальной системе используйте
  `--appimage-extract-and-run` (каталог распаковки не удаляется).
- **Sandbox**: AppImage монтируется с `nosuid`, поэтому Chromium запускается
  с `--no-sandbox`. Renderer изолирован `contextIsolation`, грузит только
  локальный backend; для локального UI это приемлемо.
- **GPU**: по умолчанию выключен; `SL6801_GPU=1` включает аппаратный путь.
- **Звук**: QEMU отдаёт PCM через socket в GUI-процесс; для слышимого
  воспроизведения нужен рабочий ALSA/PulseAudio в системе, но QEMU-бинарь
  от него больше не зависит.
- **Wayland**: проверено на X11; Electron запускается с
  `ELECTRON_OZONE_PLATFORM_HINT=auto`, на Wayland должен идти через
  XWayland/ozone.

### Файлы

```
emulator/standalone/
  electron/main.js          # Electron shell: backend sidecar, окно, IPC save, shutdown
  electron/preload.js       # contextBridge: window.slShell.saveFile
  electron/package.json
  electron/splash.html      # заставка на время старта backend
  appimage/build_appimage.sh
  appimage/AppRun
  appimage/smartlink-sl6801.desktop
  appimage/smartlink-sl6801.svg
  appimage/smartlink-sl6801.png   # генерируется при сборке
  dist/SL6801-Station-x86_64.AppImage
```

---

## 2. PyInstaller onedir (backend / отладочный вариант)

Сборка каталога:

```bash
./emulator/standalone/build.sh
```

Первый запуск создаёт venv `/tmp/opencode/pyi-venv` (или `PYI_VENV=...`)
и ставит `pyinstaller`, `pillow`.

Результат:

```
emulator/standalone/dist/sl6801-gui/
  sl6801-gui            # лаунчер (server.py + runner + hw)
  _internal/            # Python, Pillow
  data/
    gui/static/         # HTML/CSS/JS
    images/             # rom.bin, bank_00400000.bin
    firmware/rom_stub.bin
    flash/dump.bin
    emulator/scripts/   # m2_tasks_local.gdb
    emulator/tools/     # inspect_dump.py
  bin/qemu-system-arm   # wrapper: portable QEMU + bundled libs
  bin/qemu-portable/    # bin/lib/share portable-сборки
  run/                  # flash-nv, switches, screenshots, audio
```

`bin/gdb/` отсутствует по умолчанию (QEMU-side ViewTask patch); для старого
режима соберите с `INCLUDE_GDB=1`.

Запуск:

```bash
./emulator/standalone/dist/sl6801-gui/sl6801-gui --no-open --port 8899
# затем открыть http://127.0.0.1:8899/
```

Без `--no-open` лаунчер откроет браузер. Опция `--app` (chromeless Chrome)
работает как в обычном `./gui` — это отдельный режим, AppImage его не
использует.

Ограничения PyInstaller-каталога:

- QEMU зависит от системных библиотек (glib, libasound и т.д.);
- GDB нужен только для boot-патча ViewTask (по умолчанию не входит);
- для переноса на другую машину нужна совместимая glibc/glib.
