# Asset-free hardware-strict probes

Build each C source as a standalone libctru 2.7.1 `.3dsx` (for example, put it in
the devkitPro 3DS application template in place of its `main.c`). Start a fresh
emulator for each arm; use a writable disposable SD image and enable guest
`svcOutputDebugString` logging (`Debug.Emulated:Debug`). These probes report to
that log, not the display. Set environment variables in the emulator process,
not in the guest. Do **not** run the raw GSP or the dummy DSP probes on hardware.

| Probe | Strict case | Control |
|---|---|---|
| `sd_open_limit.c` | `AZAHAR_STRICT_SD_OPEN_LIMIT=3`: expect `PASS strict (9)`, three rejections (two `0x0802`, one `0x0803`), and recovery after explicit file close and after session destruction | Unset: `PASS unset (0)`, no cap warnings |
| `apt_script.c` | `AZAHAR_STRICT_APT_SCRIPT=1000,2500,4000`, HLE DSP: expect DSP sleep, APT sleep, DSP wake, APT wake, then HOME rejected and `PASS script`. Shell closed at sleep, open at wake. | Same HLE DSP, variable unset: `PASS unset` and no hook or notification lines |
| `gx_ring.c` | `AZAHAR_STRICT_GX_RING=1`: stopped shared ring count 15 is silent; 16 and 33 each warn once. `PASS (0)` and unchanged header. | Unset: same guest result, no strict warnings |
| `pmu.c` | `AZAHAR_STRICT_PMU=1`: `PASS r0=F8C007F4 r1=2 r2=2` and a strict warning for SVC `0x3E` | Unset: `PASS r0=12345678 r1=2 r2=2` and only the original unimplemented-SVC log |

The GSP probe stimulates a shared-memory *diagnostic*, not an application GX
software queue overflow. The PMU result is the generic [documented SVC stub
result](https://www.3dbrew.org/wiki/SVC), not a hardware PMU measurement.
