#include "dsp.hpp"
#include "config.hpp"
#include <fstream>
#include "presets.hpp"
#include "audio_math.hpp"
#include "alsa_backend.hpp"
#include <limits>
#include <array>

#include <iostream>
#include <cmath>
#include <cassert>
#include <complex>
#include <vector>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <algorithm>
#include <thread>
#include <atomic>

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#include <xmmintrin.h>
#include <pmmintrin.h>
#endif

namespace fs = std::filesystem;
using namespace crossfeed;

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

// Utility: bit-level IEEE-754 float inspection (immune to -ffast-math optimizations)
static inline bool is_nan_or_inf(float x) noexcept {
    uint32_t b;
    std::memcpy(&b, &x, sizeof(b));
    return ((b >> 23) & 0xFF) == 0xFF;
}

static inline bool is_denormal(float x) noexcept {
    uint32_t b;
    std::memcpy(&b, &x, sizeof(b));
    return ((b >> 23) & 0xFF) == 0 && (b & 0x7FFFFF) != 0;
}

static inline bool is_invalid_float(float x) noexcept {
    return is_nan_or_inf(x) || is_denormal(x);
}

// Compute frequency response H(e^{j*w}) of 1st-order IIR filter
static std::complex<double> onepole_transfer_function(const OnePoleCoeffs& c, double f, double fs) {
    const double w = 2.0 * M_PI * f / fs;
    const std::complex<double> z1(std::cos(-w), std::sin(-w));
    const std::complex<double> num = static_cast<double>(c.b0) + static_cast<double>(c.b1) * z1;
    const std::complex<double> den = 1.0 + static_cast<double>(c.a1) * z1;
    return num / den;
}

static void test_onepole_lowpass() {
    std::cout << "[TEST] 1st-Order Low-Pass Filter..." << std::endl;

    const float sample_rates[] = {44100.0f, 48000.0f, 96000.0f};
    const float cutoffs[] = {400.0f, 700.0f, 2000.0f};

    for (float fs : sample_rates) {
        for (float fc : cutoffs) {
            OnePoleCoeffs coeffs;
            CrossfeedDSP::compute_lowpass_1p(coeffs, fs, fc);

            // 1. DC gain check (f = 0): unity gain (1.0)
            const double h_dc = std::abs(onepole_transfer_function(coeffs, 0.0, fs));
            assert(std::abs(h_dc - 1.0) < 1e-4);

            // 2. Cutoff frequency gain check: ~ -3.01 dB (1/sqrt(2))
            const double h_fc = std::abs(onepole_transfer_function(coeffs, fc, fs));
            assert(std::abs(h_fc - 0.70710678) < 1e-3);

            // 3. Nyquist attenuation: strongly attenuated (zero at Nyquist)
            const double h_nyq = std::abs(onepole_transfer_function(coeffs, fs * 0.5, fs));
            assert(h_nyq < 1e-4);

            // 4. Time-domain simulation
            OnePole f;
            float dc_out = 0.0f;
            for (int i = 0; i < 2000; ++i) dc_out = f.process(1.0f, coeffs);
            assert(std::abs(dc_out - 1.0f) < 1e-4f);

            f.reset();
            float nyq_out = 0.0f;
            for (int i = 0; i < 2000; ++i) nyq_out = f.process((i % 2 == 0) ? 1.0f : -1.0f, coeffs);
            assert(std::abs(nyq_out) < 1e-3f);
        }
    }

    std::cout << "  PASS: 1st-order low-pass DC gain = 1.0, -3 dB at cutoff, attenuated at Nyquist" << std::endl;
}

static void test_delay_line_interpolation_and_wrap() {
    std::cout << "[TEST] DelayLine Sub-Sample Interpolation and Wrap-Around..." << std::endl;

    DelayLine dl;
    dl.reset();

    // 1. Basic write and integer delays
    dl.write(10.0f); // 4 steps ago
    dl.write(20.0f); // 3 steps ago
    dl.write(30.0f); // 2 steps ago
    dl.write(40.0f); // 1 step ago
    dl.write(50.0f); // 0 steps ago (most recent)

    assert(dl.read(0.0f) == 50.0f);
    assert(dl.read(1.0f) == 40.0f);
    assert(dl.read(2.0f) == 30.0f);
    assert(dl.read(3.0f) == 20.0f);
    assert(dl.read(4.0f) == 10.0f);

    // 2. Sub-sample linear interpolation at 2.5f
    // sample 2 is 30.0f, sample 3 is 20.0f -> 0.5 * 30.0 + 0.5 * 20.0 = 25.0f
    float read_2_5 = dl.read(2.5f);
    assert(std::abs(read_2_5 - 25.0f) < 1e-6f);

    // Fractional interpolation weights
    float read_2_25 = dl.read(2.25f); // 0.75 * 30.0 + 0.25 * 20.0 = 27.5f
    assert(std::abs(read_2_25 - 27.5f) < 1e-6f);

    float read_2_75 = dl.read(2.75f); // 0.25 * 30.0 + 0.75 * 20.0 = 22.5f
    assert(std::abs(read_2_75 - 22.5f) < 1e-6f);

    // 3. Step impulse test
    dl.reset();
    dl.write(0.0f);
    dl.write(0.0f);
    dl.write(1.0f); // impulse at delay 2
    dl.write(0.0f);
    dl.write(0.0f);

    assert(dl.read(2.0f) == 1.0f);
    assert(dl.read(3.0f) == 0.0f);
    assert(std::abs(dl.read(2.5f) - 0.5625f) < 1e-6f); // Hermite cubic h0(0.5)

    // 4. Circular buffer wrap-around past index 2048
    dl.reset();
    constexpr size_t TOTAL_SAMPLES = 5000;
    for (size_t i = 0; i < TOTAL_SAMPLES; ++i) {
        dl.write(static_cast<float>(i));
    }
    // Most recently written sample is (TOTAL_SAMPLES - 1)
    const float last_val = static_cast<float>(TOTAL_SAMPLES - 1);

    for (int d = 0; d < 1000; ++d) {
        float expected = last_val - static_cast<float>(d);
        float actual = dl.read(static_cast<float>(d));
        assert(std::abs(actual - expected) < 1e-4f);
    }

    // Fractional read across buffer boundaries
    float wrap_frac = dl.read(2.5f);
    assert(std::abs(wrap_frac - (last_val - 2.5f)) < 1e-4f);

    std::cout << "  PASS: DelayLine fractional interpolation and circular wrap verified" << std::endl;
}

