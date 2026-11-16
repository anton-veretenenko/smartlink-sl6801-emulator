# SDIO / SD-карта: реверс, модель и GUI

Документ фиксирует результаты реверса `SD/MMC`-контроллера SL6801,
живую трассу загрузки с `boot-decision=6`, проект модели для QEMU и
backend виртуальной карты для GUI.

Уровни достоверности:

- **P** — доказано трассой или дизассемблером;
- **S** — обоснованное предположение;
- **U** — не подтверждено, требует проверки.

### TL;DR

- SD/MMC host — **`0x40003000`** (не `0x40030000`). Прошивка ждёт
  бит 2 (Command Done) в **`0x40003034`**.
- Без модели boot-decision=6 висит после `CMD55`; в трассе
  **2 344 465** чтений `0x40003034`, PC зависания **`0x82879e`**.
- OCR-квирк: прошивка считает **bit31=1** признаком готовности
  (не так, как стандартная SD-карта).
- **Сейчас работает end-to-end чтение:** boot-decision=6 проходит
  `CMD0/8/55/41/2/3/9/7/55/51/6`, монтирует FAT32
  (`f_mount success.`), открывает `0:\update.up`, читает его через
  IDMAC (`sd_read result = 0!`) и данные файла реально попадают в
  RAM. Запись CMD24/25 + IDMAC проверена отдельным гостевым тестом:
  образ меняется на диске, новый `SdCard` видит новые байты.
- Модель: `emulator/qemu/smartlink_sd.c`; backend карты:
  `emulator/gui/sdcard.py` (FAT32 128 МиБ, без внешних зависимостей).
- Свитч **SD CARD** в GUI: `ON` создаёт/переиспользует
  `$GUI_RUN_DIR/sd.img` и добавляет `sd-image=` в QEMU; `OFF`
  не создаёт SD-устройство (обычная загрузка не меняется).
- HTTP-backend панели: `GET /api/sd`, `POST /api/sd/{mkdir,delete,
  upload,format}`, `GET /api/sd/image`; raw-upload до 64 МиБ, ошибки
  JSON 400/404/409/413/507 (см. §7.2–7.4).

---

## 1. Главный вывод: адрес контроллера

В аудите фигурировали `0x40030000` и `0x40033000`. Живая трасса
`boot-decision=6` и дизассемблер mask ROM дают другой ответ:

| Адрес | Что это | Статус |
|---|---|---|
| `0x40003000` | **SD/MMC host controller** (регистры команд, ответов, FIFO) | **P** |
| `0x40003034` | регистр статуса/прерываний, который опрашивает прошивка | **P** |
| `0x40003200` | data FIFO (32-битные слова) | **P** |
| `0x40030000` | аудио/DAC-блок (стерео-отсчёты), **не SD** | **P** |
| `0x40033000` | в трассе не встречается; литерала нет ни в FIRM, ни в ROM | **U** |

Доказательства:

- трасса `-d unimp` при `boot-decision=6`: 2 344 465 чтений
  `0x40003034`; других обращений к `0x4003xxxx` в этом сценарии нет;
- mask ROM, функция `0x40A2` (`sd_start_cmd`): пишет аргумент в
  `[host+0x08]`, команду — в `[host+0x04]`, ждёт сброса бита 31 в
  `[host+0x04]`;
- mask ROM, `0x4602`/`0x4610`: FIFO по `[host+0x200]`;
- FIRM, `FUN_00c42410`: `dev->host = 0x40003000` (литерал на
  `0xC42608`), затем `HAL_SD_Init_new`;
- FIRM, `FUN_00d827d0`: читает 16-битные пары из
  `(i + 0x20018000) * 2` = `0x40030000 + 2*i` — это аудио-путь, а не SD.

`0x40033000` (= `0x40003000 + 0x30000`) пока не подтверждён. Если
позже трасса покажет обращения к нему, его следует добавить как
отдельное окно (вероятно, IDMAC/DMA-страница), но **не** зеркалить
`0x40003000` вслепую: этот диапазон может принадлежать аудио-блоку.

### 1.1. Что такое `0x40030000` и `0x40033000`

- `0x40030000` — не SD. В FIRM есть функции (`0xD827xx`, `0xD82Axx`,
  `0xD82Fxx`), которые читают/пишут `0x40030000` как поток
  16-битных стерео-отсчётов: `(i + 0x20018000) * 2` = `0x40030000 +
  2*i`. Это аудио/DAC-путь; в трассе boot-decision=6 он не
  используется.
- `0x40033000` — в трассе не встречается; ни в FIRM, ни в ROM нет
  литерала `0x40033000`. Вероятно, это вторая страница того же
  аудио-блока (`0x40030000 + 0x3000`) или опечатка аудита. Для
  SD-модели не нужна; добавлять только по новой трассе.

---

## 2. Карта регистров host-контроллера

База: `HOST = 0x40003000`. Размер окна для модели — `0x1000`
(реально используются `0x000..0x200`).

| Offset | Имя | R/W | Назначение | Статус |
|---:|---|---|---|---|
| `0x000` | `CTRL` | R/W | управление: bit3 — FIFO/clock gate, bit4 — DMA enable, bit30 — data transfer mode | P |
| `0x004` | `CMD` | R/W | команда: `[5:0]` индекс, `[6]` response, `[7]` long response, `[8]` check/CRC, `[9]` data, `[10]` start/response, `[13]` , `[14]` stop/abort, `[15]` init; bit31 — start/busy | P |
| `0x008` | `ARG` | R/W | 32-битный аргумент команды | P |
| `0x00C` | `BLKSIZ` | R/W | размер блока (512) | P |
| `0x010` | `BYTCNT` | R/W | количество байт / направление data-фазы | P |
| `0x014` | `TMOUT` | R/W | таймаут (ROM пишет `0xFFFFFF40`) | P |
| `0x018` | `CTYPE` | R/W | ширина шины: bit0 = 0 — 1-bit, 1 — 4-bit | P |
| `0x02C` | `XFERCTRL` | R/W | управление data-фазой: bit3 — enable, bit14 — multi-block (S) | S |
| `0x034` | `RINTSTS` | R/W1C | статус/очистка прерываний (см. §3) | P |
| `0x038` | `RESP0` | R | response bits `31:0` | P |
| `0x03C` | `RESP1` | R | response bits `63:32` | P |
| `0x040` | `RESP2` | R | response bits `95:64` | P |
| `0x044` | `RESP3` | R | response bits `127:96` | P |
| `0x048` | `STATUS` | R | `[16:11]` — индекс команды ответа; bit2 — FIFO data available (RX); bit3 — FIFO full (TX) | P |
| `0x04C` | `FIFOTH` | R/W | пороги FIFO; ROM пишет `0x1003000C` | P |
| `0x050` | `CDETECT` | R | card detect (в трассе не использовался) | U |
| `0x064` | `DEBNCE` | R/W | debounce card detect | P |
| `0x080` | `BMOD` | R/W | IDMAC mode; ROM ставит `|= 0x83` | P |
| `0x084` | `PLDMND` | R/W | IDMAC poll demand (ROM пишет 1) | P |
| `0x088` | `DBADDR` | R/W | IDMAC descriptor base (ROM: `0x00800800`) | P |
| `0x08C` | `IDSTS` | R/W1C | IDMAC status | P |
| `0x090` | `IDINTEN` | R/W | IDMAC interrupt enable (ROM: 3) | P |
| `0x094` | `DSCADDR` | R/W | IDMAC descriptor address | S |
| `0x098` | `BUFADDR` | R/W | IDMAC buffer address | S |
| `0x100` | `VENDOR` | R/W | vendor control; ROM ставит bit1 | P |
| `0x200` | `FIFO` | R/W | 32-битное data FIFO | P |

