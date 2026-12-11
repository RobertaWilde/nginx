#!/usr/bin/env python3

from __future__ import annotations

import json
import sys
from pathlib import Path


def load_json(path: Path) -> dict:
    return json.loads(path.read_text(encoding="utf-8"))


def count_verify_errors(root: Path) -> int:
    total = 0
    for log_path in sorted((root / "run").glob("*/error.log")):
        try:
            for line in log_path.read_text(encoding="utf-8", errors="replace").splitlines():
                if "upstream SSL certificate verify error" in line:
                    total += 1
        except OSError:
            continue
    return total


def main() -> int:
    if len(sys.argv) != 2:
        print("Usage: check_results.py LAB_ROOT", file=sys.stderr)
        return 2
    root = Path(sys.argv[1])
    baseline = load_json(root / "logs" / "baseline.json")
    rotation = load_json(root / "logs" / "rotation-summary.json")

    failures = 0

    def check(name: str, ok: bool, detail: str) -> None:
        nonlocal failures
        print(f"{'PASS' if ok else 'FAIL'}: {name} ({detail})")
        if not ok:
            failures += 1

    total = int(rotation.get("total", 0))
    ok = int(rotation.get("ok", 0))
    failed = int(rotation.get("failed", 0))
    check(
        "all links verifiable during rotation",
        total > 0 and failed == 0 and ok == total,
        f"{ok}/{total} requests returned 200; failed={failed}; errors={rotation.get('error_counts', {})}",
    )

    verify_errors = count_verify_errors(root)
    check(
        "no upstream certificate verify errors in nginx error logs",
        verify_errors == 0,
        f"{verify_errors} verify error lines",
    )

    baseline_median = float(baseline.get("successful_handshake_ms", {}).get("median", 0.0)) / 1000.0
    rotation_median = float(rotation.get("successful_handshake_ms", {}).get("median", 0.0)) / 1000.0
    ratio = rotation_median / baseline_median if baseline_median > 0 else float("inf")
    print(
        "== sustained load handshake observation: "
        f"baseline median={baseline_median:.6f}s; rotation-window median={rotation_median:.6f}s; ratio={ratio:.3f}; "
        "paired per-link overhead is checked by compare_perf.py"
    )

    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
