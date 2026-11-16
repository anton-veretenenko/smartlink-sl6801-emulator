# Audio output: reverse, traces and minimal model

Date: 2026-11-07. Sources: Ghidra project `tools/ghidra-projects/smartlink_xip`
(`firm.bin`, XIP base `0xC00000`), `smartlink_flash/dump.bin`, live QEMU traces
(`-d unimp`, gdbstub) and the stock firmware's own device tables.

Confidence markers:

- **P** — proven by disassembly or a live trace;
- **S** — strongly motivated hypothesis, needs one more trace;
- **U** — unconfirmed.

This document is the result of an audio-only investigation. The machine file
`emulator/qemu/smartlink_sl6801.c` was **not** modified; the proposed model is
in [audio-model.c](audio-model.c).

---

## 0. TL;DR

- `/dev/audio0` and `/dev/audio1` are registered by one driver,
  `FUN_00d66db4`, from the device table at `0xCE53F0` / `0xCE53FC`
  (`init=0xD66DB5`, arg `0` / `0x10000`, names `/dev/audio0` `0xC4A3BE`
  and `/dev/audio1` `0xC4A39B`). **P**
- The music/voice codec is **`0x40009000`**: control, sample-rate code,
  channel enables, 9-bit volumes, power sequencer, and a 512-byte internal
  table at `0x40009400..0x400095FF`. It is **not** a PCM data port. **P**
- Audio streams use the **generic DMA controller at `0x40001000`**
  (8 channels, `0x40` bytes apart; channel 1 / `+0x40` is already used for
  the LCD). `audio_dma_config` selects a DMA channel through
  `0x40009008[28:24]`. **P (address) / S (exact descriptor fields)**
- A second DMA/audio block at **`0x40092000`** is programmed by
  `FUN_00d7fddc` (called from `FUN_00d6505c`): `+0x10 |= 0xB0`,
  `+0x14 |= 3`, after filling a software descriptor at `0x81E140`. It is a
  low-level playback/capture engine, not the music codec's main FIFO. **P**
- `0x40099000` is the auxiliary ADC/codec (jack/mic). Boot only reads
  `+0x28` and `+0x2C`. **P**
- **`0x40030000` is a PCM data window, not a register block.** The
  firmware reads it as **16-bit halfwords**, interleaved **L,R**
  (`0x40030000 + 2*i`, 32 bits per stereo frame). This is the
  capture/read side used by the audio test/record code (`FUN_00d827d0`
  and its callers). **P**
- **`0x40033000` is the playback PCM window** (`0x40030000 + 0x3000`),
  **4 KiB = 1024 stereo frames**, written as 16-bit halfwords. At boot the
  firmware fills it with a 1024-frame, ~750 Hz, amplitude-1023 stereo
  sine and repeats that 4 times (4 KiB per pass). **P**
- `0x40033000` **does** appear in a UI/audio boot trace; the SDIO agent's
  trace (`boot-decision=6`) simply never ran the audio self-test. **P**
- A "registers + FIFO" model is enough for `audio_codec_init()` to
  return, but **not** for streaming playback until the generic DMA
  completion path (`0x40001000`) is modelled. **S**

---

## 1. Cross-check with the SDIO agent's finding

The SDIO agent reported:

1. `0x40030000` is audio/DAC, not SD; `FUN_00d827d0` reads 16-bit stereo
   at `0x40030000 + 2*i`. **Confirmed (P).**
2. `0x40033000` is not seen in its trace. **Confirmed for that scenario,
   but not in general**: our UI/audio boot writes 8 KiB to
   `0x40033000..0x40033FFF` (4 passes of a 4 KiB sine table).
3. SD/MMC is `0x40003000`. **Confirmed (P)**; unrelated to audio.

### 1.1. Exact `0x40030000` semantics

`FUN_00d827d0(param_1, left, right)`:

```c
/* 0x40011010 = engine length/start; bit31 = busy */
*0x40011010 = (*0x40011010 & 0x8000ffff) | ((param_1 * 4 - 4) & 0x7fff);
*0x40011010 |= 0x8000;
*0x40011010 |= 0x80000000;
while ((int)*0x40011010 < 0) { }        /* wait for bit31 = 0 */
FUN_00d80794(1);
for (i = 0; i != param_1 * 2; i += 2) {
    puVar4 = (uint16_t *)((i + 0x20018000) * 2);  /* = 0x40030000 + 2*i */
    left[i]  = puVar4[0];                /* L, 16-bit */
    right[i] = puVar4[1];                /* R, 16-bit */
}
```

So:

| Property | Value |
|---|---|
| aperture base | `0x40030000` |
| observed transfer | `0x200` bytes = 256 halfwords = **128 stereo frames** per call |
| element | **16-bit halfword**, little-endian |
| frame | **32-bit**: `L` at `+0`, `R` at `+2` |
| driver loop | 33 calls in the boot self-test (`0x40030000..0x400301FF`) |
| read/write | **read-only for the CPU**; filled by the engine at `0x40011010` |
| confidence | **P** for read pattern; **S** for full aperture size (`0x200` is the only used part) |

The full aperture is at least `0x200`; it is plausible that the 16 KiB
region `0x40030000..0x40033FFF` is one audio sample aperture split as:

```
0x40030000 .. 0x40032FFF   capture / record page(s)   (S)
0x40033000.. 0x40033FFF    playback wave RAM, 4 KiB   (P)
```

Only `0x40033000` is referenced (as `0x40030000 + 0x3000`, not as a
literal); `0x40031000`, `0x40032000`, `0x40034000` are not referenced
anywhere in the dump. Do not mirror blindly.

### 1.2. Exact `0x40033000` semantics

At boot (UI trace, before the first UI frame) the firmware writes:

```
0x40010000 = 0x04000000        (3 times)
0x40010200 = 0x00000000
0x40033000..0x40033FFF         16-bit writes, 4 passes over the same 4 KiB
```

The first frames:

```
+0x000  L=0x03FF  R=0x0000
+0x004  L=0x03FA  R=0x0064
+0x008  L=0x03EB  R=0x00C7
...
+0x040  L=0x0000  R=0x03FF   (quarter period)
+0x080  L=0xFC51  R=0x0353
```

Interpretation:

- **16-bit signed stereo**, `L` then `R`, one 32-bit frame per 4 bytes;
- 4 KiB = **1024 stereo frames** per pass;
- quarter period at frame 16 → period 64 frames → **~750 Hz at 48 kHz**
  (**S**; the actual playback rate register for this path is still
  unknown);
- amplitude ≈ 1023, centre 0 → a simple firmware-generated test sine;
- the CPU writes it directly; there is no DMA ownership during this test.

This is the safest place to hook a **minimal WAV sink**: any 16-bit write
to `0x40033000..0x40033FFF` can be accumulated into the host stream.

