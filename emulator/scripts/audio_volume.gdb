/*
 * audio_volume.gdb -- volume-path probe.
 *
 * Logs:
 *   - the volume manager update (FUN_00CFF0EC, 0..100 step 5);
 *   - the RAM byte at *(0x81CB5C)+0x7AB0;
 *   - the three context values at 0x81BBA8+0x2C/+0x30/+0x38;
 *   - the software DSP gain call (FUN_00d68A9C) and the dev_write buffer.
 *
 * Usage:
 *   sed -e 's/:12345/:PORT/' emulator/scripts/audio_volume.gdb > /tmp/v.gdb
 *   arm-none-eabi-gdb -q -batch -x /tmp/v.gdb
 *
 * Then press vol+/vol- (ADC raw 500/800/1500) or call FUN_00CFF0EC.
 */

set pagination off
set confirm off
set architecture arm
set remotetimeout 10
target remote :12345

hbreak *0xcff0ec
commands
  printf "HIT vol_key pc=%08x key=%02x\n", $pc, $r0
  printf "  manager[0x28]=%u main=%u bt=%u fm=%u\n", \
         *(unsigned char*)0x0081BBD0, *(unsigned int*)0x0081BBD4, \
         *(unsigned int*)0x0081BBD8, *(unsigned int*)0x0081BBE0
  continue
end

hbreak *0xd17548
commands
  printf "HIT vol_set pc=%08x vol=%u path=%08x\n", \
         $pc, $r0, *(unsigned int*)0x0081CB5C
  continue
end

hbreak *0xd17054
commands
  printf "HIT pcm_write pc=%08x obj=%08x buf=%08x len=%08x\n", \
         $pc, $r0, $r1, $r2
  printf "  path=%08x vol=%u\n", *(unsigned int*)0x0081CB5C, \
         *(unsigned char*)(*(unsigned int*)0x0081CB5C + 0x7ab0)
  continue
end

hbreak *0xd68a9c
commands
  printf "HIT dsp_gain pc=%08x codec=%08x vol=%u buf=%08x len=%08x\n", \
         $pc, $r0, ($r1 & 0xffff), $r2, $r3
  continue
end

hbreak *0xd65496
commands
  printf "HIT dev_write pc=%08x fd=%08x\n", $pc, $r0
  continue
end

continue
