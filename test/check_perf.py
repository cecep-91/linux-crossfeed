#!/usr/bin/env python3
"""Fail the build if steady-state DSP cost regresses beyond the 2x gate.

Caveat: absolute numbers vary by machine class; the checked-in baseline is
measured on the CI runners (GitHub ubuntu-22.04 class). Set
CROSSFEED_BENCH_BASELINE (microseconds, float) to override locally.
"""
import json
import math
import os
from pathlib import Path
import subprocess
import sys

binary = Path(__file__).resolve().parents[1] / "bin" / "crossfeed"
baseline_file = Path(__file__).resolve().parent / "fixtures" / "bench-baseline.json"

if not binary.is_file():
    print(f"bench --json failed: missing binary {binary}", file=sys.stderr)
    sys.exit(1)

override = os.environ.get("CROSSFEED_BENCH_BASELINE")
if override:
    baseline = float(override)
else:
    baseline = float(json.loads(baseline_file.read_text())["steady_us_48k_256"])

if not (math.isfinite(baseline) and baseline > 0.0):
    print(f"bench --json failed: invalid baseline {baseline}", file=sys.stderr)
    sys.exit(1)

result = subprocess.run([str(binary), "bench", "--json"], capture_output=True, text=True, timeout=120)
if result.returncode != 0:
    print("bench --json failed:", result.stderr, file=sys.stderr)
    sys.exit(1)
lines = result.stdout.strip().splitlines()
if not lines:
    print("bench --json failed: empty output", file=sys.stderr)
    sys.exit(1)
measured = float(json.loads(lines[-1])["steady_us_48k_256"])
if not (math.isfinite(measured) and measured > 0.0):
    print(f"bench --json failed: invalid measurement {measured}", file=sys.stderr)
    sys.exit(1)

print(f"bench gate: measured {measured:.2f} us vs baseline {baseline:.2f} us (limit 2x = {baseline * 2:.2f})")
if measured > baseline * 2:
    print("FAIL: steady-state DSP cost regressed beyond 2x the baseline.", file=sys.stderr)
    sys.exit(1)
print("PASS: within the performance gate.")
