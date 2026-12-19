# esp32arc roadmap

Proposed work in priority order. See [Development](README.md#development) for the current project.

1. **Measure A3020 headroom beyond Lander.** Done (2026-12-19) on the Tab5:
   replayed *SWIV* (320×256 4-bpp scrolling + Tracker music) alongside the
   Lander baseline (320×256 8-bpp + sound) on both A3020 and A440 control
   (25 s throughput + 3×200-frame cycle captures, zero audio underruns):
   - A3020 Lander: 49.985 fps (99.97%), mean 18.28 ms (15.03–25.84 ms), 6.58M cycles/frame
   - A440 Lander: 50.045 fps (100.09%), mean 11.44 ms (7.03–16.24 ms), 4.12M cycles/frame
   - A3020 SWIV: 49.968 fps (99.94%), mean 16.68 ms (7.87–22.37 ms), 6.01M cycles/frame
   - A440 SWIV: 50.015 fps (100.03%), mean 12.18 ms (7.96–16.05 ms), 4.38M cycles/frame
   Both workloads hold ~100% of 50 Hz on A3020 with 1.7–3.3 ms mean headroom
   inside the 20 ms budget (no ARM2 cache change needed).

2. **Exercise an 8-bit desktop and the physical controls.** Partially done
   (2026-12-19): verified 256-colour RISC OS 3.11 Mode 28 (640×480 8 bpp)
   desktop with `ADFS::0.$` open, BASIC `SOUND`, and Tab5 LCD capture. Left:
   hands-on physical BLE/USB mouse drag, Tab5 Keyboard typing, and audible
   speaker check.

3. **Define the guest clock behavior.** Done (2026-12-19) in
   `components/archimedes/cmos.c`: defaults to host wall clock (auto-syncing
   CMOS `C0`/`C1` if NTP jumps the host year after boot while preserving the
   RISC OS 3 checksum); once the guest writes PCF8583 clock registers
   `01`-`06`, switches to guest-set mode advancing by emulated frames (20 ms),
   immune to host NTP jumps, handling control bit 7 stop/resume, leap years,
   year/century rollover, and persisting across warm resets (`arc_reset()`).
   Verified via host I²C tests and RISC OS 3.11.
