# UI protocol v0

Протокол между QEMU (эмулятором) и Rust-мостом/UI. Транспорт —
localhost TCP (кроссплатформенно) или Unix socket. Версия — `0`.

Связанные документы:

- [ui-and-skins.md](ui-and-skins.md) — GUI и формат скинов;
- [architecture.md](architecture.md) — общая архитектура.

## 1. Формат кадра

Все числа little-endian.

```
+--------+---------+--------+--------+--------+------------------+
| magic  | version | type   | flags  | length | payload          |
| 4 B    | 2 B     | 2 B    | 2 B    | 4 B    | length bytes     |
+--------+---------+--------+--------+--------+------------------+
```

- `magic = "SLUI"` (`0x534C5549`).
- `version = 0`.
- `type` — см. таблицу.
- `flags` — зарезервировано, `0`.
- `length` — размер payload, максимум `1 MiB`.

Ответы/события могут содержать `seq` в payload; отдельного ack нет.
При переполнении очереди эмулятор имеет право пропустить промежуточные
`FB_RECT`, но обязан прислать `FB_FULL`.

## 2. Типы сообщений

| Тип | Код | Направление | Payload |
|---|---:|---|---|
| `HELLO` | 1 | QEMU → UI | `w:u16, h:u16, format:u16, fps:u16, name:utf8` |
| `FB_RECT` | 2 | QEMU → UI | `seq:u32, x:u16, y:u16, w:u16, h:u16, pixels:RGB565[w*h]` |
| `FB_FULL` | 3 | QEMU → UI | `seq:u32, w:u16, h:u16, pixels:RGB565[w*h]` |
| `BACKLIGHT` | 4 | QEMU → UI | `value:u8` (0..100) |
| `DEV_STATE` | 5 | QEMU → UI | `count:u16, {addr:u32, value:u32}[]` |
| `LOG` | 6 | QEMU → UI | `level:u8, text:utf8` |
| `EVENT` | 7 | QEMU → UI | `kind:u16, a:u32, b:u32` |
| `TOUCH` | 16 | UI → QEMU | `state:u8 (0=up,1=down,2=move), x:u16, y:u16` |
| `BUTTON` | 17 | UI → QEMU | `id:u16, state:u8` |
| `KEY` | 18 | UI → QEMU | `code:u16, state:u8` |
| `POWER` | 19 | UI → QEMU | `state:u8` |
| `SET_BACKLIGHT` | 20 | UI → QEMU | `value:u8` |

### 2.1. HELLO

После подключения QEMU сразу отправляет `HELLO`. UI не должен слать
ввод до получения `HELLO`.

```text
format = 0  -> RGB565
format = 1  -> RGB888 (резерв)
```

### 2.2. Framebuffer

- `x/y/w/h` — логические координаты панели, `0..127 × 0..159`.
- `pixels` — построчно, слева направо, сверху вниз.
- `seq` увеличивается на каждый кадр; UI может обнаружить пропуск.
- `FB_FULL` используется при старте, после reset и при потере кадров.

### 2.3. Touch

Координаты — **логические координаты экрана** `0..127 × 0..159`.
Эмулятор сам применяет зеркалирование/масштаб CST726.

Состояния:

| Значение | Смысл |
|---:|---|
| 0 | release |
| 1 | press |
| 2 | move |

### 2.4. Buttons/keys

| `id` | Кнопка |
|---:|---|
| 0 | power |
| 1 | prev |
| 2 | next |
| 3 | play/pause |
| 4 | vol+ |
| 5 | vol- |
| 6 | back |
| 7 | menu |

`state`: 0 — отпущена, 1 — нажата.

### 2.5. DEV_STATE

Периодический снимок регистров периферии для карты регистров. Частота
не выше 30 Гц, только видимые/подписанные регистры.

### 2.6. LOG/EVENT

`LOG.level`: 0 — debug, 1 — info, 2 — warn, 3 — error.

`EVENT.kind`:

| Код | Событие |
|---:|---|
| 1 | reset |
| 2 | halt |
| 3 | resume |
| 4 | breakpoint |
| 5 | fault (HardFault/MemManage/…) |
| 6 | power off/on |

## 3. Ошибки

- Неизвестный `type` → сообщение игнорируется, в лог пишется warning.
- `length` больше лимита → соединение закрывается.
- Неверный `magic`/`version` → соединение закрывается.
- UI переподключается с backoff; после reconnect QEMU начинает с `HELLO`
  и `FB_FULL`.

## 4. Скин (`skin.json`) v0

Скин — декларативный JSON, без произвольного JS. Схема:

```json
{
  "schema": 1,
  "name": "string",
  "canvas": { "width": 480, "height": 800 },
  "background": "#0b0d10",
  "screen": {
    "x": 176, "y": 240,
    "width": 128, "height": 160,
    "scale": 2, "rotation": 0,
    "fit": "contain",
    "effects": ["lcd-grid", "backlight-glow"]
  },
  "layers": [
    { "id": "body", "type": "image", "src": "body.webp", "z": 0 },
    { "id": "screen", "type": "screen", "z": 10 }
  ],
  "controls": [
    { "id": "touch", "type": "touch", "rect": [176,240,256,320],
      "action": { "type": "touch" } },
    { "id": "power", "type": "button", "rect": [300,60,56,28],
      "action": { "type": "power" } }
  ]
}
```

Обязательные поля: `schema`, `name`, `canvas`, `screen`, `layers`,
`controls`.

Правила:

- координаты — в пикселях `canvas`;
- `scale` — целое;
- `rotation` — 0/90/180/270;
- ассеты — только относительные пути, без `..`;
- экран рендерится без сглаживания;
- при ошибке скин не загружается, UI показывает fallback.

Полный пример — [`../skins/example/skin.json`](../skins/example/skin.json).

## 5. Версионирование

- `version` увеличивается при несовместимом изменении.
- Новые поля в payload допускаются только в конце.
- UI и QEMU должны уметь работать с `version = 0`.

## 6. Следующие шаги

- добавить `FB_RECT` batching/ack;
- добавить `DEV_STATE` подписки по регионам;
- добавить `AUDIO`/`VU` кадры;
- добавить запись/воспроизведение input-сценариев.