### 1.3. What `0x40030000` is *not*

It is **not** the music codec FIFO:

- the music path (`/dev/audio0` → `0xD7D5F4` → `0x40009000`) never reads
  or writes `0x40030000`;
- `FUN_00d827d0` is called only from the **audio test / measurement**
  routines `FUN_00d82874`, `FUN_00d82994`, `FUN_00d82ab4`,
  `FUN_00d82bd4`, `FUN_00d82cf4` (channels 1/2/8/9), which compute RMS
  and weighting — a record/loopback self-test, not playback;
- the boot tone writes `0x40033000` and then those routines measure the
  captured result from `0x40030000` — a speaker/mic loopback test.

So the correct split is:

```
0x40030000 : audio capture data (read by CPU / filled by engine)
0x40033000 : audio playback data (written by CPU or DMA)
0x40009000 : music/voice codec registers (control, no PCM data)
```

---

## 2. Register map

### 2.1. Music/voice codec — `0x40009000` (4 KiB)

The block is register-only. Boot clear of `0x40009400..0x400095FF`
shows a 512-byte internal table (coefficients or channel RAM), but no
CPU-visible PCM stream there.

| Offset | Name (working) | R/W | Meaning / observed values | Conf. |
|---:|---|---|---|---|
| `+0x000` | `GLOBAL_CTRL` | R/W | bit31 block enable; bits `0x80000022`; audio path writes `0x20`, `0x04000000`, `0x01000000`, `0x10000000`, then clears bit28 | P |
| `+0x008` | `DMA_ROUTE` | R/W | DMA channel select/config: `[28:24]` = 5-bit channel; `&0xffbeffff | 0x20830000` or `|0x20430000`; bit29 set | P |
| `+0x00C` | `CAP_CTRL` | R/W | capture/ADC control: `0x10043` / `0x10083`; `&0xffffc03c` on stop; `|0x43` | P |
| `+0x014` | `?` | R/W | written by dispatcher cases 4/6 | S |
| `+0x018` | `?` | R/W | written by dispatcher cases 4/6 | S |
| `+0x020` | `PA/POWER` | R/W | `FUN_00d7bd40`: bits `0x0D`, `0xD00`, `0xD0000` = channel power/PA | P |
| `+0x02C` | `SUB_CTRL1` | R/W | bit0 = sub-block 1 power; dispatcher writes `[20:16]` | P |
| `+0x030` | `SUB_CTRL0` | R/W | bit0 / bit4 = sub-block 0/2 power; dispatcher writes `[20:16]`, `[28:24]` | P |
| `+0x040` | `CLK_EN` | R/W | bits `0x20`, `0x200`, `0x800`, `0x1000` = clock enables | P |
| `+0x04C` | `POWER/RESET` | R/W | bits `0x100`, `0x200`, `0x400`, `0x10000`, `0x20000`, `0x400000`, `0x100000` | P |
| `+0x050`/`+0x054`/`+0x058` | `CH_CLK` | R/W | bit15, bit28, bit29 = channel clock enable; low bits = channel config | P |
| `+0x064`/`+0x068`/`+0x06C` | `CH_TIMESTAMP` | R/W | values from `FUN_00cfa396`/`FUN_00cfa378`; `+0x6C = (clock & 0x7ff) >> 4` | S |
| `+0x07C` | `CLK_DIV/POWER` | R/W | mask `0x1C0`; `0x7000000`; used by DMA config | P |
| `+0x080` | `PLL/CLK` | R/W | bit3/bit7; `0x40009080` | S |
| `+0x088` | `?` | R/W | set by dispatcher case 0x19 | S |
| `+0x0FC` | `CH_RAM_CTRL` | R/W | bits `[4:0]` cleared at init | P |
| `+0x100` | `CAP_RATE/CTRL` | R/W | rate code in bits `[11:8]`; `|2`; `|0x80`; `FUN_00d7b818` writes `1` | P |
| `+0x108` | `CAP_MODE` | R/W | bit2 = stereo; `|0x80` | P |
| `+0x110` | `CLK_DIV` | R/W | 26-bit divider, `&0x3ffffff` = state `+0x78` | P |
| `+0x114` | `STATUS` | R/W | bit1 = busy/ready; `|=2` then poll until clear | P |
| `+0x130`/`+0x150`/`+0x170` | `CH_EN` | R/W | bits 0..2 = enable/mute; `|3`, `|1`, `|5` | P |
| `+0x134`/`+0x154`/`+0x174` | `CH_CTRL16` | R/W | bit16; dispatcher cases `0x22` | P |
| `+0x138`/`+0x158`/`+0x178` | `CH_VOL` | R/W | 9-bit volume (0..0x1FF) | P |
| `+0x200` | `DAC_RATE` | R/W | bit0 = enable, bit1 = power; bits `[11:8]` = sample-rate code | P |
| `+0x208` | `DAC_MODE` | R/W | bit2 = stereo, bit7 = enable | P |
| `+0x214` | `DAC_READY` | R/W | bit1 = busy; `|=2`, poll clear | P |
| `+0x224`/`+0x254`/`+0x284`/`+0x2B4` | `CH_RST` | R/W | bit16 = reset/release | P |
| `+0x228`/`+0x258`/`+0x288`/`+0x2B8` | `CH_VOL` | R/W | 9-bit volume, 4 channels | P |
| `+0x400`/`+0x410`/`+0x414` | `DAC_CFG` | R/W | bits 0x40000000, 0x1000000, 0x80000000 | P |
| `+0x400..+0x5FF` | `INT_RAM` | W | 512-byte internal table/coefficient RAM, cleared at boot (`0x40009400..0x400095FF`) | P |

Sample-rate codes (`audio_init` / `audio_config`, `0x40009200[11:8]`
and `0x40009100[11:8]`):

| Code | Rate | Code | Rate | Code | Rate |
|---:|---:|---:|---:|---:|---:|
| 0 | invalid/default | 4 | 24000 | 8 | 44100 |
| 1 | 12000 | 5 | 22050 | 9 | 96000 |
| 2 | 11025 | 6 | 32000 | 10 | 88800/88200* |
| 3 | 16000 | 7 | 48000 (default) | 11/12 | 176400/192000 |

\* 0x15888 = 88200. The `0x40009200` code is used for **playback**;
`0x40009100` is written by `audio_config` and `audio_global_init`, and is
most likely the **capture/record** rate (`S`).

### 2.2. Generic DMA controller — `0x40001000` (4 KiB)

This is the DMA actually used by the audio stream layer. It is **not**
the `0x40092000` block.

- 8 channels, stride **`0x40`** (`(short)ch * 0x40 + 0x40001000`).
  Channel 1 (`+0x40`) is already used by the LCD panel.
