#include "response.hpp"
#include "presets.hpp"
#include <cassert>
#include <cmath>
#include <cstdio>
#include <iostream>
#include <limits>
#include <vector>

using namespace crossfeed;

static constexpr double PI = 3.14159265358979323846;

static void test_complementary_and_dc_separation() {
    for (const auto& preset : g_presets) {
        for (float rate : {8000.f, 44100.f, 48000.f, 96000.f, 192000.f}) {
            CrossfeedDSP dsp;
            assert(dsp.set_all_params(rate, preset.level_db, preset.freq_hz, preset.delay_us, true));
            const auto p = dsp.get_params();
            const auto dc = response_at(p, 0.0);
            const double dc_sep_db = 20.0 * std::log10(std::abs(dc.direct) / std::max(1e-12, std::abs(dc.cross)));
            assert(std::abs(dc_sep_db - std::abs(double(preset.level_db))) < 0.01);

            const double f_max = std::min(10000.0, double(rate) * 0.45);
            double lo = 1e9, hi = -1e9;
            for (int i = 0; i <= 450; ++i) {
                const double f = 20.0 * std::pow(f_max / 20.0, i / 450.0);
                const double db = response_at(p, f).mono_db();
                lo = std::min(lo, db);
                hi = std::max(hi, db);
            }
            if (preset.delay_us == 0.f) {
                assert(std::abs(lo) < 0.001 && std::abs(hi) < 0.001);
            } else {
                const double center = (lo + hi) / 2.0;
                const double worst = std::max(hi - center, center - lo);
                if (worst > 1.5) {
                    std::printf("FAIL %s %.0f Hz: %.2f\n", preset.id, rate, worst);
                    assert(false);
                }
            }
        }
    }
}

static void test_impulse_dft_all_regimes() {
    // Compare closed-form response_at() with actual float DSP impulses across all
    // presets, rates (8..192 kHz), preamp gains, and fractional delay branches
    // (0, <=0.001 threshold, <1 sample linear, >=1 sample cubic, and 500 us max).
    constexpr size_t frames = 16384;
    for (float rate : {8000.f, 44100.f, 48000.f, 96000.f, 192000.f}) {
        for (const auto& preset : g_presets) {
            for (float delay_us : {0.0f, 0.05f, 15.0f, 31.25f, preset.delay_us, 183.3f, 280.0f, 500.0f}) {
                const float preamp_db = (delay_us == 15.0f) ? 3.5f : (delay_us == 500.0f ? 0.0f : -6.0f);
                CrossfeedDSP dsp_interleaved, dsp_planar;
                dsp_interleaved.set_preamp_db(preamp_db);
                dsp_planar.set_preamp_db(preamp_db);
                assert(dsp_interleaved.set_all_params(rate, preset.level_db, preset.freq_hz, delay_us, true));
                assert(dsp_planar.set_all_params(rate, preset.level_db, preset.freq_hz, delay_us, true));
                const auto params = dsp_interleaved.get_params();

                std::vector<float> in(2 * frames, 0.0f), out(2 * frames, 0.0f);
                std::vector<float> in_l(frames, 0.0f), in_r(frames, 0.0f), out_l(frames, 0.0f), out_r(frames, 0.0f);
                in[0] = 1.0f;
                in_l[0] = 1.0f;
                dsp_interleaved.process_interleaved(in.data(), out.data(), frames);
                dsp_planar.process_planar(in_l.data(), in_r.data(), out_l.data(), out_r.data(), frames);

                for (size_t n = 0; n < frames; ++n) {
                    assert(out[2 * n] == out_l[n] && out[2 * n + 1] == out_r[n]);
                }

                for (double f : {0.0, 40.0, 120.0, 410.0, 1200.0, double(rate) * 0.25, double(rate) * 0.45}) {
                    if (f >= double(rate) * 0.46) continue;
                    const auto z = std::polar(1.0, -2.0 * PI * f / double(rate));
                    std::complex<double> phase{1.0, 0.0}, direct{}, cross{};
                    for (size_t n = 0; n < frames; ++n, phase *= z) {
                        direct += double(out[2 * n]) * phase;
                        cross += double(out[2 * n + 1]) * phase;
                    }
                    const auto prediction = response_at(params, f);
                    assert(std::abs(prediction.direct - direct) < 1e-3);
                    assert(std::abs(prediction.cross - cross) < 1e-3);
                    const double actual_mono_db = StereoResponse::db(direct + cross);
                    const double actual_side_db = StereoResponse::db(direct - cross);
                    assert(std::abs(prediction.mono_db() - actual_mono_db) < 0.015);
                    assert(std::abs(prediction.side_db() - actual_side_db) < 0.015);
                }

                auto bypass = params;
                bypass.enabled = false;
                assert(std::abs(response_at(bypass, 410.0).mono_db() - params.preamp_db) < 1e-4);
                assert(std::abs(response_at(bypass, 410.0).side_db() - params.preamp_db) < 1e-4);
                assert(response_at(bypass, 410.0).phase_deg() == 0.0);
                assert(group_delay_us(bypass, 410.0) == 0.0);
            }
        }
    }
}

