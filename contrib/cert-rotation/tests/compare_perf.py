#!/usr/bin/env python3

from __future__ import annotations

import json
import statistics
import sys
from pathlib import Path


LINKS = ("origin", "mid", "edge")


def median_handshake(path: Path) -> float:
    data = json.loads(path.read_text(encoding="utf-8"))
    return float(data.get("successful_handshake_ms", {}).get("median", 0.0)) / 1000.0


def round_medians(perf_dir: Path, phase: str, link: str) -> list[float]:
    values = []
    for path in sorted(perf_dir.glob(f"{phase}-*-{link}.json")):
        value = median_handshake(path)
        if value > 0:
            values.append(value)
    return values


def main() -> int:
    if len(sys.argv) < 2:
        print("Usage: compare_perf.py PERF_DIR [rotation_summary.json] [baseline.json]", file=sys.stderr)
        return 2
    perf_dir = Path(sys.argv[1])
    rotation_summary = Path(sys.argv[2]) if len(sys.argv) > 2 else None
    baseline_summary = Path(sys.argv[3]) if len(sys.argv) > 3 else None

    results = {}
    failures = 0
    for link in LINKS:
        baseline_values = round_medians(perf_dir, "baseline", link)
        rotation_values = round_medians(perf_dir, "rotation", link)
        if not baseline_values or not rotation_values:
            print(f"FAIL: missing paired handshake samples for {link}")
            failures += 1
            continue
        baseline_median = statistics.mean(baseline_values)
        rotation_median = statistics.mean(rotation_values)
        ratio = rotation_median / baseline_median if baseline_median > 0 else float("inf")
        results[link] = {
            "baseline_median_s": baseline_median,
            "rotation_trust_median_s": rotation_median,
            "ratio": ratio,
            "baseline_rounds_s": baseline_values,
            "rotation_rounds_s": rotation_values,
        }
        ok = ratio <= 1.2
        print(
            f"{'PASS' if ok else 'FAIL'}: handshake overhead for {link} link within 1.2x baseline "
            f"(baseline={baseline_median:.6f}s, rotation-trust={rotation_median:.6f}s, ratio={ratio:.3f})"
        )
        if not ok:
            failures += 1

    if rotation_summary and baseline_summary and rotation_summary.exists() and baseline_summary.exists():
        baseline = json.loads(baseline_summary.read_text(encoding="utf-8"))
        rotation = json.loads(rotation_summary.read_text(encoding="utf-8"))
        base_med = float(baseline.get("successful_handshake_ms", {}).get("median", 0.0)) / 1000.0
        rot_med = float(rotation.get("successful_handshake_ms", {}).get("median", 0.0)) / 1000.0
        ratio = rot_med / base_med if base_med > 0 else float("inf")
        print(
            "INFO: sustained rotation-load client handshake median "
            f"baseline={base_med:.6f}s rotation-window={rot_med:.6f}s ratio={ratio:.3f} "
            "(includes reload scheduling; the gate uses paired idle-phase link benchmarks)"
        )
        results["sustained_load"] = {"baseline_median_s": base_med, "rotation_median_s": rot_med, "ratio": ratio}

    output = perf_dir / "perf-comparison.json"
    output.write_text(json.dumps({"results": results, "passed": failures == 0}, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
