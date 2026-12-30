# SL6801 Station

**Эмулятор на QEMU и стенд для реверс-инжиниринга недорогих MP3-плееров
YP3 / SL6801.**

[English](README.md) · **Русский**

> Публичный репозиторий: `smartlink-sl6801-emulator`. Своя прошивка — это
> отдельный проект, в этот репозиторий она не входит.
>
> Эмулятор не поставляется с вендорской прошивкой и mask ROM. Их нужно
> снять со своего плеера. См. [Какие дампы нужны](#какие-дампы-нужны).

**Демо:** один и тот же эмулятор на двух стоковых сборках — тач-плеере и
плеере без тача (панель GC9106, 5 кнопок). В тач-ролике виден спектр PCM
прошивки в панели телеметрии; в ролике без тача меню управляется физическими
кнопками, а трек играет.

| Тач-сборка: launcher → папка → `01_01.mp3` → громкость | Сборка без тача: home → Music → All songs → воспроизведение |
|---|---|
| ![Демо](assets/gifs/demo.gif) | ![Демо без тача](assets/gifs/keys-only.gif) |

![GUI эмулятора с SD-картой и системным логом](assets/screenshots/emulator-full.png)

## Что это

Это проект про семейство дешёвых китайских MP3-плееров, которые продаются
под именами **Jointbees**, **SMTLINK** и **YP3** (云P3). Внутри — SoC
Smartlink **SL6801**: экран 128×160, microSD, встроенный аудиокодек и
Bluetooth. Есть две стоковые сборки: **тач**-плеер (панель
CST726/CST816D) и плеер **без тача** (панель GC9106, клавиатура из 5
кнопок). Стоковая прошивка показывает версию вида `YP3 2.0.43`.

Публичного datasheet, SDK или карты регистров у чипа нет. В этом
репозитории — **эмулятор**, который делает стоковую прошивку наблюдаемой:
загружает оригинальный образ, подаёт тач/кнопки, снимает экран и звук,
показывает состояние железа. Своя прошивка разрабатывается отдельно и
здесь не публикуется.

## Устройство

| Параметр | Значение |
|---|---|
| SoC | Smartlink **SL6801** (Shenzhen Shenju / 云P3; на корпусе `Jointbees MP3`) |
| Ядро | ARM Cortex-M4F-класс, Thumb-2, VFP |
| Mask ROM | ~0x5C000 байт по `0x00000000` |
| SRAM | окно `0x00800000`, класс 512 КиБ |
| Flash | 2 МиБ SPI NOR (Puya P25Q16), XIP по `0x00C00000` |
| Экран | 128×160 RGB565, SPI/DBI + DMA, контроллер класса GC9106/ST7735S |
| Тач | CST726 / CST816D, I²C (тач-сборка); в сборке без тача отсутствует |
| Накопитель | microSD через SDIO, FAT32/exFAT |
| Аудио | внутренние KADC/DAC, DMA, внешний усилитель |
| Кнопки | ADC-лестница на 5 кнопок (`M` VOL+ / `Vol` VOL− / `Back`, `Forward` UP / `Backward` DOWN) + PMU power (`Select`, долгое нажатие — экран off) |
| Bluetooth | встроенное радио, вендорский Classic+LE стек |
| USB | `301A:2801` card reader, `301A:2800` ROM bootloader |

Подробнее: [`docs/HARDWARE.md`](docs/HARDWARE.md).

## Как это работает

### Цепочка загрузки

```
mask ROM (0x00000000)
  └─ HLKJ bootloader (RAM 0x00804C00, entry 0x00820001)
       └─ FIRM image (XIP 0x00C00000..)
            ├─ FIRM header + таблица разделов
            ├─ RAM-блок (0x1000 байт → 0x00804C00)
            └─ XIP-приложение (UI, media, Bluetooth, кодеки)
```

Загрузчик проверяет заголовки `HLKJ`/`CONFIG` и CRC16, затем прыгает в
XIP-образ. Стоковая прошивка — один монолит: UI, media и Bluetooth
перемешаны, отдельного SDK-раздела нет.

### Эмулятор

`emulator/qemu/smartlink_sl6801.c` моделирует SoC: CPU и SRAM (включая
управление гейтом CPU1 и трассировку/конфликты владения SRAM), SPI NOR с
latch write-enable, LCD-контроллер и DCS-поток, тач, SD/MMC с окном
занятости карты и трассой протокола, аудио DMA/кодек и PCM-tap, key-ADC и
GPIO-пады, PMU/CPLD, RTC, clock gates, USB 2.0 full-speed device controller
со встроенным эмулируемым PC-хостом (BOT/SCSI card reader) и окна регистров
on-die Bluetooth RF/baseband с HLE-мостом к виртуальной гарнитуре. GUI
(`emulator/gui`) отдаёт живой framebuffer, инжектит тач/кнопки,
переключает железо (батарея, зарядка, наушники, подсветка, USB host,
SD-карта), пишет звук/видео и снимает скриншоты.  `-icount freq=<Hz>`
запускает гостя с настраиваемой привязанной к реальному времени частотой
инструкций.

Стоковая прошивка **не модифицируется на диске**. Эмулятор применяет
несколько волатильных патчей при загрузке (wakeup'и ViewTask/context-2,
DSP-заглушки), чтобы оригинальный дамп работал в single-core модели;
кастомные образы прошивки определяются и пропускают стоковые патчи. Сам
дамп остаётся целым.

## Какие дампы нужны

Публичная сборка **не содержит** вендорских образов. Нужны два файла со
своего плеера:

| Файл | Размер | Что это |
|---|---:|---|
| `dump.bin` | `2 097 152` (2 МиБ) | образ SPI NOR: загрузчик + FIRM + UI/ассеты |
| `rom.bin` | `376 832` (`0x5C000`) | внутренний mask ROM (`0x00000000..0x005BFFF`) |

`bank_00400000.bin` **не нужен**. Известный дамп полностью нулевой и
относится к context-2, который single-core модель не использует.

### Как снять дамп через smartlink_flash

Оригинальный инструмент — [`smartlink_flash`](https://github.com/ilyakurdyukov/smartlink_flash)
автора **Ilya Kurdyukov**; в форке добавлены таймауты/ретраи USB и
chunked-хелперы. Клонируем
[`anton-veretenenko/smartlink_flash`](https://github.com/anton-veretenenko/smartlink_flash):

```bash
git clone https://github.com/anton-veretenenko/smartlink_flash
cd smartlink_flash
make
```

В `main` уже есть таймауты/ретраи USB и chunked-хелперы
(`dump_chunks.py`, `flash_ranges.py`, `verify_flash.py`) — они помогают,
когда bootloader отваливается посреди передачи или чтение приходит
обрезанным.

Перевести плеер в bootloader-режим (выключить, зажать boot-кнопку,
подключить USB; устройство видно как `301A:2800`, `SMTLINK DEVICE 2.00`),
затем:

#### Flash: через chunked-дампер

Загрузчик перестаёт отвечать примерно после 30 команд, а `read_flash` на
2 МиБ — это 512+ команд. `dump_chunks.py` читает чанками по 64 КиБ, делает
паузы, повторяет чанк до 8 раз и сбрасывает USB при зависании. Прогресс
пишется рядом с выходным файлом, поэтому повторный запуск продолжает с
недокачанного места (`--restart` — начать заново).

```bash
# весь 2 МиБ SPI NOR (стоковая прошивка) — рекомендуемый способ
sudo python3 dump_chunks.py --out dump.bin --start 0 --end 0x200000

# опционально: сравнить с эталоном и показать diff по разделам
sudo python3 dump_chunks.py --out dump.bin --start 0 --end 0x200000 \
    --compare verify_dump.bin

# быстрый вариант одной командой; подходит, только если экземпляр
# выдерживает 512 команд подряд
sudo ./smtlink_dump init flash_id read_flash 0 2M dump.bin
```

Скрипт сам ждёт устройство, режет на чанки, сбрасывает USB и повторяет
попытки — вручную `smtlink_dump` для flash запускать не нужно. Настройка:
`--retries 8` (попыток на чанк), `--wait 60` (сколько ждать устройство, с),
`--timeout 180` (таймаут одного запуска `smtlink_dump`), `--usb-timeout
5000` (USB-таймаут внутри инструмента, мс), `--delay 1.0` (пауза между
чанками). Если оборвалось на середине — просто запусти ту же команду снова.

Проверить готовый дамп по CRC, ничего не записывая:

```bash
sudo python3 verify_flash.py --dump dump.bin --start 0 --end 0x200000
```

#### Mask ROM: достаточно одного `read_mem`

`rom.bin` — всего `0x5C000` байт, помещается в одно чтение payload'ом:

```bash
sudo ./smtlink_dump init read_mem 0 0x5C000 rom.bin
```

В режиме card reader (`301A:2801`) **нельзя** использовать `init`, но
`read_mem` обычно работает напрямую:

```bash
sudo ./smtlink_dump --id 301a:2801 read_mem 0 0x5C000 rom.bin
```

Проверка:

```bash
ls -l dump.bin rom.bin
# dump.bin: 2097152
# rom.bin:   376832
```

Эмулятор проверяет `dump.bin` (`HLKJ`-заголовок, CRC16) и размер ROM.
Не коммить и не распространять дампы.

### Первый запуск

Без дампов GUI показывает окно **Bring your own dump** с двумя строками
и drop-зоной:

![Выбор дампов](assets/screenshots/dump-picker.png)

Можно:

- нажать `dump.bin` / `rom.bin` и выбрать файлы;
- **перетащить** оба файла в окно (или на главное окно);
- нажать `START EMULATOR`, когда обе строки станут `READY`.

Файлы копируются в каталог данных эмулятора и используются при следующем
запуске. `LATER` закрывает окно без запуска.

## Стек технологий

| Слой | Что используется |
|---|---|
| Эмуляция | **QEMU** 8.2 + кастомная машина `smartlink-sl6801` |
| GUI | Python HTTP-сервер + vanilla JS/CSS, WebAudio/VU, canvas |
| Desktop | **Electron** + **PyInstaller** + AppImage |
| RE | **Ghidra** 12.2 + форк **OGhidraMCP** (HTTP) |
| Дамп | форк **smartlink_flash** (USB boot ROM) |
| Сборка/релиз | GNU Make, PyInstaller, Electron, `mksquashfs`, `appimagetool` |

Сама стоковая прошивка построена на FreeRTOS и LVGL 8 и использует FatFs —
это видно по дампу. Вендорский код здесь не распространяется.

## AI-first reverse engineering

Документации на чип нет. Эмулятор строился AI-агентом, который водит Ghidra
через MCP, а человек проверяет доказательства:

- Ghidra 12.2 и форк **OGhidraMCP** с эндпоинтами для декомпиляции,
  дизассемблера, создания функций/данных, меток, комментариев, переменных,
  типов, call graph, поиска байтов, закладок, batch, undo/redo и
  `save_program`.
- Цикл: гипотеза → MCP-запрос → декомпиляция/листинг → правка эмулятора →
  скриншот/тест → запись адреса и доказательства.
- Опасные операции (`undefine`, `delete_function`, `overwrite`) требуют
  `confirm`, причины и конкретного доказательства; правила —
  в [`docs/REVERSE-ENGINEERING.md`](docs/REVERSE-ENGINEERING.md).

Цифры:

- ~**3 900** функций в базе Ghidra;
- **22** файла `step-*.md` плюс этапы эмулятора M0–M7;
- **18** дополнительных MCP-эндпоинтов в форке плагина;
- несколько сотен декомпиляций/дизассемблеров/xref-запросов (точное число
  сессий не логировалось; инструментирование в планах).

Понадобились два форка инструментов: `smartlink_flash` (дамп) и
`OGhidraMCP` (функции/данные, undo, batch, save). Эмулятор применяет
волатильные патчи к загруженному образу (wakeup'и ViewTask/context-2,
DSP-заглушки), но не к дампу на диске.

### Форки

- [`anton-veretenenko/qemu`](https://github.com/anton-veretenenko/qemu) —
  ветка `sl6801-machine` на базе QEMU `v8.2.2`: добавляет
  `hw/arm/smartlink_{sl6801,audio,sd}.c` и правки Kconfig/meson.
- [`anton-veretenenko/smartlink_flash`](https://github.com/anton-veretenenko/smartlink_flash)
- [`anton-veretenenko/OGhidra`](https://github.com/anton-veretenenko/OGhidra)
  (ветки `feat/create-function-save-program`,
  `feat/disasm-data-undo-batch`)

## С какими проблемами столкнулись

- **Нет datasheet, SDK и карты регистров.** Mask ROM — фактически и есть
  документация.
- **Непрозрачный контракт загрузки.** Заголовок FIRM, CRC16, 4 КиБ
  RAM-блок, XIP-разделение и загрузчик, который копирует не всё.
- **Context-2 / CPU1.** Стоковый UI/page-код работает во втором контексте,
  которого нет в модели; часть wakeup'ов пришлось воспроизводить локально.
- **Аудиотракт.** DMA-дескрипторы, регистры кодека, DSP-заглушки и PCM-tap;
  без них плеер встаёт на 75 % или молчит.
- **Кнопки.** Key-ADC лестница + PMU power; page manager встаёт навсегда,
  если потерять локальный wakeup «освободилось место».
- **Bluetooth.** Вендорский стек большой, перемешан с UI и говорит с
  on-die контроллером через закрытое окно регистров. HLE-мост на границе
  HCI/ACL и модель регистров baseband/IRQ26 позволяют проверять
  обнаружение, сопряжение, A2DP-воспроизведение и AVRCP без RF-тракта.
- **Правовые границы.** Стоковый ROM, прошивка и ассеты — чужие; в
  публичный репозиторий они не входят.

## Скриншоты

| | |
|---|---|
| ![GUI эмулятора](assets/screenshots/emulator-full.png) | ![Выбор дампов](assets/screenshots/dump-picker.png) |
| GUI: Hardware Bay, стоковая прошивка, SD-карта, развёрнутый лог | Первый запуск: выбор дампов |
| ![Welcome](assets/screenshots/stock-welcome.png) | ![Launcher](assets/screenshots/stock-launcher.png) |
| Загрузка / welcome | Стоковый ланчер |
| ![Папка](assets/screenshots/stock-folder.png) | ![Плеер](assets/screenshots/stock-player.png) |
| Браузер SD | Стоковый плеер |
| ![Громкость](assets/screenshots/stock-volume.png) | ![Настройки](assets/screenshots/stock-settings.png) |
| OSD громкости | Стоковые настройки (Language, Bluetooth, Date & time) |

### Фото платы

| | |
|---|---|
| ![Плата, вид сверху](assets/photos/board-top.jpg) | ![SoC](assets/photos/board-soc.jpg) |
| Плата со стороны компонентов | SoC, кварц и разъёмы |
| ![Плата, обратная сторона](assets/photos/board-back.jpg) | |
| Обратная сторона | |

## Сборка и запуск

```bash
./gui                         # dev-сервер + QEMU
./gui --port 8793 --no-open
```

Сборка AppImage — два варианта:

```bash
# A. Docker (рекомендуется): воспроизводимая сборка на Ubuntu 20.04
./emulator/standalone/docker/build.sh

# B. нативно: те же скрипты на хосте
./emulator/standalone/build.sh
./emulator/standalone/appimage/build_appimage.sh
```

При первой сборке скачиваются QEMU 8.2.2 (~124 МБ), Electron 45.2.3
(~100 МБ) и appimagetool (~10 МБ); они кэшируются в `emulator/qemu/work/`
и `emulator/standalone/.cache/`. Точные ссылки, пути кэша и переменные для
локальных копий — в [`docs/BUILD.md`](docs/BUILD.md).

Публичная сборка AppImage **не включает** дампы. Для личной сборки с
дампами:

```bash
SL6801_BUNDLE_DUMPS=1 ./emulator/standalone/build.sh
```

Такой личный образ держи у себя. См.
[`docs/BUILD.md`](docs/BUILD.md).

## Правовой раздел

- Это независимый исследовательский проект. Он **не связан** с Shenzhen
  Shenju, Smartlink, Jointbees или производителями плееров.
- В репозитории только **наш** код, заметки, скриншоты и фото. Здесь нет
  вендорского mask ROM, стоковой прошивки, извлечённых блобов кодеков,
  шрифтов, картинок и музыки.
- Пользователь снимает дампы со своих устройств и хранит их у себя.
- «YP3», «云P3», «Smartlink», «Jointbees» и другие имена — товарные знаки
  их владельцев.
- См. [`docs/LEGAL.md`](docs/LEGAL.md) и [`NOTICE.md`](NOTICE.md).

## Лицензия

- Код: **Apache-2.0** — [`LICENSE`](LICENSE), **кроме** исходников машины
  QEMU в `emulator/qemu/smartlink_*.c` — они под **GPL-2.0** (производные
  от QEMU), см. [`NOTICE.md`](NOTICE.md).
- Документация и скриншоты: **CC BY 4.0** — [`LICENSE-docs`](LICENSE-docs).
- Сторонние компоненты сохраняют свои лицензии; см. [`NOTICE.md`](NOTICE.md).

Скриншоты показывают интерфейс стоковой прошивки для документации и
совместимости; вендорская прошивка/ROM не распространяются.
