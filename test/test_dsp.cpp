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

static void test_delay_line_max_clamp_and_helpers() {
    std::cout << "[TEST] DelayLine max-delay wrap guard, LookaheadRing, PeakHold, and preset edge cases...\n";
    // 1. DelayLine max clamp must never wrap idx3 into delay 0 (newest sample).
    {
        DelayLine dl;
        dl.reset();
        // Fill oldest entries with small values [1..2047] and newest sample (delay 0) with 99999.0f.
        for (size_t i = 0; i < DelayLine::BUFFER_SIZE - 1; ++i) {
            dl.write(1.0f);
        }
        dl.write(99999.0f); // delay 0 = 99999.0f; delays 1..2047 = 1.0f!

        assert(dl.read(0.0f) == 99999.0f);
        assert(dl.read(-5.0f) == 99999.0f);
        assert(dl.read(0.0005f) == 99999.0f);
        assert(std::abs(dl.read(0.5f) - (0.5f * 99999.0f + 0.5f * 1.0f)) < 1e-2f);
        for (float huge_d : {2045.0f, 2045.5f, 2046.0f, 2046.5f, 2047.0f, 5000.0f}) {
            const float val = dl.read(huge_d);
            assert(std::abs(val - 1.0f) < 1e-5f); // Must never touch 99999.0f at delay 0!
        }
    }

    // 2. LookaheadRing and PeakHold boundary & NaN safety.
    {
        LookaheadRing ring;
        ring.configure(0); // Clamps to 1
        assert(ring.process(3.0f) == 0.0f);
        assert(ring.process(7.0f) == 3.0f);
        ring.configure(99999); // Clamps to CAPACITY - 2
        ring.reset();
        assert(ring.process(1.0f) == 0.0f);

        PeakHold hold;
        hold.configure(0); // Clamps to 1
        assert(hold.process(std::numeric_limits<float>::quiet_NaN()) == 0.0f);
        assert(hold.process(2.5f) == 2.5f);
        assert(hold.process(0.5f) == 0.5f);

        hold.configure(4);
        assert(hold.process(1.0f) == 1.0f);
        assert(hold.process(4.0f) == 4.0f);
        assert(hold.process(2.0f) == 4.0f);
        assert(hold.process(std::numeric_limits<float>::quiet_NaN()) == 4.0f);
        assert(hold.process(0.5f) == 4.0f);
        assert(hold.process(0.5f) == 2.0f); // 4.0f expired after 4 samples!
        for (int i = 0; i < 5000; ++i) {
            const float r = hold.process(0.25f);
            assert(std::isfinite(r) && r >= 0.25f);
        }
    }

    // 3. Preset lookup & active detection edge cases.
    {
        assert(find_preset("") == nullptr);
        assert(find_preset("   ---   ") == nullptr);
        assert(find_preset("a") == nullptr);
        assert(find_preset("e") == nullptr);
        assert(find_preset("Meier custom") == nullptr);
        assert(find_preset("not_meier") == nullptr);
        assert(find_preset("invalid_bs2b_99") == nullptr);
        assert(find_preset("jm") != nullptr && std::string(find_preset("jm")->id) == "jm1");
        assert(find_preset("JM-1 Diffuse") != nullptr && std::string(find_preset("JM-1 Diffuse")->id) == "jm1");
        assert(find_preset("bauer") != nullptr && std::string(find_preset("bauer")->id) == "bs2b");
        assert(find_preset("moy") != nullptr && std::string(find_preset("moy")->id) == "chumoy");

        assert(detect_active_preset(std::numeric_limits<float>::quiet_NaN(), 650.f, 0.f) == nullptr);
        assert(detect_active_preset(-9.5f, std::numeric_limits<float>::infinity(), 0.f) == nullptr);
        assert(detect_active_preset(-9.5f, 650.f, -std::numeric_limits<float>::infinity()) == nullptr);
    }
}

