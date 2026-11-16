# Дебаггер в GUI SL6801: план интеграции

**Статус:** план, реализация не начата. Документ описывает, как встроить
отладчик в текущий Python-GUI (`emulator/gui/runner.py` + `server.py` +
`static/`), не ломая запуск QEMU, boot-патч ViewTask, захват кадров и
существующие панели.

**Область:** QEMU 8.2.2, машина `smartlink-sl6801`, gdbstub на
`tcp:127.0.0.1:<port>`, QMP на Unix-сокете, stdlib HTTP-сервер.
Долгосрочные требования (FPU, NVIC, SVD, стек, OS awareness) вынесены в
приложение; они не входят в M1–M4.

**Связанные документы:**
[standalone.md](standalone.md) — упаковка без внешнего GDB;
[platform.md](platform.md) — карта памяти и периферия;
[architecture.md](architecture.md) — общая архитектура;

---

## 0. Краткий вывод

1. Делаем отдельный полноэкранный таб **DEBUGGER** рядом с текущим
   `EMULATOR`, в плотной манере OllyDbg: дизассемблер с текущим PC,
   регистры, память, breakpoints, статус.
2. Транспорт — **свой минимальный GDB RSP-клиент на Python**
   (`gdb_rsp.py`), а не внешний `arm-none-eabi-gdb` в MI-режиме.
   Причины: gdbstub QEMU 8.2.2 поддерживает ровно нужный набор пакетов
   (проверено), RSP-клиент небольшой, не требует +50 МБ бинарника,
   переиспользуется для boot-патча в M4 и лучше ложится в standalone.
3. Внешний GDB остаётся только для boot-патча ViewTask до M4. На старте
   он занимает gdbstub, затем делает `detach` и освобождает порт.
   Отладчик подключается **только после** `state == "running"`.
4. Все обращения к gdbstub идут через один **lease** (эксклюзивную
   аренду). Второй RSP-клиент QEMU не обслуживает: проверено, что вторая
   TCP-сессия принимается, но не получает ответов, пока не закрыта первая.
5. Дизассемблер — **Capstone 5.x** как опциональная зависимость
   (в окружении уже стоит 5.0.7). Без Capstone GUI работает, но вместо
   дизассемблера показывает байты и предупреждение.
6. Память и регистры в M1 — только чтение. Запись в память возвращает
   `OK` даже для ROM/MMIO (проверено), поэтому редактирование в M3
   делаем только с картой регионов, подтверждением и «force»-режимом.
7. Первый шаг — не UI и не QEMU-хук, а `gdb_rsp.py` + lease + состояния
   `pause/resume/step` и API `state/registers/memory/disasm`.

---

## 1. Цель и UX

### 1.1. Место в интерфейсе

Два верхних режима/таба:

```
┌ SL6801 // EMULATOR CONSOLE ─────────────────────────────────────┐
│  [ EMULATOR ]  [ DEBUGGER ]                                     │
└─────────────────────────────────────────────────────────────────┘
```

- **EMULATOR** — текущий экран: устройство, Hardware Bay, телеметрия,
  лог, запись. Ничего не переставляем.
- **DEBUGGER** — новый полноэкранный режим. Экран устройства можно
  оставить маленьким превью в углу (по желанию), но главное место —
  дизассемблер, регистры и память.
- Переключение — кнопкой и клавишей (например, `Ctrl+1` / `Ctrl+2`),
  состояние в URL hash `#debug`, чтобы перезагрузка страницы возвращала
  тот же таб.
- **Не подключаемся к gdbstub автоматически при открытии таба.**
  Подключение (attach) само по себе останавливает QEMU: проверено, что
  attach к running-гостю возвращает `T02` и переводит VM в `paused`.
  Поэтому первое debug-действие (Pause/Step/Attach) должно быть явным.
- Пока открыт DEBUGGER, опрос `/api/frame` можно снизить до 1–2 fps или
  остановить: кадры не нужны, а декодирование PNG в фоне тратит CPU.
  При возврате в EMULATOR — снова 30 fps.

### 1.2. Макет экрана

```
┌ SL6801 // DEBUGGER ───────────────────────────────────────────────────────┐
│ [Pause][Step][Over][Out][Run to][Stop VM][Reset]   PC=0x0080D83E  PAUSED  │
├──────────────────────────────────────────────────┬────────────────────────┤
│ DISASSEMBLY                                      │ REGISTERS              │
│ 0080D83E  4A08      ldr  r0, [pc, #0x20]    ◀PC  │ R0  00000000  R8  ...  │
│ 0080D840  6800      ldr  r0, [r0, #0]            │ R1  0082CD28  R9  ...  │
│ 0080D842  4770      bx   lr                      │ ...                    │
│ ...                                              │ SP  0082CD28  LR  ...  │
│                                                  │ PC  0080D83E  xPSR ... │
│                                                  │ [MSP][PSP][CONTROL]    │
├──────────────────────────────────────────────────┼────────────────────────┤
│ MEMORY  0x0080D83E  [1][2][4][8]  [Goto] [Follow]│ STACK / CALLS (M3)     │
│ 0080D83E  4A 08 68 00 47 70 ...   |J.h.Gp..|     │ 0086B408  ...          │
│ ...                                              │ ...                    │
├──────────────────────────────────────────────────┴────────────────────────┤
│ BREAKPOINTS (M2) │ WATCHPOINTS (M3) │ EXCEPTIONS / DEBUG LOG              │
└───────────────────────────────────────────────────────────────────────────┘
```

Плотная тёмная тема, моноширинный шрифт для адресов/байтов, без
анимаций. Цвета: текущая инструкция — янтарная подсветка, breakpoint —
красная точка в gutter, PC — стрелка `▶`, изменённые регистры —
кратковременная подсветка.

### 1.3. Элементы управления

| Элемент | Поведение | Этап |
|---|---|---|
| **Pause** | Если сессия не открыта — attach (он сам возвращает `T02` и ставит VM на паузу); если уже attached и running — `0x03`, ждать stop. | M1 |
| **Resume** | `c` / `vCont;c:1`; ответ асинхронный, UI сразу получает `running`. | M1 |
| **Step into** | `s` / `vCont;s:1`; ждать stop, обновить PC/регистры/дизасм. | M1 |
| **Step over** | Если текущая инструкция — `BL/BLX`, поставить временный breakpoint на следующую и `c`; иначе `s`. | M2 |
| **Step out** | Временный breakpoint на `LR & ~1`; если LR — `EXC_RETURN` или вне кода, показать ошибку. | M2 |
| **Run to cursor** | Временный breakpoint на выбранном адресе, `c`; после останова удалить. | M2 |
| **Stop VM** | Существующий `/api/control stop`: detach debug-сессии, убить QEMU, очистить состояние. | M1 |
| **Reset** | Холодный restart (`restart_async`): заново boot-патч ViewTask. Не `system_reset` QMP. | M1 |
| **Attach / Detach** | Явное подключение/освобождение gdbstub. Detach по умолчанию возобновляет гостя (`D`). | M1 |
| **Goto address** | Переход в дизассемблере и/или памяти по адресу. | M1/M2 |
| **Follow pointer** | Прочитать 4 байта LE по адресу и перейти, если адрес в известном регионе. | M2 |
| **Toggle breakpoint** | Клик по gutter/строке; F9. | M2 |
| **Detach & keep paused** | `D`, затем QMP `stop` (опция; по умолчанию — resume). | M3 |

Кнопки `Pause/Resume` взаимоисключающие; при `running` активна Pause,
при `paused` — Resume/Step/Over/Out. В `off/booting/error` все кнопки
отключены с подсказкой причины.

### 1.4. Дизассемблер

- Адрес, байты (2 или 4), мнемоника и операнды; опционально комментарий
  с целевым адресом перехода.
- Текущая строка: подсветка + `▶PC`; если PC попал в середину 32-битной
  инструкции, сервер выравнивает окно назад и помечает строку,
  содержащую PC.
- Скролл мышью/клавишами; при приближении к краю окна фронтенд
  запрашивает следующую порцию (64–128 инструкций).
- Переход по адресу/символу, «follow branch» по клику на операнд,
  контекстное меню: break, run to, show memory, copy address.
- Thumb — основной режим (Cortex-M4F). ARM-режим можно добавить флагом,
  но в этой машине он не нужен.
- Символы в M1 отсутствуют: показываем `??` и метки регионов
  (`XIP`, `SRAM`, `ROM`, `FB`, `PERIPH`). Ghidra/ELF-символы — позже.

### 1.5. Память

