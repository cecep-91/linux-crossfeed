#include "dsp.hpp"
#include "presets.hpp"
#include "response.hpp"
#include "user_presets.hpp"
#include <array>
#include <cassert>
#include <filesystem>
#include <iostream>
#include <thread>

using namespace crossfeed;

static void preset(CrossfeedDSP& dsp, unsigned index, float rate) {
    const auto& p = g_presets[index];
    assert(dsp.set_all_params(rate, p.level_db, p.freq_hz, p.delay_us, true));
}

// Dry follows the same shared preamp as processed audio, independently of input
// content. Compare processed samples against an otherwise identical 0 dB engine.
static void shared_preamp() {
    for (float rate : {8000.f, 44100.f, 48000.f, 96000.f, 192000.f}) {
        for (float preamp : {-6.f, -2.f, 0.f}) {
            CrossfeedDSP wet, reference, dry, planar;
            for (auto* dsp : {&wet, &reference, &dry, &planar}) {
                preset(*dsp, 0, rate);
                dsp->set_preamp_db(dsp == &reference ? 0 : preamp);
            }
            dry.set_enabled(false); planar.set_enabled(false);
            std::array<float, 512> in{}, output{}, neutral{}, bypass{};
            std::array<float, 256> left{}, right{}, out_left{}, out_right{};
            const float gain = std::pow(10.f, preamp / 20.f);
            for (unsigned block = 0; block < 12; ++block) {
                for (unsigned n = 0; n < 256; ++n) {
                    left[n] = in[2*n] = .2f * std::sin(6.28318530718 * 410 * (block*256+n) / rate);
                    right[n] = in[2*n+1] = .15f * std::cos(6.28318530718 * 2000 * (block*256+n) / rate);
                }
                wet.process_interleaved(in.data(), output.data(), 256);
                reference.process_interleaved(in.data(), neutral.data(), 256);
                dry.process_interleaved(in.data(), bypass.data(), 256);
                planar.process_planar(left.data(), right.data(), out_left.data(), out_right.data(), 256);
                for (unsigned n = 0; n < 512; ++n) {
                    assert(std::abs(output[n] - neutral[n] * gain) < 1e-6);
                    assert(std::abs(bypass[n] - in[n] * gain) < 1e-6);
                }
                for (unsigned n = 0; n < 256; ++n) {
                    assert(out_left[n] == bypass[2*n] && out_right[n] == bypass[2*n+1]);
                }
            }
            for (double hz : {20., 410., 2000.}) {
                const auto response = response_at(dry.get_params(), hz);
                assert(std::abs(response.mono_db() - preamp) < 1e-5);
                assert(std::abs(response.side_db() - preamp) < 1e-5);
            }
        }
    }
    CrossfeedDSP dsp;
    dsp.set_enabled(false);
    dsp.set_preamp_db(0);
    std::array<float, 512> in{}, out{};
    in.fill(.25f);
    dsp.process_interleaved(in.data(), out.data(), 256);
    dsp.set_preamp_db(-2);
    float previous = out.back();
    for (unsigned block = 0; block < 5; ++block) {
        dsp.process_interleaved(in.data(), out.data(), 256);
        for (float sample : out) {
            assert(sample <= previous + 1e-7f);
            assert(std::abs(sample - previous) < .001f);
            previous = sample;
        }
    }
    const float expected = .25f * std::pow(10.f, -2.f / 20.f);
    assert(std::abs(out.back() - expected) < 1e-6);
    dsp.set_limiter(true);
    dsp.store_slot(0);
    dsp.set_preamp_db(-4); dsp.set_limiter(false); dsp.store_slot(1);
    dsp.recall_slot(0); dsp.set_enabled(false);
    // Preamp is shared across A/B slots, while limiter & filter params follow the slot.
    const float shared_expected = .25f * std::pow(10.f, -.2f);
    for (int i = 0; i < 10; ++i) dsp.process_interleaved(in.data(), out.data(), 256);
    assert(std::abs(out.back() - shared_expected) < 1e-6);
    assert(dsp.get_params().limiter);
    dsp.recall_slot(1); dsp.set_enabled(false);
    for (int i = 0; i < 10; ++i) dsp.process_interleaved(in.data(), out.data(), 256);
    assert(std::abs(out.back() - shared_expected) < 1e-6);
    assert(!dsp.get_params().limiter);
    assert(!dsp.store_slot(2) && !dsp.recall_slot(2) && !dsp.set_preamp_db(NAN));
    // Rate fallback stays unscaled; prepared recovery fades from that exact gain.
    dsp.request_sample_rate(96000);
    dsp.process_interleaved(in.data(), out.data(), 256);
    assert(in == out);
    dsp.service_sample_rate();
    dsp.process_interleaved(in.data(), out.data(), 256);
    assert(std::abs(out[0] - in[0]) < .001f);
    for (int i = 0; i < 10; ++i) dsp.process_interleaved(in.data(), out.data(), 256);
    assert(std::abs(out.back() - .25f * std::pow(10.f, -.2f)) < 1e-6);
}