static void test_boundary_rates_hops_and_limiter_recovery() {
    std::cout << "[TEST] Boundary/invalid sample rates, mid-fade rate hops, and limiter rate/reset recovery...\n";

    // 1. Exhaustive invalid sample-rate rejection across all setters (including set_snapshot when requested_rate_ != 0).
    {
        CrossfeedDSP dsp;
        dsp.request_sample_rate(48000);
        assert(dsp.service_sample_rate());
        const auto baseline = dsp.get_params();

        const float bad_rates[] = {
            0.0f, -0.0f, -1.0f, -48000.0f, 1.0f, 7999.0f, 7999.99f,
            192000.5f, 192001.0f, 384000.0f,
            std::numeric_limits<float>::denorm_min(),
            -std::numeric_limits<float>::denorm_min(),
            std::numeric_limits<float>::quiet_NaN(),
            std::numeric_limits<float>::signaling_NaN(),
            std::numeric_limits<float>::infinity(),
            -std::numeric_limits<float>::infinity()
        };
        for (float bad : bad_rates) {
            assert(!CrossfeedDSP::valid_sample_rate(bad));
            assert(!dsp.set_params(bad, -10.0f, 700.0f, true));
            assert(!dsp.set_all_params(bad, -10.0f, 700.0f, 100.0f, true, false));
            FilterParams snap = baseline;
            snap.sample_rate = bad;
            snap.level_db = -18.0f;
            assert(!dsp.set_snapshot(snap));
            assert(dsp.get_params().generation == baseline.generation);
            assert(dsp.get_params().level_db == baseline.level_db);
        }

        for (float good : {8000.0f, 44100.0f, 48000.0f, 96000.0f, 192000.0f}) {
            assert(CrossfeedDSP::valid_sample_rate(good));
        }
    }

    // 2. compute_lowpass_1p extreme/subnormal/near-Nyquist pole-on-unit-circle protection.
    {
        for (float fs : {8000.0f, 48000.0f, 192000.0f}) {
            for (float edge_fc : {0.0f, -10.0f, std::numeric_limits<float>::denorm_min(),
                                  1e-6f, fs * 0.5f - 1e-5f, fs * 0.5f, fs,
                                  std::numeric_limits<float>::quiet_NaN(),
                                  std::numeric_limits<float>::infinity()}) {
                OnePoleCoeffs c;
                CrossfeedDSP::compute_lowpass_1p(c, fs, edge_fc);
                assert(!is_invalid_float(c.b0) && !is_invalid_float(c.b1) && !is_invalid_float(c.a1));
                assert(stable_1p(c));
            }
        }
    }

    // 3. unsupported -> valid -> unsupported (including rate = 0, 7999, 192001) & rapid rate hops mid-fade.
    {
        CrossfeedDSP dsp;
        assert(dsp.set_all_params(48000.0f, -6.0f, 900.0f, 200.0f, true, false));
        assert(dsp.set_preamp_db(-6.0f));
        std::array<float, 512> in{}, out{};
        for (size_t i = 0; i < 256; ++i) {
            in[2 * i] = 0.35f;
            in[2 * i + 1] = -0.25f;
        }

        // Start at unsupported rate 0 -> unscaled dry passthrough
        dsp.request_sample_rate(0);
        assert(!dsp.service_sample_rate());
        dsp.process_interleaved(in.data(), out.data(), 256);
        assert(out == in);

        // Transition to valid boundary 8000 Hz -> smooth fade recovery, then hop mid-fade!
        const uint32_t hop_sequence[] = {8000, 44100, 7999, 48000, 96000, 192001, 192000, 0, 48000};
        for (uint32_t r : hop_sequence) {
            dsp.request_sample_rate(r);
            dsp.process_interleaved(in.data(), out.data(), 64); // Unserviced or unsupported
            for (float s : out) assert(!is_invalid_float(s));
            const bool ok = dsp.service_sample_rate();
            assert(ok == CrossfeedDSP::valid_sample_rate(static_cast<float>(r)));
            // Trigger mid-fade parameter update and process partial fade before next hop
            dsp.set_level_db((r % 2 == 0) ? -8.0f : -14.0f);
            for (int b = 0; b < 3; ++b) {
                dsp.process_interleaved(in.data(), out.data(), 64);
                for (float s : out) assert(!is_invalid_float(s) && std::abs(s) <= 1.0f);
            }
        }
    }

    // 4. Regression: 48000 -> unsupported (384000) -> 48000 with limiter ON must purge stale
    // lookahead audio and stale gain reduction, and explicit reset() must reset limiter_gain to 1.0.
    {
        CrossfeedDSP dsp;
        assert(dsp.set_all_params(48000.0f, -9.5f, 650.0f, 0.0f, false, true));
        assert(dsp.set_preamp_db(12.0f));
        std::array<float, 512> loud{}, silent{}, quiet{}, out{};
        loud.fill(0.9f);
        silent.fill(0.0f);
        quiet.fill(0.1f);

        for (int b = 0; b < 10; ++b) dsp.process_interleaved(loud.data(), out.data(), 256);
        assert(dsp.get_listening_status().limiter_gain < 0.5f);

        // Hop to unsupported 384000 Hz while silent, then back to 48000 Hz while silent:
        // zero stale 0.9f samples from the pre-hop 5 ms lookahead ring may replay!
        dsp.request_sample_rate(384000);
        assert(!dsp.service_sample_rate());
        dsp.process_interleaved(silent.data(), out.data(), 256);
        for (float s : out) assert(s == 0.0f);

        dsp.request_sample_rate(48000);
        assert(dsp.service_sample_rate());
        for (int b = 0; b < 6; ++b) {
            dsp.process_interleaved(silent.data(), out.data(), 256);
            for (float s : out) assert(s == 0.0f);
        }

        // Drive heavy limiting again, then call reset() + set preamp 0 dB with quiet signal:
        // limiter_gain must immediately recover to 1.0f without an 80 ms stale-envelope sag!
        for (int b = 0; b < 10; ++b) dsp.process_interleaved(loud.data(), out.data(), 256);
        assert(dsp.get_listening_status().limiter_gain < 0.5f);
        assert(dsp.set_preamp_db(0.0f));
        dsp.reset();
        for (int b = 0; b < 4; ++b) dsp.process_interleaved(quiet.data(), out.data(), 256);
        assert(dsp.get_listening_status().limiter_gain == 1.0f);
        for (float s : out) assert(std::abs(s - 0.1f) < 1e-6f);
    }
}

