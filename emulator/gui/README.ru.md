[English](README.md) · **Русский**

# SL6801 GUI — Retro-Future Emulator Console

Локальная веб-панель для эмулятора Smartlink SL6801 на QEMU. Один экран:
живой framebuffer устройства, панель физических кнопок, панель
переключателей «железа», управление QEMU и скриншоты.

**Стиль:** тёмный фон `#070b14`, неон cyan/magenta/amber/green, сетка на
фоне, моноширинная типографика, объёмные кнопки и сегментные тумблеры.

**CRT-эффектов нет специально:** экран устройства — чистый резкий
прямоугольник, nearest-neighbour апскейл, только тонкая неоновая рамка.
Никаких скан-линий, виньетки, шума, бликов и «выпуклости» поверх пикселей.

---

## Запуск

```bash
./gui
```

Скрипт из корня репозитория:

1. проверяет QEMU и при отсутствии вызывает
   `emulator/scripts/build_qemu_m1.sh` (в текущем дереве QEMU уже собран);
2. проверяет Python 3 и Pillow;
3. запускает backend на `http://127.0.0.1:8765/`;
4. открывает браузер через `webbrowser`/`xdg-open`, если он доступен;
5. поднимает QEMU и пропатчивает ViewTask через GDB;
6. по Ctrl-C корректно останавливает backend и QEMU.

Полезные варианты:

```bash
./gui --no-open                  # без браузера
./gui --no-autostart             # GUI без автозапуска QEMU
./gui --port 8770                # другой HTTP-порт
./gui --fps 24                   # частота захвата кадров
./gui --fresh-nv                 # удалить flash-nv overlay перед стартом
SL6801_GUI_NO_BROWSER=1 ./gui    # то же, что --no-open
```

Backend можно запустить и напрямую:

```bash
python3 emulator/gui/server.py --no-open --no-autostart
```

QEMU использует **отдельный GDB-порт 12500** (если занят — 12501…),
QMP-сокет `emulator/gui/run/qmp.sock` и flash-NV
`emulator/gui/run/flash-nv.bin`. Это не конфликтует с другими прогонами.

---

## Структура

```
gui                                  # единый вход (chmod +x), обёртка над server.py
emulator/gui/
├── README.md                        # этот файл
├── server.py                        # stdlib HTTP-сервер + JSON API
├── runner.py                        # QEMU lifecycle, GDB patch, QMP→PNG
├── static/
│   ├── index.html                   # единственная страница
│   ├── styles.css                   # неоновая тема, сетка, кнопки, тумблеры
│   └── app.js                       # 30 fps canvas, статус, SD-браузер
├── .gitignore                       # run/, __pycache__/
└── run/                             # runtime: qemu.log, patch.log, qmp.sock,
                                     # flash-nv.bin, hw-state.json (создаётся сам)
```

Скриншоты сохраняются в `emulator/screenshots/gui_YYYYMMDD_HHMMSS.png`
(нативные 128×160, PNG, без апскейла).

---

## Что реально работает (проверено)

- **Живой экран 128×160** из `0x50000000` через QMP `pmemsave` на 30 fps
  (замер: `fps=30.0`, `frame_age≈0.01 s`), PNG без JPEG-артефактов,
  nearest-neighbour в браузере.
- **Boot:** QEMU поднимается, GDB-скрипт `emulator/scripts/m2_tasks_local.gdb`
  автоматически пере target-ится на выбранный порт, ViewTask патчится в
  локальную задачу CPU0 (`VIEWTASK patched type=0`), прошивка доходит до
  UI. На экране видны часы: `21:24`, `2026-11-06`, `SAT` — совпадают с
  host RTC.
- **Start / Stop / Restart** из UI и API; повторный restart во время
  boot игнорируется (сериализация операций), после остановки QEMU-процесс
  действительно исчезает.
- **Screenshot** — PNG сохраняется в `emulator/screenshots/` и отдаётся
  обратно в UI (`/shot/<name>.png`).
- **Кнопки:** Power, Reset, Up/Down/Left/Right, OK, Back, Menu, Vol+/Vol−
  с объёмным нажатием и неоновой подсветкой; клавиатура: стрелки, Enter,
  Esc, M, +/−, Space. Нажатия логируются backend и доступны через API.
- **Переключатели:** Charging/VBUS, Battery (slider, код PMU `0x2E`),
  Backlight (slider, PWM3 `0x40084000`, яркость 0–100 %),
  Headphones, Touch injection, RTC time, UI-легенда, USB host, SD card,
  Device power. Состояние хранится на backend (`run/hw-state.json`) и
  отображается в UI.