- `FUN_00d7e9a0` (stream create) configures a channel:
  - `+0x00` control: direction, burst, width, channel enable;
  - `+0x0C` length;
  - `+0x20` (`puVar6[8]`) control/start with bit1 (`|2`);
  - callback table `0x00C48908` (`+0x20..+0x3C`) is copied into a local
    descriptor for the IRQ handler.
- `audio_dma_config` (`0xD7B628`) writes `0x40009008[28:24]` with the
  channel number from `state->0xa4` — this is the codec↔DMA route.

**Current emulator state:** `0x40001000` is mapped to
`sl6801_lcddma_ops` which only implements channel 1 (`+0x40..+0x4C`).
Audio channels 0 and 2..7 are silently ignored. A playback attempt will
configure a channel, but no transfer/completion ever happens. This is the
main blocker for real sound.

### 2.3. Audio DMA / low-level engine — `0x40092000` (4 KiB)

Programmed by `FUN_00d7fddc` (from `FUN_00d6505c`, a low-level audio
device object):

```
descriptor = 0x0081E140
desc[0x88] = 0x40092000
desc[0x90] = src
desc[0x94] = dst
desc[0x8C] = len
desc[0xB4]/[0xB5] = bytes 6/7 of the config
...
0x40092010 |= 0xB0
0x40092014 |= 3
```

A second variant (`FUN_00d7fdb4`) polls bit31 of the channel register and
writes `+0x10 = 0xC000`.

**Current emulator state:** the whole block is `sl6801_all_ones_ops`
(returns `0xFFFFFFFF`). This is dangerous: any poll of bit31 will never
clear. At minimum return `0`/last-written and clear bit31. **P**

The exact bit meanings of `+0x10/+0x14` are not proven; only the values
that the firmware writes are known.

### 2.4. Auxiliary ADC / jack codec — `0x40099000` (4 KiB)

Boot only reads `+0x28` and `+0x2C` (once each) — probably a codec ID /
status. It returns 0 in the emulator and does not block. Not needed for
output; keep as a register stub returning 0 or a plausible ID.

### 2.5. Audio test/record engine — `0x40010000` / `0x40020000`

Not needed for music playback, but needed for the boot self-test and for
a future record path.

| Address | Meaning | Conf. |
|---|---|---|
| `0x40010000` | test/capture clock/control; boot writes `0x04000000` (bit26) | P |
| `0x40010200` | test/capture control; boot writes 0 | P |
| `0x40011010` | capture engine: bits `[14:0]` = length/4-1, bit15 = start?, bit31 = busy | P |
| `0x40020000` | capture/tone control block | P |
| `0x4002000C` | control, boot tone writes `0xFFFF0047` | P |
| `0x40020030` | status: bit31 (or high bit) = busy/done | P |
| `0x40020040` | fractional clock divider remainder | P |
| `0x40020044` | integer divider = `(freq*1e6 / 625) * 2`, bit31 = enable | P |
| `0x40030000` | capture PCM window (16-bit L/R) | P |
| `0x40033000` | playback wave RAM, 4 KiB | P |

The `0x40020000`/`0x40020040/44` path is a separate clock generator. It
is not touched by the music codec at boot; it is used by the audio
self-test.

---

## 3. Firmware flow

### 3.1. Device registration

```
0xCE53F0: { init = 0xD66DB5, arg = 0x00000000, name = 0xC4A3BE "/dev/audio0" }
0xCE53FC: { init = 0xD66DB5, arg = 0x00010000, name = 0xC4A39B "/dev/audio1" }
```

`FUN_00d66db4`:

- allocates a `0x7C`-byte handle;
- arg 0: `FUN_00d7e748` (global audio init), `FUN_00d7f87c` (audio1
  device), `FUN_00d7ad88` (alarm device), then codec register writes
  through `FUN_00d6885e` (I2C-like register interface);
- arg 1: installs a different op table for `/dev/audio1`;
- op table for audio0: `+4 = 0xD66D41` (write), `+8 = 0xD66B19` (no-op),
  `+0xC = 0xD66EF1` (open/config), `+0x10 = 0xD66D71` (close).

### 3.2. Boot audio init (proven by trace)

```
0x40009100 = 0x00000001                  ; AUDIO_CLK_INIT (0xD7BDA8)
0x40009138 = 0x000001FF
0x40009158 = 0x000001FF
0x40009178 = 0x000001FF
0x40009400..0x400095FC = 0              ; clear 512-byte internal table
...
0x40009100[19:16] = 5, [15:12] = 5       ; AUDIO_GLOBAL_INIT (0xD7E748)
0x40009134/54/74 = 0
0x40009008 = 0
0x4000900C = 0
0x40009138/58/78 = 0
0x40009000 = 0x20, 0x04000000, 0x01000000, 0x10000000, 0
                                         ; AUDIO1_DEV_INIT (0xD7F87C)
```

Then the audio self-test:

```
0x40010000 = 0x04000000 (3x)
0x40010200 = 0
0x40033000..0x40033FFF                    ; 4 KiB sine, 4 passes
0x40030000..0x400301FF                    ; 16-bit read, 33 passes
0x40099028, 0x4009902C                    ; aux ADC read
```

### 3.3. Playback open (`pcm_open`, `0xD6A518`)

From the decompiled function:

- config is read from the codec object:
  - `+0x0C` = sample rate (u16),
  - `+0x0E` = channels (u8),
  - `+0x0F` = bytes per sample (u8, 1 or 2),
- opens `/dev/audio0` (`0xC4A3BE`) with `dev_open_by_name`,
- opens `/dev/exti` (`0xCE6102`) and reads one byte (jack present),
- writes frames with:
  ```c
  dev_write(audio0_fd, buf, bytes / (bytes_per_sample * channels), 0);
  ```
- logs:
  `-pcm_open success! ch: %d, sample_size: %d, rate: %d, max bytes: %d`
  (`0xCE60BC`).

So the high-level format is **signed 16-bit PCM, 1 or 2 channels**
(`bytes_per_sample == 2` in practice), rate from the file/codec config.

### 3.4. Codec init (`0xD7D5F4` → `0xD7C290` → `0xD7C61C`)

`audio_codec_init`:

1. resets codec state (`+0xE4`, `+0xE8`);
2. `FUN_00d7cde4` enables sub-blocks 1..9;
3. `FUN_00d7d460` selects the path;
4. `audio_init(1)`;
5. `audio_config(1)`;
6. `FUN_00d7be3c(1)` (power sequencer);
7. `FUN_00d7cb4c(...)` (channel mapping).

`audio_init` (static, key writes):

