#!/usr/bin/env python3
"""Filter build/configure/boot logs to concise unique error/blocker lines."""

import argparse
from collections import Counter
import re
import sys
from pathlib import Path

ERROR_PATTERN = re.compile(
    r"(error|fatal|failed|cannot find|could not find|missing|not found|undefined reference|unresolved external|blocker)",
    re.IGNORECASE,
)

BOOT_PATTERN = re.compile(
    r"(error|fatal|failed|missing-target|function not found|handleSyscall\s*TODO|TODO|"
    r"CDVD|IOP|IRX|SIF|unimplemented|stub|terminate|exception|abort)",
    re.IGNORECASE,
)

MAX_BUILD_LINES = 30
MAX_BOOT_LINES = 20


def filter_build(log_path: Path) -> int:
    seen: set[str] = set()
    unique_lines: list[str] = []

    with log_path.open("r", encoding="utf-8", errors="replace") as f:
        for raw_line in f:
            line = raw_line.strip()
            if not line:
                continue
            if ERROR_PATTERN.search(line) and line not in seen:
                seen.add(line)
                unique_lines.append(line)
                if len(unique_lines) >= MAX_BUILD_LINES:
                    break

    if not unique_lines:
        print("No errors found.")
        return 0

    for line in unique_lines:
        print(line)
    return 1


def filter_boot(log_path: Path) -> int:
    counts: Counter[str] = Counter()
    total_lines = 0

    with log_path.open("r", encoding="utf-8", errors="replace") as f:
        for raw_line in f:
            total_lines += 1
            line = raw_line.strip()
            if not line:
                continue
            if BOOT_PATTERN.search(line):
                counts[line] += 1

    print(f"Total log lines: {total_lines}, unique matching lines: {len(counts)}")
    if not counts:
        print("No boot errors/blockers found.")
        return 0

    for line, count in counts.most_common(MAX_BOOT_LINES):
        print(f"[{count}x] {line}")
    return 1


def main() -> int:
    parser = argparse.ArgumentParser(description="Filter build or boot logs.")
    parser.add_argument("--boot", action="store_true", help="Top-20 unique boot errors/TODOs/IOP/CDVD lines")
    parser.add_argument("log_file", help="Path to log file")
    args = parser.parse_args()

    log_path = Path(args.log_file)
    if not log_path.is_file():
        print(f"Log file not found: {log_path}", file=sys.stderr)
        return 2

    if args.boot:
        return filter_boot(log_path)
    return filter_build(log_path)


if __name__ == "__main__":
    raise SystemExit(main())