static void test_steady_state_sine_sweeps() {
    // Feed actual continuous sine waves (mono L=+R, side L=-R, and left-only L,0)
    // through CrossfeedDSP until settled, then measure steady-state amplitude and
    // phase over an exact integer number of cycles and compare with response_at().
    constexpr size_t settle_frames = 4096;
    constexpr size_t measure_frames = 4096;
    for (float rate : {8000.f, 44100.f, 48000.f, 96000.f, 192000.f}) {
        for (const auto& preset : g_presets) {
            for (float delay_us : {preset.delay_us, 15.0f, 280.0f}) {
                for (bool enabled : {true, false}) {
                    CrossfeedDSP dsp;
                    dsp.set_preamp_db(-3.0f);
                    assert(dsp.set_all_params(rate, preset.level_db, preset.freq_hz, delay_us, enabled));
                    const auto params = dsp.get_params();

                    // Pick bin-centered frequencies (exact integer cycles in measure_frames)
                    for (unsigned bin : {8u, 35u, 97u, 311u, 1021u}) {
                        const double f = double(bin) * double(rate) / double(measure_frames);
                        if (f < 20.0 || f > double(rate) * 0.44) continue;
                        const auto expected = response_at(params, f);

                        // 1. Mono & Side sine sweeps
                        for (float sign : {1.0f, -1.0f}) {
                            dsp.reset();
                            const size_t total = settle_frames + measure_frames;
                            std::vector<float> in_l(total), in_r(total), out_l(total), out_r(total);
                            for (size_t n = 0; n < total; ++n) {
                                const float s = 0.5f * static_cast<float>(
                                    std::cos(2.0 * PI * f * double(n) / double(rate)));
                                in_l[n] = s;
                                in_r[n] = sign * s;
                            }
                            dsp.process_planar(in_l.data(), in_r.data(), out_l.data(), out_r.data(), total);

                            std::complex<double> acc{0.0, 0.0};
                            for (size_t k = 0; k < measure_frames; ++k) {
                                const size_t n = settle_frames + k;
                                const double angle = -2.0 * PI * double(bin) * double(k) / double(measure_frames);
                                acc += double(out_l[n]) * std::polar(1.0, angle);
                            }
                            // Input cosine amplitude is 0.5, so positive-frequency Fourier coefficient of input is 0.25 * measure_frames * e^{j*phi0}
                            const double measured_mag = std::abs(acc) / (0.25 * double(measure_frames));
                            const double measured_db = 20.0 * std::log10(std::max(1e-6, measured_mag));
                            const double target_db = (sign > 0.0f) ? expected.mono_db() : expected.side_db();
                            assert(std::abs(measured_db - target_db) < 0.02);
                        }

                        // 2. Left-only sine to verify phase_deg() between direct (out_l) and cross (out_r)
                        if (enabled) {
                            dsp.reset();
                            const size_t total = settle_frames + measure_frames;
                            std::vector<float> in(total * 2, 0.0f), out(total * 2, 0.0f);
                            for (size_t n = 0; n < total; ++n) {
                                in[2 * n] = 0.5f * static_cast<float>(
                                    std::cos(2.0 * PI * f * double(n) / double(rate)));
                            }
                            dsp.process_interleaved(in.data(), out.data(), total);
                            std::complex<double> acc_d{0.0, 0.0}, acc_c{0.0, 0.0};
                            for (size_t k = 0; k < measure_frames; ++k) {
                                const size_t n = settle_frames + k;
                                const double angle = -2.0 * PI * double(bin) * double(k) / double(measure_frames);
                                const auto w = std::polar(1.0, angle);
                                acc_d += double(out[2 * n]) * w;
                                acc_c += double(out[2 * n + 1]) * w;
                            }
                            if (std::abs(acc_c) > 1e-4 * double(measure_frames)) {
                                const double actual_deg = wrap_phase_rad(std::arg(acc_c) - std::arg(acc_d)) * (180.0 / PI);
                                const double diff_deg = wrap_phase_rad((actual_deg - expected.phase_deg()) * (PI / 180.0)) * (180.0 / PI);
                                assert(std::abs(diff_deg) < 0.2);
                            }
                        }
                    }
                }
            }
        }
    }
}

