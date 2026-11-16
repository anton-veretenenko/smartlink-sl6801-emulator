# Звук: miniaudio + WAV + запись видео со звуком

Документ описывает **хост-часть** звукового тракта: как PCM из
эмулятора попадает в колонки, в WAV-файл и в записываемое видео.
Модель аудиоконтроллера в QEMU описана отдельно (см. `audio.md`).

## 1. Схема

```
прошивка (audio0/audio1)
        │  MMIO / FIFO
        ▼
smartlink-audio (QEMU)                 S16LE, 48 kHz, stereo
        │  chardev socket  ──────────►  audio.py (Python)
        │                                  ├── WAV  run/audio/capture.wav
        │                                  ├── miniaudio → колонки
        │                                  └── WebSocket /ws/audio
        │                                            │
        │                                            ▼
        │                                  AudioWorklet (браузер)
        │                                            │ audio track
        │                                            ▼
        └────────────────────────────►  canvas.captureStream + MediaRecorder
                                                     → .webm (VP9 + Opus)
```

QEMU ничего не линкует с ALSA/SDL: он умеет только отдавать PCM в
chardev. Это снимает жёсткую зависимость `libasound` из бинарника
(сейчас `qemu-system-arm` линкуется с ней, для standalone сборку надо
делать с `--disable-alsa`).

## 2. Контракт PCM-потока

QEMU: `-chardev socket,id=audio0,host=127.0.0.1,port=<p>,server=on,wait=off`
и `-device smartlink-audio,chardev=audio0`.

При подключении клиента устройство отправляет текстовый заголовок:

```
SL6801-AUDIO 1 48000 2 16\n
```

Далее — сырые кадры `S16LE`, interleaved, little-endian. Заголовок
версионирован: `1 <rate> <channels> <bits>`. Backend понимает и поток без
заголовка (тогда формат по умолчанию 48000/2/16).

Транспорт — обычный TCP loopback, поэтому одинаково работает на Linux,
macOS и Windows (в отличие от Unix-сокета).

## 3. Backend: `emulator/gui/audio.py`

```
AudioEngine(host, port, run_dir)
  start()/stop()            подключение к QEMU и поток чтения
  set_enabled(bool)         включить/выключить колонки
  status() -> dict          состояние для /api/status
  serve_websocket(handler)  /ws/audio
```

* **WAV** пишется всегда, без зависимостей: `run/audio/capture.wav`,
  потоковый RIFF-заголовок, лимит 256 МиБ. Используется для тестов и
  скачивания.
* **miniaudio** — опциональный импорт. Если модуля нет или устройство не
  открылось, `status().error` объясняет причину, а эмулятор продолжает
  работать (WAV + запись видео без звука).
* **WebSocket** — один бинарный кадр = один блок PCM; первым идёт
  текстовый JSON с форматом. Медленный клиент не тормозит эмулятор:
  очередь на клиента ограничена 64 блоками, старые отбрасываются.

Установка живого вывода:

```
python3 -m pip install -r emulator/gui/requirements-audio.txt
```

Колёса miniaudio есть под Linux/macOS/Windows; на Linux библиотека
`dlopen`-ит ALSA/PulseAudio, то есть **dev-пакеты для сборки не нужны**.

## 4. Переключатель в Hardware Bay

`hw/audio.py` — `apply(emu, value)` вызывает `emu.audio.set_enabled()`.
Это не гостевой регистр: прошивка всегда управляет своим DAC, а свитч
включает только хост-вывод и решает, будет ли звук в видео.

Смысл значений:

| switch | колонки | звук в записи |
|--------|---------|----------------|
| OFF    | нет     | нет            |
| ON     | да (miniaudio) | да (Opus-дорожка) |

### 4.1. Громкость

`hw/volume.py` — слайдер **VOLUME** 0..100. Источник правды — QOM
`audio-volume`: когда C-модель увидит запись громкости от прошивки, она
обновит свойство, а `runner.audio_state()` подтянет его в `/api/status`
и слайдер сдвинется сам. Пока свойства нет, используется сохранённое
значение GUI и оно же масштабирует хост-выход (`Speaker.gain`).

Важно: громкость применяется **только к колонкам**. PCM-поток в
WebSocket всегда полный, поэтому спектр и запись не зависят от mute и
уровня громкости.