static void test_crossfeed_dsp_stability() {
    std::cout << "[TEST] CrossfeedDSP Processing Stability (48,000 frames)..." << std::endl;

    CrossfeedDSP dsp;
    constexpr size_t FRAMES = 48000;

    for (float delay_us : {0.0f, 280.0f}) {
        dsp.set_all_params(48000.0f, -10.0f, 700.0f, delay_us, true);

        // --- 1. Interleaved Silence ---
        dsp.reset();
        std::vector<float> in_silence(FRAMES * 2, 0.0f);
        std::vector<float> out_silence(FRAMES * 2, 0.0f);
        dsp.process_interleaved(in_silence.data(), out_silence.data(), FRAMES);
        for (size_t i = 0; i < FRAMES * 2; ++i) {
            assert(!is_invalid_float(out_silence[i]));
            assert(out_silence[i] == 0.0f);
        }

        // --- 2. Interleaved Impulse ---
        dsp.reset();
        std::vector<float> in_impulse(FRAMES * 2, 0.0f);
        in_impulse[0] = 1.0f; // Left impulse
        in_impulse[1] = 0.5f; // Right impulse
        std::vector<float> out_impulse(FRAMES * 2, 0.0f);
        dsp.process_interleaved(in_impulse.data(), out_impulse.data(), FRAMES);
        for (size_t i = 0; i < FRAMES * 2; ++i) {
            assert(!is_invalid_float(out_impulse[i]));
        }

        // --- 3. Planar Silence ---
        dsp.reset();
        std::vector<float> in_l_silence(FRAMES, 0.0f), in_r_silence(FRAMES, 0.0f);
        std::vector<float> out_l_silence(FRAMES, 0.0f), out_r_silence(FRAMES, 0.0f);
        dsp.process_planar(in_l_silence.data(), in_r_silence.data(),
                           out_l_silence.data(), out_r_silence.data(), FRAMES);
        for (size_t i = 0; i < FRAMES; ++i) {
            assert(!is_invalid_float(out_l_silence[i]));
            assert(!is_invalid_float(out_r_silence[i]));
            assert(out_l_silence[i] == 0.0f);
            assert(out_r_silence[i] == 0.0f);
        }

        // --- 4. Planar Impulse ---
        dsp.reset();
        std::vector<float> in_l_impulse(FRAMES, 0.0f), in_r_impulse(FRAMES, 0.0f);
        in_l_impulse[0] = 1.0f;
        in_r_impulse[0] = 0.0f;
        std::vector<float> out_l_impulse(FRAMES, 0.0f), out_r_impulse(FRAMES, 0.0f);
        dsp.process_planar(in_l_impulse.data(), in_r_impulse.data(),
                           out_l_impulse.data(), out_r_impulse.data(), FRAMES);
        for (size_t i = 0; i < FRAMES; ++i) {
            assert(!is_invalid_float(out_l_impulse[i]));
            assert(!is_invalid_float(out_r_impulse[i]));
        }
    }

    // --- 5. Pure-mode bypass (the loop above ends with effects off) ---
    dsp.set_enabled(false);
    assert(!dsp.is_enabled());
    std::vector<float> test_in(256 * 2, 0.75f);
    std::vector<float> test_out(256 * 2, 0.0f);
    for (int block = 0; block < 5; ++block)
        dsp.process_interleaved(test_in.data(), test_out.data(), 256);
    for (size_t i = 0; i < 256 * 2; ++i) {
        assert(test_out[i] == 0.75f);
    }

    std::cout << "  PASS: Silence and impulse processed with no NaN, Inf, or denormals" << std::endl;
}

static void test_config_state_roundtrip() {
    std::cout << "[TEST] Config State Round-Trip..." << std::endl;

    // Use isolated temp directory for XDG_CONFIG_HOME
    std::string template_path = (fs::temp_directory_path() / "crossfeed-config-XXXXXX").string();
    char* created = mkdtemp(template_path.data());
    assert(created);
    fs::path tmp_dir(created);

    const char* prev_xdg = std::getenv("XDG_CONFIG_HOME");
    std::string prev_xdg_val = prev_xdg ? prev_xdg : "";
    setenv("XDG_CONFIG_HOME", tmp_dir.c_str(), 1);

    ConfigState orig;
    orig.enabled = false;
    orig.level_db = -18.5f;
    orig.freq_hz = 620.0f;
    orig.delay_us = 340.0f;
    orig.preamp_db = -3.2f;
    orig.limiter = true;
    orig.backend = "alsa";
    orig.target_sink = "test_sink_device_0";
    orig.sample_rate = 96000;
    orig.buffer_frames = 1024;

    bool saved = Config::save_state(orig);
    assert(saved);
    assert(fs::exists(Config::get_state_file_path()));

    ConfigState loaded;
    // Overwrite with initial dummies to ensure values are actually read from file
    loaded.enabled = true;
    loaded.level_db = 0.0f;
    loaded.freq_hz = 0.0f;
    loaded.delay_us = 0.0f;
    loaded.preamp_db = 0.0f;
    loaded.limiter = false;
    loaded.backend = "";
    loaded.target_sink = "";
    loaded.sample_rate = 0;
    loaded.buffer_frames = 0;

    bool loaded_ok = Config::load_state(loaded);
    assert(loaded_ok);

    assert(loaded.enabled == orig.enabled);
    assert(std::abs(loaded.level_db - orig.level_db) < 1e-4f);
    assert(std::abs(loaded.freq_hz - orig.freq_hz) < 1e-4f);
    assert(std::abs(loaded.delay_us - orig.delay_us) < 1e-4f);
    assert(std::abs(loaded.preamp_db - orig.preamp_db) < 1e-4f);
    assert(loaded.limiter == orig.limiter);
    assert(loaded.backend == orig.backend);
    assert(loaded.target_sink == orig.target_sink);
    assert(loaded.sample_rate == orig.sample_rate);
    assert(loaded.buffer_frames == orig.buffer_frames);

    // Cleanup
    fs::remove_all(tmp_dir);
    if (!prev_xdg_val.empty()) {
        setenv("XDG_CONFIG_HOME", prev_xdg_val.c_str(), 1);
    } else {
        unsetenv("XDG_CONFIG_HOME");
    }

    std::cout << "  PASS: ConfigState successfully saved, reloaded, and matched" << std::endl;
}

