# esp32arc roadmap

Proposed work in priority order. See [Development](README.md#development) for the current project.

1. **Measure A3020 headroom beyond Lander.** Replay a repeatable game or demo
   with display and sound activity alongside the [Lander
   baseline](docs/optimization-status-2026-11-06.md). Record frame-time
   percentiles, late frames and audio underruns on the Tab5. Use the same trace
   on the A440 as a control before considering an ARM2 cache change.

2. **Exercise an 8-bit desktop and the physical controls.** Run a 256-colour
   RISC OS 3 desktop with a palette test, drag a Filer window using BLE and USB
   mice, type with the Tab5 Keyboard and play a BASIC `SOUND` through the
   speaker. Save a host image and a Tab5 LCD capture at the same palette
   checkpoint.

3. **Define the guest clock behavior.** Use the PCF8583 path in
   `components/archimedes/cmos.c` to check what RISC OS sees when it sets the
   clock, when the board synchronizes later, and across a warm reset and year
   rollover. Choose a guest setting policy and verify it first in the host I²C
   path.
