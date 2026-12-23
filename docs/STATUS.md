# Status — Looney Tunes: Back in Action (SLES-51794)

- **Target:** PS2 EU (`SLES-51794`), Boot-ELF: `SLES_517.94`
- **Phase:** `main-menu-verified` (**FMVs 60 FPS**; **Memory Card Slot 1 pre-formatted + save/reload verified**; **3D Main Menu clean with 0 vertex explosions**, ~3.6× faster at `24–27 guest_vps`)

## Completed (Cycles 38–46)
- **Cycles 38–45**: DMAC/IPU/Scratchpad fast-paths, `thbase` alarms, FFmpeg `sceMpeg` HLE (60 FPS artifact-free FMVs), `kMpegProgramEnd` multi-video transition, 5 missing vtable entry points, `$vf0` write protection, GS 2048px span rejection.
- **Cycle 46 (Memory Card Save/Reload, Vertex Explosions & 3D Performance RESOLVED)**:
  - **Memory Card Pre-Format (`ps2xIOP/src/emulator/core/iop_sio2.cpp`)**: Auto-formats new/blank 8 MB `.ps2` images as Sony PS2 MCFS 1.2.0.0 with bit-exact Sony ECC (verified against real `MCMAN.IRX`).
  - **Memory Card Save/Reload (`ps2xIOP/src/emulator/iop_emulator_const.h`)**: Raised `kMaxCallInstructions` `2M -> 32M` so `MCMAN.IRX` no longer aborts mid-write on `PS2.ICO` (44 KB); full save (`icon.sys`, `PS2.ICO`, `BESLES-51794LTBIA`) + `"Caricamento completato."` reload verified.
  - **Vertex Explosions (`ps2_vu1_upper.cpp`, `ps2_vu1_core.cpp`)**: Fixed `MAX`/`MINI`/`MAXbc`/`MINIbc`/`ABS`/`LOI` to compare/preserve raw 32-bit sign-magnitude bits without flushing denormal `1` flags (`MFIR`/`FCAND`/strip-restart -> `ADC=0x8000`). Main menu (ACME tower, studio lot, film canisters, Daffy Duck) renders cleanly (`0` errors).
  - **VU1/VIF1 Performance (`ps2_vu1_core.cpp`, `ps2_vu1_upper.cpp`, `ps2_vif1_interpreter.cpp`)**: Removed 64 KB `m_xgkick` memset, added O(1) cycle-bucketed pipeline ring, bulk `XGKICK` flush, per-pair FMAC flag liveness, inlined SSE/SSE2 fast paths, `MPG` `memcmp`, and VIF1 `unpackPlain`. VU1 improved `338 -> 61 ns/step` (5.5×); 3D frontend rose `6.8 -> 24–27 guest_vps` (now saturating software GS thread at 99.8%).

## Next Open Blockers
1. **Software GS Rasterizer Bottleneck (`gs-thread` 99.8% busy at `~25 guest_vps`)**:
   Further 3D speedup beyond ~25 FPS requires GS rasterizer optimization or hardware/GPU GS backend.
2. **In-Game Gameplay & Controls Triage**:
   Verify entering actual 3D gameplay from the `A/B/C` save slot menu, character rendering, audio, and controller input.

## Agent Notes (Speedup)
- **Modified PS2Recomp files**: `iop_sio2.cpp`, `iop_emulator_const.h`, `ps2_vu1.h`, `ps2_vu1_core.cpp`, `ps2_vu1_upper.cpp`, `ps2_vif1_interpreter.cpp`, `gs_cpu_backend.cpp`, `vu_translation_helpers.cpp`, `MPEG.cpp`, `ps2_stubs.h`, `ps2_runtime_macros.h`, `ps2_runtime.cpp`, `ps2_ipu.*`, `ps2_memory.*`, `ps2_iop_host.cpp`, `EeScheduler.cpp`, `iop_kernel.*`, `iop_emulator.cpp`.
- **Build**: `cmd /c "call `"C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat`" >nul 2>&1 && `"C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe`" --build build --target ltbia_recomp > logs\build.log 2>&1"`
- **Note**: Avoid editing `ps2_vu1.h` (triggers 12-min rebuild of `generated/`); keep VU1 changes `.cpp`-local (~15–30s build).