### 2.1. Кодирование команды в `CMD`

Из таблицы ROM `0x40C4` (значение — то, что пишется в `CMD` вместе с
битом 31):

| CMD | Значение | Ответ | Data |
|---:|---:|---|---|
| 0 | `0x0000A400` | R0 | — |
| 1 | `0x00002441` | R3 | — |
| 2 | `0x000025C2` | R2 (CID) | — |
| 3 | `0x00002543` | R6 | — |
| 6 | `0x00002546` | R1 | — (ACMD6 — R1) |
| 7 | `0x00002547` | R1b | — |
| 8 | `0x00002548` | R7 | — |
| 9 | `0x000025C9` | R2 (CSD) | — |
| 12 | `0x0000454C` | R1b | stop |
| 13 | `0x0000254D` | R1 | — |
| 16 | `0x00002550` | R1 | — |
| 17 | `0x00002351` | R1 | read 1 block |
| 18 | `0x00002352` | R1 | read multi |
| 24 | `0x00002758` | R1 | write 1 block |
| 25 | `0x00002759` | R1 | write multi |
| 32 | — | R1 | erase start (S) |
| 33 | — | R1 | erase end (S) |
| 38 | — | R1 | erase (S) |
| 41 | `0x00002569` | R3 | ACMD41 |
| 51 | — | R1 | ACMD51, SCR (S) |
| 55 | `0x00002577` | R1 | APP_CMD |

Биты, которые видны в значениях: `[5:0]` — индекс; `[6]` — ожидается
ответ; `[7]` — длинный ответ R2; `[8]` — проверка/CRC (S); `[9]` —
data-фаза; `[10]` — старт/ответ; `[14]` — abort/stop; `[15]` —
инициализация. Точная семантика отдельных битов не нужна модели:
достаточно индекса команды и факта data-фазы.

---

## 3. Прерывания и ожидание готовности

`RINTSTS` (`0x034`) — write-1-to-clear. Наблюдаемые биты:

| Бит | Маска | Значение | Как используется |
|---:|---:|---|---|
| 2 | `0x0004` | Command Done (CD) | прошивка ждёт его после каждой команды |
| 3 | `0x0008` | Data Transfer Over (DTO) | конец data-фазы |
| 4 | `0x0010` | TX Data Ready (TXDR) | можно писать 32 слова в FIFO |
| 5 | `0x0020` | RX Data Ready (RXDR) | можно читать 32 слова из FIFO |
| 6 | `0x0040` | Response CRC error | ошибка |
| 7 | `0x0080` | Data CRC error | ошибка |
| 8 | `0x0100` | Response timeout | ошибка |
| 9 | `0x0200` | Data timeout | ошибка |
| 10–15 | `0xFC00` | прочие ошибки (HTO/FRUN/HLE/SBE/ACD/EBE) | ошибка |

Прошивка очищает их значениями `0xBFC6`, `0xBFC2`, `0xBF80`,
`0x304`, `0x100`, `0x40`, `0x20`, `0x8`.

### 3.1. Что именно ждёт прошивка (P)

В трассе `boot-decision=6` прошивка зависает в цикле:

```asm
; RAM 0x82879E, XIP 0xC08C3E
loop:
    ldr   r2, [r3, #0x34]   ; r3 = 0x40003000
    lsls  r1, r2, #0x1d     ; проверка бита 2
    bpl   loop              ; пока бит 2 == 0
```

То есть ждёт **Command Done (бит 2) в `0x40003034`**. Без модели
регистр читается как 0, цикл бесконечный.

Вызывающий код: RAM `0x8288C4` (XIP `0xC08D64`), после отправки
`CMD55` (`0x37`) — переход к `ACMD41`. До зависания успевают пройти:

1. `CMD0` (`0x40C4(dev, 0, 0)`);
2. ROM `0x4234` — ожидание/сброс;
3. `CMD8` (`0x40C4(dev, 8, 0x1AA)`);
4. `CMD55` (`0x40C4(dev, 0x37, 0)`);
5. ожидание `0x828796` → вечный цикл на `0x40003034`.

В *нефорсированной* трассе `CMD8` не появляется: ROM `0x4234`
таймаутит (регистр читается как 0) и загрузчик пропускает CMD8.
При GDB-форсировании `0x4234` (см. §3.2) видны CMD0, CMD8, CMD55,
ACMD41, CMD2.

### 3.2. GDB-проверка гипотезы (P, без правки C)

Гипотеза: если выдавать Command Done и корректный OCR, прошивка
пойдёт дальше. Проверено скриптом на GDB (`hang-stop`, затем
принудительный возврат из функций ожидания):

- в точках `0x4234`, `0x82879e`, `0x8287ea`, `0x429A`
  (ROM/загрузчик) выполнен `return 0` (пропуск ожидания);
- после `CMD55`/`ACMD41` в `0x8289B0` подменялся OCR.

Результат:

* с `OCR = 0x40FF8000` (bit31 = 0) цикл `CMD55` + `ACMD41` повторяется
  (в нашем прогоне — 631 итерация за 15 с);
* с `OCR = 0xC0FF8000` (bit31 = 1, bit30 = 1) цикл завершается
  сразу, и прошивка отправляет **`CMD2`**.

Вывод: в этой прошивке **bit31 OCR = 1 означает «готово»**, а не
«busy», как в стандарте SD. Модель должна возвращать
`0xC0FF8000` (SDHC) или `0x80FF8000` (SDSC). Это же поведение
подтверждает ROM `0x42C8`: ветка `bge 0x43B8` (bit31=0) уходит на
повтор, а bit31=1 ведёт к проверке bit30 и успеху.

### 3.3. Ключевые блокеры после подключения модели (P, решено)

После того как команды начали завершаться, `boot-decision=6` всё
равно висел. Причины найдены по трассе и GDB:

1. **`CTRL[2:0]` — самосбрасывающиеся биты сброса.** ROM-функция
   `0x3D58` пишет в `0x40003000` значение `[ctrl] | 7` и крутится на
   `0x3D62`, ожидая сброса **бита 2**. Модель хранила `7` навсегда →
   детектор зависаний показывал `pc=0x3d62`. Теперь биты 2:0
   применяют сброс data-движка/FIFO и читаются нулём.
2. **`STATUS` (`0x40003048`) бит 2 — это FIFO *empty*, а не «data
   available».** ROM `0x4602` (чтение слова FIFO) делает
   `lsls r2,#29; bmi` — ждёт, **пока бит 2 установлен**, то есть пока
   FIFO пуст. Модель выставляла бит 2 при наличии данных → вечный
   цикл в `0x4604`. Сейчас `STATUS[2]=1` только когда читать нечего.
3. **IRQ 44 нельзя поднимать на Command Done / данные до регистрации
   обработчика.** Обработчик FIRM (`0x8222E0`) берёт объект из
   `0x82C7D8`; загрузчик записывает туда указатель только в конце
   `HAL_sd_disk_init` (`0x8226AA`). Ранний RXDR-IRQ заходил в handler
   с NULL и зацикливался (XPSR exception 60, PC в `0x8222xx`).
   Теперь data/error-биты поднимают IRQ только когда включён IDMAC
   (`BMOD.DE=1` и `IDINTEN!=0`), а во время инициализации драйвер
   опрашивает регистры, как ROM.
