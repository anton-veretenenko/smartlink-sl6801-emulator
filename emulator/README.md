# Smartlink SL6801 Emulator

Подпроект эмулятора платформы **Smartlink SL6801** (ARM Cortex-M4F,
128×160 TFT, ёмкостный тач CST726, SPI NOR 2 МиБ, XIP).

Цель — запускать стоковую и собственную прошивку целиком, начиная с
загрузчика, с экраном, тачем, отладчиком и подменяемым скином плеера.
Эмулятор нужен не только как «игрушка», а как основной инструмент для
порта: он позволит наблюдать за железом, ставить брейкпоинты, снимать
трассы MMIO, сравнивать поведение стоковой и новой прошивки и проверять
порт без риска окирпичить устройство.

**Статус:** M1 пройден, M2 в работе. Реальный mask ROM (`images/rom.bin`)
подключён, загрузчик использует настоящие ROM API, доходит до `main_init`,
проходит battery/power init, первый `malloc`, LCD init, RTOS
(`init channel 1 ok.`) и mailbox (`master_mbox:0x82DF00`). Boot context загрузчик строит сам из flash
(`0xD000` + `0xE000`), GDB-фиксап больше не нужен; synthetic reset
копирует RAM-глобалы mask ROM (`0x5B800`→`0x800000`). Вывод ROM `printf`
идёт в консоль QEMU. Карта кнопок/PA/наушников —
[docs/input-audio-map.md](docs/input-audio-map.md). SPI NOR теперь
полноценно читается/пишется/стирается, а изменяемые настройки PSMP
хранятся в overlay-файле `flash-nv` — [docs/flash-nv.md](docs/flash-nv.md).
USB закрыт заглушкой (нет PC). Для банка `0x00400000` добавлена RAM и
свойство `bank004`; снятый дамп оказался пустым (все `0x00`), корректная
процедура повторного дампа — в [docs/bank-00400000.md](docs/bank-00400000.md).
Следующий шаг — stock UI: нужен контекст 2 (см. `docs/framebuffer.md`).
Синтетический welcome-экран уже отдаётся в framebuffer `0x50000000`.

Быстрая проверка:

```bash
emulator/scripts/build_qemu_m1.sh   # один раз
emulator/scripts/run_m1.sh          # M1 PASS
emulator/scripts/run_m2.sh          # M2 PASS ... mailbox
emulator/scripts/run_m2_tasks.sh    # ViewTask local on CPU0 + view message
emulator/scripts/run_m2_fb.sh       # capture the stock LCD frame (0x50000000)
emulator/scripts/run_m2_ui.sh       # UI bring-up probe (single-core)
```

Результаты: [M1-RESULTS.md](M1-RESULTS.md), [M2-RESULTS.md](M2-RESULTS.md).

## Что должно получиться

- Запуск `dump.bin` с загрузчика: `HLKJ → bootloader → FIRM → UI`.
- Эмуляция CPU, SRAM, SPI NOR/XIP, NVIC/SysTick, FPU.
- Экран 128×160 RGB565, подсветка, тач CST726, кнопки/PMU.
- Заглушки радио, Bluetooth, SD, USB и аудио: не падать и не зависать.
- Отладка: пауза, шаг, шаг с заходом/выходом, брейкпоинты, watchpoints,
  чтение/запись любой памяти, регистры CPU/FPU/NVIC.
- Карта памяти и карта периферийных регистров с живыми значениями.
- Дизассемблер с символами и переходами.
- GUI с экраном, панелями отладчика и скинами плеера.
- Headless-режим и API для автотестов и CI.
- Кроссплатформенность: Linux, Windows, macOS.

## Ключевое решение

| Слой | Технология |
|---|---|
| Ядро эмуляции | **QEMU system-mode**, собственная машина `smartlink-sl6801` |
| CPU | `cortex-m4` с FPU, NVIC, SysTick, DWT-модель |
| Отладка | GDB Remote Serial Protocol (QEMU gdbstub) |
| Мост и бизнес-логика | **Rust** (`sl-core`, `sl-debug`, `sl-cli`) |
| GUI | **Tauri 2 + React + TypeScript + Vite** |
| Дизассемблер | **Capstone** (ARM/Thumb-2) |
| Карты регистров | YAML + импорт/экспорт **CMSIS-SVD** |
| Скины | HTML/CSS/SVG + `skin.json`, экран в `<canvas>` |

Почему именно так — в [ADR-0001](docs/decisions/0001-stack.md).
Коротко: QEMU даёт зрелый Cortex-M4 с исключениями и NVIC, которые
самописному эмулятору пришлось бы воспроизводить месяцами; Tauri даёт
современный, лёгкий и по-настоящему красивый UI с CSS-скинами.

## Структура репозитория