- **DEVICE POWER / POWER:** OFF показывает заглушку `POWER OFF`; нажатие
  `POWER` в Input Console возвращает `switches.power=true`, сохраняет
  `hw-state.json`, убирает заглушку и инжектит PMU `press`/`release`.
  Переключатель `ON` в Hardware Bay также убирает заглушку (state-only,
  отдельного QOM-свойства rail в C-модели нет).
- **Индикаторы:** RUNNING/STOPPED/BOOTING/ERROR, fps, uptime, host RTC,
  QEMU PID, GDB-порт, frame seq/age, версия/хэш прошивки (заглушка
  `STOCK dump.bin`, SHA-256 первых 12 hex), последний скриншот.
- **Адаптивность:** две колонки на десктопе, одна на узких экранах;
  проверено в 1440×1180 и 420×1300.
- **Виртуальная SD-карта (UI):** панель `VIRTUAL SD CARD` на всю ширину
  между верхними блоками и `Telemetry & Log` (видна только при включённом
  SD CARD): статус `ATTACHED / PENDING RESTART`,
  used/free/cluster, breadcrumb, вход/выход из папок, создание папки,
  удаление с подтверждением, форматирование, drag-n-drop загрузка файлов,
  скачивание образа (`IMAGE`) и автообновление раз в 2.5 с.
- **Офлайн:** без CDN, без Node/Tauri, только Python stdlib + Pillow.

---

## Запись видео

Пятая кнопка в **MAIN CONTROL** — `● REC / CAPTURE SCREEN`. Она пишет
именно экран устройства: canvas `#screen` (128×160) →

```js
canvas.captureStream(24) → MediaRecorder
```

Доступные кодеки перебираются по порядку: `video/webm;codecs=vp9`,
`video/webm;codecs=vp8`, затем `video/webm`. Чанки собираются в `Blob`,
а по STOP:

- если браузер поддерживает `window.showSaveFilePicker`, открывается
  диалог с именем `sl6801-YYYYMMDD-HHMMSS.webm`;
- иначе файл скачивается через `<a download>`;
- имя и размер показываются в toast.

Во время записи кнопка становится `■ STOP REC` с красной пульсацией и
таймером (`● REC 00:12`). Запись запрещена, пока QEMU не `running` или
нет кадра (кнопка disabled + toast при прямом вызове). При Stop/Restart
эмулятора запись автоматически останавливается и сохраняется.

Для диагностики после остановки доступен `window.__lastRecording =
{size, type, chunks}`. Проверено в headless Chrome 156 (MediaRecorder и
`captureStream` доступны, VP9): запись 128×160, 31 кадр за 2.3 с,
`.webm` с EBML-заголовком открывается.

---

## Что пока заглушка / TODO HW

Все переключатели «железа» в v1 **не пишут в модель устройства** — они
честно помечены `TODO HW` в UI:

| Переключатель | Состояние | Что нужно для реального эффекта |
|---|---|---|
| Charging / VBUS | backend | запись бита VBUS в CPLD PMU (`+0x98`/`+0x110`) |
| Battery level | backend | запись PMU `0x2E` / обновление battery callback |
| Backlight | backend | **реализовано:** PWM3 `0x40084080+4`; QOM `backlight-on`/`backlight-level` (см. `docs/backlight.md`) |
| Headphones | backend | событие jack detect (CPLD/EXTI + вспомогательный ADC) |
| Touch injection | backend | инъекция CST816D (координаты/tap/swipe) |
| RTC date/time | backend | подмена времени CPLD `0x40085000+4/+8` |
| USB host | backend | эмуляция USB-контроллера (сейчас заглушка) |
| SD card | backend | панель UI готова; нужны FAT32-образ и `/api/sd*` (backend) |
| Device power | backend + POWER key wake | QOM-свойства rail/brown-out нет; `POWER` при OFF возвращает `power=ON`, persist и PMU press/release |

**Кнопки:** `POST /api/key` реально инжектит POWER, ←/→ (PREV/NEXT),
OK и VOL+/−. POWER идёт через PMU `0x31` (`power-button`), остальные —
через KADC канал 1 (`kadc-raw-ch1`): ← = `0x0700` → keycode `0x42`,
→/OK = `0x0020` → `0x43`, VOL+ = `0x0200` → `0x20`,
VOL− = `0x0300` → `0x36`; отпускание — `0x0F00` при вставленной SD
(card-detect), иначе `0x0FFF`. Up/Down/Menu/Back/Reset пока только
логируются. Детали и HMP-проверка — `emulator/docs/adc.md`.

