# Display backlight (SL6801 stock firmware)

Дата: 2026-11-07. Источник: Ghidra-проект `tools/ghidra-projects/smartlink_xip`
(база XIP `0xC00000`), дамп `smartlink_flash/dump.bin`, живой прогон
эмулятора с GDB.

## 1. Что нашлось в прошивке

Строка `backlight_stimer` (`0xC4B2D1`) и stimer `backlight` с callback
`0xD01849` — это **не** путь установки яркости. `FUN_00d01848` только
проверяет уровень лога и печатает `backlight_stimer`; он обслуживает
авто-подсветку (`set_backlight_auto`). Штатная яркость идёт через PWM.

| Роль | Адрес | Что делает |
|---|---|---|
| UI-setter яркости | `0x00D1328C` | принимает `10..100`, пишет NV-ключ `bright`, вызывает PWM |
| PWM-setter | `0x00D4235C` | `>100` → `100`; `duty = level * 480`, `period = 48000` |
| Включить/восстановить | `0x00CFF578(0)` | читает сохранённую яркость и вызывает `0xD4235C` |
| Выключить | `0x00CFF578(1)` | вызывает `0xD4235C(0)` |
| Открытие `/dev/pwm_ch3` | `0x00D42314` | таблица устройств `0x81DE24`, канал 3 |
| PWM ioctl | `0x00D675D0` | cmd `0` — записать period/duty; cmd `1` — конфиг/старт |

`0xD4235C` формирует структуру `{channel = 3, period = 48000,
duty = level * 480}` и вызывает `dev_ioctl(handle, 0, ...)`. Драйвер
`/dev/pwm_ch3` пишет её в регистр канала 3.

### 1.1. Регистр

Контроллер PWM: `0x40084000`, шесть каналов с шагом `0x20`.
Канал 3 (подсветка): **`0x40084080`**.

| Смещение | Регистр | Значение |
|---|---|---|
| `+0x00` | control | бит 4 — разрешение канала (HAL `0xC483FC`) |
| `+0x04` | period/duty | `period << 16 | duty` (HAL `0xC4840E`) |
| `+0x10` | start/control | бит 0 — выход PWM (HAL `0xC4843C`) |

Для подсветки:

```text
period = 48000
duty   = level * 480          (level = 0..100)
reg    = (48000 << 16) | duty
```

То есть `0` — выключено, `100` — максимум, шаг — 1 %. Пример для 70 %:
`0xBB80_8340` (duty `33600`).

При включении прошивка также выставляет бит 4 в `+0x00`. В эмуляторе
этот бит считается основным признаком включения: `+0x10` в прошивке
может содержать служебные биты конфигурации, а не только on/off.

### 0x40085000, пин 7

`board_gpio_init` из загрузчика действительно трогает CPLD/GPIO
`0x40085000` и пин 7 (формула `(brightness - 600) / 20`), но это
первичная настройка/включение цепи. В рантайме стоковой FIRM яркость
регулируется именно PWM3 (`0x40084080+4`). Эмулятор поэтому моделирует
PWM-регистр, а не отдельный бит CPLD.

## 2. Модель QEMU

`emulator/qemu/smartlink_sl6801.c`:

- регион `sl6801.io_pwm`, `0x40084000`, размер `0x1000`;
- все записи сохраняются в `pwm_reg[]` и **читаются обратно** — гость
  видит собственные значения;
- канал 3 (`offset 0x80`) декодируется в состояние:
  - `backlight_level` = `duty * 100 / period` (0..100);
  - `backlight_on` = бит 4 регистра `+0x00` **и** `level > 0`;
  - запись `duty = 0` (например, `FUN_00CFF578(1)`) даёт `on = false`,
    `level = 0`.

QOM-свойства машины:

| Свойство | Тип | Назначение |
|---|---|---|
| `backlight-on` | bool | включена ли подсветка |
| `backlight-level` | uint32 | яркость 0..100, `0` = выключено |

Запись `backlight-level` не только меняет состояние, но и обновляет
регистры `0x40084084` / `0x40084080`, поэтому прошивка читает то же
значение. `backlight-on=false` пишет `duty = 0`; `backlight-on=true`
при нулевой яркости восстанавливает 100 %.

```bash
qom-get /machine backlight-level
qom-set /machine backlight-level 35
qom-get /machine backlight-on
```

## 3. Backend и GUI

- `emulator/gui/hw/backlight.py` — `apply(emu, value)` для `0..100`,
  выставляет QOM `backlight-level`.
- `emulator/gui/runner.py` — `backlight` добавлен в `DEFAULT_SWITCHES`
  (значение = уровень), а `/api/status` каждый опрос читает QOM:
  `backlight: {on, level, duty, period, source}`.
- Hardware Bay: строка **BACKLIGHT** со слайдером 0..100, readout
  `NN% · ON/OFF` и бейджем `HW`. При движении — live-preview и POST
  `/api/switch`; при опросе статуса слайдер двигается, если пользователь
  его не тянет (защита от борьбы, 900 мс).
- Яркость применяется в браузере через CSS-переменную
  `--bl-brightness` на `#screen`, idle-картинке и оверлее: `0` → чёрный
  экран. Это же можно использовать для sleep/blanking.

## 4. Проверка

```bash
# 1. слайдер/GUI -> QEMU/QOM
curl -s -X POST localhost:8833/api/switch \
  -H 'Content-Type: application/json' \
  -d '{"name":"backlight","value":35}'
curl -s localhost:8833/api/status | jq .backlight
# -> {"on":true,"level":35,"duty":16800,"period":48000,"source":"qom"}

# 2. прошивка -> GUI
# вызвать штатный setter в GDB (QEMU остановлен gdbstub'ом):
#   set $r0 = 70
#   set $pc = 0xD1328C   (Thumb)
#   $lr = текущий PC | 1; hbreak по текущему PC; continue
curl -s localhost:8833/api/status | jq .backlight
# -> level 70, слайдер в UI переезжает на 70

# 3. выключение
curl ... -d '{"name":"backlight","value":0}'
# -> on=false, level=0; экран в GUI чёрный
```

Проверено на живом прогоне (GUI на `:8833`, `GUI_RUN_DIR` отдельный):

| Действие | `backlight-level` | `backlight-on` | reg `0x40084084` |
|---|---:|---|---|
| boot | 100 | true | `0xBB80BB80` |
| firmware `0xD1328C(70)` | 70 | true | `0xBB808340` |
| GUI/QOM 25 | 25 | true | `0xBB802EE0` |
| GUI/QOM 0 | 0 | false | `0xBB800000` |
| firmware `0xCFF578(1)` | 0 | false | `0xBB800000` |

`FPS` остаётся 30.0, Start/Stop/Restart работают.
