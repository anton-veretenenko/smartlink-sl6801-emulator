# ROM API manifest (SL6801)

Внутренний mask ROM снят: `emulator/images/rom.bin`, размер `0x5C000`,
SHA256 `61058f11fa16db397726b29b6dcc4f0435347b710baf5f21e34649be8774adf6`.

Этот документ фиксирует **известные точки входа ROM** и их поведение.
Адреса подтверждены по реальному ROM, `smartlink_flash/payload/sl6801_sys.h`
и вызовам из загрузчика/FIRM.

## Векторная таблица

| Смещение | Значение | Комментарий |
|---:|---|---|
| `0x00` | `0x00806000` | начальный SP |
| `0x04` | `0x00000041` | reset, код с `0x40` |
| `0x08` | `0x0004C2C5` | NMI |
| `0x0C` | `0x0004C2C7` | HardFault |
| `0x10` | `0x0004C2CB` | MemManage |
| `0x14` | `0x0004C2C9` | BusFault |
| `0x18` | `0x0004C2CB` | UsageFault |
| `0x2C` | `0x0004C2CB` | SVCall |
| `0x30` | `0x0004C2CB` | DebugMon |
| `0x38` | `0x0004C2CB` | PendSV |
| `0x3C` | `0x0004C2CB` | SysTick |

Reset-код `0x40` очищает регистры, проверяет `0x4000000C`, ставит SP,
копирует/обнуляет память и вызывает `0x4C9C8` (кандидат на ROM main).

## Публичные функции

Адреса — **без Thumb-бита**; при вызове используется `addr + 1`.

| Адрес | Имя | Сигнатура | Примечание |
|---:|---|---|---|
| `0x02B0` | `printf` | `void printf(const char *fmt, ...)` | полноценный форматтер |
| `0x0A32` | `strcpy` | `char *strcpy(char *dst, const char *src)` | |
| `0x0A46` | `strncpy` | `char *strncpy(char *dst, const char *src, size_t n)` | |
| `0x0A6C` | `strchr` | `char *strchr(const char *s, int c)` | |
| `0x0A88` | `strrchr` | `char *strrchr(const char *s, int c)` | |
| `0x0AA2` | `strlen` | `size_t strlen(const char *s)` | |
| `0x0AB2` | `strcmp` | `int strcmp(const void *a, const void *b)` | |
| `0x0ACC` | `strncmp` | `int strncmp(const void *a, const void *b, size_t n)` | |
| `0x0AEA` | `strcat` | `char *strcat(char *dst, const char *src)` | |
| `0x0B00` | `strncat` | `char *strncat(char *dst, const char *src, size_t n)` | |
| `0x0B2A` | `memcpy` | `void *memcpy(void *dst, const void *src, size_t n)` | оптимизированная |
| `0x0BAA` | `memset` | `void *memset(void *dst, int c, size_t n)` | |
| `0x0C1E` | `memmove` | `void *memmove(void *dst, const void *src, size_t n)` | |
| `0x0C54` | `memcmp` | `int memcmp(const void *a, const void *b, size_t n)` | |
| `0x0C70` | `malloc` (wrapper) | `void *malloc(size_t n)` | `b.w 0x9D50` |
| `0x0C74` | `free` (wrapper) | `void free(void *p)` | `b.w 0x9E3C` |
| `0x09D50` | `malloc` (internal) | `void *malloc(size_t n)` | heap allocator |
| `0x09E3C` | `free` (internal) | `void free(void *p)` | |
| `0x09E88` | `heap_free` | `size_t heap_free(void)` | свободные байты |
| `0x04C9C8` | `rom_main` (кандидат) | `void rom_main(void)` | вызывается из reset `0x40` |
| `0x00264` | `putc` (internal) | `void putc(void *uart, char c)` | `printf` использует его для каждого символа |
| `0x083B4` | `flash_copy` (internal) | `void flash_copy(void *dst, uint32_t flash_offset, size_t n)` | копирует из SPI flash по смещению, не из RAM |

### `0x83B4` — flash-copy, не memcpy

Загрузчик использует `0x820A64`/`0x820A10` как обёртку копирования. Внутри
она вызывает `0x83B4` с аргументами:

```
r0 = dest
r1 = flash offset (например 0xE430)
r2 = length
```

Это **не** обычный `memcpy`: в реальном ROM `0x83B4` настраивает
flash/DMA-копирование. Поэтому при эмуляции:

- low flash offset `0xE430` нельзя читать как RAM;
- нужно копировать из XIP `0xC00000 + 0xE430 = 0xC0E430`.

В M2 это делает HLE-stub `rom_flash_memcpy` (XIP + offset). Обычный
`memcpy` остаётся на `0xB2A`.

### Boot context

Загрузчик ожидает, что mask ROM подготовит:

| Адрес | Поле |
|---:|---|
| `0x0082C940` | FIRM offset (`0xE000`) |
| `0x0082CA2C` | FIRM header (0x30 байт) |

BSS-очистка загрузчика затирает эти поля, поэтому в M2 они сохраняются
read-only overlay'ем `0x0082C940..0x0082CA7F`.

### Вывод `printf`

`printf` (`0x2B0`) и `putc` (`0x264`) — это внутренний UART-вывод.
В эмуляторе вызов `0x264` перехватывается stub'ом `rom_putc_log`:
символ пишется в QEMU-консоль `0x4000F000`, а оттуда — в stderr/`qemu.log`.
Это даёт логи загрузчика и FIRM без правок прошивки.

## Использование в загрузчике

Загрузчик вызывает как минимум:

| Адрес | Зачем |
|---:|---|
| `0x02B0` | лог/printf |
| `0x0B2A` | memcpy |
| `0x0BAA` | memset |
| `0x09D50` | malloc |
| `0x09E3C` | free |
| `0x09E88` | heap_free |
| `0x03AAC`, `0x0B5E8` | задержки/таймауты |
| `0x03118`, `0x03904`, `0x02A7C`, `0x02D58`, `0x04C014` | clock/GPIO/прочее |

Для M1 неизвестные вызовы заменялись `bx lr`/трамплинами. В M2 с реальным
ROM они должны попадать в настоящий ROM по адресу `0x0`.

## Модель памяти для эмулятора

По поведению загрузчика:

- `0x00000000..0x0005C000` — **mask ROM**;
- `0x0005C000..0x001FFFFF` — flash-алиас (как минимум `0xE000` FIRM,
  `0xD000` таблица разделов);
- `0x00C00000..0x00DFFFFF` — XIP-окно;
- вызовы ROM идут на низкие адреса (`0x2B0`, …), чтение FIRM — на
  `0xE430`, `0xD000`, то есть ROM и flash должны сосуществовать с
  приоритетом ROM на первых `0x5C000`.

Проверка дампа:

```bash
python3 emulator/tools/check_rom.py emulator/images/rom.bin \
    --dump smartlink_flash/dump.bin
```

## Открытые вопросы

- Точный механизм low-alias/remap: перекрываются ли ROM и flash на
  `0x0`, или flash-алиас начинается после ROM.
- Какие ещё ROM-функции вызываются из FIRM (не только из загрузчика).
- Поведение ROM при отсутствии/неисправности SPI flash.
- Точная сигнатура `0x4C9C8` и остальных внутренних функций.