- Произвольный адрес, hex + ASCII, 16 байт в строке.
- Селектор группы 1/2/4/8 — это **отображение** (группировка байтов),
  чтение всегда побайтовое. Для little-endian показываем слово/двойное
  слово в правильном порядке.
- Goto, follow pointer, копирование, бейдж региона
  (`ROM`, `SRAM`, `XIP`, `BANK004`, `PERIPH`, `FB`, `SCS`, `UNKNOWN`).
- Read-only в M1–M2; редактирование в M3: только на паузе, с
  подтверждением, проверкой региона и предупреждением для ROM/XIP/MMIO.
- Если адрес неизвестен, показываем «unmapped» и всё равно даём
  прочитать байты (gdbstub может вернуть данные для немаппированного
  адреса — это не доказательство валидности).

### 1.6. Регистры

| Группа | Что показываем |
|---|---|
| Core | R0–R12, SP (R13), LR (R14), PC (R15), xPSR |
| Stack | MSP, PSP; какой активен — по `CONTROL.SPSEL` и режиму |
| System | CONTROL, PRIMASK, FAULTMASK, BASEPRI |
| Decoded | APSR (N/Z/C/V/Q/GE), IPSR (номер исключения), EPSR (T-bit) |
| FPU | S0–S31/FPSCR — опционально; при выключенном FPU QEMU отдаёт `E14`, показываем `N/A` |
| NVIC/SysTick/DWT | позже, отдельной панелью (приложение) |

- Подсветка изменившихся значений между остановами.
- Клик по PC/LR/SP — переход в дизассемблер/память.
- Редактирование регистров — M3, через `P`-пакет, только на паузе.

### 1.7. Breakpoints, watchpoints, исключения

| Возможность | Этап | Примечание |
|---|---|---|
| Breakpoint по адресу (`Z0`) | M2 | QEMU реализует внутри, **не патчит flash/XIP**; проверено `OK` для `0x00C0EA30` |
| Hardware breakpoint (`Z1`) | M2 (опция) | QEMU отвечает `OK`; в UI не смешивать с `Z0` без необходимости |
| Enable/disable, список, hit count | M2 | Hit count считаем сами при остановке на адресе |
| Условные breakpoints | позже | Нужен evaluator; вне M1–M4 |
| Watchpoint write/read/access (`Z2/Z3/Z4`) | M3 | Проверить реальное срабатывание на RAM и MMIO; лимит и предупреждение о замедлении |
| Лог исключений | M1 (stop-события), M3 (расширенно) | IPSR, PC, LR, xPSR, сигнал; без непрерывной трассы |
| Breakpoints между стартами | нет | При restart список очищается; QEMU удаляет их при `detach` |

### 1.8. Горячие клавиши

| Клавиша | Действие |
|---|---|
| `F5` | Resume / Pause |
| `F7` | Step into |
| `F8` | Step over |
| `Shift+F8` | Step out |
| `F9` | Breakpoint на текущей строке/PC |
| `Ctrl+F9` | Run to cursor |
| `Ctrl+G` | Goto address |
| `Ctrl+Shift+F5` | Reset (холодный restart) |
| `Esc` | Отменить run-to / закрыть диалог |
| `F10` / `F11` | Алиасы Step over / Step into (как в GDB) |

### 1.9. Статус и пустые состояния

Статусная строка всегда показывает:

```
[PAUSED] PC=0x0080D83E  CPU0  stop=breakpoint  attached  seq=42
```

| Состояние | Что видит пользователь |
|---|---|
| QEMU off | `QEMU OFFLINE`, кнопки отключены, «Start QEMU» |
| booting | `BOOTING — debugger available after ViewTask patch` |
| running, не attached | `RUNNING`, кнопка `Attach & Pause` |
| running, attached | `RUNNING (attached)`, Pause активна |
| paused | `PAUSED`, PC, причина останова |
| stepping | `STEPPING…`, короткий спиннер |
| error | `DEBUGGER ERROR`, текст, кнопка Reconnect |
| disconnected | `DISCONNECTED`, последний PC, Reconnect |

---

## 2. Технические варианты

### 2.1. Что реально умеет gdbstub QEMU 8.2.2 (проверено)

Проверки выполнены на `qemu-system-arm` 8.2.2 (сборка
`emulator/qemu/work/qemu-8.2.2/build`), машина `smartlink-sl6801`,
`-S -gdb tcp:127.0.0.1:<port>`, сырым Python RSP-клиентом и
`arm-none-eabi-gdb` 14.2. Код репозитория не менялся.

| Проверка | Результат | Что это значит |
|---|---|---|
| `qSupported` | `PacketSize=1000;qXfer:features:read+;vContSupported+;multiprocess+` | Есть XML регистров, `vCont`, multiprocess |
| `?` при остановленном | `T05thread:01;` | SIGTRAP, поток 1 |
| `?` при running | `T02thread:01;`; VM становится `paused` | Attach сам останавливает QEMU |
| `D` (detach) | `OK`; VM становится `running` | Detach возобновляет гостя |
| Просто закрыть сокет | VM остаётся в текущем состоянии (после attach/stop — `paused`) | Не полагаться на close; отправлять `D` |
| Второй RSP-клиент | TCP принимается, ответов нет, пока не закрыт первый | Нужен эксклюзивный lease |
| `g` | 68 байт (136 hex-символов); 17 слов — R0–R15 + xPSR | Можно читать core-регистры одним пакетом |
| `p 0d/0e/0f/19` | SP / LR / PC / xPSR | Номера совпадают с ARM XML |
| `p 2b..30` | MSP, PSP, PRIMASK, CONTROL, BASEPRI, FAULTMASK | Системные регистры читаются |
| `p 10` при выключенном FPU | `E14` | FPU-регистры могут быть недоступны |
| `m` | Максимум 2048 байт; 2049 → `E22` | Читать чанками ≤ 1024–2048 |
| `m` по ROM/XIP/MMIO | Возвращает данные | Чтение не доказывает, что адрес валиден |
| `M` в `0x0` (ROM) | `OK`, значение изменилось | Запись в ROM через gdbstub проходит — нужны guard rails |
| `M` в `0x40085000` (MMIO) | `OK` | Запись в периферию может иметь побочные эффекты |
| `Z0` на XIP `0x00C0EA30` | `OK`; `z0` — `OK` | Breakpoint не патчит flash, QEMU держит его внутри |
| `Z1`, `Z2` | `OK` | Hardware breakpoints и watchpoints доступны |
| `s`, `vCont;s` | `T05`; PC меняется | Пошаговое выполнение работает |
| `vCont?` | `vCont;c;C;s;S` | Поддерживаются continue/step, все потоки/один поток |
| `qXfer:features:read` | XML + include-файлы | Можно строить карту регистров из XML |
| `qXfer:memory-map` | Пусто | Карту памяти задаём сами |
| `qfThreads` | Пусто | Перечисление потоков неполное; CPU0 = thread 1 по умолчанию |
| GDB видит | 2 потока (CPU0/CPU1) | CPU1 запаркован; для шага используем CPU0 |
| QMP `stop` / `cont` | `{}` / `{}` | Работает независимо от RSP |
| QMP `xp` | Текст hex | Годится как fallback для памяти |
| QMP `x/i` | `Asm output not supported on this arch` | Дизассемблера через QMP нет |
| QMP `info registers` | Текстовый дамп R0–R15, xPSR, FPU | Fallback для регистров без RSP |

При `multiprocess+` stop-reply выглядит как `T05thread:p01.01;` (процесс
1, поток 1), без него — `T05thread:01;`. Парсер должен поддерживать оба
формата; по умолчанию работаем с CPU0/thread 1. `vCont;s:1` проверен;
`vCont;c:1` входит в поддерживаемый набор из `vCont?`.

**Порядок байтов:** `g`/`p`/`m` отдают hex в target byte order, то есть
для ARM little-endian. Например, `p 0f` = `00040010` означает
`0x10000400`, а не `0x00040010`. Парсер должен собирать 32-битные
регистры через `int.from_bytes(bytes.fromhex(value), "little")`.

Вывод: для M1 достаточно `qSupported`, `?`, `g`, `p`, `m`, `M`, `Z0/z0`,
`s`, `c`, `vCont`, `D` и `0x03`. Этого набора хватает и для boot-патча.

### 2.2. Вариант A: внешний `arm-none-eabi-gdb` в MI-режиме

Запускать `arm-none-eabi-gdb --interpreter=mi2` как долгоживущий
subprocess и общаться командами `-target-select`, `-exec-continue`,
`-exec-interrupt`, `-exec-step-instruction`, `-exec-next-instruction`,
`-exec-finish`, `-data-read-memory-bytes`, `-break-insert`,
`-data-disassemble`.