Прошивка по-прежнему берёт время из host RTC (`-rtc clock=host,base=localtime`);
override RTC из UI — только состояние/показ.

---

## Первый запуск без дампов

Публичная сборка не содержит вендорской прошивки. Если `dump.bin` и
`rom.bin` отсутствуют, GUI показывает окно **Bring your own dump**:
выбор файлов или drag-n-drop. Нужны `dump.bin` (2 МиБ) и `rom.bin`
(0x5C000); `bank_00400000.bin` не требуется. После загрузки обоих файлов
появляется `START EMULATOR`.

## HTTP API

| Метод | Путь | Назначение |
|---|---|---|
| GET | `/api/status` | полный JSON: state, fps, seq, switches, logs, fw, dumps, battery, backlight |
| GET | `/api/dumps` | состояние `dump.bin`/`rom.bin`: путь, размер, missing |
| POST | `/api/firmware` | raw body: 2 МиБ flash или 0x5C000 mask ROM; сохраняет и перезапускает |
| GET | `/api/frame` | последний PNG-кадр, заголовок `X-Frame-Seq`; `204` если кадра нет |
| GET | `/api/log` | последние 120 строк лога |
| GET | `/api/sd?path=/Music` | листинг папки + `attached/image/stats` |
| GET | `/api/sd/image` | скачать образ SD-карты |
| POST | `/api/sd/mkdir` | `{"path":"/Music","name":"Album"}` |
| POST | `/api/sd/delete` | `{"path":"/Music","name":"book.mp3"}` |
| POST | `/api/sd/format` | `{}` — пересоздать FAT32-образ |
| POST | `/api/sd/upload?path=/Music&name=book.mp3` | raw `application/octet-stream` |
| GET | `/shot/<name>.png` | сохранённый скриншот |
| POST | `/api/control` | `{"action":"start"\|"stop"\|"restart"\|"screenshot"}` |
| POST | `/api/key` | `{"key":"up","action":"down"\|"up"\|"press"}` |
| POST | `/api/switch` | `{"name":"charging","value":true}`, battery — код 0..127, backlight — 0..100, rtc — `YYYY-MM-DD HH:MM:SS` |

Примеры:

```bash
curl -s http://127.0.0.1:8765/api/status | python3 -m json.tool
curl -s -X POST -H 'Content-Type: application/json' \
     -d '{"action":"restart"}' http://127.0.0.1:8765/api/control
curl -s -X POST -H 'Content-Type: application/json' \
     -d '{"name":"battery","value":85}' http://127.0.0.1:8765/api/switch
curl -s -X POST -H 'Content-Type: application/json' \
     -d '{"name":"backlight","value":40}' http://127.0.0.1:8765/api/switch
curl -s -X POST -H 'Content-Type: application/json' \
     -d '{"action":"screenshot"}' http://127.0.0.1:8765/api/control
```

---

## Виртуальная SD-карта (UI)

Панель `VIRTUAL SD CARD` расположена на всю ширину между верхними блоками
(`Hardware Bay` / экран / `Input Console`) и `Telemetry & Log`; на узких
экранах — после `Input Console` и перед `Hardware Bay`/телеметрией.

Что умеет панель:

- панель видна **только когда свитч SD CARD включён**; при включении
  GUI спрашивает «Restart the emulator?», при согласии перезапускает
  эмулятор, при отказе оставляет свитч OFF; при выключении спрашивает
  так же (отказ оставляет карту подключённой);
- статус `ATTACHED` / `PENDING RESTART` и бейдж `128 MiB`; пока идёт
  рестарт — `PENDING RESTART` и подсказка `restart the emulator to attach
  the card`;
- список, загрузка, `+ FOLDER`, удаление, `FORMAT` и `IMAGE` доступны,
  как только свитч ON; изменения увидит прошивка после рестарта;
- полоса заполнения и строка `used / capacity · free`, размер кластера;
- breadcrumb с кликабельными сегментами, `↑ UP`, `REFRESH`, `+ FOLDER`,
  `FORMAT` (с `confirm`);
- список папок/файлов: имя, размер, дата; папка открывается кликом,
  у любой записи есть иконка удаления с подтверждением; пустая папка
  показывает `EMPTY FOLDER`;
- drag-n-drop файлов на панель: файлы уходят последовательно в текущую
  папку (`POST /api/sd/upload`), затем список и статистика обновляются;
  drop прошивки на экран устройства по-прежнему обрабатывается отдельным
  оверлеем и не пересекается с SD-панелью;
- после каждой операции — toast `ok`/`error`; раз в 2.5 с панель тихо
  перечитывает `GET /api/sd`, чтобы показывать изменения, сделанные
  прошивкой;