static void test_lockfree_concurrent_processing() {
    std::cout << "[TEST] Lock-Free Concurrent Parameter Updates & Audio Processing..." << std::endl;

    CrossfeedDSP dsp;
    std::atomic<bool> stop_flag{false};
    constexpr size_t BLOCK_FRAMES = 256;
    std::atomic<size_t> blocks_processed{0};

    // Thread 1: Real-time Audio Processing Thread
    std::thread audio_thread([&]() {
        std::vector<float> in_buf(BLOCK_FRAMES * 2, 0.5f);
        std::vector<float> out_buf(BLOCK_FRAMES * 2, 0.0f);
        std::vector<float> in_l(BLOCK_FRAMES, 0.5f), in_r(BLOCK_FRAMES, -0.5f);
        std::vector<float> out_l(BLOCK_FRAMES, 0.0f), out_r(BLOCK_FRAMES, 0.0f);

        while (!stop_flag.load(std::memory_order_relaxed)) {
            if (blocks_processed.load() % 16 == 0)
                dsp.request_sample_rate(blocks_processed.load() % 32 == 0 ? 48000 : 96000);
            dsp.process_interleaved(in_buf.data(), out_buf.data(), BLOCK_FRAMES);
            for (float s : out_buf) {
                assert(!is_invalid_float(s));
            }

            dsp.process_planar(in_l.data(), in_r.data(), out_l.data(), out_r.data(), BLOCK_FRAMES);
            for (size_t i = 0; i < BLOCK_FRAMES; ++i) {
                assert(!is_invalid_float(out_l[i]));
                assert(!is_invalid_float(out_r[i]));
            }

            blocks_processed.fetch_add(1, std::memory_order_relaxed);
        }
    });

    while (blocks_processed.load() == 0) std::this_thread::yield();

    // Thread 2: Writer Thread updating various individual parameters
    std::thread writer_thread_1([&]() {
        for (int i = 0; i < 500 && !stop_flag.load(std::memory_order_relaxed); ++i) {
            float level = -6.0f - static_cast<float>(i % 20);
            float freq = 300.0f + static_cast<float>((i * 17) % 1500);
            dsp.set_level_db(level);
            dsp.set_freq_hz(freq);
            dsp.set_delay_us(static_cast<float>((i * 23) % 500));
            dsp.set_preamp_db(-1.0f - static_cast<float>(i % 5));
            dsp.set_limiter(i % 2 == 0);
            dsp.set_enabled(i % 3 != 0);
            std::this_thread::yield();
        }
    });

    // Thread 3: Writer Thread calling set_all_params, set_params, and reset
    std::thread writer_thread_2([&]() {
        for (int i = 0; i < 500 && !stop_flag.load(std::memory_order_relaxed); ++i) {
            dsp.service_sample_rate();
            if (i % 5 == 0) {
                dsp.reset();
            }
            dsp.set_params(48000.0f, -12.0f, 650.0f, true);
            dsp.set_all_params(44100.0f, -15.0f, 750.0f, 280.0f, true, true);
            std::this_thread::yield();
        }
    });

    writer_thread_1.join();
    writer_thread_2.join();
    stop_flag.store(true, std::memory_order_relaxed);
    audio_thread.join();

    assert(blocks_processed.load() > 0);
    std::cout << "  PASS: Concurrently updated parameters across multiple threads while processing "
              << blocks_processed.load() << " audio blocks with finite outputs (run test-tsan to check races)" << std::endl;
}

static void test_presets() {
    std::cout << "[TEST] Presets Lookup & Detection..." << std::endl;

    // 1. find_preset lookup
    assert(find_preset("meier") != nullptr);
    assert(std::string(find_preset("meier")->name) == "Jan Meier");
    assert(find_preset("Jan Meier") != nullptr);
    assert(find_preset("chumoy") != nullptr);
    assert(find_preset("bs2b") != nullptr);
    assert(std::string(find_preset("bs2b")->name) == "Bauer BS2B");
    assert(find_preset("linkwitz") != nullptr);
    assert(find_preset("studio") != nullptr);
    assert(find_preset("Studio 30°") != nullptr);
    assert(find_preset("jm1") != nullptr);
    assert(find_preset("diffuse") != nullptr);
    assert(find_preset("unknown_nonexistent") == nullptr);

    // 2. detect_active_preset matching
    const auto* p_meier = detect_active_preset(-9.5f, 650.0f, 0.0f);
    assert(p_meier != nullptr && std::string(p_meier->id) == "meier");

    // JM-1 Diffuse
    const auto* p_jm1 = detect_active_preset(-10.0f, 750.0f, 0.0f);
    assert(p_jm1 != nullptr && std::string(p_jm1->id) == "jm1");

    // Linkwitz (70 us)
    const auto* p_linkwitz = detect_active_preset(-7.0f, 1200.0f, 70.0f);
    assert(p_linkwitz != nullptr && std::string(p_linkwitz->id) == "linkwitz");

    // Tolerant matching (within small float tolerances)
    const auto* p_meier_tol = detect_active_preset(-9.52f, 651.0f, 1.0f);
    assert(p_meier_tol != nullptr && std::string(p_meier_tol->id) == "meier");

    // Bauer BS2B
    const auto* p_bs2b = detect_active_preset(-4.5f, 700.0f, 0.0f);
    assert(p_bs2b != nullptr && std::string(p_bs2b->id) == "bs2b");

    // Custom values differing from all presets -> nullptr
    assert(detect_active_preset(-20.0f, 400.0f, 100.0f) == nullptr);
    assert(detect_active_preset(-9.5f, 650.0f, 280.0f) == nullptr);

    std::cout << "  PASS: Preset lookup, ID matching, and tolerance detection verified" << std::endl;
}

static bool stable_1p(const OnePoleCoeffs& c) {
    return std::abs(static_cast<double>(c.a1)) < 1.0;
}

static void test_parameter_boundaries() {
    std::cout << "[TEST] Finite validation, Nyquist limits, and 192 kHz precision...\n";
    CrossfeedDSP dsp;
    const auto initial = dsp.get_params();
    for (float bad : {std::numeric_limits<float>::quiet_NaN(),
                      std::numeric_limits<float>::infinity(),
                      -std::numeric_limits<float>::infinity()}) {
        assert(!dsp.set_level_db(bad));
        assert(!dsp.set_freq_hz(bad));
        assert(!dsp.set_delay_us(bad));
        assert(!dsp.set_preamp_db(bad));
        assert(!dsp.set_params(bad, -10, 700, true));
        assert(dsp.get_params().generation == initial.generation);
        DelayLine delay;
        assert(delay.read(bad) == 0.0f);
    }
    assert(!dsp.set_params(0, -10, 700, true));
    assert(!dsp.set_params(384000, -10, 700, true));
    for (float rate : {8000.f, 11025.f, 16000.f, 44100.f, 48000.f, 96000.f, 192000.f}) {
        for (float cutoff : {200.f, 650.f, 4000.f}) {
            assert(dsp.set_all_params(rate, -9.5f, cutoff, 800, true, true));
            const auto p = dsp.get_params();
            assert(p.freq_hz <= rate * .45f);
            assert(p.delay_us == MAX_DELAY_US);
            assert(stable_1p(p.cross_coeffs));
            const auto lp = onepole_transfer_function(p.cross_coeffs, 0, rate);
            assert(std::abs(lp.real() - 1.0) < 1e-4);
            const double direct_dc = 1.0 - static_cast<double>(p.cross_gain) * lp.real();
            const double cross_dc = static_cast<double>(p.cross_gain) * lp.real();
            const double dc_sep = 20.0 * std::log10(direct_dc / cross_dc);
            assert(std::abs(dc_sep - 9.5) < 0.01);
            dsp.reset();
            std::vector<float> input(32768 * 2, 0.f), output(input.size());
            input[0] = 1.f;
            dsp.process_interleaved(input.data(), output.data(), 32768);
            for (float x : output) assert(!is_invalid_float(x) && std::abs(x) < 2.f);
        }
    }
    OnePoleCoeffs invalid;
    CrossfeedDSP::compute_lowpass_1p(invalid, 8000, 5000);
    assert(invalid.b0 == 1.f && invalid.b1 == 0.f && invalid.a1 == 0.f); // Public helper fails closed to identity.
}

