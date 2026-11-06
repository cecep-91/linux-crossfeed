#!/usr/bin/env python3
"""Offline verifier for the flat-mono voicing (legacy_voicing=false).

Compiles a tiny probe against src/dsp.cpp + src/response.hpp and prints, for
every factory preset at 44.1/48/96/192 kHz, the worst mono (L+R) deviation
from unity across 100 Hz - 10 kHz. Used to derive the comment block in
src/presets.hpp; not part of the automated suite (test_response.cpp asserts
the same window with the same math).
"""
import subprocess, sys, tempfile, textwrap
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

PROBE = textwrap.dedent("""
    #include "dsp.hpp"
    #include "presets.hpp"
    #include "response.hpp"
    #include <cstdio>
    using namespace crossfeed;
    int main() {
        for (const auto& preset : g_presets) {
            for (float rate : {44100.f, 48000.f, 96000.f, 192000.f}) {
                CrossfeedDSP dsp;
                dsp.set_all_params(rate, preset.level_db, preset.freq_hz, preset.delay_us,
                    preset.phase_apf_hz, preset.center_trim_db, preset.shadow_hz, true, true);
                dsp.set_limiter(false);
                auto p = dsp.get_params();
                p.legacy_voicing = false;
                dsp.set_snapshot(p);
                p = dsp.get_params();
                double worst = 0.0;
                for (int i = 0; i <= 450; ++i) {
                    const double f = 100.0 * std::pow(100.0, i / 450.0); // 100 Hz - 10 kHz
                    const double db = response_at(p, f).mono_db();
                    worst = std::max(worst, std::abs(db));
                }
                std::printf("%-12s %6.0f Hz  worst |mono dev| = %+.2f dB\\n", preset.id, rate, worst);
            }
        }
        return 0;
    }
""")

with tempfile.TemporaryDirectory() as d:
    probe = Path(d) / "probe.cpp"
    probe.write_text(PROBE)
    binary = Path(d) / "probe"
    build = subprocess.run(
        ["g++", "-O2", "-std=c++17", "-I", str(ROOT / "src"),
         str(probe), str(ROOT / "src" / "dsp.cpp"), "-o", str(binary)],
        capture_output=True, text=True)
    if build.returncode != 0:
        print(build.stderr, file=sys.stderr)
        sys.exit(1)
    sys.exit(subprocess.run([str(binary)]).returncode)
