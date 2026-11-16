# Как снять mask ROM SL6801

Mask ROM — это **внутренняя память SoC** по адресам `0x00000000..0x0005C000`
(для SL6801). Она не входит в `dump.bin` и не читается внешним
SPI-программатором: это не SPI NOR, а ROM внутри чипа.

Снять её можно **кодом, который выполняется на самом плеере**: загрузить
маленький payload в SRAM, дать ему прочитать ROM и отдать байты через USB.
В `smartlink_flash/` уже есть готовый пример.

> **Важно:** это только чтение. Ничего не записывается во flash.
> Если payload зависнет — передёрните питание, прошивка не пострадает.

---

## Способ 1: `read_mem` (быстрый, встроенный tiny payload)

В `smtlink_dump` уже встроен крошечный payload, который умеет читать
произвольную память через USB.

В bootloader-режиме (`301a:2800`):

```bash
cd smartlink_flash
sudo ./smtlink_dump init read_mem 0 0x5C000 rom.bin
```

В card-reader-режиме (`301a:2801`) команду `init` использовать **нельзя**
(она зависает), но `read_mem` обычно работает так:

```bash
cd smartlink_flash
sudo ./smtlink_dump --id 301a:2801 read_mem 0 0x5C000 rom.bin
```

Плюс: не нужно ничего собирать.
Минус: на некоторых экземплярах `read_mem` в bootloader-режиме ведёт себя
нестабильно; тогда используйте способ 2.

---

## Способ 2: `read_mem2` + `payload.bin` (рекомендуемый)

Это пример из `smartlink_flash/payload/README.md`: payload подменяет
обработчик SCSI и отдаёт память через команду `0xC0,64`.

### 2.1. Собрать payload

С современным `arm-none-eabi-gcc` LTO из Makefile может падать, поэтому
проще собрать вручную без `-flto`:

```bash
cd smartlink_flash/payload
TC=/home/egoisto/projects/smartlink/tools/arm-toolchain/arm-gnu-toolchain-13.3.rel1-x86_64-arm-none-eabi/bin/arm-none-eabi

$TC-gcc -Os -Wall -Wextra -std=c99 -pedantic -fPIE -ffreestanding \
  -march=armv7-m -mthumb -fno-strict-aliasing -DCHIP=6801 \
  -c start.s -o /tmp/sl_start.o

$TC-gcc -Os -Wall -Wextra -std=c99 -pedantic -fPIE -ffreestanding \
  -march=armv7-m -mthumb -fno-strict-aliasing -DCHIP=6801 \
  -c entry.c -o /tmp/sl_entry.o

$TC-gcc -nostartfiles -nodefaultlibs -nostdlib \
  -Wl,-T,simple.ld -Wl,-z,notext \
  -Wl,--defsym,IMAGE_START=0x820000 \
  /tmp/sl_start.o /tmp/sl_entry.o -o /tmp/sl_payload.elf

$TC-objcopy -O binary -R .bss /tmp/sl_payload.elf payload.bin
ls -l payload.bin      # ожидается ~140 байт
```

Для SL6806 используйте `-DCHIP=6806` и размер ROM `0x7D000`.
Для сборки через старый NDK/Clang можно использовать `Makefile` из
`smartlink_flash/payload/`.

### 2.2. Войти в bootloader-режим

1. Выключить плеер.
2. Зажать «boot»-клавишу и подключить USB.
3. В `lsusb` должно быть `301a:2800` (`SMTLINK DEVICE 2.00`).

Какая именно клавиша — зависит от экземпляра; подбирается перебором.
Если физического выключателя нет, из bootloader-режима можно выйти
долгим нажатием power.

### 2.3. Загрузить payload и снять ROM

```bash
cd smartlink_flash
sudo ./smtlink_dump init \
  simple_exec 0x820000 payload/payload.bin \
  read_mem2 0 0x5C000 rom.bin
```

Что происходит:

1. `init` инициализирует USB-протокол загрузчика.
2. `simple_exec 0x820000 payload/payload.bin` кладёт payload в SRAM
   `0x820000` и запускает `0x820001`.