static void ab_slots_rate_recovery_and_equivalence() {
    // 1. Empty slot recall and out-of-bounds slot queries fail without mutating state.
    CrossfeedDSP dsp_i, dsp_p;
    for (auto* dsp : {&dsp_i, &dsp_p}) {
        assert(dsp->set_all_params(48000.f, -9.5f, 650.f, 0.f, true, false));
        assert(dsp->set_preamp_db(-4.5f));
    }
    const uint64_t gen0 = dsp_i.get_params().generation;
    FilterParams queried;
    assert(!dsp_i.get_slot(0, queried) && !dsp_i.get_slot(1, queried) && !dsp_i.get_slot(2, queried));
    assert(!dsp_i.recall_slot(0) && !dsp_i.recall_slot(1) && !dsp_i.recall_slot(2));
    assert(!dsp_i.store_slot(2) && !dsp_i.store_slot(999));
    assert(dsp_i.get_params().generation == gen0);

    // 2. Store slot A while bypassed, slot B with limiter & delay, then verify bit-exact
    // planar/interleaved equivalence across A/B switches, bypass, preamp ramps, and
    // unsupported-rate unscaled fallback -> smooth fade recovery.
    for (auto* dsp : {&dsp_i, &dsp_p}) {
        dsp->set_enabled(false);
        assert(dsp->store_slot(0)); // Captures current sound even while bypassed
        assert(dsp->set_all_params(48000.f, -4.5f, 1200.f, 280.f, true, true));
        assert(dsp->store_slot(1));
    }
    assert(dsp_i.get_slot(0, queried) && queried.enabled && queried.level_db == -9.5f && !queried.limiter);
    assert(dsp_i.get_slot(1, queried) && queried.enabled && queried.level_db == -4.5f && queried.limiter);

    constexpr size_t B = 128;
    std::array<float, B * 2> in_i{}, out_i{};
    std::array<float, B> in_l{}, in_r{}, out_l{}, out_r{};

    auto step_both = [&](size_t block_idx, float scale = 0.35f) {
        for (size_t n = 0; n < B; ++n) {
            const float l = scale * std::sin(6.28318530718f * 330.f * float(block_idx * B + n) / 48000.f);
            const float r = scale * std::cos(6.28318530718f * 1100.f * float(block_idx * B + n) / 48000.f);
            in_i[2 * n] = in_l[n] = l;
            in_i[2 * n + 1] = in_r[n] = r;
        }
        dsp_i.process_interleaved(in_i.data(), out_i.data(), B);
        dsp_p.process_planar(in_l.data(), in_r.data(), out_l.data(), out_r.data(), B);
        for (size_t n = 0; n < B; ++n) {
            assert(out_i[2 * n] == out_l[n]);
            assert(out_i[2 * n + 1] == out_r[n]);
        }
    };

    size_t blk = 0;
    for (int i = 0; i < 12; ++i) step_both(blk++);

    // Recall A (re-enables crossfeed, keeps shared preamp -4.5 dB, disables limiter)
    assert(dsp_i.recall_slot(0) && dsp_p.recall_slot(0));
    assert(dsp_i.is_enabled() && !dsp_i.get_limiter() && dsp_i.get_params().preamp_db == -4.5f);
    for (int i = 0; i < 12; ++i) step_both(blk++);

    // Change shared preamp to -9.0 dB, then recall B -> preamp stays -9.0 dB!
    assert(dsp_i.set_preamp_db(-9.0f) && dsp_p.set_preamp_db(-9.0f));
    for (int i = 0; i < 10; ++i) step_both(blk++);
    assert(dsp_i.recall_slot(1) && dsp_p.recall_slot(1));
    assert(dsp_i.get_limiter() && dsp_i.get_params().preamp_db == -9.0f);
    for (int i = 0; i < 12; ++i) step_both(blk++);

    // Unsupported rate (0 Hz and 192001 Hz): fallback is UNSCALED dry passthrough
    // despite -9.0 dB preamp, and recovery fades smoothly from unity (1.0) gain!
    for (uint32_t bad_rate : {0u, 7999u, 192001u}) {
        dsp_i.set_limiter(false);
        dsp_p.set_limiter(false);
        dsp_i.set_enabled(false);
        dsp_p.set_enabled(false);
        for (int i = 0; i < 12; ++i) step_both(blk++);

        dsp_i.request_sample_rate(bad_rate);
        dsp_p.request_sample_rate(bad_rate);
        assert(!dsp_i.service_sample_rate() && !dsp_p.service_sample_rate());

        in_i.fill(0.4f);
        in_l.fill(0.4f);
        in_r.fill(0.4f);
        dsp_i.process_interleaved(in_i.data(), out_i.data(), B);
        dsp_p.process_planar(in_l.data(), in_r.data(), out_l.data(), out_r.data(), B);
        for (size_t n = 0; n < B; ++n) {
            assert(out_i[2 * n] == 0.4f && out_i[2 * n + 1] == 0.4f);
            assert(out_l[n] == 0.4f && out_r[n] == 0.4f);
        }

        // Recover to valid 48000 Hz: sample 0 starts near unscaled 0.4f and fades smoothly to 0.4f * 10^(-9/20)
        dsp_i.request_sample_rate(48000);
        dsp_p.request_sample_rate(48000);
        assert(dsp_i.service_sample_rate() && dsp_p.service_sample_rate());
        float prev = 0.4f;
        for (int b = 0; b < 12; ++b) {
            dsp_i.process_interleaved(in_i.data(), out_i.data(), B);
            dsp_p.process_planar(in_l.data(), in_r.data(), out_l.data(), out_r.data(), B);
            for (size_t n = 0; n < B; ++n) {
                assert(out_i[2 * n] == out_l[n] && out_i[2 * n + 1] == out_r[n]);
                assert(std::abs(out_i[2 * n] - prev) < 0.002f);
                prev = out_i[2 * n];
            }
        }
        const float target = 0.4f * std::pow(10.f, -9.f / 20.f);
        assert(std::abs(prev - target) < 1e-5f);
    }
}

