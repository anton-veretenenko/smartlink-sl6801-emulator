# SPI NOR и NV-настройки (PSMP)

## Что найдено

Прошивка хранит изменяемые настройки не в отдельной EEPROM, а в
key/value-хранилище **PSMP** внутри SPI NOR. Хранилище реализовано самой
прошивкой (`0xD6D49C`/`0xD6EA60`) и не является FAT/LittleFS.

Таблица разделов во flash (около `0xD030`, записи по 16 байт:
имя[8] + offset + size + flags) даёт:

| Раздел | Offset | Size |
|---|---|---|
| FIRM | `0x00E000` | `0x1950A0` |
| TONE | `0x1A4000` | `0x2038` |
| PSMP | `0x1FC000` | `0x4000` |

В дампе `smartlink_flash/dump.bin` в PSMP уже лежат записи `bt_addr`,
`device_id`, `profile`, `music`, `record` и т.п.

## Путь чтения/записи

```
pstr_*_nv_read
  -> FUN_00d46f18(key_id, buf)          # таблица ключей
  -> FUN_00d6d464(dev, key, buf, size)  # veneer
  -> FUN_00d6ece4 / FUN_00d6e7d0        # поиск записи
  -> FUN_00d6dd80 (read) / FUN_00d6dcc0 (write)
  -> 0x0080585C (read) / 0x008157A4 (write)
  -> ROM 0x83B4 / 0x8370
  -> SPI-контроллер 0x30000000
```

Контроллер `0x30000000` общий для LCD и SPI NOR. Признак flash-операции —
бит 26 (`0x04000000`) в слове команды, записываемом в `+0x10`; LCD-команды
этот бит не ставят.

Регистры контроллера (с точки зрения flash-драйвера):

| Offset | Назначение |
|---|---|
| `0x0C` | status: bit1 = ready (модель всегда возвращает `0x2`) |
| `0x10` | start (bit31) + команда/opcode |
| `0x14` | длина - 1 |
| `0x18` | flash offset |
| `0x1C` | RAM-адрес (источник для program, приёмник для read) |

Opcode в младшем байте:

| Opcode | Операция |
|---|---|
| `0x02` | page program (RAM -> NOR) |
| `0x03`, `0x3B`, `0xEB` | read (NOR -> RAM) |
| `0x20` | 4 KiB sector erase |
| `0x52` | 32 KiB block erase |
| `0xD8` | 64 KiB block erase |
| `0xC7` | chip erase |
| `0x05` | read status (возвращает 0 = ready) |
| `0x06` | write enable |
| `0x9F` | JEDEC ID (`0x14851485`, Puya P25Q16) |

## Модель в QEMU

`hw/arm/smartlink_sl6801.c`:

- образ flash грузится в RAM-регион XIP `0xC00000` **сразу** при init
  (обычный `armv7m_load_kernel` откладывает образ до reset и перезаписал бы
  NV-состояние);
- `sl6801_flash_op()` выполняет read/program/erase прямо по XIP-RAM;
- program соблюдает NOR-семантику: `flash[i] &= data[i]`;
- erase выставляет `0xFF`;
- каждый затронутый 4 KiB сектор сразу пишется в overlay-файл.

## Персистентность

Свойство машины:

```
-M smartlink-sl6801,...,flash=$FLASH,flash-nv=$ART/flash-nv.bin
```

- если `flash-nv` не существует — он создаётся как копия `$FLASH`;
- если существует — загружается поверх дампа, настройки переживают
  перезапуск;
- `run_m2.sh`/`run_m2_ui.sh` по умолчанию используют
  `qemu/work/<profile>/flash-nv.bin`; `RESET_NV=1` удаляет его перед
  запуском.

Проверка (GDB, в обход прошивки):

```gdb
# стереть сектор 0x1FF000, записать 16 байт из SRAM, прочитать обратно
set {unsigned int}0x30000014 = 0
set {unsigned int}0x30000018 = 0x001FF000
set {unsigned int}0x3000001C = 0
set {unsigned int}0x30000010 = 0x84A09120   # sector erase
...
```

После program `0x84A09502` данные видны и в XIP (`0xDFF008`), и в
`flash-nv` файле; после перезапуска QEMU они остаются на месте.

## Почему `pstr_alarm_nv_read nv get fail` — это нормально

Эти строки печатаются, когда ключа нет в PSMP. На стоковом дампе ключей
`alarm`/`ebook` действительно нет, прошивка использует значения по
умолчанию. Ошибка не означает, что NV-модель не работает: store
инициализируется, читает существующие записи и при необходимости
перезаписывает их (например, запись `profile` при каждом boot).