static void test_nan_inf_subnormal_controls_and_audio_paths() {
    std::cout << "[TEST] NaN, +/-Inf, and subnormals across control parameters and planar/interleaved audio...\n";

    const float sub_pos = std::numeric_limits<float>::denorm_min();
    const float sub_neg = -std::numeric_limits<float>::denorm_min();
    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const float snan = std::numeric_limits<float>::signaling_NaN();
    const float pinf = std::numeric_limits<float>::infinity();
    const float ninf = -std::numeric_limits<float>::infinity();

    // 1. Subnormal control parameters and tiny delay_us that would underflow delay_samples:
    // accepted (finite), clamped/flushed so zero subnormals exist in get_params() or get_requested_params().
    {
        CrossfeedDSP dsp;
        for (float sub : {sub_pos, sub_neg, 1e-40f, -1e-40f, 1e-37f}) {
            assert(dsp.set_level_db(sub));
            assert(dsp.set_freq_hz(sub));
            assert(dsp.set_delay_us(sub));
            assert(dsp.set_preamp_db(sub));
            for (const auto& p : {dsp.get_params(), dsp.get_requested_params()}) {
                assert(!is_invalid_float(p.sample_rate));
                assert(!is_invalid_float(p.level_db));
                assert(!is_invalid_float(p.freq_hz));
                assert(!is_invalid_float(p.delay_us));
                assert(!is_invalid_float(p.preamp_db));
                assert(!is_invalid_float(p.preamp_linear));
                assert(!is_invalid_float(p.cross_gain));
                assert(!is_invalid_float(p.delay_samples));
                assert(!is_invalid_float(p.cross_coeffs.b0));
                assert(!is_invalid_float(p.cross_coeffs.b1));
                assert(!is_invalid_float(p.cross_coeffs.a1));
            }
        }
    }

    // 2. Subnormal input audio samples across active, bypass, mid-fade, AND unsupported-rate passthrough:
    // must flush to +0.0f on BOTH planar and interleaved paths WITHOUT setting input_invalid!
    {
        for (int mode = 0; mode < 4; ++mode) {
            CrossfeedDSP dsp_i, dsp_p;
            for (auto* d : {&dsp_i, &dsp_p}) {
                assert(d->set_all_params(48000.0f, -9.5f, 650.0f, 120.0f, mode != 1, mode == 2));
                if (mode == 3) d->request_sample_rate(192001); // Unsupported passthrough!
            }
            std::array<float, 32> in_i{}, out_i{};
            std::array<float, 16> in_l{}, in_r{}, out_l{}, out_r{};
            for (size_t k = 0; k < 16; ++k) {
                const float v = (k % 2 == 0) ? sub_pos : sub_neg;
                in_i[2 * k] = in_l[k] = v;
                in_i[2 * k + 1] = in_r[k] = -v;
            }
            dsp_i.process_interleaved(in_i.data(), out_i.data(), 16);
            dsp_p.process_planar(in_l.data(), in_r.data(), out_l.data(), out_r.data(), 16);
            for (size_t k = 0; k < 16; ++k) {
                assert(!is_invalid_float(out_i[2 * k]) && out_i[2 * k] == 0.0f);
                assert(!is_invalid_float(out_i[2 * k + 1]) && out_i[2 * k + 1] == 0.0f);
                assert(!is_invalid_float(out_l[k]) && out_l[k] == 0.0f);
                assert(!is_invalid_float(out_r[k]) && out_r[k] == 0.0f);
            }
            assert(!dsp_i.get_listening_status().input_invalid);
            assert(!dsp_p.get_listening_status().input_invalid);
        }
    }

    // 3. Signaling/quiet NaN and +/-Inf across planar & interleaved (including in-place & passthrough)
    {
        for (bool passthrough : {false, true}) {
            CrossfeedDSP dsp_i, dsp_p;
            for (auto* d : {&dsp_i, &dsp_p}) {
                assert(d->set_all_params(48000.0f, -7.0f, 1200.0f, 70.0f, true, true));
                if (passthrough) d->request_sample_rate(0);
            }
            std::array<float, 16> buf_i{qnan, 0.2f, 0.2f, snan, pinf, -0.2f, -0.2f, ninf,
                                        sub_pos, sub_neg, 0.1f, -0.1f, 0.2f, -0.2f, 0.0f, 0.0f};
            std::array<float, 8> buf_l{}, buf_r{};
            for (size_t k = 0; k < 8; ++k) {
                buf_l[k] = buf_i[2 * k];
                buf_r[k] = buf_i[2 * k + 1];
            }
            // In-place processing!
            dsp_i.process_interleaved(buf_i.data(), buf_i.data(), 8);
            dsp_p.process_planar(buf_l.data(), buf_r.data(), buf_l.data(), buf_r.data(), 8);
            for (size_t k = 0; k < 8; ++k) {
                assert(!is_invalid_float(buf_i[2 * k]) && !is_invalid_float(buf_i[2 * k + 1]));
                assert(buf_i[2 * k] == buf_l[k] && buf_i[2 * k + 1] == buf_r[k]);
            }
            assert(dsp_i.get_listening_status().input_invalid);
            assert(dsp_p.get_listening_status().input_invalid);
        }
    }

    // 4. Null-pointer and 0-frame guards on both planar and interleaved paths.
    {
        CrossfeedDSP dsp;
        std::array<float, 8> out_i{};
        out_i.fill(1.0f);
        dsp.process_interleaved(nullptr, out_i.data(), 4);
        for (float x : out_i) assert(x == 0.0f);
        dsp.process_interleaved(out_i.data(), nullptr, 4);
        dsp.process_interleaved(nullptr, nullptr, 0);

        std::array<float, 4> ol{1.f, 1.f, 1.f, 1.f}, orr{1.f, 1.f, 1.f, 1.f};
        dsp.process_planar(nullptr, ol.data(), ol.data(), orr.data(), 4);
        for (size_t k = 0; k < 4; ++k) assert(ol[k] == 0.0f && orr[k] == 0.0f);
        dsp.process_planar(ol.data(), orr.data(), nullptr, orr.data(), 4);
        dsp.process_planar(nullptr, nullptr, nullptr, nullptr, 0);
    }
}

