/*
 * audio_tap.gdb -- PCM tap inspection.
 *
 * This is a debug helper, not a 30 fps tap.  It dumps:
 *   - the boot/test playback window 0x40033000 (S16 L/R);
 *   - the capture window 0x40030000 (S16 L/R);
 *   - the decoded PCM buffer passed to FUN_00d17054 (pre-DSP, pre-gain);
 *   - the audio path object and its bitstream ring at +0x260.
 *
 * In the final emulator, use the model's tap RAM region (see
 * docs/audio.md §10) instead: a debugger stops the guest and cannot feed
 * a spectrum analyzer at 30 fps.
 *
 * Usage:
 *   sed -e 's/:12345/:PORT/' emulator/scripts/audio_tap.gdb > /tmp/t.gdb
 *   arm-none-eabi-gdb -q -batch -x /tmp/t.gdb
 */

set pagination off
set confirm off
set architecture arm
set remotetimeout 10
target remote :12345

/* Decoded PCM before DSP volume and before dev_write.
 * r0=audio_path, r1=PCM buffer, r2=length bytes.
 */
hbreak *0xd17054
commands
  printf "PCM pre-DSP obj=%08x buf=%08x len=%08x vol=%u\n", \
         $r0, $r1, $r2, \
         *(unsigned char*)(*(unsigned int*)0x0081CB5C + 0x7ab0)
  printf "  first 16 stereo frames (S16 L/R):\n"
  x/64hd $r1
  continue
end

/* audio0 write op: r1=buf, r2=len */
hbreak *0xd66d40
commands
  printf "PCM audio0_write h=%08x buf=%08x len=%08x\n", $r0, $r1, $r2
  x/64hd $r1
  continue
end

/* After boot: dump the static test windows once. */
hbreak *0x00cfb2d0
commands
  printf "boot checkpoint: 0x40033000 (playback wave RAM)\n"
  x/64hd 0x40033000
  printf "boot checkpoint: 0x40030000 (capture window)\n"
  x/64hd 0x40030000
  printf "audio path pointer = %08x\n", *(unsigned int*)0x0081CB5C
  continue
end

continue