static std::complex<double> cross_response(const FilterParams& p, double f) {
    const double omega = 2.0 * M_PI * f / p.sample_rate;
    const auto z = std::exp(std::complex<double>(0, -omega));
    const int integer = static_cast<int>(p.delay_samples);
    const double fraction = p.delay_samples - integer;
    auto h = static_cast<double>(p.cross_gain) * onepole_transfer_function(p.cross_coeffs, f, p.sample_rate);
    if (p.delay_samples > 0.0f) {
        std::complex<double> frac_filter;
        if (integer < 1) {
            frac_filter = 1.0 - fraction + fraction * z;
        } else {
            const double f_frac = fraction;
            const double h_minus1 = -0.5 * f_frac * f_frac * f_frac + 1.0 * f_frac * f_frac - 0.5 * f_frac;
            const double h_0 = 1.5 * f_frac * f_frac * f_frac - 2.5 * f_frac * f_frac + 1.0;
            const double h_1 = -1.5 * f_frac * f_frac * f_frac + 2.0 * f_frac * f_frac + 0.5 * f_frac;
            const double h_2 = 0.5 * f_frac * f_frac * f_frac - 0.5 * f_frac * f_frac;
            frac_filter = h_minus1 * std::conj(z) + h_0 + h_1 * z + h_2 * z * z;
        }
        h *= std::pow(z, integer) * frac_filter;
    }
    return h;
}

static void test_full_chain_response() {
    std::cout << "[TEST] Complementary crossfeed impulse, DC separation, flat mono, and planar/interleaved equivalence...\n";
    constexpr size_t frames = 32768;
    for (float delay_us : {0.0f, 280.0f}) {
        for (float side : {1.f, -1.f}) {
            CrossfeedDSP dsp, planar;
            for (auto* engine : {&dsp, &planar})
                assert(engine->set_all_params(48000, -9.5f, 650, delay_us, true));
            auto p = dsp.get_params();
            std::vector<float> in(frames * 2, 0.f), out(in.size()), l(frames, 0.f), r(frames, 0.f), ol(frames), oright(frames);
            in[0] = l[0] = 1.f; in[1] = r[0] = side;
            dsp.process_interleaved(in.data(), out.data(), frames);
            planar.process_planar(l.data(), r.data(), ol.data(), oright.data(), frames);
            for (size_t n = 0; n < frames; ++n) {
                assert(out[2*n] == ol[n] && out[2*n+1] == oright[n]);
            }
            for (double f : {0., 200., 410., 650., 1500., 5000.}) {
                std::complex<double> actual(0, 0);
                const auto step = std::exp(std::complex<double>(0, -2.0 * M_PI * f / p.sample_rate));
                std::complex<double> phase(1, 0);
                for (size_t n = 0; n < frames; ++n, phase *= step) actual += static_cast<double>(ol[n]) * phase;
                const auto lp = onepole_transfer_function(p.cross_coeffs, f, p.sample_rate);
                const auto dir = 1.0 - static_cast<double>(p.cross_gain) * lp;
                const auto expected = (dir + static_cast<double>(side) * cross_response(p, f)) *
                                      static_cast<double>(p.preamp_linear);
                assert(std::abs(actual - expected) < 2e-4);
                if (delay_us == 0.0f && side == 1.f) {
                    // Complementary mono sum is strictly flat 0.00 dB across frequency!
                    const double db = 20.0 * std::log10(std::abs(actual));
                    assert(std::abs(db) < 1e-3);
                }
            }
        }
    }

    // Even at maximum -3.0 dB blend, DC separation stays positive (+3.00 dB), zero inversion!
    CrossfeedDSP max_blend;
    assert(max_blend.set_all_params(48000, -3.0f, 700, 0, true));
    const auto mp = max_blend.get_params();
    const double lp0 = onepole_transfer_function(mp.cross_coeffs, 0, mp.sample_rate).real();
    const double d0 = 1.0 - static_cast<double>(mp.cross_gain) * lp0;
    const double c0 = static_cast<double>(mp.cross_gain) * lp0;
    assert(d0 > c0);
    assert(std::abs(20.0 * std::log10(d0 / c0) - 3.0) < 0.01);
}

static void test_rate_handoff() {
    std::cout << "[TEST] Rate mismatch passthrough and bounded recovery...\n";
    CrossfeedDSP dsp;
    std::array<float, 512> in, out;
    for (size_t i = 0; i < 256; ++i) {
        in[2 * i] = .25f;
        in[2 * i + 1] = -.25f;
    }
    dsp.process_interleaved(in.data(), out.data(), 256);
    dsp.request_sample_rate(96000);
    dsp.process_interleaved(in.data(), out.data(), 256);
    assert(in == out); // Control worker has deliberately not run yet.
    assert(dsp.set_level_db(-15)); // Concurrent control change incorporates requested rate.
    assert(dsp.service_sample_rate());
    assert(dsp.get_sample_rate() == 96000 && dsp.get_level_db() == -15);
    for (int i = 0; i < 20; ++i) dsp.process_interleaved(in.data(), out.data(), 256);
    assert(out != in);
    for (float x : out) assert(!is_invalid_float(x));
    dsp.request_sample_rate(4000);
    assert(!dsp.service_sample_rate());
    dsp.process_interleaved(in.data(), out.data(), 256);
    assert(in == out);
    dsp.request_sample_rate(48000);
    assert(dsp.service_sample_rate());
    for (int i = 0; i < 12; ++i) dsp.process_interleaved(in.data(), out.data(), 256);
    assert(out != in && dsp.get_level_db() == -15);

    // Verify that requested cutoff is clamped to MAX_FREQ_HZ and survives rate transitions:
    assert(dsp.set_all_params(48000, -10.0f, 3800.0f, 280.0f, true, true));
    assert(dsp.get_requested_params().freq_hz == MAX_FREQ_HZ);
    assert(dsp.get_params().freq_hz == MAX_FREQ_HZ);

    // Drop to 8000 Hz and restore to 48000 Hz: cutoff remains MAX_FREQ_HZ (below 0.45 * 8000).
    dsp.request_sample_rate(8000);
    assert(dsp.service_sample_rate());
    assert(dsp.get_params().sample_rate == 8000.0f);
    assert(dsp.get_params().freq_hz == MAX_FREQ_HZ);
    assert(dsp.get_requested_params().freq_hz == MAX_FREQ_HZ);

    dsp.request_sample_rate(48000);
    assert(dsp.service_sample_rate());
    assert(dsp.get_params().sample_rate == 48000.0f);
    assert(dsp.get_params().freq_hz == MAX_FREQ_HZ);
}