4. **Bulk-чтение/запись идёт через IDMAC**, а не PIO. Дескриптор
   `DBADDR` (в трассе `0x00800800`) — 4 слова:
   `des0=status/control`, `des1=byte count`, `des2=buffer address`,
   `des3=next descriptor` (в наблюдённом случае self). `BYTCNT`
   содержит полный размер (4096 = 8 секторов), `XFERCTRL=0x4308`.
   Модель выполняет перенос синхронно при выдаче CMD17/18/24/25,
   пишет `des0 |= 0x0E`, выставляет `IDSTS = RI|NIS` (чтение) или
   `TI|NIS` (запись) и `DTO`.

---

## 4. Последовательность инициализации

### 4.1. Bootloader (boot-decision=6)

Инлайн-копия ROM-инициализации в загрузчике (XIP `0xC08D64`,
RAM `0x8288C4`):

```
host+0x34 = 0xBFC6            ; очистить все прерывания
CMD0
wait CD
CMD8(0x1AA)
wait CD + проверить response
CMD55(0)
wait CD                       ; <-- здесь висит без модели
ACMD41(OCR, HCS)
wait CD
...
```

### 4.2. FIRM `/dev/sd`

- `/dev/sd` init: `0xD67814` (Thumb entry `0xD67815`), регистрация
  VFS-устройства; ops: `+0x00 = 0x8132A9`, `+0x04 = 0x81327B`,
  `+0x08 = 0xD6784D` (deinit), `+0x0C = 0xD67861` (init),
  `+0x10 = 0xD67955` (read/write).
- `0xD67860` — инициализация: выделяет `0xD4` байта, поднимает
  overlay-HAL `0x815BE0`, регистрирует IRQ **44** (`0x2C`):
  `ROM 0x2348(0x2C, handler)`, `0x804DBC(0x2C, 8)`,
  `0x804CE0(0x2C)`.
- `0x815BE0` → FIRM `0xD80368` (`HAL_SD_Init_new`) → ROM
  `0x3E04/0x3D58/0x3D6A/0x42C8` → identify `CMD2/3/9` → `CMD16`.
- Верхний уровень: `0xD80368` пишет `host+0x14 = 0xFFFFFF40`,
  `host+0x18` (ширина шины), `0x40003000 |= 0x40000000`,
  `0x40003034 = 0xBFC6`; затем CMD55/ACMD51, ACMD6 (4-bit).

### 4.3. ROM API, используемые SD-драйвером (P)

| Адрес | Функция | Назначение |
|---:|---|---|
| `0x0040A2` | `sd_start_cmd` | `[host+8]=arg`, ждать bit31 в `[host+4]`, `[host+4]=cmd|0x80000000` |
| `0x0040B6` | `sd_setup_xfer` | `[host+0x14]`, `[host+0x0C]`, `[host+0x10]` |
| `0x0040C4` | `sd_send_cmd` | диспетчер команд, таблица из §2.1 |
| `0x004186` | `sd_get_resp` | `resp[i] = [host + 0x38 + 4*i]` |
| `0x004190` | `sd_get_resp_cmd` | `([host+0x48] >> 11) & 0x3F` |
| `0x00419A` | `sd_wait_resp_check` | ожидание CD + проверка индекса ответа |
| `0x004234` | `sd_wait_cd_timeout` | ожидание bit2 с таймаутом `0x10000` |
| `0x00425A/0x00429A` | `sd_wait_resp_*` | ожидание CD + проверка ошибок |
| `0x0042C8` | `sd_init_full` | полная инициализация CMD0/8/55/41 |
| `0x004474` | `sd_identify` | CMD2/3/9, CID/CSD |
| `0x004602/0x004610` | FIFO read/write word | `[host+0x200]` |
| `0x004638/0x00467A/0x004690` | data/DMA setup | `host+0x0C/0x10/0x14/0x2C/0x80/0x88/0x90/0x100` |
| `0x004738/0x0047DE` | read/write block issue | CMD17/18/24/25 |
| `0x004794` | PIO read 512 B | 32 слова × 4, очистка RXDR `0x20` |
| `0x00483A` | PIO write 512 B | 32 слова × 4, ожидание TXDR `0x10`, затем DTO `0x8` |
| `0x004898` | CMD13 loop | SEND_STATUS до 200 раз |
| `0x0048D8` | CMD12 | stop/abort |
| `0x004BC0` | wait short response | полная проверка R1 |

---

## 5. Виртуальная карта

### 5.1. Параметры

- Образ: raw-файл **128 МиБ** (262 144 сектора по 512 байт).
- FAT32, создаётся `mkfs.vfat -F 32 -n SMARTLINK`.
- `mkfs.vfat` на 128 МиБ выбирает 512-байтные кластеры; в тесте
  получилось 258 078 кластеров, этого достаточно для FAT32
  (минимум 65 525).
- Модель отдаёт `CCS=1` (SDHC) для простоты адресации блоками.
  Формально 128 МиБ — это SDSC; если понадобится строгая
  классификация, переключить `card-type=sdsc` и учитывать байтовую
  адресацию (`arg >> 9`).

### 5.2. Ответы карты

| Команда | Ответ | Значение |
|---|---|---|
| CMD0 | R0 | сброс |
| CMD8 | R7 | `0x000001AA` |
| CMD55 | R1 | `APP_CMD` (bit5) + `READY_FOR_DATA` (bit8) |
| ACMD41 | R3 | OCR `0xC0FF8000`: **bit31=1** (в этой прошивке — ready), bit30=1 (SDHC) |
| CMD2 | R2 | CID (16 байт) |
| CMD3 | R6 | `RCA=1`: `0x00010700` |
| CMD9 | R2 | CSD (16 байт) |
| CMD7 | R1b | select/deselect |
| CMD13 | R1 | status |
| CMD16 | R1 | block length = 512 |
| CMD17/18 | R1 + data | read |
| CMD24/25 | R1 + data | write |
| CMD12 | R1b | stop |
| ACMD6 | R1 | 4-bit bus |
| ACMD51 | R1 + 8 B | SCR `02 35 00 00 00 00 00 00` |
| CMD32/33/38 | R1 | erase (S) |

R1 card status: `CURRENT_STATE` = 3 (TRAN) или 4 (DATA),
`READY_FOR_DATA` (bit8), `APP_CMD` (bit5) для CMD55. Ошибки — 0.

### 5.3. CSD для 128 МиБ

CSD v2.0 (SDHC):

- `CSD_STRUCTURE = 1`;
- `TAAC = 0x0E`, `NSAC = 0`, `TRAN_SPEED = 0x32`;
- `CCC = 0x5B5`;
- `READ_BL_LEN = 9` (512), `WRITE_BL_LEN = 9`;
- `C_SIZE = 255` → `(255+1) * 512 KiB = 128 MiB`;
- `ERASE_BLK_EN = 1`, `SECTOR_SIZE = 0x7F`;
- `CRC7` по первым 15 байтам, последний байт `(crc << 1) | 1`.

ROM-парсер `0x3E2E` читает CSD так: `RESP3` = биты `127:96`,
`RESP2 = 95:64`, `RESP1 = 63:32`, `RESP0 = 31:0`. Поэтому в модели
`resp[0]` = младшие 32 бита, `resp[3]` — старшие.

### 5.4. Data-фаза

- PIO: FIFO `0x200`, 32-битные слова, 32 слова = 128 байт = 1/4
  блока 512 байт.
- **`STATUS[2]` = FIFO empty** (ROM `0x4602` крутится, пока бит 2
  установлен). `STATUS[3]` = FIFO full (ROM `0x4610` ждёт его сброса);
  модель держит его 0.
- Read (CMD17/18): модель загружает блок в FIFO и ставит `RXDR`
  (bit5). Гость читает 32 слова, пишет `RINTSTS=0x20`; модель снова
  выставляет `RXDR`, пока в блоке есть данные. Для CMD18 — следующий
  блок, пока не кончится `BYTCNT` (или до CMD12); в конце `DTO`
  (bit3).
