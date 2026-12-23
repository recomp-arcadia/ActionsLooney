# PS2Recomp Patches

`external/PS2Recomp` stays pinned at its upstream commit (`a25c97a`). All
ActionsLooney-specific changes live here under `patches/ps2recomp/` and are
applied automatically at CMake configure time by `cmake/framework_patches.cmake`.

| Patch | Scope |
|---|---|
| `0001-iop-sio2-mc-rpc-and-vblank.patch` | IOP emulator SIO2/MCFS formatting, RPC budget, VBlank, CDVD, and IOP host bridge |
| `0002-ipu-mpeg-and-memory.patch` | IPU/MPEG video decoding, EE memory/DMA/SIF/RPC syscall fixes |
| `0003-vu1-vif1-and-gs.patch` | VU1 denormal-safe MAX/MINI/LOI, VU1 fast paths, VIF1 unpack/MPG skip, GS fixes |
| `0004-runtime-scheduler-and-macros.patch` | EE scheduler, runtime macros, and presentation/loop integration |

To reset the submodule back to clean upstream state:
```bash
git -C external/PS2Recomp checkout -- .
rm -f external/PS2Recomp/.ltbia-patches-applied
```
To re-apply patches standalone:
```bash
cmake -P cmake/framework_patches.cmake
```