static void test_smooth_transitions() {
    std::cout << "[TEST] Smoothed mode, bypass, and parameter changes...\n";
    CrossfeedDSP dsp;
    std::array<float, 128> in, out;
    for (size_t i = 0; i < 64; ++i) {
        in[2 * i] = 0.25f;
        in[2 * i + 1] = -0.25f;
    }
    for (int i = 0; i < 100; ++i) dsp.process_interleaved(in.data(), out.data(), 64);
    float previous = out[126];
    for (int change = 0; change < 8; ++change) {
        dsp.set_all_params(48000, change % 2 ? -3.f : -30.f, change % 2 ? 2000.f : 200.f,
                           change % 2 ? 500.f : 0.f, change % 3 != 0, change % 4 != 0);
        dsp.set_preamp_db(change % 2 ? -6.f : 0.f);
        for (int block = 0; block < 40; ++block) {
            dsp.process_interleaved(in.data(), out.data(), 64);
            for (size_t n = 0; n < 64; ++n) {
                const float sample = out[2*n];
                assert(std::isfinite(sample));
                assert(std::abs(sample - previous) < .015f);
                previous = sample;
            }
        }
    }
    // Updates received during a fade must eventually adopt the latest target.
    dsp.set_enabled(true);
    dsp.process_interleaved(in.data(), out.data(), 64);
    dsp.set_enabled(false);
    dsp.set_preamp_db(0.0f);
    for (int i = 0; i < 60; ++i) dsp.process_interleaved(in.data(), out.data(), 64);
    assert(in == out);
}

static void test_denormal_scope() {
    std::cout << "[TEST] Production denormal policy and caller FP environment restoration...\n";
#if defined(__SSE2__)
    const unsigned original = _mm_getcsr();
    _mm_setcsr(original & ~((1u << 15) | (1u << 6)));
    const unsigned before = _mm_getcsr();
#endif
    CrossfeedDSP dsp;
    std::vector<float> in(96000 * 2, 0.f), out(in.size());
    in[0] = 1.f;
    dsp.process_interleaved(in.data(), out.data(), 96000);
#if defined(__SSE2__)
    assert(_mm_getcsr() == before);
    _mm_setcsr(original);
#endif
    for (float x : out) assert(!is_invalid_float(x));
}

static void test_lookahead_limiter() {
    std::cout << "[TEST] Stereo-linked lookahead limiter ceiling and transparency...\n";
    const float ceiling = LIMITER_CEILING_LINEAR;

    // (a) A 0 dBFS sine pushed +12 dB by preamp is held at the -0.1 dBFS ceiling.
    {
        CrossfeedDSP dsp;
        assert(dsp.set_all_params(48000.0f, -10.0f, 700.0f, 0.0f, false, true));
        assert(dsp.get_limiter());
        dsp.set_preamp_db(12.0f);
        constexpr size_t BLOCK = 256, BLOCKS = 480; // ~2.5 s
        std::vector<float> in(BLOCK * 2), out(BLOCK * 2);
        float peak = 0.0f;
        for (size_t b = 0; b < BLOCKS; ++b) {
            for (size_t i = 0; i < BLOCK; ++i) {
                const float v = std::sin(2.0f * static_cast<float>(M_PI) * 1000.0f *
                                         static_cast<float>(b * BLOCK + i) / 48000.0f);
                in[2 * i] = v;
                in[2 * i + 1] = v;
            }
            dsp.process_interleaved(in.data(), out.data(), BLOCK);
            if (b < 8) continue; // Skip the lookahead window and first convergence.
            for (float x : out) peak = std::max(peak, std::abs(x));
        }
        assert(peak <= ceiling * 1.0001f);
        assert(peak > ceiling * 0.98f); // It limits, it does not mute.
        assert(dsp.get_listening_status().limiter_gain < 0.99f); // Telemetry sees the GR.
    }

    // (b) Left-only overdrive: one shared gain, the L/R ratio is preserved.
    {
        CrossfeedDSP dsp;
        assert(dsp.set_all_params(48000.0f, -10.0f, 700.0f, 0.0f, false, true));
        dsp.set_preamp_db(6.0f);
        std::vector<float> in(512), out(512);
        for (int b = 0; b < 200; ++b) {
            for (size_t i = 0; i < 256; ++i) {
                in[2 * i] = 2.0f;
                in[2 * i + 1] = 0.25f;
            }
            dsp.process_interleaved(in.data(), out.data(), 256);
            if (b < 20) continue;
            for (size_t i = 0; i < 256; ++i) {
                assert(std::abs(out[2 * i]) <= ceiling * 1.0001f);
                assert(std::abs(out[2 * i] * 0.25f - out[2 * i + 1] * 2.0f) < 1e-5f);
            }
        }
        const auto m = dsp.get_listening_status(); // Per-channel telemetry.
        assert(std::abs(m.in_l - 2.0f) < 1e-4f && std::abs(m.in_r - 0.25f) < 1e-4f);
        assert(m.out_l >= m.out_r);
    }

    // (c) Below the threshold the path is bit-transparent (limiter on).
    // Constants are delay-invariant, so they expose any applied gain exactly.
    {
        CrossfeedDSP dsp;
        assert(dsp.set_all_params(48000.0f, -10.0f, 700.0f, 0.0f, false, true));
        std::vector<float> in(512), out(512);
        for (int b = 0; b < 40; ++b) {
            for (size_t i = 0; i < 256; ++i) {
                in[2 * i] = 0.4f;
                in[2 * i + 1] = -0.4f;
            }
            dsp.process_interleaved(in.data(), out.data(), 256);
            if (b < 4) continue; // One lookahead window.
            for (size_t i = 0; i < 512; ++i)
                assert(out[i] == in[i]); // Gain is exactly unity below the ceiling.
        }
    }

    // (d) Inter-sample overs above the ceiling engage the limiter even when
    // every individual sample sits below it.
    {
        CrossfeedDSP dsp;
        assert(dsp.set_all_params(48000.0f, -10.0f, 700.0f, 0.0f, false, true));
        constexpr size_t BLOCK = 256;
        std::vector<float> in(BLOCK * 2), out(BLOCK * 2);
        // Flat-top pattern: every sample is 0.95, but the 4x interpolation
        // between the two 0.95 crests overshoots to ~1.033.
        static const float pattern[4] = {0.3f, 1.0f, 1.0f, 0.3f};
        for (size_t i = 0; i < BLOCK; ++i) {
            const float v = 0.95f * pattern[i % 4];
            in[2 * i] = v;
            in[2 * i + 1] = v;
        }
        for (int b = 0; b < 40; ++b)
            dsp.process_interleaved(in.data(), out.data(), BLOCK);
        const auto meters = dsp.get_listening_status();
        assert(meters.limiter_gain < 0.99f); // The over between samples reduced gain.
        assert(meters.tp_out < 1.0f);        // Output true peak held below 0 dBFS.
        assert(meters.tp_out > 0.9f);        // It limits, it does not mute.
    }
}

