#!/usr/bin/env python3
"""Fail the build if steady-state DSP cost regresses beyond the 2x gate.

Caveat: absolute numbers vary by machine class; the checked-in baseline is
measured on the CI runners (GitHub ubuntu-22.04 class). Set
CROSSFEED_BENCH_BASELINE (microseconds, float) to override locally.
"""
import json
import os
from pathlib import Path
import subprocess
import sys

binary = Path(__file__).resolve().parents[1] / "bin" / "crossfeed"
baseline_file = Path(__file__).resolve().parent / "fixtures" / "bench-baseline.json"

override = os.environ.get("CROSSFEED_BENCH_BASELINE")
if override:
    baseline = float(override)
else:
    baseline = json.loads(baseline_file.read_text())["steady_us_48k_256"]

result = subprocess.run([str(binary), "bench", "--json"], capture_output=True, text=True, timeout=120)
if result.returncode != 0:
    print("bench --json failed:", result.stderr, file=sys.stderr)
    sys.exit(1)
measured = json.loads(result.stdout.strip().splitlines()[-1])["steady_us_48k_256"]

print(f"bench gate: measured {measured:.2f} us vs baseline {baseline:.2f} us (limit 2x = {baseline * 2:.2f})")
if measured > baseline * 2:
    print("FAIL: steady-state DSP cost regressed beyond 2x the baseline.", file=sys.stderr)
    sys.exit(1)
print("PASS: within the performance gate.")