- Write (CMD24/25): модель ставит `TXDR` (bit4), гость пишет 32
  слова; после 512 байт — `blk_pwrite` в образ. Для CMD25 — следующий
  блок по `BYTCNT`; в конце `DTO`.
- `blk_flush` после каждого блока (`BDRV_REQ_FUA` + `blk_flush`),
  чтобы GUI видел изменения сразу.

### 5.5. IDMAC (P, реализовано)

Формат дескриптора (наблюдён на `0x00800800` в boot-decision=6):

| Слово | Смещение | Значение |
|---:|---:|---|
| `des0` | +0 | status/control; софт кладёт `0x10` |
| `des1` | +4 | размер буфера в байтах (в трассе `0x1000`) |
| `des2` | +8 | адрес буфера в RAM (в трассе `0x0082F5A8`) |
| `des3` | +12 | следующий дескриптор (в трассе self `0x00800800`) |

Регистры: `BMOD=0x83` (DE|FB|SWR), `IDINTEN=3`, `DBADDR` = первый
дескриптор, `BYTCNT=0x1000`. Модель при выдаче CMD17/18/24/25 с
включённым `BMOD.DE` проходит цепочку `des3`, копирует данные между
образом и RAM через `dma_memory_read/write`, пишет
`des0 = (des0 & 0x10) | 0x0E`, затем выставляет `IDSTS`:
`RI|NIS` (`0x102`) для чтения или `TI|NIS` (`0x101`) для записи,
и `DTO`. IRQ 44 поднимается по `IDSTS` (и по data/error битам только
когда IDMAC взведён).

Ограничение: один self-дескриптор с `des1` меньше `BYTCNT`
завершает перенос после первого буфера; для больших файлов драйвер
использует цепочку `des3` (поддерживается) или повторные команды.

---

## 6. Интеграция в QEMU

Устройство реализовано в `emulator/qemu/smartlink_sd.c` и создаётся
машиной в `smartlink_sl6801.c` только при наличии свойства
`sd-image`:

```c
DeviceState *sd = qdev_new("sl6801-sdio");
qdev_prop_set_string(sd, "sd-image", s->sd_image_path);
qdev_prop_set_uint32(sd, "card-type", 1);          /* SDHC */
sysbus_realize_and_unref(SYS_BUS_DEVICE(sd), &error_fatal);
sysbus_mmio_map_overlap(SYS_BUS_DEVICE(sd), 0, 0x40003000, 4);
sysbus_connect_irq(SYS_BUS_DEVICE(sd), 0,
                   qdev_get_gpio_in(armv7m, 44));
```

- Окно `0x40003000` имеет приоритет 4 и перекрывает
  `create_unimplemented_device` (`0x30000000..0x5FFFFFFF`).
- Образ открывается с явным `driver=raw`, иначе QEMU отказывает в
  записи блока 0 (это ломало бы форматирование из прошивки).
- IRQ 44 подключён; на время инициализации data-IRQ не поднимается
  (см. §3.3), чтобы не попасть в ещё не зарегистрированный handler.
- Свойства устройства: `sd-image` (путь), `card-type` (1 = SDHC),
  `read-only`.

### 6.1. GUI-свитч SD CARD

`emulator/gui/runner.py`:

- при `sd_card = ON` вызывается `sdcard.ensure_image(RUN_DIR/sd.img)`
  (128 МиБ FAT32) и в `-M` добавляется `,sd-image=<путь>`;
- при `OFF` свойство не передаётся — SD-контроллер не создаётся,
  обычная загрузка остаётся прежней (проверено: 30 fps);
- переключение на лету меняет состояние и готовит образ, но
  устройство появляется/исчезает после перезапуска QEMU (об этом
  пишется в лог).

---

## 7. GUI: панель файлов карты

Панель должна располагаться **над** блоком «Telemetry & Log».
HTTP-backend уже реализован в `emulator/gui/server.py` (§7.2–7.4);
разметка/скрипты панели живут в `static/*` и могут подключаться
отдельно — контракт ниже фиксирует поля и коды ответов.

### 7.1. Структура

```
┌ SD CARD / FILES ────────────────────────────────┐
│ [128 MiB]  used ████████░░░░  free 96 MiB       │
│ [Refresh] [Format]                              │
│ ┌ drop zone ──────────────────────────────────┐ │
│ │  Перетащите файлы сюда                      │ │
│ │  📁 Music/                                  │ │
│ │    🎵 song.mp3        4.2 MiB      [x]      │ │
│ │  📄 README.TXT        128 B        [x]      │ │
│ └─────────────────────────────────────────────┘ │
└─────────────────────────────────────────────────┘
```

- Заголовок: имя карты, индикатор `used/free` (128 МиБ), кнопки
  Refresh и Format (format — с подтверждением).
- Тело: drop-zone на всю панель; `dragenter/dragover/drop`;
  несколько файлов; прогресс на каждый файл.
- Список: один уровень текущей папки (`GET /api/sd?path=...`), имя,
  размер; у файлов — кнопка удаления, у папок — вход по клику и
  «вверх» по полю `parent`.
- Лимит: 128 МиБ на образ; UI не даёт загрузить больше, чем
  `free` (с учётом FAT32 overhead). При превышении — сообщение
  и HTTP 507/413.
- После `upload/delete/format` — `GET /api/sd/tree`.
- Периодический refresh (например, 2 с) или по кнопке, чтобы
  увидеть форматирование/запись, сделанные прошивкой изнутри.
- Индикатор «card busy», пока идёт запись/форматирование.

Минимальный HTML-каркас (вставить **перед** `section.bottom-panel`
в `static/index.html`; сам файл сейчас занят другим агентом):

```html
<section class="panel sd-panel" id="sd-panel">
  <div class="panel-title"><span class="title-plain">SD CARD / FILES</span></div>
  <div class="sd-body">
    <div class="sd-meter">
      <span id="sd-cap">128 MiB</span>
      <div class="sd-bar"><div id="sd-bar-fill"></div></div>
      <span id="sd-free">—</span>
    </div>
    <div class="sd-actions">
      <button id="sd-refresh" type="button">Refresh</button>
      <button id="sd-format" type="button">Format</button>
    </div>
    <div id="sd-drop" class="sd-drop">Перетащите файлы сюда</div>
    <div id="sd-tree" class="sd-tree"></div>
  </div>
</section>
```

JS-каркас (в `static/app.js`, после готовности DOM):

```js
async function sdRefresh(path = '/') {
  const r = await fetch('/api/sd?path=' + encodeURIComponent(path));
  const j = await r.json();
  // j.entries: [{name,path,is_dir,size,mtime_iso}, ...]
  // j.stats: {capacity,used,free,image_size,cluster_size}
  // j.attached: bool, j.note: optional hint when detached
  renderSdTree(j.entries);
  renderSdMeter(j.stats.used, j.stats.free, j.stats.capacity);
  renderSdAttached(j.attached, j.note);
}
async function sdUpload(files, dir = '/') {
  for (const f of files) {
    const r = await fetch(
      '/api/sd/upload?path=' + encodeURIComponent(dir) +
      '&name=' + encodeURIComponent(f.name),
      { method: 'POST',
        headers: {'Content-Type': 'application/octet-stream'},
        body: f });
    if (!r.ok) showError((await r.json()).error);
  }
  await sdRefresh(dir);
}
const dz = document.getElementById('sd-drop');
dz.addEventListener('dragover', e => { e.preventDefault(); dz.classList.add('over'); });
dz.addEventListener('dragleave', () => dz.classList.remove('over'));
dz.addEventListener('drop', e => {
  e.preventDefault(); dz.classList.remove('over');
  sdUpload(e.dataTransfer.files);
});
document.getElementById('sd-refresh').onclick = () => sdRefresh();
document.getElementById('sd-format').onclick = async () => {
  if (!confirm('Format the 128 MiB virtual card?')) return;
  await fetch('/api/sd/format', { method: 'POST',
    headers: {'Content-Type': 'application/json'}, body: '{}' });
  await sdRefresh();
};
setInterval(() => sdRefresh(), 2000);   // pick up firmware-side writes
```