```
0x40009000 |= 0x80000022
0x40009000 |= 0x40000000
0x400090FC &= ~0x1F
0x40009200 = (old & ~2) | 1
0x40009200[11:8] = rate_code
0x40009208 |= 0x80; bit2 = (channels == 2)
0x40009228/58/88/B8 = state[0x90..0x9C]   ; 4 x 9-bit volume
0x40009200 |= 2                            ; DAC enable
```

`audio_config`:

```
0x40009000 |= 0x80000022
0x40009110 = state[0x78]                   ; 26-bit clock divider
0x40009100 = (old & 0xfffff0ff) | 2 | (rate_code << 8)
0x40009108 |= 0x80; bit2 = stereo
0x40009114 |= 2; while (0x40009114 & 2) { } ; ready/busy handshake
0x40009130/50/70 |= enable/mute bits
0x40009138/58/78 = state[0x7C]             ; 9-bit volume
```

`FUN_00d7be3c` then powers the sub-blocks through `0x4000902C`,
`0x40009030`, `0x40009040`, `0x4000904C`, `0x40009050/54/58` and writes
clock snapshots to `0x40009064/68/6C`.

`audio_start` (`0xD7D760`) re-runs the relevant sub-block power
functions and calls `audio_dma_config`, then waits 200 units.

### 3.5. Stream / DMA path

`FUN_00d7e9a0` creates a stream DMA channel at:

```
0x40001000 + channel * 0x40
```

`FUN_00d7f1f4` / `FUN_00d7f25c` supply the 10-byte engine descriptor
(`0x20`-byte entries etc.); the DMA channel callback table is
`0x00C48908`.

`FUN_00d7fddc` (low-level, `0x40092000`) is a second path, used by
`FUN_00d6505c` when the audio device object is in mode 2.

**Open question:** the exact source/destination fields written into the
`0x40001000` channel for a PCM stream are not yet traced. The
`audio_dma_config` route select (`0x40009008[28:24]`) proves the codec is
connected to that controller, but not which FIFO address is used as the
DMA destination. A playback trace is required (see §6).

---

## 4. Live trace results

### 4.1. How the traces were taken

- QEMU machine: `smartlink-sl6801`, stock `dump.bin`, `rom=images/rom.bin`,
  `rom-stub`, `bank004`, `-S -gdb tcp::PORT`, `-d unimp -D unimp.log`.
- GDB: `emulator/scripts/audio_boot.gdb` (boot milestones and
  `FUN_00d7b588` field writes), `audio_codec_call.gdb` (manual call of
  `audio_codec_init`), `audio_play.gdb` (playback/DMA probe).
- Host control: QMP (`-qmp unix:...`) and the GUI runner with a unique
  `GUI_RUN_DIR` / ports.

### 4.2. Boot field writes

From `audio_boot.gdb`:

```
HIT audio_drv_init0         r0=0
HIT audio_global_init
HIT audio_clk_init
FIELD base=40009138 mask=000001ff val=000001ff
FIELD base=40009158 mask=000001ff val=000001ff
FIELD base=40009178 mask=000001ff val=000001ff
FIELD base=40009100 mask=000f0000 val=00000005
FIELD base=40009100 mask=0000f000 val=00000005
FIELD base=40009134 mask=00010000 val=00000000
FIELD base=40009154 mask=00010000 val=00000000
FIELD base=40009174 mask=00010000 val=00000000
HIT audio1_dev_init
FIELD base=40009138 mask=000001ff val=00000000
FIELD base=40009158 mask=000001ff val=00000000
FIELD base=40009178 mask=000001ff val=00000000
FIELD base=40009000 mask=00000020 val=00000001
FIELD base=40009000 mask=0c000000 val=00000001
FIELD base=40009000 mask=01000000 val=00000001
FIELD base=40009000 mask=10000000 val=00000001
FIELD base=40009000 mask=10000000 val=00000000
HIT audio_alarm_init
HIT audio_drv_init0         r0=1
```

`audio_init`, `audio_config`, `audio_dma_config` and `audio_codec_setup`
were **not** hit at boot; they belong to the playback/record open path.

### 4.3. Manual `audio_codec_init()` call

The stock firmware was booted, then GDB called `0xD7D5F5` with a safe
stack and a `bx lr` trampoline at `0x00400200`. The call returned. The
field log shows the tail of `audio_init`/`audio_config`:

```
0x40009228/58/88/B8 = 0x000 (9-bit volume)
0x40009110 = 0x00000000 (clock divider)
0x40009138/58/78 = 0x000 (9-bit volume)
```

This proves that the codec init path can be driven from GDB and does not
depend on a working DMA/IRQ for the register-only part.

### 4.4. Self-test sine and capture

`unimp.log` (absolute addresses):

```
0x40010000 = 0x04000000
0x40033000..0x40033FFF  (4 passes)
0x40030000..0x400301FF  (33 reads of 16-bit)
0x40099028, 0x4009902C
```

The sine pattern is identical in all four passes, which means the
firmware re-writes the same 4 KiB wave RAM for each measurement round.

### 4.5. What the firmware waits on

| Address | Bit | Firmware action | Model requirement |
|---|---|---|---|
| `0x40009114` | bit1 | writes 2, polls until 0 | return 0 for bit1 |
| `0x40020030` | bit31/high | polls busy | return 0 |
| `0x40092000+0x10` | bit31 | polls in `FUN_00d7fdb4` | never return all-ones |
| `0x40001000` channels | done/IRQ | DMA callback | needs a model or playback stalls |
| `0x40009000` | bit31 | enable/read-back | store it |

---

## 5. Minimal model for output

### 5.1. Scope of v0

The goal of v0 is **a real WAV/ALSA file with the boot test tone**, and
the register set that lets `audio_codec_init` and the stream open path
complete. It does not need the MP3 decoder: the firmware already produces
PCM in `0x40033000` at boot.

Components:

1. `0x40009000` register model (4 KiB, RAM-backed, status bits).
2. `0x40033000` playback PCM window (4 KiB, 16-bit L/R) → ring buffer →
   `AUD_write`.
3. `0x40030000` capture window (read): return 0 or a loopback copy of
   the playback window for the self-test (optional).
4. `0x40001000` generic DMA: 8 × `0x40`, memory-to-memory copy with
   completion; route to host if destination is the playback window.
5. `0x40092000`: register stub returning 0, clear bit31, log writes.
6. `0x40099000`: register stub, `+0x28/+0x2C` return 0.
7. `0x40020000/0x40010000`: register stubs; return 0 for busy bits.

### 5.2. Host output

Preferred for tests: QEMU's WAV backend.

```bash
qemu-system-arm -M smartlink-sl6801,... \
  -audiodev wav,id=snd0,path=/tmp/sl6801-audio.wav \
  -global?  # model picks up machine->audiodev
```

The model should use:

