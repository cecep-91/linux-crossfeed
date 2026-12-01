#include "response.hpp"
#include <cstdio>
#include "presets.hpp"
#include <cassert>
#include <iostream>
#include <vector>

using namespace crossfeed;

static void test_complementary_and_dc_separation() {
    for (const auto& preset : g_presets) {
        for (float rate : {44100.f, 48000.f, 96000.f}) {
            CrossfeedDSP dsp;
            assert(dsp.set_all_params(rate, preset.level_db, preset.freq_hz, preset.delay_us, true));
            const auto p = dsp.get_params();
            const auto dc = response_at(p, 0.0);
            const double dc_sep_db = 20.0 * std::log10(std::abs(dc.direct) / std::max(1e-12, std::abs(dc.cross)));
            assert(std::abs(dc_sep_db - std::abs(double(preset.level_db))) < 0.01);

            double lo = 1e9, hi = -1e9;
            for (int i = 0; i <= 450; ++i) {
                const double f = 100.0 * std::pow(100.0, i / 450.0); // 100 Hz - 10 kHz
                const double db = response_at(p, f).mono_db();
                lo = std::min(lo, db);
                hi = std::max(hi, db);
            }
            if (preset.delay_us == 0.f) {
                assert(std::abs(lo) < 0.001 && std::abs(hi) < 0.001);
            } else {
                const double center = (lo + hi) / 2.0;
                const double worst = std::max(hi - center, center - lo);
                if (worst > 1.5) { std::printf("FAIL %s %.0f Hz: %.2f\n", preset.id, rate, worst); assert(false); }
            }
        }
    }
}

int main() {
    test_complementary_and_dc_separation();
    // Compare the GUI's closed-form model with actual float DSP impulses, across
    // presets, extra delays, rates and fractional delays. No GTK/audio server required.
    constexpr size_t frames = 32768;
    for (float rate : {8000.f, 44100.f, 48000.f, 96000.f, 192000.f}) {
        for (const auto& preset : g_presets) {
            for (float delay_us : {preset.delay_us, 280.0f}) {
                CrossfeedDSP dsp;
                dsp.set_preamp_db(-6.0f);
                assert(dsp.set_all_params(rate, preset.level_db, preset.freq_hz, delay_us, true));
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
                assert(std::abs(response_at(bypass, 410).mono_db() - params.preamp_db) < 1e-4);
                assert(std::abs(response_at(bypass, 410).side_db() - params.preamp_db) < 1e-4);
            }
        }
    }
    std::cout << "PASS: GUI response matches DSP impulses across all presets, delays and 8–192 kHz; bypass matches preamp.\n";
}