```
emulator/
├── README.md                 ← этот файл
├── M1-RESULTS.md             ← bootloader → FIRM → main_init
├── M2-RESULTS.md             ← реальный ROM, DWT, первые устройства
├── docs/
│   ├── platform.md           ← что известно о железе и как это эмулировать
│   ├── architecture.md       ← компоненты, потоки данных, QEMU-машина
│   ├── debugger.md           ← отладчик: RSP, регистры, память, дизасм
│   ├── ui-and-skins.md       ← GUI, экран, формат скинов
│   ├── ui-protocol.md        ← UI protocol v0 и skin v0
│   ├── rom-dump.md           ← как снять mask ROM
│   ├── rom-api.md            ← manifest ROM API
│   └── decisions/
│       └── 0001-stack.md     ← выбор технологий и альтернативы
├── images/
│   ├── rom.bin               ← реальный mask ROM
│   └── README.md
├── profiles/
│   └── sl6801.yaml           ← описание машины и периферии
├── firmware/
│   ├── rom_stub.S            ← synthetic reset stub + ROM HLE
│   └── Makefile
├── qemu/
│   ├── 0001-smartlink-sl6801.patch
│   └── smartlink_sl6801.c
├── scripts/
│   ├── build_qemu_m1.sh
│   ├── run_m1.sh
│   ├── run_m2.sh
│   ├── run_m2_tasks.sh
│   └── run_m2_fb.sh
├── skins/
│   └── example/skin.json     ← пример скина
└── tools/
    ├── inspect_dump.py       ← проверка dump.bin, CRC, разбор загрузчика
    ├── check_rom.py          ← проверка дампа mask ROM
    └── patch_rom_calls.py    ← временный HLE через SRAM-трамплины
```

## MVP

MVP считается готовым, когда:

1. `sl-cli run --profile stock` доходит от загрузчика до стокового UI.
2. В GUI виден экран 128×160 и работает тап по нему.
3. Можно поставить брейкпоинт на `main_init`, выполнить шаг и увидеть
   регистры, память и дизассемблированный код.
4. Открыта карта периферии, значения регистров обновляются.
5. Стоковые экраны Bluetooth/FM/плеера не роняют эмулятор.
6. Есть скин плеера с экраном и кнопками.
7. `make test` в headless-режиме проверяет загрузку и хэш кадра.

## Быстрый старт

Уже работает:

```bash
# проверить дамп
python3 emulator/tools/inspect_dump.py smartlink_flash/dump.bin

# собрать QEMU-машину (один раз)
emulator/scripts/build_qemu_m1.sh

# bootloader -> FIRM -> main_init
emulator/scripts/run_m1.sh
```

Целевой интерфейс (после M2–M5):

```bash
cargo run -p sl-cli -- run --profile stock --until main_init
cargo tauri dev --manifest-path emulator/ui/src-tauri/Cargo.toml
```

## Принципы

1. **Fidelity first.** Сначала честная модель CPU/шины, потом удобства.
2. **Один эмулятор — много интерфейсов.** GUI, CLI и API используют один
   Rust-мост и один QEMU-процесс.
3. **Неизвестное не должно ронять.** Любое неописанное MMIO логируется и
   возвращает безопасное значение; strict-режим включается флагом.
4. **Всё наблюдаемо.** Каждое обращение к периферии, каждый кадр и каждое
   прерывание можно записать и сравнить.
5. **Скин — это данные, а не код приложения.** Декларативный `skin.json`
   плюс CSS/SVG/PNG, без произвольного JS в v1.
6. **Детерминизм.** Одинаковый вход + одинаковый образ = одинаковый кадр
   и одинаковая трасса (icount, фиксированное время).

## Документы

- [M1-RESULTS.md](M1-RESULTS.md) — bootloader → FIRM → main_init.
- [M2-RESULTS.md](M2-RESULTS.md) — реальный ROM, DWT и первые устройства.
- [docs/rom-dump.md](docs/rom-dump.md) — как снять внутренний mask ROM плеера.
- [docs/rom-api.md](docs/rom-api.md) — manifest реального ROM API.
- [docs/ui-protocol.md](docs/ui-protocol.md) — UI protocol v0 и skin v0.
- [docs/input-audio-map.md](docs/input-audio-map.md) — кнопки, PA динамика,
  earphone-событие.
- [docs/framebuffer.md](docs/framebuffer.md) — framebuffer 128×160,
  welcome-экран и путь к stock UI.
- [docs/bank-00400000.md](docs/bank-00400000.md) — банк `0x00400000`:
  вызовы, как снять, связь с контекстом 2.
- [qemu/README.md](qemu/README.md) — QEMU-машина и её свойства.
- [docs/platform.md](docs/platform.md) — карта памяти, загрузка, периферия.
- [docs/architecture.md](docs/architecture.md) — как всё устроено.
- [docs/debugger.md](docs/debugger.md) — отладчик и карты регистров.
- [docs/ui-and-skins.md](docs/ui-and-skins.md) — GUI и скины.
- [docs/decisions/0001-stack.md](docs/decisions/0001-stack.md) — выбор стека.
- [images/README.md](images/README.md) — образы, включая `rom.bin`.

## Связанные документы проекта

- [`../hardware/hardware.md`](../hardware/hardware.md) — железо.
- [`../step-15.md`](../step-15.md) — XIP-база FIRM.
- [`../step-20.md`](../step-20.md) — путь вывода LCD.
- [`../step-21.md`](../step-21.md) — загрузчик и карта памяти.
- [`../step-22.md`](../step-22.md) — тач CST726.
