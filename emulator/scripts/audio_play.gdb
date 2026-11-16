/*
 * audio_play.gdb -- playback-path probe.
 *
 * Use this when a real playback is triggered (alarm tone, music player,
 * or a manual pcm_open call).  It logs:
 *   - codec init / config / DMA route;
 *   - the generic DMA stream setup (0x40001000 channel);
 *   - the low-level 0x40092000 descriptor at 0x81E140;
 *   - the PCM buffer passed to FUN_00d68a9c / dev_write (r1/r2);
 *   - the 0x40009000 field writes.
 *
 * Usage:
 *   sed -e 's/:12345/:PORT/' emulator/scripts/audio_play.gdb > /tmp/p.gdb
 *   arm-none-eabi-gdb -q -batch -x /tmp/p.gdb
 */

set pagination off
set confirm off
set architecture arm
set remotetimeout 10
target remote :12345

hbreak *0xd7d5f4
commands
  printf "HIT audio_codec_init pc=%08x\n", $pc
  continue
end

hbreak *0xd7c290
commands
  printf "HIT audio_init pc=%08x\n", $pc
  continue
end

hbreak *0xd7c61c
commands
  printf "HIT audio_config pc=%08x\n", $pc
  continue
end

hbreak *0xd7d760
commands
  printf "HIT audio_start pc=%08x\n", $pc
  continue
end

/* audio_dma_config: log the DMA route field at 0x40009008[28:24] */
hbreak *0xd7b628
commands
  printf "HIT audio_dma_config pc=%08x state=%08x route=%08x\n", \
         $pc, *(unsigned int*)0x0081DCB8, *(unsigned int*)0x40009008
  continue
end

/* generic stream DMA create: channel = (short)r3 */
hbreak *0xd7e9a0
commands
  printf "HIT stream_create pc=%08x cfg=%08x r1=%08x r2=%08x\n", \
         $pc, $r0, $r1, $r2
  continue
end

/* low-level 0x40092000 engine: dump descriptor fields */
hbreak *0xd7fddc
commands
  printf "HIT dma92000 pc=%08x arg=%08x\n", $pc, $r0
  printf "  desc[0x88]=%08x [0x8c]=%08x [0x90]=%08x [0x94]=%08x\n", \
         *(unsigned int*)0x0081E1C8, *(unsigned int*)0x0081E1CC, \
         *(unsigned int*)0x0081E1D0, *(unsigned int*)0x0081E1D4
  continue
end

/* audio0 write op: r0=handle, r1=buf, r2=len */
hbreak *0xd66d40
commands
  printf "HIT audio0_write pc=%08x h=%08x buf=%08x len=%08x\n", \
         $pc, $r0, $r1, $r2
  continue
end

/* FUN_00d17054: decoded PCM before DSP volume and before dev_write.
 * r0=audio_path, r1=PCM buffer, r2=length bytes, r3=?
 */
hbreak *0xd17054
commands
  printf "HIT pcm_before_dsp pc=%08x obj=%08x buf=%08x len=%08x\n", \
         $pc, $r0, $r1, $r2
  printf "  volume=%u rate?\n", *(unsigned char*)(*(unsigned int*)0x0081CB5C + 0x7ab0)
  continue
end

/* FUN_00d68a9c: DSP gain; r1 holds the 0..100 volume value.
 * r0=codec handle, r1=volume, r2=PCM buffer, r3=length.
 */
hbreak *0xd68a9c
commands
  printf "HIT dsp_gain pc=%08x codec=%08x vol=%u buf=%08x len=%08x\n", \
         $pc, $r0, ($r1 & 0xffff), $r2, $r3
  continue
end

/* Hardware field writer, to see which codec registers the path touches. */
hbreak *0xd7b588
commands
  printf "FIELD pc=%08x base=%08x mask=%08x val=%08x\n", $pc, $r0, $r1, $r2
  continue
end

continue