`renderSdAttached()` — новый хелпер панели: при `attached=false`
показывает подсказку «restart QEMU to attach», но не блокирует
mkdir/upload/delete/format.

### 7.2. API-контракт (реализовано в `server.py`)

Все пути виртуальные и абсолютные от корня карты (`/`, `/Music`).
Query-параметры декодируются через `unquote`; компонент `..` запрещён
(400). Несуществующая папка — 404. Ошибки всегда JSON-объект
`{"ok":false,"error":"..."}` со статусом 400/404/409/413/507.

| Метод | Путь | Тело | Ответ |
|---|---|---|---|
| GET | `/api/sd?path=/Music` | — | `{"ok":true,"attached":bool,"image":"...","path":"/Music","parent":"/","entries":[...],"stats":{...}}` |
| POST | `/api/sd/mkdir` | `{"path":"/","name":"New Folder"}` | `{"ok":true,"path":"/New Folder"}` |
| POST | `/api/sd/delete` | `{"path":"/","name":"file.mp3"}` | `{"ok":true}` |
| POST | `/api/sd/format` | `{}` | `{"ok":true,"stats":{...}}` |
| POST | `/api/sd/upload?path=/Music&name=book.mp3` | raw bytes, `Content-Type: application/octet-stream` | `{"ok":true,"entry":{...}}` |
| GET | `/api/sd/image` | — | raw `application/octet-stream`, `Content-Disposition: attachment; filename="sd.img"` |
| GET | `/api/sd/tree` | — | legacy `snapshot()` (плоский `entries` + вложенный `tree`) |

Элемент `entries` (только эти поля):

```json
{"name":"book.mp3","path":"/Music/book.mp3","is_dir":false,
 "size":1024,"mtime_iso":"2026-11-08T12:56:24"}
```

`stats` в `GET /api/sd` и `POST /api/sd/format`:

```json
{"capacity":132135936,"used":3072,"free":132132864,
 "image_size":134217728,"cluster_size":512}
```

`capacity` считается по кластерам данных и чуть меньше 128 МиБ из-за
FAT/reserved; `image_size` — ровно 128 МиБ.

- `switch` — состояние свитча **SD CARD**;
- `attached` — true только если **текущий** QEMU запущен с `sd-image`;
- `restart_required` — `switch=true`, но QEMU ещё не перезапущен;
- `image` — путь к `RUN_DIR/sd.img`.

Если карта ещё не подключена к работающему QEMU, ответ содержит
`"note":"restart the emulator to attach the card"`.

`POST /api/sd/upload` принимает **сырое тело**, а не multipart. Имя
передаётся в query (`name`), папка — в `path`; папка должна существовать
(иначе 404). `POST /api/sd/delete` удаляет папки рекурсивно.
`POST /api/sd/format` пересоздаёт FAT32 **на месте**: файл усекается и
форматируется без `unlink`, поэтому inode не меняется и QEMU, уже
открывший образ, продолжает писать в тот же файл.

Пример запросов:

```bash
B=http://127.0.0.1:8770
curl -s "$B/api/sd?path=/Music"
curl -s -X POST -H 'Content-Type: application/json' \
     -d '{"path":"/","name":"Music"}' "$B/api/sd/mkdir"
curl -s -X POST -H 'Content-Type: application/octet-stream' \
     --data-binary @book.mp3 "$B/api/sd/upload?path=/Music&name=book.mp3"
curl -s -X POST -H 'Content-Type: application/json' \
     -d '{"path":"/Music","name":"book.mp3"}' "$B/api/sd/delete"
curl -s -X POST -H 'Content-Type: application/json' -d '{}' "$B/api/sd/format"
curl -s -OJ "$B/api/sd/image"
```

### 7.3. Лимиты и проверки

- образ всегда 128 МиБ (`IMAGE_SIZE`), FAT32;
- raw-upload: максимум **64 МиБ** на запрос (`MAX_SD_UPLOAD`);
  обязателен корректный `Content-Length`, иначе 400; при превышении —
  413, тело не читается, соединение закрывается;
- не хватило свободных кластеров — `SdNoSpace` → 507;
- JSON-тела (`mkdir`/`delete`/`format`) ограничены `MAX_BODY = 64 КиБ`
  (400 при превышении);
- имя файла/папки: непустое, не `.`/`..`, без `/`, `\`, NUL и
  управляющих символов, не длиннее 255 символов (400);
- `..` в `path` запрещён (400), отсутствующая папка — 404;
- удаление папки рекурсивное; перезапись существующего файла при
  upload разрешена (старая цепочка кластеров освобождается).

### 7.4. `attached` / `ejected`: когда прошивка видит изменения

- Свитч **SD CARD** — это состояние на момент *запуска* QEMU:
  `ON` добавляет `sd-image=RUN_DIR/sd.img`, `OFF` не создаёт
  SD-контроллер. Переключение на лету само устройство не
  подключает/отключает.
- Панель **показывается только при включённом свитче SD CARD**.
- Включение свитча в GUI спрашивает подтверждение перезапуска:
  «Restart the emulator?». При согласии — restart; при отказе свитч
  остаётся OFF. Выключение спрашивает так же; при отказе карта остаётся
  подключённой (свитч ON).
- Пока идёт рестарт, `switch=true`, `attached=false` → панель показывает
  `PENDING RESTART`.
- Операции с образом (`mkdir`/`upload`/`delete`/`format`) доступны, как
  только свитч ON; файл лежит в `RUN_DIR`, а записи увидит прошивка
  после перезапуска QEMU.
- Если QEMU запущен с `sd_card=ON`, все записи из GUI попадают в тот же
  raw-образ. Прошивка увидит их при следующем монтировании/чтении FAT
  (или после перезапуска плеера/прошивки). Для гарантированно
  согласованного состояния (и особенно после `format`) **перезапустите
  QEMU**.
- Если QEMU запущен с `sd_card=OFF`, включите свитч и перезапустите
  QEMU — только тогда контроллер и образ появятся в системе.
- QEMU и GUI не используют `flock`: параллельная запись/форматирование
  во время работы QEMU возможна, но гонка остаётся. Модель делает
  `blk_flush` после каждого блока, backend перечитывает BPB/FAT по
  `mtime`, однако кэш FAT внутри прошивки может перезаписать изменения
  GUI. Для предсказуемого результата меняйте карту при остановленном
  QEMU и затем стартуйте его.

`ensure_image()` вызывается лениво при первом обращении к `/api/sd*`,
поэтому `RUN_DIR/sd.img` существует до запуска QEMU.

---

## 8. `emulator/gui/sdcard.py`

Модуль реализует FAT32 без внешних зависимостей.

### 8.1. Публичный API

```python
ensure_image(path=None) -> Path
SdCard(path=None, readonly=False)
    .list_tree() -> list[dict]
    .tree() -> list[dict]
    .list_dir(path) -> dict        # {"path","parent","entries"}
    .exists(path) -> bool
    .stats() -> dict
    .snapshot() -> dict
    .read_file(path) -> bytes
    .add_file(path, data: bytes) -> dict
    .mkdir(path) -> dict
    .delete(path) -> None
    .refresh(force=False) -> bool
    .format_card() -> dict
