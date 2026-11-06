#include "response.hpp"
#include <cstdio>
#include "presets.hpp"
#include <cassert>
#include <iostream>
#include <vector>

using namespace crossfeed;

static void test_flat_mono_window() {
    for (const auto& preset : g_presets) {
        for (float rate : {44100.f, 48000.f, 96000.f}) {
            CrossfeedDSP dsp;
            assert(dsp.set_all_params(rate, preset.level_db, preset.freq_hz, preset.delay_us,
                preset.phase_apf_hz, preset.center_trim_db, preset.shadow_hz, true, true));
            auto p = dsp.get_params();
            p.legacy_voicing = false;
            assert(dsp.set_snapshot(p));
            p = dsp.get_params();
            assert(!p.legacy_voicing && p.cross_gain <= FLAT_MONO_MAX_CROSS + 1e-9f);
            assert(p.dir_coeffs.b0 == 1.0f && p.dir_coeffs.a1 == 0.0f); // Flat direct tap.
            double lo = 1e9, hi = -1e9;
            for (int i = 0; i <= 450; ++i) {
                const double f = 100.0 * std::pow(100.0, i / 450.0); // 100 Hz - 10 kHz
                const double db = response_at(p, f).mono_db();
                lo = std::min(lo, db);
                hi = std::max(hi, db);
            }
            const double center = (lo + hi) / 2.0;
            const double worst = std::max(hi - center, center - lo);
            if (worst > 1.5) { std::printf("FAIL %s %.0f Hz: %.2f\n", preset.id, rate, worst); assert(false); }
        }
    }
}

static void test_legacy_golden() {
    // Frozen golden capture of the legacy Jan Meier coefficients @ 48 kHz.
    // Exact float equality against %.9g round-trips of the historical bits;
    // test_dsp additionally pins the characterized -5.6 dB @ 410 Hz dip.
    CrossfeedDSP dsp;
    assert(dsp.set_all_params(48000.0f, -9.5f, 650.0f, 280.0f, 1500.0f, -1.5f, 3200.0f, true, true));
    const auto p = dsp.get_params();
    assert(p.legacy_voicing);
    assert(p.dir_coeffs.b0 == 0.994512498f);
    assert(p.dir_coeffs.b1 == -1.87481892f);
    assert(p.dir_coeffs.b2 == 0.886516869f);
    assert(p.dir_coeffs.a1 == -1.8741951f);
    assert(p.dir_coeffs.a2 == 0.88165319f);
    assert(p.cross_coeffs.b0 == 0.00166709116f);
    assert(p.cross_coeffs.a1 == -1.83667994f);
    assert(p.cross_coeffs.a2 == 0.843348265f);
    assert(p.gain2 == 0.334965438f);
    assert(p.cross_gain == p.gain2); // Legacy: effective gain equals the blend.
}

int main() {
    test_flat_mono_window();
    test_legacy_golden();
    // Compare the GUI's closed-form model with actual float DSP impulses, across
    // presets, modes, rates and fractional delays. No GTK/audio server required.
    constexpr size_t frames = 32768;
    for (float rate : {8000.f, 44100.f, 48000.f, 96000.f, 192000.f}) {
        for (const auto& preset : g_presets) {
            for (bool advanced : {false, true}) {
                CrossfeedDSP dsp;
                assert(dsp.set_all_params(rate, preset.level_db, preset.freq_hz,
                    preset.delay_us, preset.phase_apf_hz, preset.center_trim_db,
                    preset.shadow_hz, advanced, true));
                const auto params = dsp.get_params();
                std::vector<float> in(2 * frames), out(2 * frames);
                in[0] = 1;
                dsp.process_interleaved(in.data(), out.data(), frames);
                for (double f : {0.0, 80.0, 410.0, 1500.0, double(rate) * 0.45}) {
                    const auto z = std::polar(1.0, -6.28318530717958647692 * f / rate);
                    std::complex<double> phase{1, 0}, direct{}, cross{};
                    for (size_t n = 0; n < frames; ++n, phase *= z) {
                        direct += double(out[2*n]) * phase;
                        cross += double(out[2*n+1]) * phase;
                    }
                    const auto prediction = response_at(params, f);
                    assert(std::abs(prediction.direct - direct) < 0.001);
                    assert(std::abs(prediction.cross - cross) < 0.001);
                }
                auto bypass = params;
                bypass.enabled = false;
                const double trim = advanced ? params.center_trim_db : 0;
                assert(std::abs(response_at(bypass, 410).mono_db() - trim) < 1e-5);
                assert(std::abs(response_at(bypass, 410).side_db() - trim) < 1e-5);
            }
        }
    }
    std::cout << "PASS: GUI response matches DSP impulses across all presets, modes and 8–192 kHz; bypass is flat.\n";
}