**Плюсы**

- Уже есть в проекте для boot-патча и `headphones`, не нужно новое
  транспортное ядро.
- Готовый дизассемблер, символы, обработка XML регистров, `finish`,
  условные breakpoints.
- MI-поток даёт структурированные ответы `^done` и async `*stopped`.

**Минусы**

- Долгоживущий subprocess: жизненный цикл, зомби, перезапуск при
  падении, отдельный reader-поток и парсер MI.
- MI-команды надо подавать именно в MI-поток: при проверке через
  `-ex "-data-disassemble ..."` GDB ответил `Undefined command`; это
  добавляет свой раннер/парсер, а не «просто subprocess».
- GDB кэширует регистры/память и может показывать устаревшие значения;
  нужны явные flush/чтения.
- Второй GDB-процесс конфликтует с debug-сессией так же, как любой
  второй RSP-клиент.
- Для standalone это +50 МБ и внешняя зависимость; `standalone.md`
  прямо ставит цель убрать GDB из рантайма.
- `-exec-finish` на стоковой прошивке без DWARF/CFI ненадёжен; для
  step out всё равно нужен LR + временный breakpoint.

### 2.3. Вариант B: собственный минимальный GDB RSP-клиент

`gdb_rsp.py` реализует framing `$payload#checksum`, ACK/NAK, таймауты,
чтение пакетов, `qSupported`, `?`, `g`, `p`, `P`, `m`, `M`, `Z0..Z4`,
`z0..z4`, `s`, `c`, `vCont`, `0x03`, `D`, `qXfer:features:read`.

**Плюсы**

- Нет внешнего GDB; работает в standalone и в упаковке pywebview.
- Полный контроль над жизненным циклом сокета, stop-событиями и
  таймаутами; не нужно парсить MI.
- Проверенный набор пакетов небольшой; ориентировочно 500–700 строк
  вместе с парсером stop-reply и чанкованием памяти.
- Тот же клиент в M4 выполняет boot-патч ViewTask, то есть внешний GDB
  можно убрать без QEMU-хука.
- Легко тестировать: fake RSP-сервер в unit-тестах + реальный QEMU в
  integration-тестах.

**Минусы**

- Нужно самим реализовать:
  - checksum/ACK и чтение пакетов (включая `O`-пакеты консоли);
  - stop-reply (`T05`, `T02`, `W`, `X`, поля `thread:`, `watch:`,
    `rwatch:`, `awatch:`);
  - чанкование `m`/`M` (≤ 2048/1024 байт);
  - карту регистров из `qXfer:features` + запасной вариант по номерам;
  - step over/out и временные breakpoints;
  - дизассемблер (Capstone);
  - политику одного клиента/lease.
- Ошибки RSP легко превращаются в зависший HTTP-запрос, если не
  поставить таймауты. Это лечится дисциплиной и тестами.

### 2.4. Вариант C: только QMP (`human-monitor-command`)

QMP умеет `stop`/`cont`, `human-monitor-command` с `xp` (память) и
`info registers` (регистры). Но:

- нет пошагового выполнения;
- `x/i` на ARM не поддерживается (`Asm output not supported on this
  arch`), дизассемблера нет;
- ответы — текст, который надо парсить;
- запись в память/периферию через HMP имеет побочные эффекты;
- нет нормального stop-события по breakpoint.

Годится только как **деградированный fallback**: если RSP-соединение
недоступно, можно показать «paused» и прочитать регистры/память через
QMP. Основным транспортом быть не может.

### 2.5. Сравнение

| Критерий | A: GDB MI | B: свой RSP | C: QMP |
|---|---|---|---|
| Внешний бинарник | нужен (+50 МБ) | нет | нет |
| Пошаговое выполнение | да | да | нет |
| Дизассемблер | есть (через MI) | Capstone | нет |
| Символы | лучше | позже | нет |
| Объём работы M1 | средний | средний | малый |
| Контроль над сокетом | через GDB | полный | через QMP |
| Standalone | плохо | отлично | отлично, но без шага |
| Риск зависания | средний | средний (таймауты) | низкий |
| Переиспользование для boot-патча | нет | да | нет |

### 2.6. Рекомендация

**B, свой RSP-клиент, с M1.** Внешний GDB оставляем только для
существующего boot-патча до M4; вариант A — как аварийный spike на 1 день,
если B не успевает, но не как архитектура. QMP — только fallback.

Почему не A сначала:

- M1–M3 на A всё равно придётся переписать на B в M4, а step over/out,
  карта регионов и guard rails памяти — общие для обоих вариантов.
- MI не даёт бесплатного step out для стоковой прошивки; основная
  сложность не в транспорте, а в логике отладчика.
- B сразу снимает зависимость от GDB и упрощает standalone.

Дизассемблер:

- `capstone>=5` как **опциональная** зависимость (`try: import capstone`).
- Если Capstone нет: показываем байты, кнопки Step over/Run to
  работают в ограниченном режиме (step over = step), в статусе —
  предупреждение. GUI не должен падать.
- Для упаковки M4 Capstone включается в бандл; альтернатива —
  минимальный Thumb-декодер только для `BL/BLX` (не рекомендуется как
  основной путь).

Границы модулей:

- `gdb_rsp.py` не знает про HTTP, QEMU-процесс и UI — только транспорт.
- `debugger.py` знает про сессию, breakpoints, кэши и состояния, но не
  про `BaseHTTPRequestHandler`.
- `server.py` только маршрутизирует и сериализует JSON.
- `runner.py` остаётся единственным владельцем процесса QEMU и QMP.

### 2.7. Boot-патч ViewTask и сосуществование

Текущая последовательность (`runner.py`):

1. `start()` → `state = "starting"`, QEMU запускается с `-S -gdb`.
2. Захват кадров стартует до патча, чтобы было видно boot-анимацию.
3. `_apply_task_patch()` ждёт gdbstub и запускает
   `arm-none-eabi-gdb -batch -x m2_tasks_local.gdb`.
4. Скрипт пишет code cave и статические патчи, ставит `hbreak` на
   `0x00CFB2D0`, делает `continue`, патчит descriptor на стеке, затем
   `detach`.
5. `detach` освобождает gdbstub и возобновляет гостя; только после
   этого `state = "running"`.

Правила интеграции:

- **Debugger доступен только при `state == "running"`.** В `starting`
  API `pause/step/attach` возвращает `409` с текстом «guest is booting;
  debugger available after ViewTask patch».
- **Один владелец gdbstub.** Вводим `GdbLease` (в `runner.py` или
  `debugger.py`): boot-патч, debug-сессия и `hw/headphones.py` берут
  его по очереди. Второй RSP/GDB-клиент не запускаем.
- **Debug-сессия не стартует во время boot.** Даже если пользователь
  нажал Pause в момент `starting`, запрос ждёт или получает 409.
- **Detach обязателен.** На `stop()`, `restart_async()`,
  `load_firmware()` и завершении работы сначала `debug.shutdown()`
  (отправляет `D`, закрывает сокет), потом убиваем QEMU. Иначе сокет
  умрёт с EOF, а VM останется в неопределённом состоянии.
- **`D` возобновляет гостя.** Проверено. Если нужен «detach, но
  оставить на паузе», после `D` отправить QMP `stop`.
- **Breakpoints не переживают detach/restart.** QEMU удаляет их при
  `D`; список хранится в backend и переустанавливается при повторном
  attach. При restart список очищается (требование «между стартами —
  нет»).
- **`hw/headphones.py`** сейчас запускает отдельный GDB-процесс. Пока
  debug-сессия attached, он должен возвращать `409 debugger attached`
  (M1) или позже — автоматически detach → инъекция → reattach с
  восстановлением breakpoints (M3).
- **M4:** либо портировать `m2_tasks_local.gdb` на наш RSP-клиент
  (рекомендуется, см. §5.4), либо сделать QEMU-хук. В обоих случаях
  lease сохраняется.

---

## 3. Архитектура

### 3.1. Схема