```c
card.state = audio_state_by_name(machine->audiodev, &err);
AUD_register_card("sl6801-audio", &s->card, &err);
audsettings as = {
    .freq = rate, .nchannels = 2, .fmt = AUDIO_FORMAT_S16,
    .endianness = 0,
};
s->voice = AUD_open_out(&s->card, s->voice, "sl6801.out",
                        s, sl6801_audio_out_cb, &as);
```

Then a 10 ms `QEMUTimer` (or an `audio_callback_fn`) drains a lock-free
ring buffer with `AUD_write`. `-audiodev alsa,id=snd0` works the same
way; SDL is not built into this QEMU (available drivers: `none`, `alsa`,
`oss`, `wav`).

Sample rate: decode `0x40009200[11:8]`; if it changes, close/reopen the
voice. Volume: map 9-bit `0x40009138/58/78` to 0..255 for
`AUD_set_volume_out`.

### 5.3. PA / jack routing

- PA is **GPIO port 1, pin 30** (`0x40081040` in the real chip), driven
  through ROM `0x7AC` with `0x1F00B` (on) / `0x1F000` (off). It is not a
  bit in `0x40009000`; there is no MMIO to snoop in the current machine.
- The emulator already has `jack-present` (`SL6801MachineState.jack_present`,
  bit 8 of CPLD `+0x98`).
- v0 proposal: expose `pa-enabled` as a QOM property on the machine,
  update it from the existing pinmux/ROM HLE, and mute the host voice
  when `jack-present == true` (speaker off) unless a separate headphone
  voice is added. For a WAV test, output regardless and log the route.
- Do **not** try to model the headphone detect through `0x40099000` in
  v0: the stock firmware gets it from `/dev/exti`, which is absent from
  CPU0 (see `input-audio-map.md`).

### 5.4. Data-path policy

Since the exact codec FIFO is not yet proven, the model should accept PCM
from **all** plausible ports, in this order:

1. **CPU writes to `0x40033000..0x40033FFF`** (proven at boot; 16-bit
   L/R). This alone gives the boot tone.
2. **DMA writes/reads through the `0x40001000` channels**; if the
   destination or source falls in `0x40033000` or `0x40009000+0x400`,
   feed the host stream.
3. **CPU writes to `0x40009400..0x400095FF`** (the 512-byte internal
   table). Treat as PCM only when `0x40009000` bit31 is set and the
   stream is active; otherwise store as codec RAM.

This "capture everything" approach is acceptable for v0 and lets the
first playback trace tell us which port is real.

### 5.5. Insertion points in `smartlink_sl6801.c`

The machine is owned by another agent; this is the proposed patch shape.

1. Add to `SL6801MachineState`:
   ```c
   MemoryRegion io_audio;        /* 0x40009000, 0x1000 */
   MemoryRegion io_audio_cap;    /* 0x40030000, 0x1000 */
   MemoryRegion io_audio_play;   /* 0x40033000, 0x1000 */
   uint32_t audio_reg[0x400];
   uint32_t audio_int_ram[0x80];
   QEMUSoundCard audio_card;
   SWVoiceOut *audio_voice;
   QEMUTimer *audio_timer;
   uint32_t audio_rate;
   bool pa_enabled;
   /* ring buffer */
   uint8_t audio_ring[...];
   ```
2. In `sl6801_init()`:
   ```c
   memory_region_init_io(&s->io_audio, NULL, &sl6801_audio_ops, s,
                         "sl6801.audio", 0x1000);
   memory_region_add_subregion_overlap(system_memory, 0x40009000,
                                       &s->io_audio, 2);
   memory_region_init_io(&s->io_audio_cap, NULL, &sl6801_audio_cap_ops, s,
                         "sl6801.audio.cap", 0x1000);
   memory_region_add_subregion_overlap(system_memory, 0x40030000,
                                       &s->io_audio_cap, 2);
   memory_region_init_io(&s->io_audio_play, NULL, &sl6801_audio_play_ops, s,
                         "sl6801.audio.play", 0x1000);
   memory_region_add_subregion_overlap(system_memory, 0x40033000,
                                       &s->io_audio_play, 2);
   ```
3. Replace the `0x40092000` all-ones region with `sl6801_audio_dma_ops`
   (returns 0, stores writes, clears bit31).
4. Extend `0x40001000` from the LCD-only model to an **8-channel DMA**
   region; keep the LCD channel 1 semantics for compatibility. Audio
   channels complete immediately and set their done bit (and, if the
   firmware uses an IRQ, raise the corresponding NVIC line; the IRQ
   number is the next trace item).
5. Add `machine_add_audiodev_property(mc)` to the machine class and
   register the card in `sl6801_init()`.

---

## 6. What is proven, what is left for real sound

### Proven

- `/dev/audio0/1` registration and init functions.
- PCM format: 16-bit signed, 1/2 channels, rate code table, default 48k.
- `0x40009000` is a register block; the exact sample-rate/volume/enable
  offsets and the ready bit `0x40009114.1`.
- `0x40030000` is a 16-bit L/R **capture** window; `0x40033000` is a
  16-bit L/R **playback** window (4 KiB), used by the boot self-test.
- The boot self-test tone and the exact register sequence.
- `0x40092000` is programmed with `+0x10 |= 0xB0`, `+0x14 |= 3`; the
  current all-ones stub is unsafe.

### Remaining for real music playback

1. **Trace one actual playback** (alarm/music) and capture:
   - `audio_init`/`audio_config`/`audio_dma_config` write sequence;
   - the `0x40001000` DMA channel number, source, destination, length;
   - the codec FIFO address used as the DMA destination;
   - the NVIC IRQ number for DMA completion.
2. Model the `0x40001000` DMA controller (8 channels) and its IRQ.
   Without it the stream callback never runs.
3. Decide the real data port:
   - `0x40033000` (test tone) vs `0x40009400..0x400095FF` (codec RAM)
     vs a DMA destination in `0x40009000`.
4. PA/jack: hook the existing pinmux HLE to a `pa-enabled` property
   (no MMIO exists).
5. Optional: MP3/SBC decode is **not** needed in QEMU — the guest
   decoder produces PCM; the model only needs the PCM port.

### Estimate

| Task | Effort |
|---|---|
| `0x40009000` register + status model | 1 day |
| `0x40033000` sink + WAV/ALSA | 0.5 day |
| `0x40030000` capture stub/loopback | 0.5 day |
| `0x40001000` 8-channel DMA + IRQ | 1.5–2 days |
| playback trace and port confirmation | 0.5 day |
| PA/jack property hook | 0.5 day |
| total to first WAV tone | **2–3 days** |
| total to music playback | **4–5 days** |

---

## 7. Practical recipes

### 7.1. Get the boot test tone as WAV