# module-level wrappers for server.py:
list_tree(image=None) -> list[dict]
tree(image=None) -> list[dict]
list_dir(path, image=None) -> dict
exists(path, image=None) -> bool
stats(image=None) -> dict
snapshot(image=None) -> dict
add_file(path, data, image=None) -> dict
mkdir(path, image=None) -> dict
delete(path, image=None) -> None
read_file(path, image=None) -> bytes
format_card(path=None) -> dict
```

`list_dir()` отдаёт только один уровень: `path`/`parent` и элементы
текущей папки; все пути в ответе абсолютные (`/Music`), в отличие от
`list_tree()`/`tree()`, где путь исторически хранится без ведущего
слеша. `exists()` — тонкая проверка без исключения. `format_card()`
после пересоздания образа на месте форсирует `refresh(force=True)` у
закэшированного `SdCard`, чтобы следующий запрос не читал старую FAT.

Внутри:

- BPB: `bytes_per_sector`, `sectors_per_cluster`, `reserved`,
  `num_fats`, `fat_size_32`, `root_cluster`, `fsinfo`;
- FAT: чтение FAT#0, запись во все копии;
- цепочки кластеров с защитой от циклов;
- директории: 8.3 + LFN (UTF-16LE, checksum, последовательности);
- `add_file`: выделение кластеров, запись данных, обновление FAT,
  directory entry, FSInfo;
- `delete`: рекурсивное удаление, пометка `0xE5`, освобождение
  цепочки;
- `refresh`: сравнение `st_mtime_ns`/`st_size`; при изменении —
  перечитывает BPB/FAT с диска. Это ключ к сценарию «прошивка
  форматирует карту»: backend не держит собственный формат.

### 8.2. Результаты теста (без QEMU)

Тест `test_sdcard.py` (временный, вне репозитория):

- образ 128 МиБ создан `mkfs.vfat -F 32`;
- `stats`: `capacity=132135936`, `used=512`, `free=132135424`,
  `cluster_size=512`, `clusters=258078`;
- 8.3-файл `README.TXT` — добавлен/прочитан;
- длинное имя `Music/Долгое имя песни.mp3` (LFN, UTF-16) — добавлено,
  прочитано;
- файл 1.2 МиБ (multi-cluster) — прочитан побайтно, совпал;
- повторное открытие образа новым `SdCard` — файлы видны
  (листинг читается с диска, не из кэша);
- рекурсивное удаление `Music` — папка и файл исчезли;
- внешнее изменение (переименование `README.TXT` → `FEADME.TXT`
  прямой записью в directory entry) — новый экземпляр увидел
  изменение;
- «форматирование прошивкой»: образ, созданный `mkfs.vfat -F 32 -s 8`
  (4 КиБ кластеры, 32 700 кластеров), читается и пишется — backend
  берёт геометрию из BPB, а не из своих констант;
- `format_card()` — пустая карта;
- `ensure_image()` на испорченном образе — пересоздал FAT32.

`python3 sdcard.py` — встроенный self-test, печатает
`sdcard selftest OK`.

### 8.3. Проверка HTTP API без QEMU (curl, 2026-11-08)

Сервер запускался как
`GUI_RUN_DIR=/tmp/opencode/run-sdapi ./gui --no-open --no-autostart --port 18791`
(свитч `sd_card` по умолчанию OFF):

| Шаг | Результат |
|---|---|
| `GET /api/sd?path=/` | 200, `attached=false`, `switch=false`, `note` про restart, `entries=[]`, `capacity=132135936`, `used=512`, `free=132135424`, `image_size=134217728`, `cluster_size=512` |
| `POST /api/sd/mkdir` `Music` | 200, `{"ok":true,"path":"/Music"}` |
| `POST /api/sd/upload` 1024 B → `/Music/book.mp3` | 200, `entry.size=1024`, `used=3072`, `free=132132864` |
| `GET /api/sd?path=/Music` | 200, один элемент `book.mp3`, `size=1024` |
| `GET /api/sd?path=/Music/..` | 400, `path escapes the card root` |
| `POST /api/sd/delete` | 200, `used=2048` (папка осталась, файл удалён) |
| `POST /api/sd/format` | 200, `used=512`, `free=132135424` |
| `POST /api/switch sd_card=true` (без рестарта) + `GET /api/sd` | `switch=true`, `attached=false`, `restart_required=true`, `note` |
| `GET /api/sd/image` | 200, `Content-Length=134217728`, скачано 134217728 B |
| upload 65 МиБ | 413, тело не читается |
| upload в `/Nope` | 404, `not found: Nope` |
| имя `../escape` | 400, запрещён `/` |
| delete отсутствующего | 404 |

Независимый `SdCard('/tmp/opencode/run-sdapi2/sd.img')` после upload
увидел `Music/book.mp3` размером 1024 B, `read_file()` вернул те же
байты (`00 01 02 03 ...`), после delete — пустой `Music`. Это
подтверждает, что HTTP-слой пишет в тот же образ, который читает
`SdCard`/QEMU, а не в отдельный кэш.

---

## 9. Сценарии «прошивка форматирует карту» и «прошивка пишет файл»

### 9.1. Форматирование из прошивки

1. Прошивка инициализирует карту: CMD0/8/55/41/2/3/9/7/16/13.
2. Форматировщик пишет:
   - LBA 0 — BPB;
   - LBA 1 — FSInfo;
   - LBA 6 — backup boot;
   - FAT#1/FAT#2 (резерв + `fat_size_32` секторов);
   - корневой каталог (кластер `root_cluster`, обычно 2).
3. Команды: CMD24/25 (write block/multi), при необходимости
   CMD32/33/38 (erase), CMD12 (stop).
4. Модель:
   - принимает 512-байтные блоки через FIFO `0x200` (PIO) или
     IDMAC;
   - `blk_pwrite` в `run/sd.img`;
   - `blk_flush` после DTO/CMD12;
   - ставит `TXDR`/`DTO`/`CD`, чтобы гость не завис.
5. Backend:
   - `GET /api/sd/tree` вызывает `refresh()`;
   - `refresh()` видит новый `mtime/size`, перечитывает BPB/FAT;
   - если кластер/размер изменились — листинг строится заново.
6. GUI: обновляет дерево; если карта была отформатирована в другой
   FAT32 (другой cluster size), backend это увидит.

### 9.2. Запись файла из прошивки

1. Прошивка обновляет FAT (alloc), пишет данные CMD24/25, обновляет
   directory entry и FSInfo.
2. Модель сохраняет каждый блок; flush.
3. Backend при следующем `list_tree()` видит новый файл/размер.
4. GUI показывает файл; `GET /api/sd/image` отдаёт актуальный образ.

### 9.3. Конкурентный доступ

QEMU и Python открывают один файл. Для корректности:

- модель делает `blk_flush` после каждой операции записи;
- backend читает `mtime_ns`/`size` и перечитывает BPB/FAT;
- при загрузке файла из GUI во время работы QEMU возможна гонка:
  рекомендуется ставить эмулятор на паузу (или использовать
  `flock`/отдельный lock-файл). Для MVP — предупреждение в UI.

---

## 10. Статус реализации

| Этап | Статус | Доказательство |
|---|---|---|
| Регистры `0x40003000`, `RINTSTS[2]`, R1/R3/R7 | **готово** | boot-decision=6 проходит CMD0/8/55/41 |
| CMD2/3/9/7/16/13, CID/CSD/OCR | **готово** | `uSdCardInf[0].CardType 2`, CID `SDSL680...` в RAM |
| CMD17/18 + PIO | **готово** | ACMD51 SCR читается, `DTO` |
| CMD24/25 + запись в образ | **готово** | гостевой тест: LBA 4067 изменён, `SdCard` видит новые байты |
| `blk_flush`, `sd-image`, FAT32 128 МиБ | **готово** | `f_mount success.`, второй QEMU-процесс видит образ |
| GUI `sdcard.py` + свитч | **готово** | ON → `sd-image=`; OFF → без устройства; 30 fps |
| Card-detect через key-ADC | **готово (модель)** | `sd-image` → KADC ch1 `0xF00`, SD-иконка, `HAL_sd_disk_init`; см. §13 |
| HTTP API карты (`/api/sd*`) | **готово** | `list_dir`, mkdir/upload/delete/format/image, curl-тесты §8.3 |
| IDMAC, CMD18/25 multi-block, erase | **готово** (IDMAC/PIO/erase) | `IDSTS=0x102/0x101`, `des0=0x1E`, `des3`-цепочка |
| IRQ 44 | **готово (data/IDMAC)** | прерывание по `IDSTS`; CD остаётся polling |

### 10.1. Что осталось / ограничения

1. **Триггер записи из штатной прошивки** (плеер/диктофон/настройки)
   не найден; запись проверена гостевым кодом через те же CMD24/25 +
   IDMAC и подтверждена на образе. F_open/F_read из загрузчика
   проверены на реальном файле `0:\update.up`.
2. **Self-дескриптор с `des1 < BYTCNT`** не зацикливается: перенос
   завершается после буфера. Для файлов драйвер использует цепочку
   `des3` (поддерживается) или повторные команды.
3. **`0x40033000`** так и не подтверждён; не маппится.
4. **SDHC для 128 МиБ** — прагматичное отклонение; прошивка его
   принимает (`CardType 2`).
5. **Размер блока** — 512 байт (CMD16); другие значения не проверялись.
6. **Конкурентный доступ** QEMU + GUI к одному `sd.img`: запись
   флашится после каждого блока, backend перечитывает BPB/FAT по
   mtime, но блокировки файла нет.
7. **Тач после SD-init**: после `HAL_sd_disk_init` штатный опрос
   CST816D прекращается (нет I2C-доступа), хотя key-ADC и навигация
   работают. Поэтому «папка» открывается только до SD-init; листинг
   файлов в штатном менеджере пока не подтверждён (§13.4). Нужен
   bank004/контекст-2 или реверс перерегистрации тач-таймера.

### 10.2. Риски

- `0x40030000` — аудио/DAC, не SD; `0x40033000` не трогать без трассы.
- IRQ 44 намеренно не поднимается на Command Done: handler FIRM
  оставляет бит 2 установленным, это дало бы шторм.
- Формат IDMAC-дескриптора подтверждён только для наблюдённой
  конфигурации (`BMOD=0x83`, 4 KiB, self/chain).

---

## 11. Быстрые команды для повторения

```bash
QEMU=emulator/qemu/work/qemu-8.2.2/build/qemu-system-arm
IMG=/tmp/sd.img
python3 - <<'PY'
import sys; sys.path.insert(0, 'emulator/gui')
import sdcard; sdcard.ensure_image('/tmp/sd.img')
PY
$QEMU -M "smartlink-sl6801,rom=emulator/images/rom.bin,\
rom-stub=emulator/firmware/build/rom_stub.bin,\
flash=smartlink_flash/dump.bin,flash-nv=/tmp/sd-nv.bin,\
boot-decision=6,sd-image=$IMG,hang-detect=on,hang-ms=10000,hang-action=pause" \
  -display none -serial none -d unimp,guest_errors > /tmp/sd.log 2>&1