```
┌────────────────────────── browser ──────────────────────────┐
│  EMULATOR tab (app.js)          DEBUGGER tab (debug.js)      │
│  /api/frame, /api/status        /api/debug/*, /api/debug/events
└───────────────┬──────────────────────────┬───────────────────┘
                │                          │
┌───────────────▼──────────────────────────▼───────────────────┐
│ server.py — stdlib ThreadingHTTPServer                       │
│   Handler: GET/POST, JSON, SSE                               │
│                                                              │
│ Emulator (runner.py)                                         │
│   ├─ QmpClient ─────────────── QMP ──────── QEMU             │
│   ├─ capture thread ────────── QMP ──────── framebuffer       │
│   ├─ boot patch (GDB, до M4) ─ RSP/TCP ──── QEMU gdbstub     │
│   └─ Debugger ──────────────── RSP/TCP ──── QEMU gdbstub     │
│         ├─ BreakpointManager                                 │
│         ├─ RegisterCache / MemoryCache                       │
│         ├─ DisasmService (Capstone)                          │
│         └─ RegionMap (platform.md)                           │
└──────────────────────────────────────────────────────────────┘
```

QMP и RSP — два независимых сокета. QMP остаётся для жизненного цикла,
кадров, QOM-хуков, audio; RSP — для CPU/памяти/шагов. Не смешиваем их
в одном потоке и не блокируем capture thread отладчиком.

### 3.2. Новые модули

| Модуль | Ответственность | Зависимости | Оценка |
|---|---|---|---|
| `emulator/gui/gdb_rsp.py` | framing, ACK, checksum, таймауты, `RspClient`, `StopReply`, `GdbError` | stdlib `socket`, `struct`, `threading`, `queue` | 1–2 дня |
| `emulator/gui/debugger.py` | `Debugger`/`DebugSession`, lease, state machine, breakpoints, кэши, high-level API | `gdb_rsp`, `disasm`, `regions` | 2–3 дня |
| `emulator/gui/disasm.py` | Capstone-обёртка, `DisasmEntry`, кэш страниц, аннотации символов | `capstone` (optional) | 1 день |
| `emulator/gui/regions.py` | статическая карта памяти/регионов, `region_for(addr)` | — | 0.5 дня |
| `emulator/gui/static/debug.js` | таб, состояние, fetch/SSE, рендер панелей | `app.js` helpers или свои | 2–3 дня |
| `emulator/gui/static/debug.css` | сетка, моноширинный стиль, состояния | `styles.css` переменные | 0.5–1 день |
| `emulator/gui/tests/test_gdb_rsp.py` | unit-тесты на fake RSP-сервере | `unittest` | 0.5–1 день |
| `emulator/gui/tests/test_debug_api.py` | интеграционные API-тесты | `unittest`, реальный QEMU | 1 день |

`server.py` и `runner.py` меняются минимально: маршруты + хуки
жизненного цикла. `headphones.py` — замена прямого GDB на lease/RSP.

### 3.3. Потоки и блокировки

```
HTTP thread ── wait_reply() ──┐
                              ├─ RSP socket (single reader thread)
reader thread ── stop queue ──┘
        │
        └─ publish(event) → SSE subscribers / state seq
```

- **Один reader thread** на RSP-соединение. Он читает байты, разбирает
  пакеты, отправляет ACK, кладёт `T/W/X` в очередь stop-событий,
  `O` — в лог, остальные ответы — в `Future`/`Condition` ожидающего
  command-потока.
- **Один command lock** на сессию: `pause`, `step`, `read_memory`,
  `set_break` не выполняются параллельно. HTTP-запросы сериализуются;
  второй одновременный step получает `409 busy`.
- **`resume` асинхронный.** `c` не отвечает до останова, поэтому
  `resume()` отправляет пакет, ставит `state = running` и сразу
  возвращает `202`. Reader thread позже получает `T` и публикует
  `stop`.
- **`step`/`pause` синхронные** с таймаутом; HTTP-поток ждёт stop.
- **QMP lock** отдельный (`QmpClient._lock` уже есть); capture thread
  не трогает RSP.
- **SSE subscribers** — список bounded-очередей; публикация под lock;
  медленный клиент отбрасывает старые события, а не блокирует
  отладчик.
- **Idle timeout** не нужен, пока сессия attached: reader thread просто
  блокируется на сокете. Таймаут — только на команды.

Таймауты по умолчанию:

| Операция | Таймаут |
|---|---|
| TCP connect | 2 с |
| `qSupported`/`?` handshake | 2 с |
| `m`/`M`/`p`/`P` | 2 с |
| `Z0`/`z0` | 2 с |
| `s`/`vCont;s` | 5 с (шаг может задеть исключение) |
| `pause` (0x03 + stop) | 3 с |
| `detach` (`D`) | 1 с |
| SSE heartbeat | 15 с |
| `c` | без таймаута (ждём событие) |

### 3.4. Состояния

```
                 start                patch ok
   ┌────────┐ ──────────▶ ┌─────────┐ ──────────▶ ┌─────────┐
   │  OFF   │             │ BOOTING │             │ RUNNING │
   └────────┘ ◀────────── └─────────┘             └────┬────┘
        ▲         stop/error                          │ attach/pause
        │                                              ▼
        │                                         ┌─────────┐
        │                                         │ PAUSED  │
        │                                         └────┬────┘
        │                                              │ step
        │                                         ┌────▼────┐
        │                                         │STEPPING │
        │                                         └────┬────┘
        │                                              │ stop
        │                                         ┌────▼────┐
        └─────────────────────────────────────────│  ERROR  │
                                                  └─────────┘
```

| Состояние | `attached` | Разрешено |
|---|---|---|
| `off` | false | start, attach → 409 |
| `booting` | false | stop; debug → 409 |
| `running` | false/true | pause, attach, stop/restart |
| `paused` | true | resume, step, step_over/out, break, memory/disasm, detach |
| `stepping` | true | pause (0x03), ждать stop |
| `error` | false | reconnect, stop/restart |
| `disconnected` | false | reconnect; последний PC сохраняется |

`seq` увеличивается на каждом переходе/stop; SSE `id` = `seq`.

### 3.5. API-контракт

Базовый префикс `/api/debug`. Все ответы JSON с `ok`; ошибки —
`{"ok": false, "error": "..."}`. Адреса и значения — hex-строки
(`"0x0080D83E"`), чтобы не зависеть от JS-чисел.

#### Управление

| Метод | Путь | Тело | Ответ | Этап |
|---|---|---|---|---|
| POST | `/api/debug/attach` | `{}` | `{ok, state, pc}`; attach останавливает VM | M1 |
| POST | `/api/debug/detach` | `{"resume": true}` | `{ok, state}`; `D`, по умолчанию resume | M1 |
| POST | `/api/debug/pause` | `{}` | `{ok, state:"paused", stop:{...}}` | M1 |
| POST | `/api/debug/resume` | `{}` | `202 {ok, state:"running"}` | M1 |
| POST | `/api/debug/step` | `{}` | `{ok, state:"paused", stop:{...}, registers:{...}}` | M1 |
| POST | `/api/debug/step_over` | `{}` | то же | M2 |
| POST | `/api/debug/step_out` | `{}` | то же | M2 |
| POST | `/api/debug/run_to` | `{"addr":"0x..."}` | то же | M2 |
| POST | `/api/debug/reset` | `{}` | `202 {ok, state:"booting"}` (alias restart) | M1 |
| POST | `/api/debug/reconnect` | `{}` | `{ok, state}` | M2 |

`pause` при `off/booting` → `409`. `resume` без attach сначала
подключается (attach сам останавливает VM), затем `c`. `step` без
attach сначала подключается и останавливает VM, затем шагает.

#### Чтение

| Метод | Путь | Query | Ответ | Этап |
|---|---|---|---|---|
| GET | `/api/debug/state` | — | компактный снимок: state, attached, pc, stop, breakpoints, seq, error | M1 |
| GET | `/api/debug/registers` | — | `{regs:{...}, changed:[...], seq}`; только paused | M1 |
| GET | `/api/debug/disasm` | `addr`, `count≤200`, `mode=thumb` | `{start, pc, entries:[...]}` | M1 |
| GET | `/api/debug/memory` | `addr`, `len≤4096`, `group=1 / 2 / 4 / 8` | `{addr, len, hex, ascii, rows, region, mapped}` | M1 |
| GET | `/api/debug/breakpoints` | — | `{breakpoints:[...]}` | M2 |
| GET | `/api/debug/exceptions` | `limit≤200` | `{events:[{seq,pc,lr,xpsr,signal,reason}]}` | M1/M3 |
| GET | `/api/debug/stack` | `depth≤32` | `{sp, frames:[{addr,confidence}]}` | M3 |

`disasm`/`memory`/`registers` при `running` → `409` (данные меняются);
фронтенд показывает последний снимок с бейджем `stale`. Чтение
`/state` при `running` дешёвое и не трогает RSP.

#### Изменение состояния и памяти (M2–M3)

