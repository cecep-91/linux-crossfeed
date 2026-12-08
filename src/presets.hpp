#pragma once

#include <vector>
#include <string>
#include <cmath>
#include <algorithm>
#include <cctype>

namespace crossfeed {

struct CrossfeedPreset {
    const char* id;
    const char* name;
    const char* description;
    float level_db;
    float freq_hz;
    float delay_us;
};

// Complementary 1st-order crossfeed presets: exact |level_db| low-frequency
// channel separation, flat 0.00 dB mono sum when delay_us = 0, and realistic
// natural ITD (~255–345 us). Linkwitz adds +70 us to reach ~259 us ITD at 1200 Hz.
inline const CrossfeedPreset g_presets[] = {
    {"meier", "Jan Meier", "Jan Meier (Corda) — natural presentation for fatigue-free listening", -9.5f, 650.0f, 0.0f},
    {"chumoy", "Chu Moy", "Chu Moy (HeadWize) — classic balanced crossfeed curve", -6.0f, 700.0f, 0.0f},
    {"bs2b", "Bauer BS2B", "Bauer BS2B — strong stereophonic-to-binaural blend", -4.5f, 700.0f, 0.0f},
    {"linkwitz", "Linkwitz", "Siegfried Linkwitz — higher cutoff with subtle delay for wide staging", -7.0f, 1200.0f, 70.0f},
    {"studio", "Studio 30°", "Natural Studio — near-field monitor triangle at 30°", -8.0f, 850.0f, 0.0f},
    {"jm1", "JM-1 Diffuse", "JM-1 Diffuse — subtle crossfeed tuned for diffuse-field IEMs", -10.0f, 750.0f, 0.0f},
};

inline const CrossfeedPreset* find_preset(const std::string& query) {
    auto normalize = [](const std::string& str) -> std::string {
        std::string res;
        for (char c : str) {
            if (std::isalnum(static_cast<unsigned char>(c))) {
                res += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
        }
        return res;
    };

    const std::string q = normalize(query);
    if (q.empty()) return nullptr;

    // 1. Exact ID or normalized display-name match first.
    for (const auto& p : g_presets) {
        if (q == normalize(p.id) || q == normalize(p.name)) {
            return &p;
        }
    }
    // 2. Prefix match (>= 2 alphanumeric chars, e.g. "jm").
    if (q.size() >= 2) {
        for (const auto& p : g_presets) {
            const std::string pid = normalize(p.id);
            const std::string pname = normalize(p.name);
            if (pid.rfind(q, 0) == 0 || pname.rfind(q, 0) == 0) {
                return &p;
            }
        }
    }
    // 3. Substring match inside ID or display name (>= 3 alphanumeric chars, e.g. "diffuse").
    if (q.size() >= 3) {
        for (const auto& p : g_presets) {
            const std::string pid = normalize(p.id);
            const std::string pname = normalize(p.name);
            if (pname.find(q) != std::string::npos || pid.find(q) != std::string::npos) {
                return &p;
            }
        }
    }
    return nullptr;
}

inline const CrossfeedPreset* detect_active_preset(float level, float freq, float delay) {
    if (!std::isfinite(level) || !std::isfinite(freq) || !std::isfinite(delay)) {
        return nullptr;
    }
    const CrossfeedPreset* best = nullptr;
    float best_score = 1e9f;
    for (const auto& p : g_presets) {
        const float dl = std::abs(p.level_db - level);
        const float df = std::abs(p.freq_hz - freq);
        const float dd = std::abs(p.delay_us - delay);
        if (dl < 0.2f && df < 6.0f && dd < 6.0f) {
            const float score = (dl / 0.2f) + (df / 6.0f) + (dd / 6.0f);
            if (score < best_score) {
                best_score = score;
                best = &p;
            }
        }
    }
    return best;
}

} // namespace crossfeed
