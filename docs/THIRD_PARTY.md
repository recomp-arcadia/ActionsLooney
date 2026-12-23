# Third-Party Components

This document tracks upstream provenance for vendored and submodule third-party code in this repository.

## PS2Recomp (Vendored)
- **Repository:** `https://github.com/ran-j/PS2Recomp` (`ran-j/PS2Recomp`)
- **Upstream Base Commit:** `a25c97a4284aab547cbf6f50758238c8cf4ac827` (`2026-12-11 01:37:51 -0300` — *Store packet DMA QWC once, in terminate (#378)*)
- **Local Path:** `external/PS2Recomp/`
- **Integration Status:** Vendored directly into the main repository (converted from a Git submodule) with 40 locally modified files carrying *Looney Tunes: Back in Action* (`SLES-51794`) runtime, IOP, VU1/VIF1, GS, IPU/MPEG, and recompiler adaptations.

## dq8-gfx (Vendored)
- **Local Path:** `thirdparty/dq8-gfx/`
- **Purpose:** SDL3 GPU hardware GS backend (Vulkan) with `ps2recomp_compat.h` compatibility shim for `ran-j/PS2Recomp` and MSVC.

## libchdr (Git Submodule)
- **Repository:** `https://github.com/rtissera/libchdr.git`
- **Local Path:** `external/libchdr/`
- **Purpose:** CHD/ISO extraction for `ltbia_prepare`.