| Метод | Путь | Тело | Ответ | Этап |
|---|---|---|---|---|
| POST | `/api/debug/memory` | `{"addr":"0x...","hex":"deadbeef","force":false}` | `{ok, addr, len, written, readback}` | M3 |
| POST | `/api/debug/registers` | `{"name":"r0","value":"0x..."}` | `{ok, regs}` | M3 |
| POST | `/api/debug/break` | `{"addr":"0x...","kind":"sw" / "hw"}` | `{ok, breakpoints}` | M2 |
| POST | `/api/debug/remove_break` | `{"addr":"0x..."}` | `{ok, breakpoints}` | M2 |
| POST | `/api/debug/clear_breaks` | `{}` | `{ok, breakpoints:[]}` | M2 |
| POST | `/api/debug/watch` | `{"addr":"0x...","len":4,"kind":"write" / "read" / "access"}` | `{ok, watchpoints}` | M3 |
| POST | `/api/debug/remove_watch` | `{"addr":"0x..."}` | `{ok, watchpoints}` | M3 |

#### События

| Метод | Путь | Формат | Этап |
|---|---|---|---|
| GET | `/api/debug/events` | SSE `text/event-stream` | M2 (M1 — polling) |

События: `state`, `stop`, `breakpoints`, `log`, `error`. Пример:

```
event: stop
id: 42
data: {"seq":42,"reason":"breakpoint","signal":5,"pc":"0x0080D83E",
       "registers":{"r0":"0x00000000",...,"pc":"0x0080D83E"},
       "bp":{"addr":"0x0080D83E"}}
```

- `retry: 1000`, heartbeat `: ping` каждые 15 с.
- `Last-Event-ID` позволяет дослать пропущенные события из deque.
- При `BrokenPipeError` — удалить подписчика, не падать.
- Fallback без SSE: `GET /api/debug/state` каждые 250 мс на паузе и
  1 с в running.

#### Коды ошибок

| Код | Когда |
|---|---|
| 400 | битый адрес/hex/count, неизвестный регистр |
| 403 | debug-эндпоинты отключены для не-loopback хоста |
| 409 | неверное состояние (`off`, `booting`, `busy`), запись на running |
| 429 | слишком много SSE-клиентов |
| 503 | gdbstub недоступен, connect failed |
| 504 | таймаут RSP-команды |
| 500 | неожиданная ошибка |

#### Примеры JSON

`GET /api/debug/state`:

```json
{
  "ok": true,
  "state": "paused",
  "attached": true,
  "pc": "0x0080D83E",
  "cpu": 0,
  "stop": {"reason": "breakpoint", "signal": 5, "pc": "0x0080D83E",
           "bp": "0x0080D83E"},
  "breakpoints": [
    {"id": 1, "addr": "0x0080D83E", "kind": "sw",
     "enabled": true, "hits": 1, "temporary": false}
  ],
  "registers": {
    "r0": "0x00000000", "r1": "0x0082CD28", "r2": "0x00000008",
    "sp": "0x0082CD28", "lr": "0x0080D83F", "pc": "0x0080D83E",
    "xpsr": "0x21000000", "msp": "0x0086B408", "psp": "0x0082CD28",
    "control": "0x00000002", "primask": "0x00000000",
    "basepri": "0x00000000", "faultmask": "0x00000000"
  },
  "gdb_port": 12500,
  "seq": 42,
  "error": ""
}
```

`GET /api/debug/disasm?addr=0x0080D83E&count=4`:

```json
{
  "ok": true,
  "start": "0x0080D83E",
  "pc": "0x0080D83E",
  "entries": [
    {"addr": "0x0080D83E", "bytes": "4A08", "size": 2,
     "mnemonic": "ldr", "op_str": "r0, [pc, #0x20]",
     "target": null, "symbol": null, "current": true},
    {"addr": "0x0080D840", "bytes": "6800", "size": 2,
     "mnemonic": "ldr", "op_str": "r0, [r0]",
     "target": null, "symbol": null, "current": false}
  ]
}
```

`GET /api/debug/memory?addr=0x50000000&len=32&group=2`:

```json
{
  "ok": true,
  "addr": "0x50000000",
  "len": 32,
  "group": 2,
  "region": "FB",
  "mapped": true,
  "hex": "c610c610c610c610...",
  "ascii": "................",
  "rows": [
    {"addr": "0x50000000", "bytes": "c610c610c610c610", "ascii": "........"}
  ]
}
```

### 3.6. SSE или polling

- **M1:** polling `/api/debug/state` раз в 250 мс на паузе и раз в 1 с
  в running. Этого достаточно, потому что stop-события редки, а
  текущий UI уже живёт на polling.
- **M2:** SSE `/api/debug/events` как основной канал; polling остаётся
  fallback. SSE проще WebSocket: нужен только server→client поток,
  `BaseHTTPRequestHandler` умеет писать в `wfile` и `flush()`.
- WebSocket не обязателен. Если понадобится bidirectional, в
  `audio.py` уже есть минимальная WS-реализация, которую можно
  переиспользовать, но для отладчика это лишнее.
- SSE не должен блокировать `ThreadingHTTPServer`: каждый клиент — свой
  поток, лимит 4; медленный клиент отбрасывает события.

### 3.7. Frontend

- `index.html`: добавить tab-bar и секцию `#debug-view`; существующие
  ID не переименовывать, чтобы не ломать `app.js`.
- `static/debug.js`: собственный маленький модуль без фреймворка.
  Дублировать `$`/`api`/`toast` не обязательно — можно экспортировать
  их из `app.js` в `window.SL_GUI` (минимальная правка) или написать
  локальные helpers. Предпочтительно второе, чтобы не связывать
  модули.
- `static/debug.css`: grid-раскладка, monospace, цвета из текущих
  CSS-переменных; добавить классы `dbg-*`, не переопределять общие.
- Рендер:
  - дизасм — список строк, при >200 строк виртуализация или окно;
  - память — 16 байт/строку, обновлять только изменившиеся ячейки;
  - регистры — таблица, diff-подсветка;
  - статус — отдельный элемент, не перерисовывать весь экран.
- При активном DEBUGGER:
  - остановить polling `/api/frame` (или 1 fps);
  - не останавливать QEMU и не менять `/api/status`;
  - сохранять последний кадр для превью.
- При возврате в EMULATOR — возобновить 30 fps и обычный polling.
- Клавиатура: обработчик только когда DEBUGGER активен и фокус не в
  input; иначе F5 может перезагрузить страницу — `preventDefault`.

### 3.8. Интеграция в `runner.py`

- `Emulator.__init__`: `self.debug = Debugger(self)`; соединение не
  открывается.
- `start()`: `self.debug.on_boot_start()` (сброс состояния), после
  успешного патча — `self.debug.on_ready(self.gdb_port)`.
- `stop()`: до `_kill_qemu()` вызвать `self.debug.shutdown()`; после —
  `self.debug.on_off()`.
- `_restart_worker()`: `stop()` уже всё очистит; `start()` заново
  поднимет порт.
- `load_firmware()`: restart → debug очищается; UI показывает
  «breakpoints cleared».
- `status()`: добавить компактный блок `debug`:
  `{"state": "...", "attached": bool, "pc": "...", "stop": "..."}`.
  Это дешево и не ломает существующих потребителей.
- `_capture_loop()`: если `self.debug.paused`, пропускать `pmemsave`
  (оставить последний кадр), чтобы не гонять QMP 30 раз в секунду
  впустую. При resume — продолжить.
- `press_key`/`touch_event`: работают и на паузе (QOM), но гость не
  обработает до resume; UI показывает «queued / guest paused».
- `audio`: на паузе QEMU не отдаёт PCM; audio engine может буферизовать
  или молчать. Не считать это ошибкой; в статусе — «paused».

### 3.9. Интеграция с `headphones.py` и другими GDB-потребителями

- Сейчас `hw/headphones.py` запускает `arm-none-eabi-gdb -batch` с
  `interrupt`, чтением/записью регистров, `break`, `continue`,
  `detach`. Это второй клиент gdbstub.
- В M1: если `emu.debug.attached`, `apply()` возвращает
  `{"applied": false, "note": "debugger attached; detach first"}`.
  Пользователь видит это в Hardware Bay.
- В M2/M3: `debug.suspend_for_external()` — detach, выполнить
  инъекцию (можно тем же RSP-клиентом), reattach, восстановить
  breakpoints. Это лучше отдельного GDB-процесса.
- В M4: переписать инъекцию на `gdb_rsp.py` (те же `p`/`P`, `m`/`M`,
  `Z0`, `c`, `D`), внешний GDB больше не нужен.

---

## 4. Состояния и крайние случаи

