#include "dsp.hpp"
#include "presets.hpp"
#include <array>
#include <cassert>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <new>
#include <pthread.h>

static thread_local bool in_audio = false;
static size_t allocations = 0, deallocations = 0, locks = 0;

void* operator new(std::size_t size) {
    if (in_audio) ++allocations;
    if (void* p = std::malloc(size == 0 ? 1 : size)) return p;
    throw std::bad_alloc();
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    if (in_audio) ++allocations;
    return std::malloc(size == 0 ? 1 : size);
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    if (in_audio) ++allocations;
    return std::malloc(size == 0 ? 1 : size);
}
void operator delete(void* p) noexcept {
    if (in_audio && p) ++deallocations;
    std::free(p);
}
void operator delete[](void* p) noexcept {
    if (in_audio && p) ++deallocations;
    std::free(p);
}
void operator delete(void* p, std::size_t) noexcept {
    if (in_audio && p) ++deallocations;
    std::free(p);
}
void operator delete[](void* p, std::size_t) noexcept {
    if (in_audio && p) ++deallocations;
    std::free(p);
}

extern "C" int __real_pthread_mutex_lock(pthread_mutex_t* mutex);
extern "C" int __wrap_pthread_mutex_lock(pthread_mutex_t* mutex) {
    if (in_audio) ++locks;
    return __real_pthread_mutex_lock(mutex);
}

struct RtScope {
    RtScope() noexcept { in_audio = true; }
    ~RtScope() noexcept { in_audio = false; }
};

static void verify_branch_suite(bool planar) {
    crossfeed::CrossfeedDSP dsp;
    std::array<float, 2048> input{}, output{};
    std::array<float, 1024> in_l{}, in_r{}, out_l{}, out_r{};

    auto run_block = [&](size_t frames, bool in_place = false) {
        RtScope rt;
        if (!planar) {
            if (in_place) {
                std::copy(input.begin(), input.begin() + frames * 2, output.begin());
                dsp.process_interleaved(output.data(), output.data(), frames);
            } else {
                dsp.process_interleaved(input.data(), output.data(), frames);
            }
        } else {
            for (size_t i = 0; i < frames; ++i) {
                in_l[i] = input[2 * i];
                in_r[i] = input[2 * i + 1];
            }
            if (in_place) {
                std::copy(in_l.begin(), in_l.begin() + frames, out_l.begin());
                std::copy(in_r.begin(), in_r.begin() + frames, out_r.begin());
                dsp.process_planar(out_l.data(), out_r.data(), out_l.data(), out_r.data(), frames);
            } else {
                dsp.process_planar(in_l.data(), in_r.data(), out_l.data(), out_r.data(), frames);
            }
            for (size_t i = 0; i < frames; ++i) {
                output[2 * i] = out_l[i];
                output[2 * i + 1] = out_r[i];
            }
        }
    };

    input.fill(0.25f);

    // 1. Edge-case 0-frame and null-pointer guards in RT scope.
    {
        RtScope rt;
        dsp.process_interleaved(input.data(), output.data(), 0);
        dsp.process_interleaved(nullptr, output.data(), 16);
        dsp.process_interleaved(input.data(), nullptr, 16);
        dsp.process_planar(in_l.data(), in_r.data(), out_l.data(), out_r.data(), 0);
        dsp.process_planar(nullptr, in_r.data(), out_l.data(), out_r.data(), 16);
        dsp.process_planar(in_l.data(), in_r.data(), nullptr, out_r.data(), 16);
    }

    // 2. Cold startup immediate adoption + steady-state across delay regimes (0, <1 sample, >=1 sample).
    for (float delay_us : {0.0f, 12.0f, 70.0f, 500.0f}) {
        dsp.set_all_params(48000.0f, -9.5f, 650.0f, delay_us, true, false);
        for (int b = 0; b < 12; ++b) run_block(256, b % 2 == 1);
    }

    // 3. Dual-engine 20 ms crossfade + mid-fade coalescing + preamp ramp.
    dsp.set_level_db(-4.5f);
    dsp.set_freq_hz(1400.0f);
    dsp.set_delay_us(320.0f);
    dsp.set_preamp_db(-3.5f);
    run_block(128); // Mid-fade
    dsp.set_level_db(-18.0f); // Coalesced while fade_remaining_ > 0
    dsp.set_delay_us(0.0f);
    for (int b = 0; b < 20; ++b) run_block(128);

    // 4. Bypass transitions (enabled -> disabled -> enabled) with shared preamp.
    dsp.set_enabled(false);
    for (int b = 0; b < 12; ++b) run_block(256);
    dsp.set_enabled(true);
    for (int b = 0; b < 12; ++b) run_block(256);

    // 5. A/B slot store & recall transitions + bypass comparison.
    dsp.set_all_params(48000.0f, -9.5f, 650.0f, 0.0f, true, false);
    dsp.store_slot(0);
    dsp.set_all_params(48000.0f, -6.0f, 1200.0f, 250.0f, true, true);
    dsp.store_slot(1);
    for (int cycle = 0; cycle < 6; ++cycle) {
        dsp.recall_slot(cycle % 2);
        for (int b = 0; b < 6; ++b) run_block(128);
        if (cycle % 2 == 1) {
            dsp.set_enabled(false);
            for (int b = 0; b < 6; ++b) run_block(128);
        }
    }

    // 6. Lookahead limiter: sample-peak limiting, 4x Catmull-Rom inter-sample true-peak limiting, release.
    dsp.set_all_params(48000.0f, -8.0f, 700.0f, 70.0f, true, true);
    dsp.set_preamp_db(9.0f);
    static const float isp_pattern[4] = {0.3f, 1.0f, 1.0f, 0.3f};
    for (int b = 0; b < 20; ++b) {
        for (size_t i = 0; i < 256; ++i) {
            const float v = 0.95f * isp_pattern[i % 4];
            input[2 * i] = v;
            input[2 * i + 1] = -v;
        }
        run_block(256);
    }
    dsp.set_preamp_db(0.0f);
    dsp.set_limiter(false);
    for (int b = 0; b < 10; ++b) run_block(256);

    // 7. Valid & unsupported rate transitions (0, 7999, 8000, 44100, 48000, 96000, 192000, 192001, 384000).
    for (uint32_t rate : {0u, 7999u, 8000u, 44100u, 48000u, 96000u, 192000u, 192001u, 384000u, 48000u}) {
        {
            RtScope rt;
            dsp.request_sample_rate(rate);
        }
        run_block(128); // Unserviced mismatch / unsupported passthrough branch
        dsp.service_sample_rate();
        for (int b = 0; b < 8; ++b) run_block(rate >= 192000u ? 1024 : 128);
    }

    // 8. Poisoned inputs (NaN, +Inf, -Inf, subnormals), input_reset_pending_ purge, reset_meters(), and RT reset().
    input.fill(0.2f);
    input[0] = std::numeric_limits<float>::quiet_NaN();
    input[3] = std::numeric_limits<float>::infinity();
    input[4] = -std::numeric_limits<float>::infinity();
    input[7] = std::numeric_limits<float>::denorm_min();
    input[9] = -std::numeric_limits<float>::denorm_min();
    run_block(256);
    input.fill(0.2f);
    run_block(256); // Exercises input_reset_pending_ state purge
    assert(dsp.get_listening_status().input_invalid);

    dsp.reset_meters();
    run_block(64); // Exercises meter_revision_ != pending_snapshot_.meter_reset
    assert(!dsp.get_listening_status().input_invalid);

    {
        RtScope rt;
        dsp.reset();
    }
    run_block(64); // Exercises explicit reset_requested_ branch
}