Once the model from `audio-model.c` is inserted:

```bash
qemu-system-arm -M smartlink-sl6801,rom=...,flash=... \
  -audiodev wav,id=snd0,path=/tmp/sl6801-tone.wav \
  -display none -serial none
```

The boot self-test writes `0x40033000`; the model streams it to the WAV.
If only the `0x40009000` registers are modelled, the firmware still boots
and the tone is visible in `unimp.log`, but no file is produced.

### 7.2. Trace a playback attempt

Use `emulator/scripts/audio_play.gdb` with a running QEMU that has
`-d unimp` and `-gdb tcp::PORT`. It breaks on:

- `0xD7C290` (`audio_init`),
- `0xD7C61C` (`audio_config`),
- `0xD7B628` (`audio_dma_config`),
- `0xD7D5F4` (`audio_codec_init`),
- `0xD7E9A0` (DMA stream create),
- `0xD7FDDC` (`0x40092000` engine),
- `0xD66DB4` (audio driver init),
- `0xD66D40` (audio0 write).

Log `r0..r3`, `pc`, and for `0xD7FDDC` also the descriptor fields at
`0x81E140+0x88..0x94`.

For volume, use `emulator/scripts/audio_volume.gdb`: it logs
`FUN_00CFF0EC`, the RAM byte at `*(0x81CB5C)+0x7AB0`, the three context
values, the DSP gain call and the `dev_write` buffer.  For a raw PCM
snapshot use `emulator/scripts/audio_tap.gdb`; remember that a debugger
stops the guest, so the final GUI must use the model tap (§10).

### 7.3. Manual codec init from GDB

`emulator/scripts/audio_codec_call.gdb` calls `0xD7D5F5` with
`SP=0x0087F000` and a `bx lr` trampoline at `0x00400200`. This is useful
to force the codec register sequence without a playback trigger.

---

## 8. Open questions

1. Which DMA channel does `audio_dma_config` select (`0x40009008[28:24]`)
   for the normal music path, and what is its destination address?
2. Is `0x40009400..0x400095FF` a coefficient table or the real codec
   FIFO? A playback trace on writes there decides.
3. What is the NVIC IRQ number for `0x40001000` channel completion?
4. Does `0x40092000` have its own IRQ, and what are `+0x10/+0x14` bits?
5. Is the boot tone rate 48 kHz (750 Hz) or derived from
   `0x40020044`? The divider value was not observed in the boot path.

---

## 9. Volume

### 9.1. Where the value lives (P)

The volume buttons (`0x20` = vol+, `0x36` = vol−) enter
`FUN_00CFF0EC`.  The function keeps a small manager at **`0x0081BBA8`**:

| Offset | Type | Meaning |
|---:|---|---|
| `+0x28` | u8 | current context: `1` = main/music, `2` = BT, `3` = FM |
| `+0x2C` | u32 | main/music volume, **0..100** |
| `+0x30` | u32 | context 2 (BT) volume, **0..100** |
| `+0x38` | u32 | context 3 (FM) volume, **0..100** |

The context is selected from `FUN_00d46b60()` (returns `*0x0081CCE4`):

```
mode < 0x10        -> context 1 (previous value 1/0)
0x10..0x12         -> context 2 (BT)
0x31..0x32         -> context 3 (FM)
```

Both vol+ and vol− change the selected context by **5**, clamped to
**0..100**:

```c
if (key == 0x20) v = min(v + 5, 100);
if (key == 0x36) v = max(v - 5,   0);
```

There is no 1-step mode and no 0..N other than 0..100.

After the update, the function writes the **main context** value as one
byte into the open audio path object:

```c
audio_path = *(uint32_t *)0x0081CB5C;   /* NULL if player closed */
if (audio_path)
    *(uint8_t *)(audio_path + 0x7AB0) = (uint8_t)manager->main_volume;
```

Note the quirk: even when the selected context is BT or FM, the DSP
receives `manager->main_volume` (`+0x2C`), not the selected `+0x30/+0x38`
value.  The BT/FM values are kept for their own paths but do not change
the byte at `audio_path+0x7AB0`.

So the source of truth for the **currently playing** volume is:

```
*(uint8_t *)(*(uint32_t *)0x0081CB5C + 0x7AB0)   /* 0..100 */
```

The three context values remain in `0x0081BBA8+0x2C/+0x30/+0x38`.
`0x0081CB5C` is also referenced by the audio path code at `0xD16D78`,
`0xD16E18`, `0xD17034`..`0xD1708C`, `0xD17474`, `0xD17514`.. — it is the
single global pointer to the media audio object.

### 9.2. NV key (P/S)

The NV key is the string **`audio_volume`** at `0xCDB512`; its config id
is **`0x18`** in `FUN_00d46d70` / `FUN_00d46f18`.

- `FUN_00d46f18(0x18, ...)` reads **4 bytes** through
  `FUN_00d6d464("audio_volume", dst, 4)` (**P**).
- The 4-byte blob matches the `audio_volume = 4 values` note in
  `step-6.md` (e.g. `100,75,75,100`).  The exact mapping of the four
  bytes to the three contexts (and a fourth default) is **S** — it needs
  one NV read trace or a UI set/readback test.
- Defaults are programmed by `FUN_00d47224` (20 keys), which calls
  `FUN_00d6d48c` for each key.

### 9.3. Does it program an MMIO register? (P)

**No.**  The volume is applied in **software**:

`FUN_00d17054`:

```c
audio_path = *(uint32_t *)0x0081CB5C;
volume     = *(uint8_t *)(audio_path + 0x7AB0);   /* 0..100 */
codec      = *(uint32_t *)(audio_path + 0x7AB4);  /* decoder/DSP handle */
FUN_00d68a9c(codec, volume, pcm, len);            /* software gain/DSP */
dev_write(*(uint32_t *)(audio_path + 0x7A88),      /* /dev/audio0 fd */
          pcm, len, 0);
```

`FUN_00d68a9c` is a float DSP/resampler (`0xD68A9C`); it scales the PCM
samples with the 0..100 value and only then hands them to
`/dev/audio0`.  The codec's 9-bit hardware volume registers
`0x40009138/58/78` are set by `audio_config` from the codec state field
`+0x7C`, which `FUN_00d7E748` initialises to **`0x1FF` (maximum)** and
the volume-key path does **not** update.

Consequences:

- **Do not mirror the UI volume from `0x40009138`** — that register is
  fixed at maximum in the stock firmware.
