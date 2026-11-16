/*
 * audio_boot.gdb -- boot-time audio trace for the SmartLink SL1 SmartLink
 * emulator.  Usage:
 *
 *   arm-none-eabi-gdb -q -batch -x emulator/scripts/audio_boot.gdb
 *
 * The port is 12345 (the repo default).  If QEMU uses another port:
 *
 *   sed -e 's/:12345/:PORT/' emulator/scripts/audio_boot.gdb > /tmp/a.gdb
 *
 * Start QEMU with a unique GUI_RUN_DIR and:
 *   ... -S -gdb tcp:127.0.0.1:12345 -d unimp -D /tmp/sl6801-unimp.log
 *
 * What it proves:
 *   - /dev/audio0/1 driver init order;
 *   - the exact 0x40009000 field writes at boot;
 *   - that audio_init/audio_config/audio_dma_config are NOT touched at
 *     boot (they belong to the playback/record open path).
 */

set pagination off
set confirm off
set architecture arm
set remotetimeout 10
target remote :12345

hbreak *0xd66db4
commands
  printf "HIT audio_drv_init pc=%08x r0=%08x r1=%08x\n", $pc, $r0, $r1
  continue
end

hbreak *0xd7e748
commands
  printf "HIT audio_global_init pc=%08x\n", $pc
  continue
end

hbreak *0xd7f87c
commands
  printf "HIT audio1_dev_init pc=%08x\n", $pc
  continue
end

hbreak *0xd7ad88
commands
  printf "HIT audio_alarm_init pc=%08x\n", $pc
  continue
end

hbreak *0xd7bda8
commands
  printf "HIT audio_clk_init pc=%08x\n", $pc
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

hbreak *0xd7b628
commands
  printf "HIT audio_dma_config pc=%08x\n", $pc
  continue
end

hbreak *0xd7d5f4
commands
  printf "HIT audio_codec_init pc=%08x\n", $pc
  continue
end

/* FUN_00d7b588(reg, mask, value): the hardware field writer. */
hbreak *0xd7b588
commands
  printf "FIELD pc=%08x base=%08x mask=%08x val=%08x\n", $pc, $r0, $r1, $r2
  continue
end

continue