static void meters_and_preamp() {
    CrossfeedDSP dsp;
    dsp.set_enabled(false);
    dsp.set_preamp_db(4);
    std::array<float, 128> input{}, output{};
    input.fill(.75f);
    dsp.process_interleaved(input.data(), output.data(), 64);
    auto stats = dsp.get_listening_status();
    assert(stats.output_clip && !stats.input_clip);
    assert(std::abs(stats.output_hold - .75 * std::pow(10, .2)) < 1e-5);
    assert(std::abs(response_at(dsp.get_params(), 1000).mono_db() - 4) < 1e-5);
    input.fill(0);
    dsp.process_interleaved(input.data(), output.data(), 64);
    assert(dsp.get_listening_status().output_clip);
    dsp.reset_meters();
    dsp.process_interleaved(input.data(), output.data(), 64);
    assert(!dsp.get_listening_status().output_clip);
    assert(dsp.get_listening_status().output_hold == 0);

    // Multi-writer + multi-reader + high-frequency RT audio concurrency stress
    // across both parameter and telemetry triple buffers (exercised under ASan/UBSan & TSan).
    std::atomic<bool> done{false};
    auto check_status_invariants = [](const ListeningStatus& m) {
        assert(std::isfinite(m.input_peak) && std::isfinite(m.output_peak));
        assert(std::isfinite(m.input_hold) && std::isfinite(m.output_hold));
        assert(std::isfinite(m.limiter_gain) && m.limiter_gain > 0.0f && m.limiter_gain <= 1.0f);
        assert(std::isfinite(m.in_l) && std::isfinite(m.in_r));
        assert(std::isfinite(m.out_l) && std::isfinite(m.out_r));
        assert(std::isfinite(m.env_in_l) && std::isfinite(m.env_in_r));
        assert(std::isfinite(m.env_out_l) && std::isfinite(m.env_out_r));
        assert(std::isfinite(m.tp_in) && std::isfinite(m.tp_out) && std::isfinite(m.rms_out));
        assert(m.input_hold + 1e-6f >= m.input_peak);
        assert(m.output_hold + 1e-6f >= m.output_peak);
        assert(m.hold_in_l + 1e-6f >= m.in_l);
        assert(m.hold_out_l + 1e-6f >= m.out_l);
    };

    std::vector<std::thread> writers;
    for (int w = 0; w < 3; ++w) {
        writers.emplace_back([&, w] {
            for (int i = 0; i < 600; ++i) {
                const int k = i + w * 97;
                dsp.store_slot(k % 2);
                dsp.recall_slot((k + 1) % 2);
                dsp.set_preamp_db(float((k % 37) - 24));
                dsp.set_level_db(-30.0f + float(k % 28));
                dsp.set_freq_hz(200.0f + float((k * 43) % 1800));
                dsp.set_delay_us(float((k * 19) % 501));
                dsp.set_enabled((k % 3) != 0);
                dsp.set_limiter((k % 2) == 0);
                dsp.service_sample_rate();
                if (k % 11 == 0) dsp.reset_meters();
                if (k % 29 == 0) dsp.reset();
                // Rejected invalid updates must never corrupt valid state.
                if (k % 17 == 0) {
                    assert(!dsp.set_preamp_db(NAN));
                    assert(!dsp.set_params(7999.0f, -10.0f, 700.0f, true));
                }
            }
        });
    }

    std::vector<std::thread> readers;
    for (int r = 0; r < 3; ++r) {
        readers.emplace_back([&] {
            FilterParams slot_p;
            while (!done.load(std::memory_order_relaxed)) {
                check_status_invariants(dsp.get_listening_status());
                const auto p = dsp.get_params();
                assert(CrossfeedDSP::valid_sample_rate(p.sample_rate));
                assert(p.level_db >= MIN_LEVEL_DB && p.level_db <= MAX_LEVEL_DB);
                (void)dsp.get_requested_params();
                (void)dsp.get_slot(0, slot_p);
                (void)dsp.get_slot(1, slot_p);
            }
        });
    }

    std::thread audio([&] {
        std::array<float, 128> buf_i{}, out_i{};
        std::array<float, 64> buf_l{}, buf_r{}, out_l{}, out_r{};
        static constexpr uint32_t rates[] = {8000, 44100, 48000, 96000, 192000, 7999, 192001, 0, 48000};
        size_t iter = 0;
        while (!done.load(std::memory_order_relaxed)) {
            if (iter % 24 == 0) dsp.request_sample_rate(rates[(iter / 24) % 9]);
            const float v = (iter % 13 == 0) ? 1.25f : 0.2f;
            buf_i.fill(v);
            buf_l.fill(v);
            buf_r.fill(-v);
            if (iter % 31 == 0) buf_i[4] = NAN;
            if (iter % 37 == 0) buf_l[2] = std::numeric_limits<float>::denorm_min();
            if (iter % 2 == 0) {
                dsp.process_interleaved(buf_i.data(), out_i.data(), 64);
                for (float s : out_i) assert(std::isfinite(s));
            } else {
                dsp.process_planar(buf_l.data(), buf_r.data(), out_l.data(), out_r.data(), 64);
                for (size_t n = 0; n < 64; ++n) assert(std::isfinite(out_l[n]) && std::isfinite(out_r[n]));
            }
            ++iter;
        }
    });

    for (auto& w : writers) w.join();
    done.store(true, std::memory_order_relaxed);
    audio.join();
    for (auto& r : readers) r.join();
    check_status_invariants(dsp.get_listening_status());
}

