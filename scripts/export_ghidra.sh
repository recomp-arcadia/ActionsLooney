#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

GHIDRA_DIR="${1:-${GHIDRA_INSTALL_DIR:-}}"
ELF_PATH="${2:-dumps/elf/SLES_517.94}"
CONFIG_DIR="${3:-config}"
BASE_NAME="${4:-sles_51794}"

if [[ -z "$GHIDRA_DIR" ]]; then
    echo "Error: Ghidra directory not specified. Pass as arg1 or set GHIDRA_INSTALL_DIR." >&2
    exit 1
fi

ANALYZE_HEADLESS="$GHIDRA_DIR/support/analyzeHeadless"
if [[ ! -x "$ANALYZE_HEADLESS" ]]; then
    echo "Error: analyzeHeadless not found or not executable at: $ANALYZE_HEADLESS" >&2
    exit 1
fi

[[ "$ELF_PATH" = /* ]] && ELF_ABS="$ELF_PATH" || ELF_ABS="$REPO_ROOT/$ELF_PATH"
[[ "$CONFIG_DIR" = /* ]] && CONFIG_ABS="$CONFIG_DIR" || CONFIG_ABS="$REPO_ROOT/$CONFIG_DIR"

if [[ ! -f "$ELF_ABS" ]]; then
    echo "Error: Boot ELF not found at: $ELF_ABS" >&2
    exit 1
fi

TMP_ROOT="$REPO_ROOT/dumps/ghidra_tmp"
PROJ_DIR="$TMP_ROOT/proj"
LOG_ABS="$REPO_ROOT/logs/ghidra_export.log"
TOML_ABS="$CONFIG_ABS/$BASE_NAME.toml"
CSV_ABS="$CONFIG_ABS/$BASE_NAME.csv"
GHIDRA_SCRIPT_DIR="$REPO_ROOT/external/PS2Recomp/ps2xRecomp/tools/ghidra"

mkdir -p "$CONFIG_ABS" "$REPO_ROOT/logs" "$PROJ_DIR"

"$ANALYZE_HEADLESS" "$PROJ_DIR" "ltbia_proj" \
    -import "$ELF_ABS" \
    -overwrite \
    -scriptPath "$GHIDRA_SCRIPT_DIR" \
    -postScript ExportPS2Functions.java "$TOML_ABS" "$CSV_ABS" \
    -deleteProject > "$LOG_ABS" 2>&1 || {
    rm -rf "$TMP_ROOT"
    echo "Error: analyzeHeadless failed. See $LOG_ABS" >&2
    exit 1
}

rm -rf "$TMP_ROOT"

if [[ ! -f "$TOML_ABS" || ! -f "$CSV_ABS" ]]; then
    echo "Error: Expected output files not created ($TOML_ABS, $CSV_ABS). See $LOG_ABS" >&2
    exit 1
fi

python3 - "$TOML_ABS" "$BASE_NAME" <<'PY'
import re, sys
from pathlib import Path
p = Path(sys.argv[1])
base = sys.argv[2]
txt = p.read_text(encoding="utf-8")
txt = re.sub(r'^input\s*=.*$', 'input = "dumps/elf/SLES_517.94"', txt, flags=re.M)
txt = re.sub(r'^output\s*=.*$', 'output = "generated"', txt, flags=re.M)
txt = re.sub(r'^ghidra_output\s*=.*$', f'ghidra_output = "config/{base}.csv"', txt, flags=re.M)
txt = re.sub(r'^single_file_output\s*=.*$', 'single_file_output = false', txt, flags=re.M)
p.write_text(txt, encoding="utf-8")
PY

echo "Ghidra export complete: $TOML_ABS, $CSV_ABS"
