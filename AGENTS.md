# AGENTS.md — Looney Tunes: Back in Action (SLES-51794)

## Clean-Room / BYOG Policy
- **Bring Your Own Game (BYOG)**: Never commit, bundle, or embed copyrighted game assets (`*.iso`, `*.chd`, `SLES_517.94`, `assets/`, `dumps/`).
- Target: *Looney Tunes: Back in Action* (PS2 EU, `SLES-51794`, Boot-ELF: `SLES_517.94`).

## Direct Main-Repo Ownership (No PS2Recomp Patches)
- **Never create or maintain patch files** (e.g. under `patches/`) for `external/PS2Recomp`.
- `external/PS2Recomp` is directly vendored and tracked in the main repository: apply all changes directly to the tracked source files in the main repo and verify that no existing customizations are lost.

## Token & Context Hygiene (Highest Priority)
1. **Never fully read** files in `generated/`, `build/`, `external/`, `assets/`, `dumps/`, or `*.iso` / `*.chd`.
   - If `external/` must be inspected, use targeted grep (`rg -n` / `Select-String`) or small line ranges only.
2. **Always redirect build/configure/boot output to `logs/`** (e.g. `logs/configure.log`, `logs/build.log`, `logs/boot.log`).
   - Evaluate only filtered output (max 30 unique error/blocker lines) using `python scripts/filter_log.py logs/<name>.log`.
3. **Large TOML / CSV / map files**: Search only via script or grep; never load them completely into context.
4. **Concise responses**: Report Status, changed files, and next blocker only.
5. **Status tracking**: Update `docs/STATUS.md` after every task (**strict max: 40 lines**).
