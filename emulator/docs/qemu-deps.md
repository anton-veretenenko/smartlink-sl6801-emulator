# Переносимый QEMU SL6801: зависимости и бандл для AppImage

Версия QEMU: **8.2.2**, host: Ubuntu 24.04 / x86_64, glibc 2.39, GLib 2.80.0.

Документ фиксирует, что нужно QEMU для запуска машины `smartlink-sl6801`,
что из этого можно/нельзя убрать и как собрать переносимый каталог для
AppImage.

## Кратко

| Вопрос | Ответ |
|---|---|
| `libasound` | **убрана**: сборка с `--disable-alsa` (плюс остальные host-audio backend'ы) |
| `libcurl` и TLS/сеть | **убраны**: `--disable-curl --disable-gnutls --disable-nettle --disable-gcrypt --disable-libssh` |
| `libudev` | **убрана**: `--disable-libudev` |
| GLib/GObject/GIO | **убрать нельзя**, QEMU 8.2 использует их как ядро |
| Статическая GLib | архивы есть, но QEMU так собрать нельзя (см. ниже) |
| Рабочий путь | **бандлить `.so`** рядом с QEMU + wrapper с `LD_LIBRARY_PATH` |
| Результат | `emulator/qemu/portable/`, 85 MiB, 10 библиотек в `lib/` |
| Тест | запуск из `/tmp` через `run-qemu.sh`, **30.0 fps**, `libasound` отсутствует |

## Сборка

```bash
# обычная сборка эмулятора (теперь тоже без ALSA)
emulator/scripts/build_qemu_m1.sh

# переносимый бандл (отдельное build-дерево, не трогает build/)
emulator/scripts/build_qemu_portable.sh

# произвольные пути
PORTABLE_DIR=/tmp/qemu-portable \
QEMU_BUILD_DIR=/tmp/qemu-build \
  emulator/scripts/build_qemu_portable.sh
```

Скрипт:

1. синхронизирует `emulator/qemu/smartlink_*.c` в дерево QEMU;
2. конфигурирует QEMU с отключёнными host-зависимостями;
3. собирает `qemu-system-arm`;
4. раскладывает `bin/`, `lib/`, `share/qemu/pc-bios/keymaps/`;
5. генерирует `run-qemu.sh` и `deps.txt`;
6. печатает `du -sh` и `ldd`; падает, если в `ldd` остался `libasound`.

Переменные: `QEMU_VERSION`, `WORK`, `QEMU_BUILD_DIR` (по умолчанию
`<src>/build-portable`), `PORTABLE_DIR`, `JOBS`, `FORCE_CONFIGURE=1`,
`QEMU_STATIC=1` (экспериментально), `SL6801_SYNC_SOURCES=0`.

## Зависимости «до»

Исходная сборка (`ldd build/qemu-system-arm`) тянула 45 библиотек:

- **Ядро QEMU/GLib:** `libglib-2.0.so.0`, `libgobject-2.0.so.0`,
  `libgio-2.0.so.0`, `libgmodule-2.0.so.0`, `libz.so.1`, `libffi.so.8`,
  `libpcre2-8.so.0`, `libmount.so.1`, `libselinux.so.1`, `libblkid.so.1`;
- **звук:** `libasound.so.2`;
- **устройства:** `libudev.so.1`;
- **CURL/TLS/SSH-цепочка:** `libcurl.so.4`, `libnghttp2.so.14`,
  `libidn2.so.0`, `libpsl.so.5`, `librtmp.so.1`, `libssh.so.4`,
  `libssl.so.3`, `libcrypto.so.3`, `libgnutls.so.30`, `libhogweed.so.6`,
  `libnettle.so.8`, `libgmp.so.10`, `libgssapi_krb5.so.2`,
  `libkrb5.so.3`, `libk5crypto.so.3`, `libkrb5support.so.0`,
  `libcom_err.so.2`, `libsasl2.so.2`, `libldap.so.2`, `liblber.so.2`,
  `libunistring.so.5`, `libp11-kit.so.0`, `libtasn1.so.6`,
  `libkeyutils.so.1`, `libbrotlidec.so.1`, `libbrotlicommon.so.1`,
  `libzstd.so.1`, `libcap.so.2`, `libresolv.so.2`;
- **glibc/loader:** `libc.so.6`, `libm.so.6`, `ld-linux-x86-64.so.2`,
  `linux-vdso.so.1`.

## Зависимости «после»

`ldd emulator/qemu/portable/bin/qemu-system-arm` (с `LD_LIBRARY_PATH` бандла):

| Библиотека | Зачем QEMU | Решение |
|---|---|---|
| `libglib-2.0.so.0` | GHashTable, GString, GMainLoop, таймеры, UTF-8 — базовый runtime | **бандлить** |
| `libgobject-2.0.so.0` | QOM: объекты, свойства, сигналы | **бандлить** |
| `libgio-2.0.so.0` | GFile/GDBus, system-сборка QEMU линкует gio | **бандлить** |
| `libgmodule-2.0.so.0` | GModule для TCG-плагинов | **бандлить** |
| `libz.so.1` | zlib: qcow2/vmdk, сжатие миграции | **бандлить** |
| `libffi.so.8` | замыкания/сигналы GObject | **бандлить** |
| `libpcre2-8.so.0` | `GRegex` внутри GLib | **бандлить** |
| `libmount.so.1` | gio: монтирования/тома | **бандлить** |
| `libselinux.so.1` | gio: SELinux-метки при монтировании | **бандлить** |
| `libblkid.so.1` | зависимость libmount | **бандлить** |
| `libfdt` | flatten device tree | **не нужна динамически**: в этой сборке статический `subprojects/dtc/libfdt/libfdt.a`, в `ldd` отсутствует |
| `libasound.so.2` | ALSA host audio | **удалена** (`--disable-alsa`) |
| `libpulse`, `libjack`, OSS, PipeWire | host audio | **отключены** (`--disable-pa/jack/oss/pipewire/sndio`), не линкуются |
| `libudev.so.1` | перечисление host-устройств | **удалена** (`--disable-libudev`) |
| `libcurl` + TLS/SSH-цепочка | block driver `curl`, `ssh`, crypto | **удалены** |
| `libc.so.6`, `libm.so.6`, `libpthread`, `libdl`, `librt`, `libresolv` | glibc | **системные**, не бандлить |
| `ld-linux-x86-64.so.2` | динамический загрузчик | **системный**, не бандлить |
| `linux-vdso.so.1` | ядро | **системная** |
| `libgcc_s.so.1`, `libstdc++.so.6` | C++/unwind | в текущем бандле отсутствуют; если появятся — **бандлить** |

Итог: 10 библиотек в `lib/` (+ QEMU), ~85 MiB вместе с бинарником.
`libasound` в `ldd` больше нет.

## Почему GLib нельзя полностью убрать

QEMU 8.2 жёстко требует GLib:

```meson
glib_req_ver = '>=2.56.0'
glib_pc = dependency('glib-2.0', required: true, method: 'pkg-config')
```

GLib/GObject — это не «опциональная библиотека», а слой, на котором
построены QOM (объектная модель), main loop, таймеры, обработка ошибок,
структуры данных и GIO. Опции `--disable-glib` в QEMU нет. Убрать её —
значит переписать значительную часть QEMU.

### Что со статической линковкой

Статические архивы на host есть:

```
/usr/lib/x86_64-linux-gnu/libglib-2.0.a     2.3 MiB  (GLib 2.80.0)
/usr/lib/x86_64-linux-gnu/libgobject-2.0.a  760 KiB
/usr/lib/x86_64-linux-gnu/libgio-2.0.a      4.8 MiB
/usr/lib/x86_64-linux-gnu/libgmodule-2.0.a   18 KiB
```

Но QEMU так собрать нельзя. Проверено тремя способами:

1. **Прямая линковка `-static -lglib-2.0`** (именно так meson передаёт
   зависимости, без `pkg-config --static`):

   ```
   undefined reference to `pcre2_substring_nametable_scan_8'
   undefined reference to `pcre2_get_error_message_8'
   ...
   ```

   Приватные зависимости GLib (`pcre2`, `ffi`, `mount`, `selinux`, ...)
   не попадают в командную строку.

2. **`pkg-config --static --libs glib-2.0`** — статический бинарник
   собирается, то есть архивы рабочие. Но QEMU meson не вызывает
   pkg-config с `--static`.

3. **Штатный `./configure --static` QEMU** (опция есть, добавляет
   `-static`/`-static-pie`). Сборка доходит до линковки и падает:

   ```
   /usr/bin/ld: cannot find -lmount: No such file or directory
   /usr/bin/ld: cannot find -lmount: No such file or directory
   ```

   На host нет `libmount.a`; даже с ним пришлось бы вручную собирать
   статические pcre2/ffi/selinux/zlib и бороться с статической glibc
   (NSS-предупреждения, ABI).

Вывод: **не ломаем сборку, а бандлим динамические `.so`**. Это штатный
подход AppImage. `QEMU_STATIC=1` оставлен в скрипте только для повторения
эксперимента; для поставки он не используется.

## Переносимый запуск

```bash
emulator/qemu/portable/run-qemu.sh --version

emulator/qemu/portable/run-qemu.sh \
  -M smartlink-sl6801,rom=.../rom.bin,rom-stub=.../rom_stub.bin,flash=.../dump.bin \
  -display none -serial none -S -gdb tcp:127.0.0.1:12500 -qmp unix:/tmp/qmp.sock,server=on,wait=off
```

`run-qemu.sh` делает:

```bash
export LD_LIBRARY_PATH="$HERE/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
exec "$HERE/bin/qemu-system-arm" -L "$HERE/share/qemu" "$@"
```

Для GUI достаточно указать:

```bash
QEMU=$PWD/emulator/qemu/portable/run-qemu.sh ./gui
```

Проверка того, что грузятся именно бандленные библиотеки:

```bash
cd /tmp
LD_DEBUG=libs /path/to/emulator/qemu/portable/run-qemu.sh --version 2>&1 \
  | grep 'calling init'
# calling init: .../portable/lib/libglib-2.0.so.0
# calling init: .../portable/lib/libgio-2.0.so.0
```

## Результаты теста

Запуск из чистого каталога `/tmp`, HEAD-версия `runner.py`,
`SL6801_AUDIO_DEVICE=0`, 30 fps:

```
state=running fps=30.0 seq=355 uptime=11.8s
```

`ldd` бандла: `libasound` — 0 совпадений; `LD_DEBUG` — 47 загрузок из
`portable/lib`, `libasound` не загружается.

Ограничение теста: на этой машине системные GLib/остальные `.so` тоже
установлены, поэтому «чистый каталог» проверяет пути загрузки, а не
отсутствие библиотек в системе. Полная изоляция — chroot/контейнер без
этих пакетов.

Бандл в `emulator/qemu/portable/` собран из текущего рабочего дерева (на
момент сборки в нём были незакоммиченные изменения ViewTask). После
изменений в `smartlink_*.c` бандл нужно пересобрать скриптом — он копирует
исходники в дерево QEMU при каждом запуске.

## AppImage

Рекомендуемая раскладка:

```
usr/lib/smartlink-sl6801/qemu/
  bin/qemu-system-arm
  lib/*.so*
  share/qemu/pc-bios/keymaps/
  run-qemu.sh
```

В `AppRun` (или в окружении backend'а):

```bash
export QEMU="$APPDIR/usr/lib/smartlink-sl6801/qemu/run-qemu.sh"
```

Либо, если QEMU запускается напрямую:

```bash
export LD_LIBRARY_PATH="$APPDIR/usr/lib/smartlink-sl6801/qemu/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
```

Правила:

- **Не бандлить** `libc.so.6`, `libm.so.6`, `libpthread.so.0`, `libdl.so.2`,
  `librt.so.1`, `libresolv.so.2`, `ld-linux*.so*` — glibc и загрузчик
  должны быть системными.
- Не использовать `LD_PRELOAD` для подмены glibc.
- Если в AppImage уже есть GLib (PyInstaller, GTK, WebKit), держать **одну**
  версию: порядок `LD_LIBRARY_PATH` должен вести на неё; смешивать
  GLib 2.80 и 2.7x в одном процессе нельзя.
- Собирать бандл на **самой старой** поддерживаемой ОС: `.so` из GLib 2.80
  требуют glibc не новее сборочной (здесь 2.39). Иначе на старых distro
  будет `GLIBC_2.xx not found`.
- Проверять `ldd` и `LD_DEBUG` уже внутри AppImage.
- `share/qemu/pc-bios/keymaps` нужен для `-L`; BIOS/option ROM этой машине
  не требуются.

## Другие ОС

| ОС | Что делать |
|---|---|
| **Linux (glibc)** | этот скрипт; бандл `.so`, glibc системная |
| **Linux (musl, Alpine)** | пересобрать QEMU и зависимости против musl; бинарник glibc-бандла не совместим |
| **macOS** | Homebrew GLib; бандлить `.dylib`, править `install_name_tool -change ... @loader_path/../lib/...`; подпись/нотаризация; `LD_LIBRARY_PATH` не используется |
| **Windows (MinGW/MSYS2)** | бандлить DLL рядом с `.exe`; загрузчик ищет их в каталоге exe, `PATH`; `--disable-alsa` неприменим, отключать `dsound`/`wasapi` |
| **FreeBSD/OpenBSD** | libc в базовой системе; GLib из ports/pkg; бандлить GLib и её зависимости, libc не трогать |
| **Другая архитектура** | бандл платформо-зависим: собрать заново на целевой arch (x86_64/aarch64/...); QEMU — host-бинарник |

## Ограничения

- Бандл x86_64 и требует glibc >= версии сборочной машины (2.39).
- Статическая сборка QEMU не поддерживается (см. эксперимент).
- GLib остаётся обязательной; «полностью без зависимостей» QEMU 8.2 не
  бывает.
- Динамические TCG-плагины QEMU не поставляются; `libgmodule` нужен только
  для их загрузки, если пользователь передаст `-plugin`.
- В бандле нет `libgcc_s`/`libstdc++`, потому что текущий `ldd` их не
  требует; при смене toolchain/флагов скрипт скопирует их автоматически.