### 4.1. Остановка, запуск, перезапуск QEMU

| Событие | Что делает debugger | Что видит UI |
|---|---|---|
| `stop` | `shutdown()`: `D` (если attached), закрыть сокет, очистить breakpoints, state=off | `QEMU OFFLINE` |
| `restart` | то же, затем booting; после патча — running, detached | `BOOTING` → `RUNNING`; breakpoints очищены |
| `load_firmware` | restart + сброс; новый `gdb_port` | «firmware loaded, breakpoints cleared» |
| QEMU упал | reader thread получает EOF; state=error; HTTP не блокируется | `DEBUGGER ERROR`, последний PC |
| повторный `start` | новый порт; сессия не переиспользует старый | Reconnect доступен |

### 4.2. `-S` и boot-патч

- QEMU стартует запаркованным (`-S`); boot-патч подключается первым и
  делает `detach` (resume).
- До `state == "running"` debug API возвращает 409.
- Если boot-патч упал, текущий `runner.py` убивает QEMU и ставит
  `error`. Отладчик недоступен. На будущее (не в M1) можно оставить
  QEMU живым для post-mortem, но это меняет поведение GUI.
- Если пользователь хочет отлаживать сам загрузчик, нужен отдельный
  профиль запуска без boot-патча (позже); в текущем GUI — только после
  ViewTask.

### 4.3. Capture thread на паузе

- `pmemsave` на паузе возвращает тот же кадр; это не ошибка, но
  лишний QMP-трафик.
- В `_capture_loop` проверять `debug.paused` и пропускать чтение;
  `frame_seq` не увеличивать, `last_frame_at` не обновлять (или
  обновлять, но UI показывает «paused»).
- При resume — сбросить `next_t`, чтобы не было burst.
- Не останавливать capture thread полностью: при resume он должен
  быстро вернуться, а `stop_event` уже управляет жизненным циклом.

### 4.4. Конкурентный доступ к gdbstub

- QEMU обслуживает **одно** RSP-соединение. Вторая сессия висит без
  ответов — это проверено. Поэтому:
  - `GdbLease` с `acquire(owner, timeout)` / `release()`;
  - владельцы: `boot-patch`, `debug-session`, `hw-inject`;
  - `debug.attach()` берёт lease; `detach()` отпускает;
  - `hw-inject` при занятом lease получает 409 (M1) или ждёт/делает
    suspend (M3);
  - второй HTTP-запрос step/pause при активной команде — 409 busy.
- Не полагаться на TCP-таймаут QEMU: он может принять соединение и
  молчать. Свой connect-таймаут 2 с и явная ошибка.

### 4.5. Таймауты, reconnect, «зависший» сокет

- Любая команда, кроме `c`, имеет таймаут; по истечении — закрыть
  соединение, state=error, показать «reconnect».
- `c` не имеет таймаута: stop придёт событием. Если пользователь
  хочет прервать — `0x03` (pause).
- Если `0x03` не дал stop за 3 с — считать сессию сломанной,
  попытаться `D`, затем закрыть; QEMU мог зависнуть внутри TCG.
- Reconnect: заново `connect` → `qSupported` → `?`; breakpoints
  переустановить из backend-списка (если адреса ещё валидны).
- Не оставлять «полузакрытые» сокеты: всегда `shutdown(SHUT_RDWR)` и
  `close()` в `finally`.
- Проверять, что порт всё ещё тот же: `emu.gdb_port` мог измениться
  после restart.

### 4.6. Breakpoints между стартами

- QEMU удаляет breakpoints при `D` и при reset. Список в backend —
  источник истины на время жизни сессии.
- При detach/reattach — переустановить все enabled breakpoints.
- При restart — очистить список (требование: между стартами нет
  сохранения). UI показывает «breakpoints cleared on restart».
- Если позже понадобится сохранение — `run/debug-state.json`, но это
  отдельное решение и не M1–M2.

### 4.7. Безопасность памяти

- `M` в ROM (`0x0`) и MMIO (`0x40085000`) вернул `OK` — gdbstub не
  защищает регионы. Поэтому:
  - статическая карта `regions.py` с флагами `readonly`, `mmio`,
    `flash`, `ram`, `unknown`;
  - по умолчанию запись разрешена только в `ram`/`bank004`/`fb`
    (fb — с осторожностью);
  - для `rom`/`xip`/`mmio` — обязательный `force:true` + подтверждение
    в UI + запись в debug-лог;
  - после записи — readback и инвалидация disasm-кэша;
  - не писать в `0x00400100` (code cave ViewTask) без предупреждения:
    это сломает boot-патч.
- Чтение немаппированного адреса может вернуть данные; `mapped`
  определяется картой, а не успехом `m`.

### 4.8. Безопасность API

- Сервер по умолчанию слушает `127.0.0.1`; gdbstub тоже только
  localhost. Это обязательное условие.
- Если `--host` не loopback, debug-эндпоинты по умолчанию `403`.
  Разрешать только явным `--allow-remote-debug` и, лучше, с токеном.
- Debug API умеет писать память и менять PC — это фактически RCE в
  гостевой прошивке. Не выставлять наружу.
- Проверять `Origin`/`Host` для POST debug-эндпоинтов или требовать
  заголовок `X-Debug-Token` (генерируется при старте, отдаётся в
  index.html). Для localhost-сценария достаточно проверки Host/Origin,
  но токен надёжнее.
- Не логировать содержимое памяти целиком (может быть чувствительным);
  логировать только адрес/длину/операцию.

### 4.9. Ввод, аудио, прошивка на паузе

- `press_key`/`touch_event` через QOM работают, но гость не исполняется;
  события могут накопиться или потеряться. UI: «guest paused».
- Audio: QEMU не генерирует PCM на паузе; audio engine может показать
  тишину. Не считать это ошибкой.
- `load_firmware` на паузе: сначала detach, потом restart; иначе
  сокет умрёт.
- Screenshot на паузе: отдаёт последний кадр; это нормально.

### 4.10. Исключения и шаг

- Cortex-M: шаг может остановиться в обработчике исключения
  (`IPSR != 0`), а не на следующей инструкции. UI показывает
  «stopped in exception N» и не считает это ошибкой.
- `step out`: если `LR` — `EXC_RETURN` (`0xFFFFFFF1/...F9`), выходим из
  исключения, а не из функции; step out недоступен, показать
  объяснение. Если `LR == 0` или вне кодового региона — ошибка.
- `step over` через `BL/BLX`: временный breakpoint на следующей
  инструкции. Если вызов не вернётся (tail call, бесконечный цикл),
  пользователь жмёт Pause; временный breakpoint удаляется в `finally`.
- Breakpoint на текущем PC: после `c` QEMU может не сработать на нём
  сразу; для «run to current» сначала сделать `s`, затем `c`.
- Условные breakpoints/исключения по fault — позже; в M1–M3 только
  безусловные.

### 4.11. Несколько клиентов и вкладок

- Одна debug-сессия на процесс. Вторая вкладка браузера видит то же
  состояние; команды сериализуются.
- Если одна вкладка делает step, другая получает 409 busy (или ждёт).
- SSE-клиентов ≤ 4; лишние — 429.
- При закрытии вкладки отправить `navigator.sendBeacon('/api/debug/detach')`
  (по возможности) или оставить сессию; idle-таймаут не должен
  внезапно resume-ить гостя.

### 4.12. Порты и каталоги

- `gdb_port` выбирается `next_free_port(GDB_PORT_BASE)` при каждом
  старте; debug-сессия читает его из `emu.gdb_port` и не кэширует
  между restart.
- `RUN_DIR` может быть переопределён `GUI_RUN_DIR`; тесты должны
  использовать уникальные `GUI_RUN_DIR`, `GUI_HTTP_PORT`,
  `GUI_GDB_PORT`, чтобы не конфликтовать с рабочим GUI.
- QMP-сокет `run/qmp.sock` один на процесс; debug его не трогает.

---

## 5. Поэтапный план

Оценки — в человеко-днях, без учёта непредвиденных проблем с QEMU.
Итого: **15–23 дня**; при варианте B с M1 верхняя граница ближе к 18.

### 5.1. M1 — каркас, pause/resume/step, регистры, память, дизасм (read-only)

