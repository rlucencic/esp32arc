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

3. **Define the guest clock behavior.** Done (2026-12-19) in
   `components/archimedes/cmos.c`: defaults to host wall clock (auto-syncing
   CMOS `C0`/`C1` if NTP jumps the host year after boot while preserving the
   RISC OS 3 checksum); once the guest writes PCF8583 clock registers
   `01`-`06`, switches to guest-set mode advancing by emulated frames (20 ms),
   immune to host NTP jumps, handling control bit 7 stop/resume, leap years,
   year/century rollover, and persisting across warm resets (`arc_reset()`).
   Verified via host I²C tests and RISC OS 3.11.