static void library() {
    std::vector<UserPreset> presets{{"My \"quoted\" sound", FilterParams{}}, {"Studio / café", FilterParams{}}};
    presets[0].params.preamp_db = -4;
    presets[1].params.limiter = true;
    presets[1].params.delay_us = 180;
    std::vector<UserPreset> decoded;
    std::string error;
    assert(UserPresets::decode(UserPresets::encode(presets), decoded, error));
    assert(decoded[0].name == presets[0].name && decoded[0].params.preamp_db == -4);
    assert(decoded[1].params.limiter && decoded[1].params.delay_us == 180);
    // Backward compatibility with v1 and v2 preset files.
    assert(UserPresets::decode(
        "CROSSFEED_PRESETS 1\n\"Legacy pure\" -14 900 280 1500 -2 3200 0 -4\n", decoded, error));
    assert(decoded.size() == 1 && decoded[0].params.level_db == -14 && decoded[0].params.delay_us == 0 &&
           decoded[0].params.preamp_db == -4 && !decoded[0].params.limiter);
    assert(UserPresets::decode(
        "CROSSFEED_PRESETS 2\n\"Legacy adv\" -7 1200 70 1500 0 3200 1 -2 1\n", decoded, error));
    assert(decoded.size() == 1 && decoded[0].params.level_db == -7 && decoded[0].params.freq_hz == 1200 &&
           decoded[0].params.delay_us == 70 && decoded[0].params.preamp_db == -2 && !decoded[0].params.limiter);
    const auto original = decoded;
    for (const auto& malformed : {std::string("CROSSFEED_PRESETS 99\n"), std::string(65537, 'x'),
         std::string("CROSSFEED_PRESETS 3\n\"bad\" -10 700 280 nan 0\n")}) {
        assert(!UserPresets::decode(malformed, decoded, error));
        assert(decoded.size() == original.size() && decoded[0].name == original[0].name);
    }
    presets.push_back(presets[0]);
    assert(!UserPresets::decode(UserPresets::encode(presets), decoded, error));
    presets.pop_back();
    char folder[] = "/tmp/crossfeed-presets-XXXXXX";
    assert(mkdtemp(folder));
    const std::string filename = std::string(folder) + "/nested/test.crossfeed";
    assert(UserPresets::save(filename, presets, error));
    assert(UserPresets::load(filename, decoded, error));
    assert(decoded[0].name == presets[0].name);
    std::filesystem::remove_all(folder);
}

int main() {
    shared_preamp();
    ab_slots_rate_recovery_and_equivalence();
    meters_and_preamp();
    library();
    std::cout << "PASS: dry/processed share preamp at 8–192 kHz; smooth preamp changes, A/B recall, planar/interleaved equivalence, rate recovery, meters, multi-writer/reader concurrency and preset v1/v2/v3 round-trips.\n";
}