| Задача | Результат | Оценка |
|---|---|---|
| `gdb_rsp.py`: framing, ACK, checksum, таймауты, `RspClient` | unit-тесты на fake-сервере | 1–2 дня |
| `Debugger`: lease, state machine, attach/detach, pause/resume/step | API-тесты на реальном QEMU | 1–1.5 дня |
| Регистры: `g`, `p`, xPSR/APSR/IPSR, MSP/PSP, CONTROL | JSON `/registers` | 0.5 дня |
| Память: `m` чанками, hex/ASCII, регионы | `/memory` | 0.5–1 день |
| Дизасм: Capstone, кэш, текущий PC | `/disasm` | 1 день |
| API + polling state | `/state`, `/pause`, `/resume`, `/step`, `/reset` | 1 день |
| UI: таб, тулбар, дизасм/регистры/память, статус | скриншот, клавиши | 2–3 дня |
| Тесты: boot patch не сломан, fps | чеклист | 1 день |

**Итого M1: 4–6 дней.**

**Приёмка M1:**

- [ ] QEMU стартует, ViewTask patch проходит, `state=running`.
- [ ] `POST /api/debug/pause` → `paused`, PC не `0x0`, регистры читаются.
- [ ] `POST /api/debug/step` меняет PC и возвращает stop.
- [ ] `POST /api/debug/resume` → `running`, через 1 с pause снова работает.
- [ ] `/api/debug/disasm?addr=<pc>` возвращает валидные Thumb-инструкции.
- [ ] `/api/debug/memory?addr=0x50000000&len=64` возвращает данные FB.
- [ ] При `stop/restart` debug-сессия не зависает, порт освобождается.
- [ ] В EMULATOR fps не изменился; в DEBUGGER нет утечек потоков.
- [ ] Внешний GDB boot-патча всё ещё работает (до M4).

### 5.2. M2 — breakpoints, step over/out, текущая строка, скролл

| Задача | Результат | Оценка |
|---|---|---|
| BreakpointManager: `Z0/z0`, список, enable/disable, hit count | API + UI | 1 день |
| Временные breakpoints для step over/out/run-to | корректная очистка | 1 день |
| Step over: определение `BL/BLX` через Capstone | работает на стоке | 0.5–1 день |
| Step out: `LR & ~1`, проверка `EXC_RETURN` | ошибки понятны | 0.5 дня |
| Текущая строка, скролл, goto, follow branch | UX | 1–1.5 дня |
| SSE `/api/debug/events` + fallback polling | stop-события без задержки | 1 день |
| Hit count, лог остановок | `/exceptions` | 0.5 дня |

**Итого M2: 3–4 дня.**

**Приёмка M2:**

- [ ] Breakpoint на известном адресе срабатывает, hit count растёт.
- [ ] Удаление breakpoint и `clear_breaks` работают.
- [ ] Step over через `BL` возвращается на следующую инструкцию.
- [ ] Step out возвращается на `LR`; `EXC_RETURN` даёт понятную ошибку.
- [ ] Run to cursor останавливается на адресе и убирает temp breakpoint.
- [ ] Текущая строка подсвечена после каждого останова.
- [ ] Скролл не делает запрос на каждую строку (кэш/окно).
- [ ] SSE-событие `stop` приходит < 100 мс после останова.

### 5.3. M3 — watchpoints, стек, редактирование, исключения

| Задача | Результат | Оценка |
|---|---|---|
| Watchpoints `Z2/Z3/Z4`, парсинг `watch:` | работает на RAM; MMIO проверен | 1–1.5 дня |
| Stack: SP/MSP/PSP, эвристика возврата | панель стека с confidence | 1–1.5 дня |
| Memory edit: `M`, guard rails, readback | безопасный редактор | 1 день |
| Register edit: `P`, валидация, кэш | редактор регистров | 0.5–1 день |
| Exception log: IPSR, signal, PC/LR/xPSR | панель | 0.5–1 день |
| Live PC/running (опционально, QMP fallback) | статус в running | 0.5 дня |
| Тесты на запись/сбои | чеклист | 1 день |

**Итого M3: 4–6 дней.**

**Приёмка M3:**

- [ ] Watchpoint на запись в SRAM срабатывает; hit count/PC корректны.
- [ ] Watchpoint на MMIO либо работает, либо явно помечен «не
  поддерживается» (не вешаем UI).
- [ ] Стек показывает SP и несколько кадров; ложные кадры помечены.
- [ ] Запись в SRAM `0x00400000` проходит и читается обратно.
- [ ] Запись в ROM/MMIO по умолчанию запрещена; с `force` — предупреждение
  и лог.
- [ ] Редактирование регистра меняет значение и сбрасывает кэш.
- [ ] Лог исключений показывает HardFault/IRQ с номером и PC.

### 5.4. M4 — standalone: без внешнего GDB, ViewTask-патч (RSP или QEMU-хук), упаковка

| Задача | Результат | Оценка |
|---|---|---|
| Портировать `m2_tasks_local.gdb` на `gdb_rsp.py` | boot без GDB-бинарника | 2–3 дня |
| Заменить `headphones` GDB на RSP | одна сессия/lease | 1 день |
| Удалить `_gdb_command`/GDB из рантайма (оставить опцию) | standalone | 1 день |
| Capstone в бандл, fallback без него | упаковка | 1 день |
| QEMU-хук ViewTask (опционально, вместо RSP-патча) | property/QMP | 3–5 дней |
| Тесты на чистой машине без toolchain | чеклист | 1–2 дня |

**Итого M4: 4–7 дней** (если B уже в M1; без RSP-патча и с QEMU-хуком
дороже).

**Приёмка M4:**

- [ ] `arm-none-eabi-gdb` отсутствует в PATH — GUI всё равно грузит
  ViewTask и работает.
- [ ] Boot-патч через RSP даёт тот же результат (`VIEWTASK patched
  type=0`, UI, fps). Если выбран QEMU-хук — гость грузится без остановки
  на `0x00CFB2D0`, ViewTask работает, внешний GDB не нужен.
- [ ] `headphones` инъекция работает без внешнего GDB.
- [ ] В бандле есть Capstone; без него — деградация, не падение.
- [ ] Нет висящих RSP-сокетов/потоков после 10 циклов start/stop.
- [ ] `standalone.md` обновлён: GDB больше не обязателен.

#### Вариант M4 с QEMU-хуком (альтернатива)

- Машинное свойство `viewtask-local=on` или QMP
  `sl6801-apply-viewtask-patch`.
- Статические патчи (code cave, branch patches, mailbox helpers) можно
  применить при reset/realize до старта CPU.
- Runtime-патч descriptor на стеке в `0x00CFB2D0` требует либо
  code cave (заменить инструкцию переходом в пещеру, пропатчить стек и
  вернуться), либо внутреннего breakpoint с callback (не публичный API
  QEMU, более инвазивно).
- Плюс: гость не останавливается на boot вообще.
- Минус: дольше, риск сломать загрузку, сложнее тестировать.
- **Рекомендация:** сначала RSP-патч (переиспользует M1-клиент, сохраняет
  семантику), QEMU-хук — позже, если понадобится «чистый» boot.

---

## 6. Риски и проверки

### 6.1. Риски

| Риск | Вероятность | Влияние | Смягчение |
|---|---|---|---|
| Второй RSP-клиент вешает gdbstub | высокая | высокое | lease, один владелец, 409 busy |
| Attach неожиданно ставит QEMU на паузу | высокая | среднее | не подключаться при открытии таба; явная кнопка; подсказка |
| Запись в ROM/MMIO ломает гостя | средняя | высокое | карта регионов, `force`, подтверждение, readback |
| Step over/out зависает (tail call, цикл) | средняя | высокое | Pause по 0x03, temp breakpoint в `finally`, таймаут 5 с |
| QEMU падает/перезапускается во время сессии | низкая | высокое | EOF → error, reconnect, очистка состояния |
| Забытый `D` оставляет VM в неожиданном состоянии (часто paused) | высокая | среднее | `shutdown()` в `stop/restart`, `finally`, тест |
| Breakpoints теряются при detach | высокая | низкое | список в backend, переустановка при reattach |
| FPU-регистры `E14` | высокая | низкое | показывать N/A, не валить чтение |
| Capture thread зря жжёт QMP на паузе | средняя | низкое | skip `pmemsave` при paused |
| `headphones` конфликтует с debug | средняя | высокое | lease, 409, позже auto-suspend |
| Capstone отсутствует | средняя | среднее | optional import, fallback на байты |
| SSE-поток утекает | низкая | среднее | bounded queue, heartbeat, лимит клиентов |
| Remote debug без защиты | низкая | критическое | 403 для не-loopback, токен |
| Исключение во время step сбивает UX | высокая | низкое | показывать IPSR, объяснять |
| Дизасм с середины 32-битной инструкции | средняя | низкое | выравнивание/скан назад, предупреждение |
| FPS падает из-за debug-панелей | средняя | низкое | не опрашивать frame в DEBUGGER, виртуализация, кэш |