- кнопка `IMAGE` скачивает текущий образ через `GET /api/sd/image`.

Ответ `GET /api/sd?path=/Music`:

```json
{
  "ok": true,
  "attached": true,
  "image": "/path/to/sd-card.img",
  "path": "/Music",
  "parent": "/",
  "entries": [
    {"name": "Album", "path": "/Music/Album", "is_dir": true,
     "size": 0, "mtime_iso": "2026-11-08T03:00:00"}
  ],
  "stats": {"capacity": 134217728, "used": 3407872, "free": 130809856,
            "image_size": 134217728, "cluster_size": 4096}
}
```

Backend отдаёт `switch` (свитч), `attached` (текущий QEMU реально
запущен с картой) и `restart_required`; панель показывает `ATTACHED`
или `PENDING RESTART`. Чтобы прошивка увидела карту, включите `SD CARD`
и согласитесь на перезапуск эмулятора.

---

## Как устроен захват кадра

1. QEMU стартует с `-S` (CPU припаркован).
2. Backend подключается к QMP (`unix:run/qmp.sock`) и ждёт gdbstub.
3. GDB batch-скрипт патчит ViewTask и делает `detach` — CPU идёт.
4. Поток capture каждые ~33 мс выполняет QMP `pmemsave` региона
   `0x50000000`, 40960 байт (128×160×2, RGB565 LE), конвертирует через
   предвычисленный LUT в RGB888 и отдаёт PNG.
5. Браузер опрашивает `/api/frame` каждые 32 мс и рисует в
   `<canvas width=128 height=160>` с `imageSmoothingEnabled = false`;
   CSS `image-rendering: pixelated`.

Никаких внешних зависимостей, кроме Pillow (только серверная сторона).

---

## Остановка и уборка

- `Ctrl-C` в терминале с `./gui` → `server.py` получает SIGINT/SIGTERM,
  вызывает `Emulator.shutdown()`, убивает QEMU (SIGTERM, затем SIGKILL)
  и закрывает QMP.
- Если backend упал, QEMU может остаться; проверьте:
  `pgrep -af qemu-system-arm` и при необходимости `pkill -f smartlink-sl6801`.
- Runtime-файлы: `emulator/gui/run/` (можно удалить целиком, пересоздастся).

---

## Результаты финального теста

Проверено на этой машине (2026-11-06):

| Проверка | Результат |
|---|---|
| `./gui --port 8765` | поднялся, URL `http://127.0.0.1:8765/`, QEMU PID выдан |
| Boot + GDB patch | `VIEWTASK patched type=0`, state `starting → running` |
| Живой экран | `fps=30.0`, `frame_seq` растёт, на экране часы host RTC |
| Start после Stop | `stopping → stopped → starting → running`, новый PID |
| Restart | `stopping → starting → running`, новый PID, кадры пошли |
| Двойной restart | второй запрос `accepted:false`, boot не сломан |
| Screenshot | `emulator/screenshots/gui_20261106_212356.png`, 6168 B, 128×160 |
| Switch battery=110 | `0x6E / 4359 mV / 100%` |
| RTC `2026-11-06 12:34:56` | сохранён как `2026-11-06T12:34:56` |
| Невалидные данные | `400` (battery 999, unknown switch, unknown action) |
| Frame while stopped | `204` |
| Screenshot while stopped | `409 no frame captured yet` |
| Ctrl-C / SIGINT | backend и QEMU завершились, процессов не осталось |
| UI (headless Chrome) | без console errors; 1440×1180 и 420×1300 |

Артефакты:

- `emulator/screenshots/gui_20261106_211655.png` — часы после boot;
- `emulator/screenshots/gui_20261106_212356.png` — финальный кадр;
- `emulator/screenshots/console_desktop.png` — скриншот всего UI (1440×1180);
- `emulator/screenshots/console_mobile.png` — адаптив 420×1300.

### Панель виртуальной SD-карты (2026-11-08)

UI проверялся в headless Chrome 156 на временном mock-сервере вне
репозитория (статика из `emulator/gui/static/` + in-memory реализация
контракта `/api/sd*`), чтобы не зависеть от параллельной работы над
backend.

