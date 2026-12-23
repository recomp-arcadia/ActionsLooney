# Status — Looney Tunes: Back in Action (SLES-51794)

- **Target:** PS2 EU (`SLES-51794`), Boot-ELF: `SLES_517.94`
- **Phase:** `boot-triage` (**Intro FMVs locked 60.0 fps / 0 underruns / artifact-free** via FFmpeg `sceMpeg` HLE + Rogue Galaxy `0046`/`0048`/`0049` runtime patches; **Memory Card Slot 1 detected (`type=2`)**)

## Completed (Cycles 38–43)
- **Cycle 38–41**: DMAC/IPU/Scratchpad fast-paths, `thbase` `SetAlarm`/`CancelAlarm`, `/O2 /bigobj` on `ltbia_recomp`, and IOP call-stack zeroing in `IopEmulator::Impl::reset()` (Memory Card Slot 1 detected as `type=2`).
- **Cycle 42 (FMV Stutter + Visual Artifacts RESOLVED — `logs/boot_ffmpeg2.log`, `logs/frame_dump.png`)**:
  - Hooked `SLES_517.94` `libmpeg` (`0x2a2690..0x2a29b0`) to FFmpeg-backed `ps2_stubs` in `overrides.cpp`, applied Rogue Galaxy patches `0046`/`0048`/`0049` (`MPEG.cpp`, `ps2_runtime_macros.h`), synchronous `dispatchStreamCallbacks`, and yield-safe single-threaded PSS pull (`0x298458`).
- **Cycle 43 (Multi-Video Transition RESOLVED — `logs/boot_multi_video.log`)**:
  - Root cause: `sceMpegIsEnd` in `MPEG.cpp` required `currentCdStreamEofSeen` (set by `sceCdStRead`), whereas `SLES_517.94` streams via `STREAM.IRX` and ends `.pss` files with `0x000001B9` (`kMpegProgramEnd`, setting `playback.streamEnded`).
  - Fix: Updated `sceMpegIsEnd` in `MPEG.cpp` so `(playback.streamEnded && sameGeneration)` completes the movie once `decodedFrames` drains.
  - **Verified**: `movies/wb.pss` (`60.0 vps`, `+0` underruns) transitions cleanly into `movies/warthog.pss` (`59.9 vps`, `+0` underruns) and then into the 3D frontend (`hfFE.hog`, `smusic.hog`, `HUD_Daffy.mdl`).

## Next 3 Open Blockers
1. **3D Frontend Missing Recompiled Targets (`0x2c2f78`, `0x2c32f8`)**:
   In `logs/boot_multi_video.log`, once past `warthog.pss` into the 3D frontend, `No exact recompiled function for guest PC 0x2c2f78` and `0x2c32f8` fire (`guest_vps` drops to `48.4`). Identify/add these targets to `config/sles_51794.toml` or `overrides.cpp`.
2. **In-Game Save & Format Verification (`dumps/elf/mc0.ps2`)**:
   Confirm in-game formatting + save/load round-trip on Slot 1 (`mc0.ps2`) once in the title/save screen.
3. **Additional Rogue Galaxy Runtime Speedups (Optional)**:
   Port Rogue Galaxy patches `0051` (inline EE safe-point countdown), `0050` (lean direct call), and `0053` if needed during 3D gameplay.

## Agent Notes (Speedup)
- **Modified PS2Recomp files**: `MPEG.cpp`, `ps2_stubs.h`, `ps2_runtime_macros.h`, `gs_cpu_backend.cpp` (+ earlier `ps2_ipu.h/.cpp`, `ps2_memory.h/.cpp`, `ps2_runtime.cpp`, `ps2_iop_host.cpp`, `EeScheduler.cpp`, `iop_kernel.h/.cpp`, `iop_emulator.cpp`).
- **Env Vars**: `PS2X_PERF_LOG=1`, `PS2X_GS_STATS=1`, `PS2X_TEST_PRESS_CROSS=1`, `PS2X_DIAG_BL1=1`, `PS2X_DUMP_FRAME_VSYNC=<tick>`.
- **Build**: `cmd /c "call `"C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat`" >nul 2>&1 && `"C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe`" --build build --target ltbia_recomp > logs\build.log 2>&1"`
- **Boot (`BypassSandbox: true`)**: `cmd /c "set PS2X_PERF_LOG=1&& set PS2X_TEST_PRESS_CROSS=1&& build\ltbia_recomp.exe --input `"D:\looney tunes\Looney Tunes - Back in Action (Europe) (En,Fr,De,Es,It).chd`" --timeout 35 > logs\boot.log 2>&1"`
