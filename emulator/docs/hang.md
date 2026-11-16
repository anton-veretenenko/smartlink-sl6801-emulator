# Детектор зависаний (guest PC watchdog)

Машина периодически (каждые 100 мс виртуального времени) сэмплирует PC
CPU0. Если PC не меняется дольше порога, в stderr выводится **одна**
строка на эпизод:

```text
HANG pc=0x0087f000 after 3000ms
```

После этого детектор не спамит, пока PC снова не изменится (или пока
гость не перезапустится).

## Свойства машины

| свойство | по умолчанию | смысл |
|---|---|---|
| `hang-detect` | `on` | включить/выключить сэмплер |
| `hang-ms` | `5000` | сколько миллисекунд один и тот же PC считается зависанием |
| `hang-action` | `none` | `none` — только лог, `pause` — остановить VM, `exit` — завершить QEMU |

Примеры:

```bash
qemu-system-arm -M smartlink-sl6801,...,hang-ms=2000,hang-action=pause ...
qemu-system-arm -M smartlink-sl6801,...,hang-detect=off ...
```

Свойства можно менять и через QMP:

```json
{"execute":"qmp_capabilities"}
{"execute":"qom-set","arguments":{"path":"/machine","property":"hang-ms","value":1000}}
```

## Что не считается зависанием

- `WFI`/halted CPU0 (`first_cpu->halted`) — это штатный idle.
- CPU1 не сэмплируется: в текущем M2-профиле он намеренно припаркован в
  цикле `b .`.

## Проверка

`emulator/scripts/hang_inject.gdb` записывает `b .` в SRAM
`0x0087F000` и переводит туда PC:

```bash
qemu-system-arm -M smartlink-sl6801,...,hang-ms=500,hang-action=exit \
    -S -gdb tcp:127.0.0.1:12752 ...
sed 's/:12345/:12752/' emulator/scripts/hang_inject.gdb > /tmp/hang.gdb
arm-none-eabi-gdb -q -batch -x /tmp/hang.gdb
```

Ожидаемый результат:

```text
HANG pc=0x0087f000 after 500ms
```

Для `hang-action=exit` QEMU завершается; для `pause` VM останавливается
в состоянии `paused`; для `none` гость продолжает работать.

Проверено: обычная загрузка до UI с `hang-ms=2000` за 8 секунд не даёт
ни одного `HANG`; искусственный `b .` даёт ровно одну строку.