- The correct mirror is the guest RAM byte above.
- Because it is a plain RAM write, QEMU cannot snoop it with an MMIO
  handler.  Expose a **QOM getter** that reads guest memory, e.g.:

  ```c
  static void sl6801_get_audio_volume(Object *obj, Visitor *v, ...)
  {
      SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
      uint32_t base = 0, vol = 0;
      address_space_read(&address_space_memory, 0x0081CB5C,
                         MEMTXATTRS_UNSPECIFIED, &base, 4);
      if (base) {
          address_space_read(&address_space_memory, base + 0x7AB0,
                             MEMTXATTRS_UNSPECIFIED, &vol, 1);
      }
      vol = MIN(vol, 100);
      visit_type_uint32(v, name, &vol, errp);
  }
  ```

  A QOM **setter** should write the same byte (and optionally
  `0x81BBA8+0x2C`) so the GUI can change volume without injecting keys.
  Range check: `0..100`, round to a multiple of 5 if the firmware UI must
  stay consistent.

- If the player object is not open, `*0x81CB5C == 0`; fall back to
  `0x81BBA8+0x2C`.

### 9.4. Can the firmware read it back?

Yes, but only internally: the playback path itself reads
`[audio_path+0x7AB0]` at `0xD17066` and passes it to the DSP.  There is
no read-back MMIO register and no getter in the UI protocol.  For the
emulator, reading the RAM byte is sufficient; no extra firmware
cooperation is needed.

### 9.5. Summary for the GUI

| Question | Answer |
|---|---|
| source of truth | `*(u8 *)(*(u32 *)0x81CB5C + 0x7AB0)` |
| range / step | 0..100 / 5 |
| contexts | `0x81BBA8+0x28` mode, `+0x2C` main, `+0x30` BT, `+0x38` FM |
| NV key | `audio_volume` (`0xCDB512`), config id `0x18`, 4 bytes |
| MMIO register | **none**; software DSP gain before `dev_write` |
| codec hardware volume | `0x40009138/58/78`, fixed at `0x1FF` |
| QOM mirror | read/write guest RAM byte; no MMIO hook needed |
| firmware keys | VOL+ = KADC raw `0x0200`, VOL− = raw `0x0300`, release `0x0FFF` (or `0x0F00` with SD card-detect asserted; the `0x20`/`0x36` values are keycodes) |
| GUI slider | writes QOM `audio-volume`, then reconciles `0x81BBA8+0x2C` with VOL key pulses (5-step grid) |

