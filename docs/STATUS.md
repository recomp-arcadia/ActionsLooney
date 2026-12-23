# Status — Looney Tunes: Back in Action (SLES-51794)

- **Target:** PS2 EU (`SLES-51794`), Boot-ELF: `SLES_517.94`
- **Phase:** `main-menu-gpu-60fps` (**FMVs & 3D Main Menu locked 60.0 FPS on Vulkan via SDL3 GPU backend**; Memory Card save/reload verified; `external/PS2Recomp` directly vendored in main repo)

## Completed (Cycles 38–47)
- **Cycles 38–45**: DMAC/IPU/Scratchpad fast-paths, `thbase` alarms, FFmpeg `sceMpeg` HLE (60 FPS FMVs), `kMpegProgramEnd` multi-video transition, missing vtable epilogues, `$vf0` write protection, GS span rejection.
- **Cycle 46**: Sony MCFS 1.2.0.0 Memory Card pre-format + ECC, `kMaxCallInstructions=32M` (full save/reload verified), VU1 denormal-safe `MAX`/`MINI`/`LOI` (0 vertex explosions), VU1/VIF1 SSE2 fast paths (`338 -> 61 ns/step`).
- **Cycle 47 (SDL3 GPU Backend & Clean PS2Recomp Patch System RESOLVED)**:
  - **Clean Submodule Patch System**: Exported all 40 `external/PS2Recomp` modifications into 4 patches under `patches/ps2recomp/` (`0001`–`0004`), applied automatically at configure via `cmake/framework_patches.cmake`. `external/PS2Recomp` stays pinned at upstream `a25c97a` (`ignore = dirty` in `.gitmodules`).
  - **SDL3 GPU Backend (`thirdparty/dq8-gfx`)**: Vendored `dq8-gfx` (from DQ8-Recompiled / Rogue Galaxy Recompiled) with `ps2recomp_compat.h` shim for `ran-j/PS2Recomp` + MSVC. Wired into `src/game_overrides/sles_51794/main.cpp` (default GPU, `LTBIA_GS=sw` fallback, `LTBIA_GS_SCALE=1..4`).
  - **Verified (`logs/boot_sdlgpu_65s.log`)**: Initializes `sdlgpu (vulkan)` cleanly with 0 errors; 3D main menu runs at locked **`60.0 guest_vps` / `59.8 host_fps`** (up from `24–27 guest_vps` on software GS).
- **PS2Recomp Vendoring**: Converted `external/PS2Recomp` from a Git submodule to directly vendored source in the main repo (upstream `ran-j/PS2Recomp` @ `a25c97a`, documented in `docs/THIRD_PARTY.md`), preserving all 40 local modifications cleanly without submodule dirty-state issues.

## Next Open Blockers
1. **In-Game Gameplay & Controls Triage**:
   Verify entering actual 3D gameplay from the `A/B/C` save slot menu on the Vulkan GPU backend (visual accuracy, character/world rendering, audio, controller input).
2. **Optional Native SDL3 Window + High-Res Scaling**:
   Currently `SdlGpuBackend` presents through raylib's window (`1x` default). Opening SDL3's own swapchain window would enable zero-readback `2x`/`3x`/`4x` internal resolution scaling.

## Agent Notes (Speedup)
- **PS2Recomp**: Directly vendored in `external/PS2Recomp` (upstream `a25c97a`, see `docs/THIRD_PARTY.md`); edit and commit changes directly in the main repo.
- **Build**: `cmake --build build --target ltbia_recomp > logs\build.log 2>&1` (incremental rebuilds ~10–30s; avoid editing `ps2_vu1.h`/`ps2_runtime.h` to skip 197-file Unity PCH rebuild).
