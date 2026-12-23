# Status — Looney Tunes: Back in Action (SLES-51794)

- **Target:** PS2 EU (`SLES-51794`), Boot-ELF: `SLES_517.94`
- **Phase:** `gpu-vulkan-async-accurate` (**`sdlgpu (vulkan, scale=1x, async)` active & visually accurate**; intro/FMVs locked `60.0 FPS`; 3D Main Menu `29–30 guest_vps`, now **VU1-interpreter bound**)

## Completed (Cycles 38–49)
- **Cycles 38–46**: DMAC/IPU/Scratchpad fast-paths, `thbase` alarms, FFmpeg `sceMpeg` (60 FPS FMVs), MCFS 1.2.0.0 Memory Card + ECC, VU1 denormal-safe SSE2 (`338 -> 61 ns/step`), directly vendored `external/PS2Recomp` + `thirdparty/dq8-gfx`.
- **Cycle 48 (Real GPU GS Activation & Resolve-Storm Fix)**:
  - Fixed silent SW overwrite in `PS2Runtime::run()` (`--gs=sw` / `LTBIA_GS=sw` explicit fallback only); added `[gs-status]` + 1 Hz `[perf]` logging to `logs/perf.log`.
  - Fixed `sampledTexelRect`, `samplesFitSurface` (`bound-live: 0 -> 600`), and added GPU `GS_PSM_T8H` alpha expansion (`resolves: 1290 -> 120`, `submits: 1290 -> 150` per 60 frames).
- **Cycle 49 (Blocker Fixes & Direct Main-Repo Policy)**:
  - **No PS2Recomp Patches Policy**: Verified all 40 `external/PS2Recomp` customizations exist directly in the main repo; removed obsolete `patches/` and `cmake/framework_patches.cmake`; added rule to `AGENTS.md`.
  - **3D Green/Yellow Tint RESOLVED (`sdlgpu_backend.cpp`)**: Fixed `colorWriteMaskFromFbmsk` for `PSMCT16` (`0xF8`/`0x80` masks) and enabled `destinationRead` on `partialMask` so `gs_draw.frag` applies bit-exact `FBMSK`. Verified pixel-accurate blue sky/logo in `logs/frame_perf_58s.png`.
  - **Async GPU Worker (`main.cpp`)**: Added `AsyncGsBackend` offloading `SdlGpuBackend` onto a dedicated worker thread (`LTBIA_GS_ASYNC=0` to disable).
  - **Before -> After (`logs/perf.log`)**:
    - **Intro 3D / FMVs**: `48–54 vps` (SW) -> **locked `60.0 vps / 16.7 ms`** (`gs=10–22%`).
    - **3D Main Menu**: `25.8 vps` (SW) -> `22–24 vps` (sync GPU) -> **`29–30 vps / 16.7 ms`** (`sdlgpu vulkan async`; `vu1=58%`, `gs=45%` parallel, `ee=72%`).

## Next Open Blockers
1. **3D Scene Performance (`VU1Interpreter` ~58% on GameThread)**:
   `VU1Interpreter` is now the dominant bottleneck in 3D Main Menu (`29–30 vps`) and heavy 3D gameplay (`10–14 vps`). Next step: VU1 microprogram JIT / block compiler or SIMD micro-op fusion.
2. **Optional Native SDL3 Swapchain Window**:
   Eliminate remaining `~6–7%` per-frame raylib readback and enable `2x`–`4x` internal resolution scaling.

## Agent Notes (Speedup)
- **Direct Main-Repo Policy**: Never create `patches/` for `external/PS2Recomp`; edit tracked files directly in the main repo.
- **Build**: `cmd /c '"C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul && cmake --build build --target ltbia_recomp' > logs\build.log 2>&1` (~15–30s `.cpp`-only).
