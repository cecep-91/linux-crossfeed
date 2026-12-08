#include "benchmark.hpp"
#include "dsp.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <locale>
#include <sstream>
#include <vector>

namespace crossfeed {

static void bench_rate(float rate, size_t frames, bool decay, bool changes, bool comparing, bool json_mode) {
    CrossfeedDSP dsp;
    dsp.set_params(rate, -10.0f, 700.0f, true);
    std::vector<float> in(frames * 2, 0.0f), out(in.size());
    if (decay) in[0] = 0.5f;
    else for (size_t n = 0; n < frames; ++n) {
        in[2*n] = 0.4f * std::sin(6.283185307179586 * 440.0 * n / rate);
        in[2*n+1] = 0.3f * std::sin(6.283185307179586 * 660.0 * n / rate);
    }
    if (comparing) {
        dsp.store_slot(0);
        dsp.set_level_db(-6); dsp.store_slot(1); dsp.set_level_db(-10);
    }
    dsp.process_interleaved(in.data(), out.data(), frames);
    if (decay) std::fill(in.begin(), in.end(), 0.f);
    double elapsed = 0.0, worst = 0.0;
    constexpr int blocks = 2000;
    for (int block = 0; block < blocks; ++block) {
        // Model control updates outside the measured callback interval.
        if (changes && block % 32 == 0)
            dsp.set_delay_us(block % 64 == 0 ? 100.f : 400.f);
        if (comparing && block % 32 == 0) dsp.recall_slot((block / 32) % 2);
        if (comparing && block % 32 == 16) dsp.set_enabled(false);
        const auto start = std::chrono::steady_clock::now();
        dsp.process_interleaved(in.data(), out.data(), frames);
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        elapsed += seconds;
        worst = std::max(worst, seconds);
    }
    if (json_mode) {
        // The gate metric: steady-state mean at 48 kHz / 256 frames.
        if (!decay && !changes && !comparing && rate == 48000.f && frames == 256) {
            std::ostringstream ss;
            ss.imbue(std::locale::classic());
            ss << "{\"steady_us_48k_256\":" << (elapsed / blocks * 1e6) << "}\n";
            std::cout << ss.str();
        }
        return;
    }
    std::ostringstream ss;
    ss.imbue(std::locale::classic());
    ss << std::fixed << std::setprecision(0) << "  " << rate << " Hz, " << frames
       << " frames, " << (comparing ? "compare" : decay ? "decay  " : changes ? "changes" : "steady ")
       << std::setprecision(2) << ": mean " << elapsed / blocks * 1e6
       << " us, max observed " << worst * 1e6 << " us, "
       << (elapsed / blocks) / (frames / rate) * 100.0 << "% of quantum on average\n";
    std::cout << ss.str();
}

void run_benchmark(int argc, char** argv) {
    bool json_mode = false;
    if (argv) {
        for (int i = 1; i < argc; ++i) {
            if (argv[i] && std::strcmp(argv[i], "--json") == 0) json_mode = true;
        }
    }
    if (json_mode) {
        // Gate metric only; identical measurement loop to the human report.
        constexpr size_t frames = 256;
        bench_rate(48000.f, frames, false, false, false, true);
        return;
    }
    std::cout << "Crossfeed DSP callback computation benchmark\n";
    for (float rate : {44100.f, 48000.f, 96000.f, 192000.f}) {
        const size_t frames = rate >= 192000 ? 1024 : rate >= 96000 ? 512 : 256;
        bench_rate(rate, frames, false, false, false, false);
        bench_rate(rate, frames, true, false, false, false);
        bench_rate(rate, frames, false, true, false, false);
        bench_rate(rate, frames, false, false, true, false);
    }
    std::cout << "These are offline processing times, not graph/device latency or a guarantee against xruns.\n";
}

} // namespace crossfeed