### 6.2. Как тестировать

**Unit (без QEMU):**

- `gdb_rsp`: framing, checksum, ACK/NAK, частичные пакеты, `E14/E22`,
  таймаут, stop-reply `T05thread:01;`, `T02`, `W`, `X`, `watch:`.
- Чанкование `m` (2048/2049), `M` (hex, нечётная длина — ошибка).
- Парсер регистров: `g` первые 17 слов, `p 0d/0e/0f/19`, отсутствие
  FPU → N/A.
- Capstone-обёртка: Thumb 16/32, невалидные байты, кэш.
- BreakpointManager: add/remove/enable/hit count, temp breakpoints.

**Integration (реальный QEMU, уникальные порты/каталоги):**

```bash
GUI_RUN_DIR=/tmp/sl-debug-run \
GUI_HTTP_PORT=18765 GUI_GDB_PORT=12700 \
python3 emulator/gui/server.py --no-open --fps 30
```

Проверки через `curl`:

```bash
curl -s localhost:18765/api/status | python3 -m json.tool
curl -s -X POST localhost:18765/api/debug/pause
curl -s localhost:18765/api/debug/state | python3 -m json.tool
curl -s 'localhost:18765/api/debug/disasm?addr=0x0080D83E&count=16'
curl -s 'localhost:18765/api/debug/memory?addr=0x50000000&len=64'
curl -s -X POST localhost:18765/api/debug/step
curl -s -X POST localhost:18765/api/debug/resume
```

- Boot patch regression: дождаться `state=running`, проверить
  `patch.log` на `VIEWTASK patched type=0`.
- Breakpoint: pause → прочитать PC → поставить breakpoint на PC →
  resume → ожидать stop `reason=breakpoint` (если PC в цикле; иначе
  выбрать адрес из disasm, который точно исполняется).
- Step over: найти `BL` в disasm, выполнить, проверить PC = next.
- Step out: остановиться в функции, проверить возврат на `LR`.
- Memory write: SRAM `0x00400000`, readback; ROM/MMIO — отказ без
  `force`.
- Restart: pause → restart → дождаться running → debug снова работает,
  breakpoints пусты.
- Stop: pause → stop → state off, порт свободен, процесс убит.
- Concurrency: два параллельных `step` → один 200, один 409, без
  повреждения сессии.
- Headphones: attach → переключить наушники → 409/понятное сообщение;
  после detach — работает.

**UI:**

- Открыть `#debug`, снять скриншот при 1500×1000 и 1280×800.
- Проверить: текущая строка, gutter, скролл, goto, follow, регистры,
  память, статус, отключённые кнопки в off/booting.
- F5/F7/F8/Shift+F8/F9/Ctrl+G; F5 не перезагружает страницу.
- Нет ошибок в консоли браузера; SSE переподключается после restart.
- Возврат в EMULATOR: fps снова ~30, кадры идут.

**Производительность:**

- `/api/status` fps до/после attach в running: не должно падать
  (RSP простаивает).
- В paused fps = 0 — ожидаемо; UI не показывает это как ошибку.
- Латентность: pause < 100 мс, step < 50 мс, disasm 64 инстр. < 20 мс,
  memory 4 КБ < 30 мс (локально).
- 10 минут цикла pause/step/resume: нет роста потоков/сокетов
  (`ss -tnp | grep <gdb_port>`), нет утечек памяти.

**Регрессия:**

- `emulator/gui/runner.py --seconds 5 --shot` без debug-сессии.
- `/api/frame`, `/api/switch`, `/api/key`, `/api/touch`,
  `/api/firmware`, `/api/audio` — без изменений.
- Boot patch, аудио, SD, Hardware Bay, запись видео.

### 6.3. Чеклист готовности API

- [ ] Все ответы содержат `ok`.
- [ ] Ошибки — 400/403/409/429/503/504 с текстом.
- [ ] Адреса — hex-строки; значения не теряют 32-битность.
- [ ] `pause/resume/step` идемпотентны в разумных пределах.
- [ ] `step` возвращает stop + регистры, не требует отдельного запроса.
- [ ] `/state` не трогает RSP в running.
- [ ] `/disasm` и `/memory` требуют paused (или отдают stale).
- [ ] `/events` корректно закрывается и не течёт.
- [ ] Debug-эндпоинты недоступны при не-loopback без флага.

### 6.4. Чеклист готовности UI

- [ ] Таб DEBUGGER не ломает EMULATOR.
- [ ] Кнопки соответствуют состоянию; причины отключения видны.
- [ ] Текущая строка и PC всегда совпадают с `/state`.
- [ ] Скролл/ goto не спамят сервер.
- [ ] Память: hex+ASCII, группа, goto, follow, регион.
- [ ] Регистры: R0–R15, xPSR, SP/LR/PC, MSP/PSP, changed.
- [ ] Breakpoints: список, toggle, hit count.
- [ ] Ошибки показываются, а не проглатываются.
- [ ] Клавиши работают и не конфликтуют с браузером.
- [ ] Нет CDN/фреймворков; стиль совместим с текущим.

---

## 7. Открытые вопросы

| Вопрос | Вариант по умолчанию | Когда решить |
|---|---|---|
| Capstone как зависимость? | optional, в бандл M4 | до M1 |
| Attach при открытии таба? | нет, только явная кнопка | M1 |
| Сохранять breakpoints в файл? | нет, чистить при restart | M2 |
| Показывать CPU1? | CPU0 основной, CPU1 read-only позже | M2 |
| Reset: soft или cold? | cold restart (нужен boot-патч) | M1 |
| Watchpoints на MMIO? | проверить в M3; если нет — явно писать «не поддержано» | M3 |
| Символы: ELF/Ghidra? | M1 без символов; M2+ CSV/ELF | M2/M3 |
| Редактирование XIP flash | запрет по умолчанию, force с предупреждением | M3 |
| SSE или polling | SSE в M2, polling в M1 | M2 |
| Boot-патч: RSP или QEMU-хук | RSP (M4), QEMU-хук позже | M4 |
| Remote debug | 403 по умолчанию | M1 |
| Живой PC в running | не в M1; QMP fallback в M3 | M3 |

---

## 8. Приложение: что остаётся за рамками M1–M4 (из прежней версии документа)

Эти требования важны, но не мешают сделать MVP. Архитектура должна
оставлять для них место:

- FPU S0–S31/FPSCR (при выключенном FPU — N/A).
- NVIC/SysTick/DWT: ISER/ICER/ISPR/ICPR/IPR, CTRL/LOAD/VAL/CALIB.
- Условные breakpoints (evaluator по регистрам/памяти).
- Символы ELF/DWARF и Ghidra CSV/JSON, ручные метки.
- Стек вызовов по DWARF CFI и эвристике; RTOS awareness.
- Карта периферии YAML/SVD, живые значения, редактирование битфилдов.
- Трассы MMIO/IRQ/UART, hang detector, timeline.
- OS awareness: задачи, стеки, очереди, таймеры.
- Поиск по памяти, экспорт/импорт региона, сравнение запусков.
- Удалённая отладка с аутентификацией (если когда-либо понадобится).

---

## 9. Что делать первым

1. **Зафиксировать API-контракт** из §3.5 и не менять его без причины.
2. **Написать `gdb_rsp.py`** с fake RSP-сервером: framing, ACK,
   таймауты, `?`, `g`, `p`, `m`, `M`, `Z0`, `s`, `c`, `D`, `0x03`.
   Это 1–2 дня и снимает главный технический риск.
3. **Добавить `GdbLease` и состояния** в `Debugger`: `attach`,
   `detach`, `pause`, `resume`, `step`; без UI. Проверить на реальном
   QEMU, что boot-патч не ломается, а порт освобождается.
4. **Сделать backend M1:** `/api/debug/state`, `/pause`, `/resume`,
   `/step`, `/registers`, `/memory`, `/disasm`; прогнать curl-тесты.
5. **Сделать UI M1:** таб DEBUGGER, тулбар, дизасм, регистры, память,
   статус; без breakpoints и редактирования.
6. **Только после M1** — breakpoints и step over/out (M2), затем
   watchpoints/стек/редактирование (M3).
7. **M4** — портировать boot-патч на `gdb_rsp.py` и убрать внешний GDB;
   QEMU-хук рассматривать вторым шагом, а не первым.

**Не начинать с:** GDB MI-интеграции, QEMU-хука ViewTask, SSE и
редактирования памяти. Это либо переработка, либо риск, который не
нужен для первого рабочего отладчика.