static void test_planar_interleaved_bit_exact_all_scenarios() {
    std::cout << "[TEST] Bit-exact equivalence between process_planar() and process_interleaved() across all scenarios...\n";

    CrossfeedDSP dsp_i, dsp_p;
    for (auto* d : {&dsp_i, &dsp_p}) {
        assert(d->set_all_params(48000.0f, -9.5f, 650.0f, 0.0f, true, false));
    }

    size_t sample_cursor = 0;
    auto run_step = [&](size_t frames, bool inject_poison = false) {
        std::vector<float> in_i(frames * 2), out_i(frames * 2);
        std::vector<float> in_l(frames), in_r(frames), out_l(frames), out_r(frames);
        for (size_t n = 0; n < frames; ++n) {
            const float t = static_cast<float>(sample_cursor + n);
            float l = 0.6f * std::sin(2.0f * float(M_PI) * 310.0f * t / 48000.0f) +
                      0.35f * std::cos(2.0f * float(M_PI) * 2400.0f * t / 48000.0f);
            float r = -0.5f * std::cos(2.0f * float(M_PI) * 520.0f * t / 48000.0f) +
                      0.4f * std::sin(2.0f * float(M_PI) * 4100.0f * t / 48000.0f);
            if (inject_poison && n == 0) l = std::numeric_limits<float>::quiet_NaN();
            if (inject_poison && n == frames / 2) r = std::numeric_limits<float>::denorm_min();
            in_i[2 * n] = in_l[n] = l;
            in_i[2 * n + 1] = in_r[n] = r;
        }
        sample_cursor += frames;
        dsp_i.process_interleaved(in_i.data(), out_i.data(), frames);
        dsp_p.process_planar(in_l.data(), in_r.data(), out_l.data(), out_r.data(), frames);
        for (size_t n = 0; n < frames; ++n) {
            assert(!is_invalid_float(out_i[2 * n]) && !is_invalid_float(out_i[2 * n + 1]));
            assert(std::memcmp(&out_i[2 * n], &out_l[n], sizeof(float)) == 0);
            assert(std::memcmp(&out_i[2 * n + 1], &out_r[n], sizeof(float)) == 0);
        }
        const auto mi = dsp_i.get_listening_status();
        const auto mp = dsp_p.get_listening_status();
        auto eq_f = [](float a, float b) { return std::memcmp(&a, &b, sizeof(float)) == 0; };
        assert(eq_f(mi.input_peak, mp.input_peak) && eq_f(mi.output_peak, mp.output_peak));
        assert(eq_f(mi.input_hold, mp.input_hold) && eq_f(mi.output_hold, mp.output_hold));
        assert(mi.input_clip == mp.input_clip && mi.output_clip == mp.output_clip);
        assert(mi.input_invalid == mp.input_invalid && eq_f(mi.limiter_gain, mp.limiter_gain));
        assert(eq_f(mi.in_l, mp.in_l) && eq_f(mi.in_r, mp.in_r));
        assert(eq_f(mi.out_l, mp.out_l) && eq_f(mi.out_r, mp.out_r));
        assert(eq_f(mi.hold_in_l, mp.hold_in_l) && eq_f(mi.hold_in_r, mp.hold_in_r));
        assert(eq_f(mi.hold_out_l, mp.hold_out_l) && eq_f(mi.hold_out_r, mp.hold_out_r));
        assert(eq_f(mi.tp_in, mp.tp_in) && eq_f(mi.tp_out, mp.tp_out) && eq_f(mi.rms_out, mp.rms_out));
        assert(eq_f(mi.env_in_l, mp.env_in_l) && eq_f(mi.env_in_r, mp.env_in_r));
        assert(eq_f(mi.env_out_l, mp.env_out_l) && eq_f(mi.env_out_r, mp.env_out_r));
    };

    // 1. Varied block sizes in steady state
    for (size_t sz : {1, 3, 7, 64, 127, 256, 513}) run_step(sz);

    // 2. Sub-sample linear delay (<1 sample) -> Catmull-Rom delay (>=1 sample) crossfade + coalescing
    for (auto* d : {&dsp_i, &dsp_p}) d->set_delay_us(12.0f);
    run_step(128);
    for (auto* d : {&dsp_i, &dsp_p}) {
        d->set_level_db(-4.5f);
        d->set_freq_hz(1400.0f);
        d->set_delay_us(340.0f);
        d->set_preamp_db(-3.0f);
    }
    run_step(96); // Mid-fade coalesced update
    for (auto* d : {&dsp_i, &dsp_p}) d->set_level_db(-12.0f);
    for (int i = 0; i < 12; ++i) run_step(128);

    // 3. Store A, switch to bypass, store B with limiter + +9 dB boost, switch A/B
    for (auto* d : {&dsp_i, &dsp_p}) assert(d->store_slot(0));
    for (auto* d : {&dsp_i, &dsp_p}) d->set_enabled(false);
    for (int i = 0; i < 10; ++i) run_step(128);
    for (auto* d : {&dsp_i, &dsp_p}) {
        assert(d->set_all_params(48000.0f, -6.0f, 850.0f, 180.0f, true, true));
        assert(d->set_preamp_db(9.0f));
        assert(d->store_slot(1));
    }
    for (int i = 0; i < 12; ++i) run_step(128);
    for (auto* d : {&dsp_i, &dsp_p}) assert(d->recall_slot(0));
    for (int i = 0; i < 12; ++i) run_step(128);
    for (auto* d : {&dsp_i, &dsp_p}) assert(d->recall_slot(1));
    for (int i = 0; i < 12; ++i) run_step(128);

    // 4. Rate hops (valid unserviced -> serviced -> unsupported -> serviced) + poison + reset_meters + reset
    for (auto* d : {&dsp_i, &dsp_p}) d->request_sample_rate(96000);
    run_step(64);
    for (auto* d : {&dsp_i, &dsp_p}) assert(d->service_sample_rate());
    for (int i = 0; i < 20; ++i) run_step(128);

    for (auto* d : {&dsp_i, &dsp_p}) d->request_sample_rate(7999);
    run_step(64, true); // Poison during unsupported passthrough
    for (auto* d : {&dsp_i, &dsp_p}) {
        d->request_sample_rate(48000);
        assert(d->service_sample_rate());
    }
    run_step(128, true); // Poison during active processing
    run_step(128);       // State purge block
    for (auto* d : {&dsp_i, &dsp_p}) d->reset_meters();
    run_step(64);
    for (auto* d : {&dsp_i, &dsp_p}) d->reset();
    run_step(128);
}