| Проверка | Результат |
|---|---|
| `node --check app.js` | OK |
| Расположение | панель ниже верхних блоков и выше `Telemetry & Log`; на 420 px — после `Input Console` |
| Листинг / вход в папку | `/` → `Music` → `Album`, breadcrumb `/ / Music`, `↑ UP` назад |
| `+ FOLDER` / удаление | папка создаётся и удаляется, оба действия с toast |
| Drag-n-drop | 2 файла загружены последовательно; drop на SD не показывает firmware-overlay |
| Внешние изменения | автообновление раз в 2.5 с подхватило файл, созданный мимо панели |
| `FORMAT` | confirm, пустой root, сообщение `EMPTY FOLDER`, toast |
| SD OFF | панель скрыта; INSERT с отказом от рестарта оставляет свитч OFF |
| SD ON | подтверждение рестарта, `PENDING RESTART` → `ATTACHED`, панель видна |
| EJECT | подтверждение рестарта, панель скрывается, свитч OFF |
| JS errors | нет (кроме ожидаемого 404 `/ws/audio` у mock-сервера) |
| Adaptive | 1440×1600 и 420×1800, горизонтального скролла нет |

Артефакты:

- `emulator/screenshots/sd_panel_desktop_1440.png` — панель на десктопе,
  открыта `/Music`;
- `emulator/screenshots/sd_panel_mobile_420.png` — адаптив 420 px;
- `emulator/screenshots/sd_panel_ejected_1440.png` — состояние `EJECTED`.

---

## Дальнейшие шаги

1. Провести VBUS/battery/headphones/touch/RTC через свойства машины
   (`-M ...,vbus=on,battery=0x55`) и QMP `qom-set`.
2. Touch-инъекция CST816D и тач-зона поверх экрана.
3. Long-press/repeat для KADC-кнопок и RECORD, если подтвердится.
4. Сериализация состояния переключателей в snapshot/воспроизведение.
5. Скины (`skin.json`) и hot reload — см. `emulator/docs/ui-and-skins.md`.

---

## Прошивка и тач (v1.1)

### Загрузка прошивки перетаскиванием

Перетащите `.bin`/`.dump`/`.img` на экран устройства (или в любое место окна) —
появится оверлей `DROP FIRMWARE`. После отпускания файл сохраняется в
`emulator/gui/run/`, QEMU перезапускается уже с этим образом, а в телеметрии
`FIRMWARE` показывает имя загруженного файла.

Ограничения: до 16 МиБ; пустой образ (все `0x00/0xFF`) отвергается.
Выбор живёт до перезапуска самого GUI (при старте снова берётся
`smartlink_flash/dump.bin`).

API: `POST /api/firmware` (raw body + заголовок `X-Filename`).

### Тач

Клик и протаскивание по экрану превращаются в pointer-события и уходят в
`POST /api/touch` как `{"x":0..127,"y":0..159,"action":"down|move|up"}`.
На экране рисуется неоновый маркер касания.

В QEMU-модели это отображается в регистры CST816D через QOM-свойства
`touch-x`, `touch-y`, `touch-gesture`, `touch-pressed`; пока эти свойства
не добавлены в сборку QEMU, события помечаются как `state only`.

### Инъекция кнопок (QOM)

- `POWER` → QOM `power-button` (`press`/`release`, авто-release через 180 мс).
  Если `DEVICE POWER` был OFF, `POWER down/press` сначала ставит
  `switches.power=true` (persist) и снимает заглушку `POWER OFF`; для
  QEMU в состоянии `paused` перед инъекцией отправляется QMP `cont`.
  Чтобы короткий PMU-press не оставил панель в `SLEEP MODE`, после release
  восстанавливается прежний уровень backlight (100 %, если экран был
  выключен). `POST /api/key` возвращает актуальный `switches`, поэтому UI
  обновляет тумблер и overlay сразу, не ожидая следующего `/api/status`.
- `OK` → QOM `kadc-raw-ch1` (`0x20` = нажатие → keycode `0x43`, `0x0FFF` = отпущено).
- Остальные кнопки пока только логируются: их key-ADC пороги/коды ещё не
  сопоставлены с именами.

Проверка: `POST /api/key {"key":"ok","action":"press"}` → `injected: true`;
IRQ3/PMU power event доходит до key manager. Для сценария OFF → POWER:
`POST /api/switch {"name":"power","value":false}` → `POST /api/key
{"key":"power","action":"down"}` → ответ содержит `switches.power=true`,
overlay скрывается, затем `action:"up"` отправляет `power-button=release`.

### Параллельные экземпляры

По умолчанию все запуски используют `emulator/gui/run/` (flash-nv, QMP-сокет,
hw-state, скриншоты). Для нескольких GUI одновременно задайте отдельный
каталог:

```bash
GUI_RUN_DIR=/tmp/sl6801-run2 ./gui --port 8802
```

Тогда у каждого процесса свой `qmp.sock`, `flash-nv.bin` и `hw-state.json`.
