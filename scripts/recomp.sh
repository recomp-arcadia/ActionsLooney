#!/usr/bin/env bash
set -euo pipefail

INPUT_PATH=""
while [[ $# -gt 0 ]]; do
    case "$1" in
        --input)
            INPUT_PATH="${2:-}"
            shift 2
            ;;
        *)
            echo "Unknown argument: $1" >&2
            echo "Usage: scripts/recomp.sh --input \"<path.iso|.chd>\"" >&2
            exit 2
            ;;
    esac
done

if [[ -z "$INPUT_PATH" || ! -f "$INPUT_PATH" ]]; then
    echo "Usage: scripts/recomp.sh --input \"<path.iso|.chd>\"" >&2
    exit 2
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
LOGS_DIR="$REPO_ROOT/logs"
BUILD_DIR="$REPO_ROOT/build"
RECOMP_BUILD_DIR="$BUILD_DIR/ps2recomp"

mkdir -p "$LOGS_DIR" "$REPO_ROOT/generated"

if [[ ! -x "$BUILD_DIR/ltbia_prepare" ]]; then
    echo "Building ltbia_prepare..."
    cmake -S "$REPO_ROOT" -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE=RelWithDebInfo -DLTBIA_BUILD_PS2RECOMP=OFF > "$LOGS_DIR/configure_prepare.log" 2>&1
    cmake --build "$BUILD_DIR" --target ltbia_prepare > "$LOGS_DIR/build_prepare.log" 2>&1
fi

if [[ ! -f "$REPO_ROOT/dumps/elf/SLES_517.94" ]]; then
    "$BUILD_DIR/ltbia_prepare" --input "$INPUT_PATH" --out "$REPO_ROOT/dumps/elf" --extract-elf-only
fi

if [[ ! -d "$REPO_ROOT/assets" || -z "$(ls -A "$REPO_ROOT/assets" 2>/dev/null)" ]]; then
    "$BUILD_DIR/ltbia_prepare" --input "$INPUT_PATH" --out "$REPO_ROOT/assets"
fi

if [[ ! -x "$RECOMP_BUILD_DIR/ps2xRecomp/ps2_recomp" ]]; then
    echo "Building ps2_recomp (RelWithDebInfo)..."
    cmake -S "$REPO_ROOT/external/PS2Recomp" -B "$RECOMP_BUILD_DIR" -DCMAKE_BUILD_TYPE=RelWithDebInfo \
        -DPS2X_BUILD_RECOMP=ON -DPS2X_BUILD_RUNTIME=OFF -DPS2X_BUILD_ANALYZER=OFF \
        -DPS2X_BUILD_TEST=OFF -DPS2X_BUILD_STUDIO=OFF > "$LOGS_DIR/configure_recomp.log" 2>&1
    cmake --build "$RECOMP_BUILD_DIR" --target ps2_recomp > "$LOGS_DIR/build_recomp.log" 2>&1
fi

TOML_PATH="$REPO_ROOT/config/sles_51794.toml"
if [[ ! -f "$TOML_PATH" ]]; then
    if [[ -n "${GHIDRA_INSTALL_DIR:-}" && -x "$GHIDRA_INSTALL_DIR/support/analyzeHeadless" ]]; then
        "$SCRIPT_DIR/export_ghidra.sh" "$GHIDRA_INSTALL_DIR"
    else
        echo "Missing $TOML_PATH. Run scripts/export_ghidra.sh first." >&2
        exit 1
    fi
fi

echo "Running ps2_recomp..."
(cd "$REPO_ROOT" && "$RECOMP_BUILD_DIR/ps2xRecomp/ps2_recomp" "$TOML_PATH" > "$LOGS_DIR/recomp.log" 2>&1)

echo "Configuring and building ActionsLooney (RelWithDebInfo)..."
cmake -S "$REPO_ROOT" -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE=RelWithDebInfo -DLTBIA_BUILD_PS2RECOMP=ON > "$LOGS_DIR/configure.log" 2>&1
cmake --build "$BUILD_DIR" > "$LOGS_DIR/build.log" 2>&1

echo "Recompilation and RelWithDebInfo build succeeded."