3. Payload регистрирует SCSI-команду `0xC0,64`, которая копирует
   `len` байт по адресу `addr` в USB-буфер (через ROM `memcpy` `0xB2A`).
4. `read_mem2 0 0x5C000 rom.bin` читает ROM кусками по 64 байта.

Если `simple_exec`/`read_mem2` не сработали, попробуйте способ 1.

---

## Проверка, что это действительно ROM

Быстрая проверка:

```bash
python3 emulator/tools/check_rom.py smartlink_flash/rom.bin     --dump smartlink_flash/dump.bin
```

Скрипт проверяет размер, векторную таблицу, известные ROM API,
`malloc`/`free`-обёртки и отсутствие пустых областей.

Ручная проверка:

```bash
ls -l rom.bin                 # SL6801: 376832 = 0x5C000
xxd -l 64 rom.bin
python3 - <<'PY'
import struct
d = open('rom.bin', 'rb').read()
print('size', len(d), hex(len(d)))
print('first 16:', d[:16].hex())
print('zero ratio:', d.count(0) / len(d))
print('ff ratio:  ', d.count(0xff) / len(d))
print('SP:', hex(struct.unpack_from('<I', d, 0)[0]))
print('reset:', hex(struct.unpack_from('<I', d, 4)[0]))
PY
```

Хороший признак:

- размер ровно `0x5C000`;
- первый word — правдоподобный SP (например, `0x008xxxxx`);
- второй word — reset-вектор внутри ROM с выставленным Thumb-битом;
- нет 100% нулей/`0xFF`;
- по известным адресам есть код:

```bash
objdump -D -b binary -marm -Mforce-thumb rom.bin \
  --start-address=0x2B0 --stop-address=0x2F0     # printf
objdump -D -b binary -marm -Mforce-thumb rom.bin \
  --start-address=0x9D50 --stop-address=0x9E90   # malloc/free/heap_free
objdump -D -b binary -marm -Mforce-thumb rom.bin \
  --start-address=0xB2A --stop-address=0xBBA     # memcpy/memset
```

Ориентиры из `sl6801_sys.h`:

| Адрес | Функция |
|---:|---|
| `0x2B0` | `printf` |
| `0x9D50` | `malloc` |
| `0x9E3C` | `free` |
| `0x9E88` | `heap_free` |
| `0xB2A` | `memcpy` |
| `0xBAA` | `memset` |

Можно также проверить `strings -a -n 4 rom.bin | head` — в ROM обычно
есть форматные строки и сообщения.

---

## Если ROM не читается

- Убедитесь, что вы в **bootloader-режиме** (`301a:2800`), а не в card
  reader (`301a:2801`). Для `read_mem2` нужен именно bootloader.
- Проверьте, что `payload.bin` собран под `CHIP=6801` и загружен по
  `0x820000`; `simple_exec` запускает `0x820001`.
- Попробуйте `read_mem` вместо `read_mem2`.
- Попробуйте альтернативные алиасы ROM, если они есть на конкретном
  экземпляре: `0xFFBF0000`, `0xFFFF0000` (в документации проекта они
  упоминаются как ROM/библиотечные окна). Но основной адрес — `0x0`.
- Если везде нули/`0xFF`, ROM может быть защищён от чтения. Тогда нужен
  аппаратный debug (JTAG/SWD), если он выведен, либо другие методы —
  это уже сильно сложнее и рискованнее.

---

## Куда положить результат

Для эмулятора:

```
emulator/images/rom.bin
```

Пока M1 использует synthetic ROM. Когда появится реальный `rom.bin`,
его можно будет загрузить в QEMU по адресу `0x0` и убрать
`firmware/rom_stub.S`/трамплины для соответствующих вызовов.

## Ссылки

- [`../../smartlink_flash/README.md`](../../smartlink_flash/README.md)
- [`../../smartlink_flash/payload/README.md`](../../smartlink_flash/payload/README.md)
- [`../M1-RESULTS.md`](../M1-RESULTS.md)