// An unsupported negotiated rate must keep audio in dry fallback without
// blocking control updates; the last valid rate stays prepared.
static void test_control_updates_during_unsupported_rate() {
    std::cout << "[TEST] Control updates survive an unsupported negotiated rate...\n";
    CrossfeedDSP dsp;
    assert(dsp.set_all_params(48000, -10.0f, 700.0f, 280.0f, true));
    dsp.request_sample_rate(384000);
    assert(!dsp.service_sample_rate());
    assert(dsp.set_level_db(-20.0f));
    dsp.set_enabled(false);
    assert(dsp.get_level_db() == -20.0f && !dsp.is_enabled());
    assert(dsp.get_sample_rate() == 48000.0f); // Coefficients keep the last valid rate.
    dsp.request_sample_rate(48000);
    assert(dsp.service_sample_rate());
    assert(dsp.get_level_db() == -20.0f && !dsp.is_enabled()); // Writes were not lost.
}

// Publishing identical audio (slot stores, meter resets) must not trigger a
// fade between two engines that sound the same.
static void test_generation_skips_identical_publishes() {
    std::cout << "[TEST] Identical publishes keep the generation...\n";
    CrossfeedDSP dsp;
    assert(dsp.set_all_params(48000, -10.0f, 700.0f, 280.0f, true));
    const uint64_t generation = dsp.get_params().generation;
    assert(dsp.store_slot(0));
    assert(dsp.get_params().generation == generation);
    dsp.reset_meters();
    assert(dsp.get_params().generation == generation);
    assert(dsp.set_level_db(-20.0f));                 // Audible change bumps.
    assert(dsp.get_params().generation == generation + 1);
    assert(dsp.set_preamp_db(-3.0f));                 // Preamp crossfades too.
    assert(dsp.get_params().generation == generation + 2);
    assert(dsp.recall_slot(0));                       // Different sound bumps.
    assert(dsp.get_params().generation == generation + 3);
    assert(dsp.recall_slot(0));                       // Identical recall does not.
    assert(dsp.get_params().generation == generation + 3);
    assert(dsp.get_level_db() == -10.0f);
}

// An unsupported negotiated rate keeps processing on the passthrough path, so
// the envelopes must decay at that rate; a decay latched at unity would pin
// every channel at the first transient until a supported rate returns.
static void test_meter_envelopes_unsupported_rate() {
    std::cout << "[TEST] Meter envelopes decay at an unsupported negotiated rate...\n";
    CrossfeedDSP dsp;
    dsp.set_all_params(48000, -10.0f, 700.0f, 280.0f, false, false);
    dsp.request_sample_rate(384000);
    constexpr size_t B = 512;
    std::vector<float> in(B * 2, 0.0f), out(B * 2);
    in[0] = in[1] = 1.0f;
    dsp.process_interleaved(in.data(), out.data(), B);
    assert(out[0] == 1.0f && out[1] == 1.0f); // Unprepared rate: dry passthrough.
    std::fill(in.begin(), in.end(), 0.0f);
    dsp.process_interleaved(in.data(), out.data(), B);
    assert(dsp.get_listening_status().env_in_l > 0.99f); // The transient is kept.
    for (int block = 0; block < 100; ++block)
        dsp.process_interleaved(in.data(), out.data(), B);
    // ~24 dB/s at 384 kHz: 100 blocks of 512 samples is ~0.13 s ≈ -3.2 dB.
    const float env = dsp.get_listening_status().env_in_l;
    assert(env < 0.9f && env > 0.5f);
}

// The explicit reset clears engine state; envelope peaks and holds published
// before it must not survive as phantom levels in telemetry.
static void test_reset_clears_meter_envelopes() {
    std::cout << "[TEST] Explicit reset clears meter envelopes and holds...\n";
    CrossfeedDSP dsp;
    dsp.set_all_params(48000, -10.0f, 700.0f, 280.0f, false, false);
    constexpr size_t B = 64;
    std::vector<float> in(B * 2, 0.0f), out(B * 2);
    in[0] = in[1] = 1.0f;
    dsp.process_interleaved(in.data(), out.data(), B);
    assert(dsp.get_listening_status().env_in_l > 0.99f); // Decays within the block.
    assert(dsp.get_listening_status().hold_in_l == 1.0f);
    dsp.reset();
    std::fill(in.begin(), in.end(), 0.0f);
    dsp.process_interleaved(in.data(), out.data(), B);
    assert(dsp.get_listening_status().env_in_l == 0.0f);
    assert(dsp.get_listening_status().hold_in_l == 0.0f);
}

// Decaying envelopes keep transients visible to telemetry polls that run
// slower than the audio quantum.
static void test_meter_envelopes() {
    std::cout << "[TEST] Decaying meter envelopes catch transients across blocks...\n";
    CrossfeedDSP dsp;
    dsp.set_all_params(48000, -10.0f, 700.0f, 280.0f, false, false);
    constexpr size_t B = 64;
    std::vector<float> in(B * 2, 0.0f), out(B * 2);
    in[0] = in[1] = 1.0f; // One loud sample in an otherwise silent block.
    dsp.process_interleaved(in.data(), out.data(), B);
    std::fill(in.begin(), in.end(), 0.0f);
    dsp.process_interleaved(in.data(), out.data(), B);
    const auto meters = dsp.get_listening_status();
    assert(meters.in_l == 0.0f);          // Block peak only sees the last block.
    assert(meters.env_in_l > 0.99f);      // Envelope kept the transient (~24 dB/s).
    // Long silence decays the envelope toward the floor.
    for (int block = 0; block < 900; ++block)
        dsp.process_interleaved(in.data(), out.data(), B);
    assert(dsp.get_listening_status().env_in_l < 0.05f);
    // METERS RESET clears the envelopes along with the holds.
    in[0] = in[1] = 1.0f;
    dsp.process_interleaved(in.data(), out.data(), B);
    dsp.reset_meters();
    std::fill(in.begin(), in.end(), 0.0f);
    dsp.process_interleaved(in.data(), out.data(), B);
    assert(dsp.get_listening_status().env_in_l == 0.0f);
    assert(dsp.get_listening_status().input_hold == 0.0f);
}