### 4.2. Спектроанализатор

`static/audio-spectrum.js` — 32 полосы, 50 Гц..16 кГц, FFT 2048,
15 кадров/с. Работает поверх того же `/ws/audio`, но считает FFT в JS
(без `AudioContext`) — поэтому не требует user gesture и продолжает
рисовать при выключенном звуке. Верхние 15 % шкалы сжимаются мягким
лимитером (`tanh`), пик выше порога зажигает LED **LIMIT**; уровень
RMS в dBFS выводится в заголовке. Панель встроена в Telemetry.

## 5. Запись видео со звуком

`static/audio-capture.js`:

1. создаёт `AudioContext({sampleRate: 48000})` (по клику REC — требование
   браузера к user gesture);
2. грузит `static/pcm-worklet.js`;
3. подключается к `ws://<host>/ws/audio`, передаёт бинарные блоки в
   worklet (transferable, без копирования);
4. worklet конвертирует S16LE → Float32, держит ring-буфер ~1 с и
   ограничивает задержку 250 мс;
5. `MediaStreamAudioDestinationNode` даёт `MediaStreamTrack`, который
   добавляется в поток canvas.

`MediaRecorder` получает `video/webm;codecs=vp9,opus` → в файле две
дорожки: VP9 128×160 и Opus 48 кГц stereo. Синхронизация автоматическая:
обе дорожки живут на одном `MediaStream` и одном медиачасе.

Если звук выключен или backend недоступен — запись идёт как раньше,
только видео.

## 6. API (контракт для `server.py`)

| метод | путь | тело/ответ |
|-------|------|-----------|
| GET  | `/ws/audio` | WebSocket: JSON-метаданные, затем бинарный PCM |
| GET  | `/api/audio` | `engine.status()` |
| GET  | `/api/audio/wav` | скачать `capture.wav` |
| POST | `/api/switch` | `{"name":"audio","value":true}` |
| POST | `/api/switch` | `{"name":"volume","value":0..100}` |

`runner.py` при старте QEMU: поднимает `AudioEngine` на свободном порту,
добавляет chardev/device, после остановки — `audio.stop()`.

## 7. Проверено

Без QEMU, на синтетическом тоне 440 Гц:

* поток 48000 Гц / 2 канала / S16: 192 000 байт/с, WAV валиден
  (`ffprobe`: `pcm_s16le`, 48000, 2);
* WebSocket: 192 000 байт за 1 с, 100 кадров;
* miniaudio: `playing=true`, backend `PulseAudio`;
* headless Chrome: запись 3.2 с → `.webm` с дорожками `vp9` + `opus`
  (48000 Гц, 2 канала), 57 КБ.

## 8. Модель QEMU

`emulator/qemu/smartlink_audio.c`, тип `sl6801-audio`:

| Окно | Что моделируется |
|------|------------------|
| `0x40009000..0x400095FF` | регистры кодека: значения читаются обратно, busy-биты `+0x114/+0x214` всегда сброшены |
| `0x40033000..0x40033FFF` | wave RAM 4 КиБ (1024 stereo-кадра S16LE) |

- Завершённый 4 КиБ буфер проигрывается в chardev блоками по 8 мс на
  48 кГц — это подтверждённый boot-тест прошивки (синус ~750 Гц,
  амплитуда 1023).
- QOM `audio-volume` читает/пишет гостевой байт
  `*(0x0081CB5C) + 0x7AB0` — саму громкость плеера. Регистры
  `0x40009138/...` прошивка держит в максимуме и кнопками не меняет.
- Подключение: `-chardev socket,id=audio0,...` +
  `-device sl6801-audio,chardev=audio0,id=snd0`; устройство само
  маппит окна с приоритетом 4 поверх unimplemented-пространства.

## 9. Что осталось

1. **DMA `0x40001000`**: аудиоканалы (сейчас смоделирован только LCD
   channel 1). Это единственный блокер для музыки: декодер MP3/FLAC/AAC
   у прошивки **программный** (строки `-decode out:`, `codec.mp3`,
   `rom decoder`), железо — только DAC/PCM.
2. Модель `0x40092000` (low-level playback engine) — возвращать 0 и
   сбрасывать bit31, иначе возможен вечный poll.
3. Сборка QEMU с `--disable-alsa` для standalone.