int main() {
    verify_branch_suite(false);
    verify_branch_suite(true);

    // Long mixed interleaved/planar RT soak with periodic rate hops, NaN/Inf, A/B recalls, and telemetry reads.
    crossfeed::CrossfeedDSP dsp;
    std::array<float, 512> input{}, output{};
    input.fill(.2f);
    dsp.store_slot(0);
    dsp.set_level_db(-6);
    dsp.store_slot(1);
    for (int block = 0; block < 1000; ++block) {
        if (block % 20 == 0) dsp.set_delay_us(block % 40 ? 800.f : 0.f);
        if (block % 100 == 0) dsp.set_enabled(block % 200 == 0);
        if (block % 50 == 0) dsp.set_limiter(block % 100 != 0);
        if (block % 10 == 1) dsp.service_sample_rate();
        input[10] = (block % 7 == 3) ? std::nanf("") : .2f;
        input[300] = (block % 11 == 5) ? HUGE_VALF : .2f;
        {
            RtScope rt;
            if (block % 100 == 0) dsp.request_sample_rate(block % 200 ? 96000 : 48000);
            if (block % 3 == 0) dsp.reset();
            if (block % 2) dsp.process_interleaved(input.data(), output.data(), 256);
            else dsp.process_planar(input.data(), input.data() + 256, output.data(), output.data() + 256, 256);
        }
    }
    dsp.request_sample_rate(48000);
    dsp.service_sample_rate();
    dsp.set_limiter(true);
    for (int block = 0; block < 900; ++block) {
        if (block % 50 == 0) dsp.recall_slot((block / 50) % 2);
        if (block % 50 == 25) dsp.set_enabled(false);
        if (block % 30 == 0) dsp.set_preamp_db(-float(block % 6));
        for (unsigned i = 0; i < 256; ++i)
            input[2 * i] = input[2 * i + 1] = .2f * std::sin(6.283185307179586 * 410 * (block * 256 + i) / 48000);
        {
            RtScope rt;
            dsp.process_interleaved(input.data(), output.data(), 256);
        }
        (void)dsp.get_listening_status();
    }
    assert(dsp.get_listening_status().output_hold > 0);
    assert(dsp.get_listening_status().input_invalid);
    assert(allocations == 0 && deallocations == 0 && locks == 0);
    std::cout << "PASS: all planar & interleaved RT branches (steady, crossfade, coalescing, bypass, limiter, A/B, valid/unsupported rate hops, NaN/Inf/subnormal recovery, reset) used zero heap allocations/frees and zero pthread mutex locks.\n";
}