static void test_input_nan_recovery() {
    std::cout << "[TEST] NaN/Inf input sanitization and state recovery...\n";
    CrossfeedDSP dsp;
    assert(dsp.set_all_params(48000, -10.0f, 700.0f, 280.0f, true));
    constexpr size_t BLOCK = 256;
    std::vector<float> in(BLOCK * 2), out(BLOCK * 2);
    auto fill_sine = [&](size_t sample_offset) {
        for (size_t i = 0; i < BLOCK; ++i) {
            const float v = 0.5f * std::sin(2.0f * static_cast<float>(M_PI) * 440.0f *
                static_cast<float>(sample_offset + i) / 48000.0f);
            in[2 * i] = v;
            in[2 * i + 1] = v;
        }
    };

    // Warm up with valid signal; no invalid-input flag may appear.
    for (size_t b = 0; b < 8; ++b) {
        fill_sine(b * BLOCK);
        dsp.process_interleaved(in.data(), out.data(), BLOCK);
    }
    assert(!dsp.get_listening_status().input_invalid);

    // One block carries NaN and +/-Inf frames among valid samples.
    fill_sine(8 * BLOCK);
    in[2 * 3] = std::numeric_limits<float>::quiet_NaN();
    in[2 * 10 + 1] = std::numeric_limits<float>::infinity();
    in[2 * 20] = -std::numeric_limits<float>::infinity();
    dsp.process_interleaved(in.data(), out.data(), BLOCK);
    for (float x : out) assert(!is_nan_or_inf(x));
    assert(dsp.get_listening_status().input_invalid);

    // All following blocks stay finite and audio processing remains audible.
    for (size_t b = 9; b < 9 + 190; ++b) {
        fill_sine(b * BLOCK);
        dsp.process_interleaved(in.data(), out.data(), BLOCK);
        for (float x : out) assert(!is_nan_or_inf(x));
    }
    float peak = 0.0f;
    for (float x : out) peak = std::max(peak, std::abs(x));
    assert(peak > 0.01f);
    assert(dsp.get_listening_status().input_invalid); // Latched until meters reset.

    // reset_meters clears the latch.
    dsp.reset_meters();
    fill_sine(200 * BLOCK);
    dsp.process_interleaved(in.data(), out.data(), BLOCK);
    assert(!dsp.get_listening_status().input_invalid);

    // The planar path sanitizes the same way.
    std::vector<float> l(BLOCK, 0.4f), r(BLOCK, 0.4f), ol(BLOCK), orr(BLOCK);
    l[7] = std::numeric_limits<float>::quiet_NaN();
    r[9] = std::numeric_limits<float>::infinity();
    dsp.process_planar(l.data(), r.data(), ol.data(), orr.data(), BLOCK);
    for (float x : ol) assert(!is_nan_or_inf(x));
    for (float x : orr) assert(!is_nan_or_inf(x));
    assert(dsp.get_listening_status().input_invalid);
}

static void test_config_fuzz() {
    std::cout << "[TEST] Malformed state files keep defaults, never throw...\n";
    char template_path[] = "/tmp/crossfeed-config-fuzz-XXXXXX";
    assert(mkdtemp(template_path));
    const std::string tmp_dir(template_path);
    const char* prev_xdg = std::getenv("XDG_CONFIG_HOME");
    std::string prev_val = prev_xdg ? prev_xdg : "";
    setenv("XDG_CONFIG_HOME", tmp_dir.c_str(), 1);
    fs::path state = fs::path(tmp_dir) / "pipewire-crossfeed" / "state.json";
    fs::create_directories(state.parent_path());

    const char* cases[] = {
        "{\"level_db\":-8,\"level_db\":-40,\"freq_hz\":900}",         // duplicate keys
        "{\"target_sink\":\"broken\"quote\",\"backend\":\"alsa\"}",   // unterminated string
        "{\"target_sink\":\"a\\\"b\\\"c\"}",                          // embedded quotes (valid JSON, bad name)
        "{\"level_db\":1e300,\"freq_hz\":-1e300,\"sample_rate\":1e300}",
        "{\"buffer_frames\":99999999999999999999}",
        "{ this is not json at all ]",
        "",
    };
    for (const char* text : cases) {
        std::ofstream out(state);
        out << text;
        out.close();
        ConfigState loaded; // Defaults for anything the file fails to supply.
        const bool ok = Config::load_state(loaded);
        assert(ok); // Loading a corrupt file still "loads" (defaults).
        assert(loaded.level_db <= 0.0f && loaded.level_db >= -30.0f);
        assert(loaded.freq_hz >= MIN_FREQ_HZ && loaded.freq_hz <= MAX_FREQ_HZ);
        assert(loaded.sample_rate >= 8000 && loaded.sample_rate <= 192000);
        assert(loaded.buffer_frames >= 1 && loaded.buffer_frames <= 65536);
        // Whatever target_sink came through, saving it again must not corrupt.
        ConfigState next = loaded;
        next.target_sink = "ok.sink";
        assert(Config::save_state(next));
    }

    // Out-of-range but finite values clamp to their DSP ranges at load.
    {
        std::ofstream out(state);
        out << "{\"level_db\":6,\"freq_hz\":99999,\"delay_us\":5000,\"preamp_db\":40}";
        out.close();
        ConfigState loaded;
        assert(Config::load_state(loaded));
        assert(loaded.level_db == MAX_LEVEL_DB);
        assert(loaded.freq_hz == MAX_FREQ_HZ);
        assert(loaded.delay_us == MAX_DELAY_US);
        assert(loaded.preamp_db == 12.0f);
    }

    fs::remove_all(tmp_dir);
    if (!prev_val.empty()) setenv("XDG_CONFIG_HOME", prev_val.c_str(), 1);
    else unsetenv("XDG_CONFIG_HOME");

    std::cout << "  PASS: corrupt or hostile state files never throw or escape bounds\n";
}

