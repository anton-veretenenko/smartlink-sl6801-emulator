# AI-first reverse engineering

## The problem

There is no datasheet, SDK or register map for the SL6801. The mask ROM is
the only authoritative code, and the stock image is a single XIP monolith
with UI, media and Bluetooth interleaved.

## The loop

1. **Hypothesis** — a string, xref, table or behaviour suggests a function.
2. **MCP query** — decompile, disassemble, xrefs, call graph, data types.
3. **Experiment** — patch the emulator model or the port firmware.
4. **Observation** — screenshot, audio capture, logs, device test.
5. **Documentation** — address, evidence, open questions.

## Tooling

- Ghidra 12.2.
- Forked **OGhidraMCP** HTTP server:
  `/disassemble`, `/decompile_function`, `/create_function`,
  `/create_data`, `/undefine`, `/create_label`, `/variables`,
  `/data_types`, `/set_comment`, `/basic_blocks`, `/call_graph`,
  `/search_bytes`, `/bookmark`, `/batch`, `/undo`, `/redo`,
  `/save_program`.
- Safety rules: destructive operations require `confirm=true`, a reason and
  concrete evidence and a written reason, recorded in the analysis notes.
- The analysis is **AI-assisted**: every claim is checked against the dump,
  the emulator or the device.

## Artifacts in the development repository

- `step-*.md` — chronological RE notes.
- `emulator/docs/mp3-playback-plan.md` — audio/DMA path.
- `bluetooth.md` — vendor host stack, inquiry, PSMP.
- `hardware/hardware.md` — hardware map with evidence levels.

## Forks

- <https://github.com/anton-veretenenko/smartlink_flash>
- <https://github.com/anton-veretenenko/OGhidra>
