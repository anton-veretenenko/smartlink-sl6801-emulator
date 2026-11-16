# Standalone-упаковка GUI эмулятора SL6801

Документ сравнивает варианты поставки GUI как настольного приложения
(вне браузера) и фиксирует рекомендуемый путь.

## 1. Что уже есть

- Backend: Python 3 stdlib (`http.server`) + Pillow, `emulator/gui/server.py`,
  `runner.py`.
- Frontend: статический HTML/CSS/JS (`emulator/gui/static`), без CDN.
- Эмулятор: `qemu-system-arm` (машина `smartlink-sl6801`), образы ROM/flash.
- Патч ViewTask: сейчас применяется внешним `arm-none-eabi-gdb`.
- Единый вход: `./gui` (bash), опция `--app` открывает chromeless-окно
  Chrome/Chromium.

## 2. Варианты

### 2.1. `--app` (уже реализовано)

`./gui --app` запускает Chrome/Chromium/Edge с `--app=URL` в отдельном
профиле: окно без вкладок и адресной строки.

- Плюсы: ноль новых зависимостей, работает сегодня.
- Минусы: нужен установленный браузер; нет нативной иконки/меню/
  автообновления.

### 2.2. pywebview + PyInstaller (рекомендуется)

Python-обёртка вокруг системного webview:
Linux — WebKitGTK, Windows — WebView2, macOS — WKWebView.

- Backend остаётся тем же (можно запускать в том же процессе).
- PyInstaller собирает один исполняемый файл/каталог, включая Pillow,
  статику, QEMU и образы.
- Плюсы: минимум переделок, нативное окно, размер ~QEMU+Python.
- Минусы: на Linux нужен `python3-gi`/WebKitGTK; сборки под каждую ОС;
  нужно решить проблему GDB (см. §3).
- Оценка: 2–4 дня на первый рабочий бандл Linux, ещё по 1–2 дня на
  Windows/macOS.

### 2.3. Tauri 2 (по PLAN)

Rust-шелл + системный webview; frontend как есть.

- Backend (Python) запускается как sidecar (PyInstaller one-file) или
  переписывается на Rust.
- Плюсы: маленький размер, нативные меню/трей/обновления, подпись.
- Минусы: нужен Rust-тулчейн и настройка sidecar; дольше.
- Оценка: 1–2 недели.

### 2.4. Electron

Chromium + Node, frontend как есть; Python — sidecar.

- Плюсы: предсказуемый рендеринг, простая упаковка.
- Минусы: 100–150 МБ, тяжёлый runtime, две среды (Node + Python).
- Оценка: 3–5 дней.

### 2.5. Wails / Neutralino

Лёгкие альтернативы Tauri/Electron.

- Плюсы: меньше размер, чем Electron.
- Минусы: меньше экосистема; backend всё равно sidecar.

## 3. Общий блокер: GDB в рантайме

Сейчас GUI патчит ViewTask через `arm-none-eabi-gdb` при каждом старте.
Для standalone это плохо: +50 МБ и внешняя зависимость.

Решение: добавить в QEMU свойство (например `viewtask-local=on`), которое
применяет те же патчи внутри машины при reset (запись code-cave и
патчей в RAM до запуска гостя) — либо отдельную QMP-команду
`sl6801-apply-viewtask-patch`. После этого GDB в рантайме не нужен,
остаётся только для отладки.

## 4. Что включать в бандл

| Компонент | Обязательно | Примечание |
|---|---|---|
| `qemu-system-arm` | да | собрать под целевую ОС |
| `rom.bin`, `rom_stub.bin`, `dump.bin`, `bank_00400000.bin` | да | образы |
| `emulator/gui` (Python + static) | да | backend + UI |
| Pillow | да | PNG-кадры; можно заменить на встроенный энкодер |
| `arm-none-eabi-gdb` | пока да | убрать после QEMU-side патча |
| профиль/настройки | да | `run/` (flash-nv, switches, screenshots) |

## 5. Рекомендуемый порядок

1. Убрать GDB из рантайма (QEMU-side патч ViewTask).
2. Собрать pywebview-обёртку: окно + backend в одном процессе.
3. PyInstaller one-file/one-dir + ресурсы; проверить на чистой машине.
4. Добавить `--app` как fallback без webview.
5. Позже — Tauri, если нужны нативные обновления/трей/подпись.

## 6. Критерии готовности

- Запуск одним файлом/ярлыком без терминала и браузера.
- Окно с экраном, кнопками, Hardware bay; Start/Stop/Restart работают.
- Flash/дамп грузится drag-n-drop, валидатор отказывает битым образам.
- Запись видео и сохранение лога работают через нативные диалоги.
- Нет зависимости от внешнего GDB.
- Сборки Linux/Windows/macOS в CI.

---

## 7. Реализовано: PyInstaller-бандл (2026-11-08)

Добавлены `emulator/standalone/build.sh`, `emulator/standalone/entry.py`, `emulator/standalone/README.md`.

- `runner.py` научился брать пути из окружения: `SL6801_GUI_DIR`,
  `SL6801_ROOT`, `SL6801_EMU`, `SL6801_PATCH`, `SL6801_INSPECT`,
  `SL6801_GDB_LIB` (плюс уже существующие `QEMU`, `ROM`, `ROM_STUB`,
  `FLASH`, `BANK004`, `GDB`, `GUI_RUN_DIR`).
- `entry.py` при `sys.frozen` выставляет эти переменные на каталог бандла
  и запускает `server.main()`; ищет данные в `data/`,
  `_internal/data/` и `_MEIPASS/data/`.
- Бандл: `--onedir`, QEMU и GDB копируются в `bin/`, образы и `static/`
  — в `_internal/data/`, `run/` — рядом с бинарником.
- Проверено на чистом cwd (`/tmp`): сервер стартует, QEMU поднимается,
  **30 fps**, кадры идут (`has_frame=true`), boot-патч ViewTask
  применяется встроенным GDB.
- Размер: ~133 МБ (QEMU 87 МБ, GDB 10.8 МБ, Python/Pillow ~39 МБ).
- Ограничения: QEMU зависит от системных glib/ALSA; GDB пока нужен для
  boot-патча; для другой ОС нужна своя сборка QEMU.