static void test_group_delay_slot_and_adversarial_inputs() {
    // 1. Adding +250 us delay increases low-frequency group_delay_us by ~250 us.
    {
        CrossfeedDSP dsp0, dsp250;
        assert(dsp0.set_all_params(48000.f, -9.5f, 650.f, 0.f, true));
        assert(dsp250.set_all_params(48000.f, -9.5f, 650.f, 250.f, true));
        const double gd0 = group_delay_us(dsp0.get_params(), 100.0);
        const double gd250 = group_delay_us(dsp250.get_params(), 100.0);
        assert(gd0 > 100.0 && gd0 < 500.0);
        assert(std::abs((gd250 - gd0) - 250.0) < 2.0);
    }

    // 2. Stored A/B slot response stays updated across sample-rate & shared preamp changes.
    {
        CrossfeedDSP dsp;
        assert(dsp.set_all_params(48000.f, -6.0f, 850.f, 140.f, false)); // Stored while bypassed!
        assert(dsp.store_slot(0));
        dsp.request_sample_rate(96000);
        assert(dsp.service_sample_rate());
        assert(dsp.set_preamp_db(-4.5f));
        assert(dsp.set_level_db(-18.0f));

        FilterParams slot_a;
        assert(dsp.get_slot(0, slot_a));
        assert(slot_a.enabled);
        assert(slot_a.sample_rate == 96000.f);
        assert(slot_a.preamp_db == -4.5f);

        assert(dsp.recall_slot(0));
        const auto recalled = dsp.get_params();
        for (double f : {50.0, 410.0, 1500.0, 8000.0}) {
            const auto ra = response_at(slot_a, f);
            const auto rr = response_at(recalled, f);
            assert(std::abs(ra.mono_db() - rr.mono_db()) < 1e-6);
            assert(std::abs(ra.side_db() - rr.side_db()) < 1e-6);
            assert(std::abs(ra.phase_deg() - rr.phase_deg()) < 1e-6);
        }
    }

    // 3. Adversarial & boundary inputs: zero NaN/Inf leaks and zero phase-wrap hangs.
    assert(wrap_phase_rad(std::numeric_limits<double>::quiet_NaN()) == 0.0);
    assert(wrap_phase_rad(std::numeric_limits<double>::infinity()) == 0.0);
    assert(wrap_phase_rad(-std::numeric_limits<double>::infinity()) == 0.0);
    assert(std::abs(wrap_phase_rad(1e15)) <= PI + 1e-9);
    assert(std::abs(wrap_phase_rad(-PI) - PI) < 1e-12);

    CrossfeedDSP valid_dsp;
    assert(valid_dsp.set_all_params(8000.f, -9.5f, 650.f, 200.f, true));
    const auto vp = valid_dsp.get_params();
    for (double bad_f : {-500.0, 0.0, 0.5, 1.0, 3999.5, 4000.0, 4500.0,
                         std::numeric_limits<double>::quiet_NaN(),
                         std::numeric_limits<double>::infinity(),
                         -std::numeric_limits<double>::infinity()}) {
        const auto r = response_at(vp, bad_f);
        assert(std::isfinite(r.mono_db()) && std::isfinite(r.side_db()) && std::isfinite(r.phase_deg()));
        const double gd = group_delay_us(vp, bad_f);
        assert(std::isfinite(gd));
    }

    FilterParams corrupt = vp;
    corrupt.sample_rate = 0.0f;
    assert(std::isfinite(response_at(corrupt, 440.0).mono_db()));
    assert(group_delay_us(corrupt, 440.0) == 0.0);

    corrupt = vp;
    corrupt.cross_coeffs.a1 = -1.0f; // Pole on DC
    assert(std::isfinite(response_at(corrupt, 0.0).mono_db()));

    corrupt = vp;
    corrupt.preamp_linear = std::numeric_limits<float>::quiet_NaN();
    corrupt.delay_samples = 99999.0f;
    assert(std::isfinite(response_at(corrupt, 440.0).mono_db()));
    assert(std::isfinite(StereoResponse{{std::numeric_limits<double>::infinity(), 0.0}, {1.0, 0.0}}.mono_db()));
    assert(std::isfinite(StereoResponse{{std::numeric_limits<double>::quiet_NaN(), 0.0}, {1.0, 0.0}}.phase_deg()));
}

int main() {
    test_complementary_and_dc_separation();
    test_impulse_dft_all_regimes();
    test_steady_state_sine_sweeps();
    test_group_delay_slot_and_adversarial_inputs();
    std::cout << "PASS: response.hpp matches CrossfeedDSP impulse DFTs and steady-state sine sweeps across all presets, fractional delays, modes, and 8–192 kHz; boundary/NaN/Inf inputs stay finite.\n";
}