static void test_multi_writer_triple_buffer_stress() {
    std::cout << "[TEST] Multi-writer + multi-reader + high-frequency RT triple-buffer stress...\n";
    CrossfeedDSP dsp;
    std::atomic<bool> stop{false};
    std::atomic<size_t> rt_blocks{0};

    std::thread rt_thread([&] {
        std::array<float, 128> in_i{}, out_i{};
        std::array<float, 64> in_l{}, in_r{}, out_l{}, out_r{};
        static constexpr uint32_t rates[] = {8000, 44100, 48000, 96000, 192000, 0, 7999, 192001, 48000};
        size_t iter = 0;
        while (!stop.load(std::memory_order_relaxed)) {
            if (iter % 20 == 0) dsp.request_sample_rate(rates[(iter / 20) % 9]);
            for (size_t n = 0; n < 64; ++n) {
                const float v = (iter % 9 == 0) ? 1.1f : 0.3f;
                in_i[2 * n] = in_l[n] = v;
                in_i[2 * n + 1] = in_r[n] = -v;
            }
            if (iter % 29 == 0) in_i[6] = std::numeric_limits<float>::quiet_NaN();
            if (iter % 31 == 0) in_l[3] = std::numeric_limits<float>::denorm_min();
            if (iter % 2 == 0) {
                dsp.process_interleaved(in_i.data(), out_i.data(), 64);
                for (float x : out_i) assert(!is_invalid_float(x));
            } else {
                dsp.process_planar(in_l.data(), in_r.data(), out_l.data(), out_r.data(), 64);
                for (size_t n = 0; n < 64; ++n) {
                    assert(!is_invalid_float(out_l[n]) && !is_invalid_float(out_r[n]));
                }
            }
            ++iter;
            rt_blocks.fetch_add(1, std::memory_order_relaxed);
        }
    });

    while (rt_blocks.load(std::memory_order_relaxed) == 0) std::this_thread::yield();

    std::vector<std::thread> writers;
    for (int w = 0; w < 4; ++w) {
        writers.emplace_back([&, w] {
            for (int i = 0; i < 400; ++i) {
                const int k = i + w * 131;
                dsp.service_sample_rate();
                dsp.set_level_db(-30.0f + float(k % 28));
                dsp.set_freq_hz(200.0f + float((k * 37) % 1801));
                dsp.set_delay_us(float((k * 23) % 501));
                dsp.set_preamp_db(-24.0f + float(k % 37));
                dsp.set_limiter((k % 2) == 0);
                dsp.set_enabled((k % 3) != 0);
                if (k % 7 == 0) dsp.store_slot(k % 2);
                if (k % 9 == 0) dsp.recall_slot((k + 1) % 2);
                if (k % 13 == 0) dsp.reset_meters();
                if (k % 25 == 0) dsp.reset();
                if (k % 19 == 0) {
                    FilterParams snap = dsp.get_requested_params();
                    snap.level_db = -9.5f;
                    dsp.set_snapshot(snap);
                    snap.sample_rate = -1.0f;
                    assert(!dsp.set_snapshot(snap));
                }
            }
        });
    }

    std::vector<std::thread> readers;
    for (int r = 0; r < 3; ++r) {
        readers.emplace_back([&] {
            FilterParams sp;
            while (!stop.load(std::memory_order_relaxed)) {
                const auto m = dsp.get_listening_status();
                assert(!is_invalid_float(m.input_peak) && !is_invalid_float(m.output_peak));
                assert(!is_invalid_float(m.env_in_l) && !is_invalid_float(m.env_out_l));
                assert(!is_invalid_float(m.tp_in) && !is_invalid_float(m.tp_out));
                assert(m.limiter_gain > 0.0f && m.limiter_gain <= 1.0f);
                const auto p = dsp.get_params();
                assert(CrossfeedDSP::valid_sample_rate(p.sample_rate));
                assert(stable_1p(p.cross_coeffs));
                (void)dsp.get_requested_params();
                (void)dsp.get_slot(0, sp);
                (void)dsp.get_slot(1, sp);
            }
        });
    }

    for (auto& w : writers) w.join();
    stop.store(true, std::memory_order_relaxed);
    rt_thread.join();
    for (auto& r : readers) r.join();
    assert(rt_blocks.load() > 0);
}

int main() {
    std::cout << "========================================" << std::endl;
    std::cout << "Running Crossfeed DSP & Core Test Suite" << std::endl;
    std::cout << "========================================" << std::endl;

    test_onepole_lowpass();
    test_delay_line_interpolation_and_wrap();
    test_delay_line_max_clamp_and_helpers();
    test_crossfeed_dsp_stability();
    test_config_state_roundtrip();
    test_lockfree_concurrent_processing();
    test_presets();
    test_parameter_boundaries();
    test_boundary_rates_hops_and_limiter_recovery();
    test_nan_inf_subnormal_controls_and_audio_paths();
    test_planar_interleaved_bit_exact_all_scenarios();
    test_multi_writer_triple_buffer_stress();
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