static void test_meter_warmup_and_tp_reset() {
    std::cout << "[TEST] Meter sample 0..2 detection and TP history reset...\n";
    // First-3-sample clipping/peak detection: a transient at sample 0 must not be dropped.
    {
        CrossfeedDSP dsp;
        dsp.set_all_params(48000, -10.0f, 700.0f, 0.0f, false, false);
        std::array<float, 16> in{}, out{};
        in[0] = 1.5f;
        in[1] = -1.5f;
        dsp.process_interleaved(in.data(), out.data(), 8);
        const auto m = dsp.get_listening_status();
        assert(m.input_clip && m.output_clip);
        assert(std::abs(m.in_l - 1.5f) < 1e-4f && std::abs(m.in_r - 1.5f) < 1e-4f);
        assert(m.tp_in >= 1.5f && m.env_in_l > 1.4f);
    }
    // Resetting clears true-peak interpolation history so pre-reset transients
    // cannot produce phantom overshoots after reset().
    {
        CrossfeedDSP dsp;
        dsp.set_all_params(48000, -10.0f, 700.0f, 0.0f, false, false);
        std::array<float, 8> spike{0.3f, 0.3f, 1.0f, 1.0f, 1.0f, 1.0f, 0.3f, 0.3f}, out{};
        dsp.process_interleaved(spike.data(), out.data(), 4);
        assert(dsp.get_listening_status().tp_in > 1.01f);
        dsp.reset();
        std::array<float, 16> quiet{}, qout{};
        dsp.process_interleaved(quiet.data(), qout.data(), 8);
        assert(dsp.get_listening_status().tp_in == 0.0f);
    }
}

int main() {
    std::cout << "========================================" << std::endl;
    std::cout << "Running Crossfeed DSP & Core Test Suite" << std::endl;
    std::cout << "========================================" << std::endl;

    test_onepole_lowpass();
    test_delay_line_interpolation_and_wrap();
    test_crossfeed_dsp_stability();
    test_config_state_roundtrip();
    test_lockfree_concurrent_processing();
    test_presets();
    test_parameter_boundaries();
    test_full_chain_response();
    test_rate_handoff();
    test_smooth_transitions();
    test_denormal_scope();
    test_lookahead_limiter();
    test_input_nan_recovery();
    test_control_updates_during_unsupported_rate();
    test_generation_skips_identical_publishes();
    test_meter_envelopes();
    test_meter_envelopes_unsupported_rate();
    test_reset_clears_meter_envelopes();
    test_meter_warmup_and_tp_reset();

    std::cout << "[TEST] ALSA capture/playback rate guard...\n";
    assert(alsa_rates_match(48000, 48000));
    assert(alsa_rates_match(44100, 44100));
    assert(!alsa_rates_match(44100, 48000));
    assert(!alsa_rates_match(48000, 44100));
    assert(!alsa_rates_match(0, 0));
    assert(!alsa_rates_match(48000, 0));
    assert(!alsa_rates_match(0, 48000));
    test_config_fuzz();

    std::cout << "[TEST] True-peak and RMS telemetry...\n";
    {
        // 0 dBFS sine: TP must stay essentially at the sample peak.
        CrossfeedDSP dsp;
        dsp.set_all_params(48000, -10.0f, 700.0f, 0.0f, false, false);
        constexpr size_t B = 256;
        std::vector<float> in(B * 2), out(B * 2);
        float tp = 0, rms = 0;
        for (int block = 0; block < 40; ++block) {
            for (size_t i = 0; i < B; ++i) {
                const float v = std::sin(2.0f * float(M_PI) * 997.0f * (block * B + i) / 48000.0f);
                in[2*i] = v; in[2*i+1] = v;
            }
            dsp.process_interleaved(in.data(), out.data(), B);
            const auto m = dsp.get_listening_status();
            tp = std::max(tp, m.tp_out);
            rms = std::max(rms, m.rms_out);
        }
        const float tp_db = 20.0f * std::log10(std::max(tp, 1e-9f));
        assert(tp_db < 0.1f);   // Sine: no significant inter-sample over.
        // Mono sine at unity (pure bypass): RMS of the stereo pair is
        // sqrt(mean(l^2+r^2)) = sqrt(2 * 0.5) = 1.0 for amplitude-1 channels.
        assert(std::abs(rms - 1.0f) < 0.02f);
    }
    {
        // Hard-clipped signal with genuine inter-sample structure must show
        // TP strictly above the sample peak (Catmull-Rom overshoot).
        CrossfeedDSP dsp;
        dsp.set_all_params(48000, -10.0f, 700.0f, 0.0f, false, false);
        constexpr size_t B = 256;
        std::vector<float> in(B * 2), out(B * 2);
        float tp = 0, sample_peak = 0;
        for (int block = 0; block < 40; ++block) {
            for (size_t i = 0; i < B; ++i) {
                const float v = std::sin(2.0f * float(M_PI) * 3000.0f * (block * B + i) / 48000.0f);
                const float clipped = std::clamp(v * 2.0f, -1.0f, 1.0f);
                in[2*i] = clipped; in[2*i+1] = clipped;
            }
            dsp.process_interleaved(in.data(), out.data(), B);
            const auto m = dsp.get_listening_status();
            tp = std::max(tp, m.tp_out);
            sample_peak = std::max(sample_peak, m.out_l);
        }
        assert(tp > sample_peak);       // Inter-sample over detected.
        assert(tp > 0.9f && tp < 1.3f); // Ballpark, not a calibrated reference.
    }
    {
        // Anti-phase channels: a per-sample "louder channel" series would
        // alternate between L and R and interpolate through values that exist
        // on neither channel, missing each channel's inter-sample over.
        CrossfeedDSP dsp;
        dsp.set_all_params(48000, -10.0f, 700.0f, 0.0f, false, false);
        constexpr size_t B = 256;
        std::vector<float> in(B * 2), out(B * 2);
        // L peaks at samples where R dips and vice versa; each channel's
        // 0.95/0.285 flat-top overshoots to ~1.033 on its own.
        static const float l_pattern[4] = {0.3f, 1.0f, 1.0f, 0.3f};
        static const float r_pattern[4] = {1.0f, -0.3f, -0.3f, 1.0f};
        for (int block = 0; block < 8; ++block) {
            for (size_t i = 0; i < B; ++i) {
                in[2 * i] = 0.95f * l_pattern[i % 4];
                in[2 * i + 1] = 0.95f * r_pattern[i % 4];
            }
            dsp.process_interleaved(in.data(), out.data(), B);
        }
        const float tp = dsp.get_listening_status().tp_in;
        assert(tp > 1.02f); // Per-channel interpolation sees the over (~1.033).
    }

    std::cout << "========================================" << std::endl;
    std::cout << "All DSP and core characterization tests passed!" << std::endl;
    std::cout << "========================================" << std::endl;

    return 0;
}