```

Ожидаемые строки:

```
sdio(i):HAL_sd_disk_init: ...
sdio(i):sd busmode 2
sdio(i):sd ClockDiv = 1
sdio(i):uSdCardInf[0].CardType 2, 1 ++++++++
f_mount success.
boot sdupdate--->succeed find fil      # если на карте есть 0:\update.up
boot sdupdate--->succeed get update buff
sd_read result = 0!
```

Трассировка SD-регистров (opt-in, только для отладки):

```bash
SL6801_SD_TRACE=1 $QEMU ... 2>&1 | grep sd-trace
```

GDB-скрипты: [`../scripts/sdio_hang.gdb`](../scripts/sdio_hang.gdb),
[`../scripts/sdio_trace.gdb`](../scripts/sdio_trace.gdb).

---

## 12. Итог (2026-11-07)

- **Работает end-to-end чтение**: идентификация, ACMD51, ACMD6,
  монтирование FAT32, открытие `0:\update.up`, чтение файла через
  IDMAC. Содержимое буфера проверено в RAM (`UPDT...`).
- **Работает запись**: CMD25 + IDMAC в LBA 4067; `IDSTS=0x101`,
  `des0=0x1E`; `sdcard.read_file()` в новом процессе вернул новые
  байты (`TIRW...`).
- **Backend**: `refresh()` по mtime возвращает `True` и видит внешнюю
  запись; `format_card()`/`ensure_image()`/`list_tree()` работают.
- **GUI-свитч**: `ON` → образ 128 МиБ + `sd-image=`, загрузка 30 fps;
  `OFF` → без SD-устройства, загрузка 30 fps.
- **Не является блокером**: `HANG pc=0x828560` после чтения —
  это осознанный `b .` загрузчика при невалидном заголовке
  `update.up`, а не SD.

---

## 13. Card-detect через key-ADC (2026-11-08)

### 13.1. Причина «no memory device detected»

В обычном UI (`boot-decision=0`) прошивка **не обращается к
`0x40003000`**, пока не увидит событие присутствия карты. Это событие
приходит не через `CDETECT`/GPIO, а через **key-ADC канал 1**
(`0x40096000`), запись 14 таблицы `0xC46284`:

| Поле | Значение |
|---|---|
| threshold | `0xF50` (3920) |
| keycode | `0x38` |
| mode | `1` (detect, не кнопка) |
| строка | `-key id sd_detect key` (`0xC4B9C9`) |

Сканер отдаёт `raw 0x38`; центральный key handler `FUN_00CFF6D0`
(`0xCFF6D0`) вызывает `FUN_00D017B8` (`0xD017B8`). Для key `0x50`
тот выставляет флаг присутствия в `0x81BBA8+0x3E` и запускает
`HAL_sd_disk_init` (`0xD80368` → `/dev/sd`, строка `0xCE78E9`).
Без этого флага файловый менеджер сразу показывает
«устройство хранения без обнаружения», а SD-host не трогается вообще
(в трассе нет ни одного `0x40003000`).

Проверка: если вручную передать `kadc-raw-ch1=0xF00`, прошивка делает
`HAL_sd_disk_init`, монтирует FAT32 и в статус-баре появляется иконка
SD. Это подтверждает, что детект идёт именно через KADC, а не через
регистр карты.

### 13.2. Что изменено в модели

`emulator/qemu/smartlink_sl6801.c`:

- добавлен признак `kadc_raw_user[]`: QOM-значение `kadc-raw-ch1`
  имеет приоритет над модельным детектом;
- при наличии `sd-image` (и `boot-decision != 6`) машина на старте
  выставляет `kadc_raw[1] = 0xF00` (порог карты, ниже `0xF50`) и через
  **2.5 с гостевого времени** возвращает канал в idle `0x0FFF`;
- `boot-decision=6` не получает синтетическое событие: загрузчик сам
  инициализирует карту;
- без `sd-image` канал 1 остаётся idle, обычная загрузка не меняется.

Значение `0xF00` выбрано между предыдущим порогом `0xD00` и порогом
карты `0xF50`; остальные каналы и их QOM-значения не затрагиваются.

### 13.3. Результаты проверок

| Сценарий | Результат |
|---|---|
| без карты (`SD CARD=OFF`) | ланчер, тач работает (`page_home_touch_event_cb code:4`), HANG нет |
| `SD CARD=ON`, `sd-image` | `sdio(i):HAL_sd_disk_init`, `uSdCardInf CardType 2`, SD-иконка; с touch-rekick тап доходит до `page_home_touch_event_cb` и создаёт `DbsTask`; `fps=30`, HANG нет. Листинг файлового менеджера не отрисован |
| `boot-decision=6` + `sd-image` | CMD0/8/55/41/2/3/9/7, `f_mount success.`, HANG нет |
| GUI | `state=running`, `fps=30.0`; свитч ON добавляет `sd-image` |

### 13.4. Ограничение: после `/dev/sd` init перестаёт опрашиваться тач

После `HAL_sd_disk_init` прошивка больше не читает CST816D по I2C:
`SL6801_SD_TRACE`/`trace-mmio` не показывают ни одного `i2c`-доступа,
хотя key-ADC и page-навигация продолжают работать. В памяти меняется
поле устройства тача `0x82B370` (`0x00780060 → 0`), но ручное
восстановление поля и слота таймера (`0x87A404`) не возвращает опрос.
Диагностический тест: если запустить модель с `SL6801_SD_READ_ONLY=1`
(образ открывается read-only, `blk_pwrite` не выполняется),
`HAL_sd_disk_init` и `write err1(4)` всё равно происходят, но
**тач после init продолжает работать** (`page_home_touch_event_cb`
приходит). Значит, опрос тача ломает не сам init/чтение и не создание
`flush_write_timer`, а **путь записи** (CMD24/25 + последующие
действия прошивки). Пропуск блока создания `flush_write_timer`
(ветка `0xC425A4`) не помогает.

Тот же путь даёт косметический `sdio(i):write err1(4).`:
`FUN_00c42a34` логирует ошибку, но возвращает `0`; запись LBA32
реально попадает в образ (меняется FAT). Причина побочного эффекта,
вероятно, в отсутствующем банке кода контекста 2 / `bank004`:
`/dev/sd` read/write вызывает высокие алиасы
`0x011ABxxx..0x011AFxxx`, которые в дампе — `0xFF`/нули; эмулятор
подставляет `bx lr`, но полноценного банка нет.

В текущем дереве поверх этого уже есть HLE `touch_rekick_timer`
(см. `docs/touch.md` §10): он 10 раз в секунду переписывает состояние
`/dev/tp`/indev и бит `0x81BBE4`, поэтому после SD-init тап снова
доходит до `page_home_touch_event_cb`, а нажатие на «Папку» запускает
`DbsTask`. В этой ветке дополнительно исправлен поиск `/dev/tp`:
`touch_dev_scanned` больше не выставляется, если объект ещё не
существует, поэтому сканирование SRAM повторяется до первого
успешного совпадения (быстрый старт GUI не теряет тач). Но `ViewTask`
остаётся в состоянии `0x81BB38 == 2`, и отрисовка файлового
менеджера не завершается — визуально остаётся ланчер. Это тот же
context-2/page-manager блокер, что и раньше.

Итог: детект карты, SD-иконка, `HAL_sd_disk_init`, тач после init и
запуск задачи «Папки» работают. **Листинг файлов в штатном
файловом менеджере пока не подтверждён** — нужен валидный дамп
bank004/контекста 2 либо диспетчер `0x55AA`/page-manager для
single-core. Диагностический `SL6801_SD_READ_ONLY=1` (только для
тестов) показывает, что именно путь записи CMD24/25 вызывает побочный
эффект; HLE re-kick его компенсирует.

---

## 14. `write err1(4)` и провал mount: корень найден (2026-11-08)

Ошибка была не косметической: из-за неё FatFs не мог завершить mount,
и файловый менеджер показывал «No Memory Device Detected».

### 14.1. Трасса

Для CMD24 (запись sector 32, FAT[0]) после data-фазы IRQ 44 заходил
в handler `0x815AC8 → 0x8159EC` и читал `IDSTS=0x101` (`TI|NIS`) и
`RINTSTS=0x0C` (`DTO|CD`). Затем поток возвращался в
`sd_wait_ready` (ROM `0x4AA0`), который крутится на слове
`[sd+0x74]`:

```text
4aa0: ...
4ab4: ldr  r3,[r5,#0x74]
4ab6: lsls r2,r3,#30      ; bit1 -> success
4ab8: bpl  4abe
4aba: movs r0,#0          ; success
...
4abe: ldr  r3,[r5,#0x74]
4ac0: lsls r3,r3,#26      ; bit5 -> error 0x29
...
4ad2: movs r0,#4          ; timeout
```

`+0x74` оставался `0`, поэтому ROM возвращал `4` (timeout), а
`FUN_00816204` печатал `sdio(i):write err1(4).` и abort-ил CMD24.

### 14.2. Почему бит не ставился

Handler записи (`0x815A34`, ветка `dir==1`) считает два события:
`RINTSTS.DTO` (bit3) и **бит 14** (`0x4000`). Он инкрементирует
`[sd+0xC1]` и `[sd+0xC2]`, и только когда оба ненулевые, вызывает
ROM `0x4B16` (`[sd+0x74] |= 2`). Модель выставляла только `DTO`,
поэтому второй счётчик оставался нулевым, успех не сигналился, и
ROM ждал до таймаута.

На реальном контроллере оба бита приходят в одном прерывании
завершения записи IDMAC. Модель теперь делает то же самое:
`RINT_ACD` (`1 << 14`) добавляется к `RINTSTS` для write-транзакций
(IDMAC и PIO) в `emulator/qemu/smartlink_sd.c`.

### 14.3. Результат

| Проверка | Результат |
|---|---|
| лог | `write err1(4)` исчез; вместо него CMD18/CMD24/CMD13, FAT-записи, `-watch db open seccess` |
| образ | firmware создаёт `DBROOT`/`RECORD`; `fsck.fat -n`: 15 files, FS корректен |
| GUI | `state=running`, 30 fps; детект карты и `HAL_sd_disk_init` на месте |
| тач | первый тап доходит до `page_home_touch_event_cb code:4`; отрисовка app-страницы по-прежнему упирается в context-2/page-manager |

Остаётся отдельный, не связанный с SD блокер: ViewTask/page-manager
не рисует app-страницу (`0x81BB38 == 2`). Карта при этом читается и
пишется корректно.

### 14.4. Card-detect — это уровень, а не импульс

Синтетический KADC-импульс нельзя отпускать через 2.5 с: как только
канал 1 возвращается в idle `0x0FFF`, FIRM считает карту извлечённой
и вызывает `HAL_sd_disk_deinit` / `Un Mount <0:>`. Файловый менеджер
после этого честно пишет `No Memory Device Detected`, хотя FAT уже
смонтирован и на карте лежат `DBROOT`/`RECORD`.

Правильное поведение — держать уровень ниже порога `0xF50` всю
сессию. В модели `sl6801_sd_detect_hold` оставляет `kadc_raw[1] =
0xF00` (таймер на 2.5 с лишь повторно подтверждает уровень после
установки сканера). Проверка с удержанным уровнем:

- в логе нет `HAL_sd_disk_deinit`/`Un Mount`;
- тап по «Папке» запускает `DbsTask` и порождает 25 новых `CMD18`
  (FAT + каталог + файлы), т.е. прошивка реально читает карту;
- app-страница всё ещё не отрисовывается (context-2/page-manager),
  но сообщение об отсутствии устройства больше не выставляется.