When the media path is closed (`*0x81CB5C == 0`) the QOM getter has no
player byte to read, so `runner.audio_volume_state` reads the manager
`0x81BBA8+0x2C` directly.  That is what makes the firmware OSD and the
Input Console VOL buttons move the Hardware Bay slider on the home
screen, not only during playback.  See
[input-audio-map.md §1.4](input-audio-map.md#14-эмулятор-vol--vol--и-osd)
for the raw KADC windows and the exact injection path.

---

## 10. PCM tap for the spectrum analyzer

### 10.1. What is available at which stage

There are three different "PCM" locations, and they are not the same:

| Stage | Address / object | Format | Stable? | Use |
|---|---|---|---|---|
| boot/test wave RAM | `0x40033000..0x40033FFF` | S16 L/R, 1024 frames | **P**, fixed | test tone only |
| decoded PCM ring | `*(u32*)0x81CB5C + 0x260`, size `0x7800` | S16 L/R | **S/P** (object lives while player is open) | best guest-RAM tap |
| decoded PCM passed to DSP | caller buffer of `FUN_00d17054` (`r1`, `r2`) | S16 L/R | dynamic pointer | pre-gain tap, needs a hook |
| `/dev/audio0` write | `dev_write(fd, buf, len)`, `fd = audio_path+0x7A88` | S16 L/R | dynamic pointer | post-gain |
| stream DMA ring | created by `FUN_00d7e9a0`; source pointer in the stream object `0x81DCBC + ch*0x10` | S16 L/R | dynamic (heap) | post-gain |
| codec/DMA destination | `0x40001000 + ch*0x40` / codec `0x40009000` | S16 L/R | needs a playback trace (U) | final hardware |

**There is no static physical address for normal music PCM**, but there
is a semi-stable object pointer.  The decoder allocates its own buffers:
`FUN_00d1726c` allocates `0x7AC8` bytes for the audio path object and a
`0x7800`-byte sample/bitstream area at `+0x260`; the PCM buffer passed
to `FUN_00d17054` is inside that object.  A static `pmemsave` of one
fixed address is not enough for music, but dereferencing `0x81CB5C`
gives the current object (see §10.1.1).

### 10.1.1. Guest-RAM PCM ring (the one exception)

There is one semi-stable guest pointer: the **audio path object**.

```
0x0081CB5C        u32   pointer to the audio path object (0 while closed)
  + 0x000                 ...
  + 0x260          ...   PCM / sample ring, 0x7800 bytes
  + 0x7A60..+0x7A84      stream metadata (sample rate, size, header)
  + 0x7A7C         u32   current payload length, <= 0x7800
  + 0x7A7A         u16   container magic (0x6463 / 0x7762)
  + 0x7A88         u32   /dev/audio0 fd
  + 0x7AB0         u8    volume 0..100
  + 0x7AB4         u32   DSP/decoder handle
```

The playback pump `FUN_00d17090` reads chunks from
`audio_path + 0x260 + offset` and calls
`FUN_00d17054(audio_path, chunk, len)`; that function applies the
software volume, then calls `dev_write(fd, chunk, len, 0)`.  So for a
**normal playback** the decoded PCM is in `audio_path+0x260` and the
current chunk length is bounded by `*(u32*)(audio_path+0x7A7C)`.

Limitations:

- the object is heap-allocated and moves between player sessions; always
  dereference `0x81CB5C` first and check for 0;
- the ring is filled by the decoder in chunks, so a whole-`0x7800`
  snapshot may contain stale samples at the edges; use the last
  `0x7A7C` bytes or the chunk length captured at `0xD17054`;
- the sample rate is the u16 at `audio_path+0x7A74` (used as
  `FUN_00d68a68(0, rate, 2, 2)`), not necessarily `0x40009200[11:8]`;
- still **post-guest-volume** if you read after the DSP; the DSP call at
  `0xD17054` receives the pre-gain chunk, so a debugger/callback there is
  the only true pre-gain tap.

For a 30 fps GUI, prefer the model tap (§10.2); the guest ring above is
a useful fallback and a way to verify the model.

### 10.2. Recommended tap

Put the tap in the **audio model**, not in guest RAM:

1. Whenever the model converts a write/DMA block into host PCM, copy the
   same bytes into a **tap ring** in `Sl6801AudioState`, *before*
   `AUD_set_volume_out` / host mute.
2. Expose the tap as a RAM `MemoryRegion` (so the existing GUI
   `pmemsave` path can read it) plus a head counter:

```
tap region:  0x50010000, size 0x8000 (32 KiB = 8192 stereo frames)
tap format:  S16_LE, 2 channels, interleaved L,R (4 bytes/frame)
tap rate:    guest rate (48 kHz default; 44.1 kHz when code 8)
head:        QOM uint32 "audio-tap-head", monotonically increasing frame index
```

The GUI reads `0x8000` bytes with `pmemsave` and `audio-tap-head`, then
unwraps the ring; it works while `-audiodev none` is used or the host
volume is muted.

If the model is not yet inserted, the only thing that can be read is the
boot/test window `0x40033000` (the self-test sine) and the fixed
`0x40030000` capture page (silence/loopback).  That is not enough for
music.

### 10.3. To tap *before guest volume*

The stock volume is software (`FUN_00d68a9c`) and happens before
`dev_write`, so any model-level tap (DMA/FIFO) is already **post-guest
volume**.  If the GUI needs pre-gain samples (e.g. a constant-level
spectrum independent of the volume setting), there are two options:

1. **Firmware hook (recommended for a true pre-gain tap):** add a small
   GDB/emulation hook at `0xD17054` entry and copy `r1`/`r2` (the
   decoded PCM) into the tap ring.  This is a debug path; it stops the
   guest at every block and is not suitable for 30 fps UI.
2. **Compensate in the GUI:** read the current volume byte
   (`0x81CB5C+0x7AB0`) and scale the FFT magnitudes by
   `100 / max(volume, 1)`.  This is exact for a linear DSP gain and
   needs no firmware hook.

For a production GUI, option 2 is enough.  The analyzer then shows the
post-gain signal unless it compensates; the host mute/volume never
affects it because the tap is taken before `AUD_write`.

### 10.4. Format confirmation

- **S16_LE**, signed 16-bit little-endian.
- **2 channels** for the test tone and for normal stereo playback;
  mono files are expanded to stereo by the driver (`audio_path+0x74`
  mono flag in `FUN_00d66ef0`).
- **Interleaved L,R**: 4 bytes per frame; `L` at `+0`, `R` at `+2`
  (proven in the `0x40033000` dump and in `FUN_00d827d0`).
- **Rate**: `0x40009200[11:8]` (playback), default code 7 = 48000;
  44100 is code 8.  The boot test tone is consistent with 48 kHz
  (~750 Hz), but the test path's own divider is not traced, so the tone
  rate is **S**.
- Frame count for `dev_write` is
  `bytes / (bytes_per_sample * channels)`; with 16-bit stereo that is
  `bytes / 4`.

### 10.5. QOM / QMP sketch

```c
/* getter, reads guest RAM, never blocks the vCPU */
object_class_property_add(oc, "audio-volume", "uint32", get, set, ...);
object_class_property_add(oc, "audio-tap-head", "uint32", get_head, NULL, ...);
```

```json
{"execute":"qom-get",
 "arguments":{"path":"/machine","property":"audio-volume"}}
{"execute":"pmemsave",
 "arguments":{"val":1343094784,"size":32768,
              "filename":"/tmp/pcm-tap.bin"}}
```

(`0x50010000` = 1342504960; adjust to the actual chosen address and make
sure it does not collide with the framebuffer at `0x50000000`, size
`0x8000`.)

### 10.6. Summary for the GUI

| Question | Answer |
|---|---|
| fixed PCM address for music? | **No**; decoder/stream buffers are dynamic |
| fixed address for boot tone? | `0x40033000`, 4 KiB, S16 L/R |
| best tap point | model's PCM sink, before `AUD_write`/host mute |
| format | S16_LE, 2ch, interleaved, 4 bytes/frame |
| rate | `0x40009200[11:8]`, default 48000 |
| read without disturbing guest | RAM region + `pmemsave`, or QOM getter |
| pre-gain tap | only with a `0xD17054` hook, or compensate by volume |

---

## 11. Ghidra renames from the MP3 investigation (2026-11-12)

Renamed in the `smartlink_xip` project (`firm.bin`) and saved:

| Address | Name | Meaning |
|---|---|---|
| `0x00D02564` | `app_state_get_time` | `*(u32*)(0x81BBF0+4)`, current time |
| `0x00D0258C` | `app_state_get_duration` | `*(u32*)(0x81BBF0+8)`, total time |
| `0x00D0254C` | `app_state_reset_speed` | clears `+0xC` |
| `0x00D0C538` | `page4_draw_time` | formats `MM:SS` from state |
| `0x00D0C5EC` | `page4_draw_duration` | formats total time |
| `0x00D0C6A0` | `page4_draw_progress` | time + progress bar |
| `0x00D0C2C8` | `page4_draw_title` | sets the track title text |
| `0x00D0C15C` | `page4_draw_track_count` | `index+1 / total` |
| `0x00D0C200` | `page4_draw_album_art` | loads cover for current index |
| `0x00D0C3A0` | `page4_draw_play_state` | play/pause icon |
| `0x00D0C408` | `page4_draw_loop_mode` | loop mode icon |
| `0x00D7E9A0` | `audio_stream_dma_open` | configures a generic DMA channel |
| `0x00D7F1F4` | `audio_stream_open_playback` | playback stream descriptor |
| `0x00D7F25C` | `audio_stream_open_capture` | capture stream descriptor |
| `0x00D6505C` | `audio_device_start` | starts the low-level audio engine |
| `0x00D7FDDC` | `audio_engine_config` | programs `0x40092000` |
| `0x00D827D0` | `audio_capture_read` | reads `0x40030000` stereo S16 |
| `0x00D6A770` | `media_task_is_busy` | mutex try-lock (returns busy) |
| `0x00D6A784` | `media_task_unlock` | mutex unlock |
| `0x00D6AFDC` | `media_task_set_children_state` | loops child nodes |
| `0x00D6AFA8` | `media_task_children_cmd` | dispatches command to children |

The stock plugin (`OGhidraMCP`) only renames inside a Ghidra transaction and
has no save endpoint, so the first batch was saved manually (Ctrl+S in the
CodeBrowser). The fork at `tools/oghidra-mcp/OGhidra` (branch
`feat/create-function-save-program`, remote
`https://github.com/anton-veretenenko/OGhidra`) adds `POST /create_function`
and `POST /save_program`; `save_program` retries for up to 3 s because
`CreateFunctionCmd` schedules an Auto Analysis task and the first save attempt
fails with `Unable to lock due to active transaction`.

Verified 2026-11-15 10:38 after a Ghidra restart: `create_function` at
`0x0080cc6e` started Auto Analysis (0.86 s), the immediate `save_program`
waited it out and returned success, and the program database got a new
version (`idata/00/~00000000.db/db.200.gbf`). The run left one harmless
placeholder function, `FUN_0080cc6e` (undefined code between
`FUN_0080cc4c` and `FUN_0080cd1c`).
