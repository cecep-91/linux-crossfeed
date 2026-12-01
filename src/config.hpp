#pragma once

#include <string>
#include <vector>
#include <cstdint>

namespace crossfeed {

struct ConfigState {
    bool enabled = true;
    float preamp_db = 0.0f;
    float level_db = -9.5f;
    float freq_hz = 650.0f;
    float delay_us = 0.0f;
    bool limiter = false;
    std::string backend = "auto";
    std::string target_sink = "auto";
    std::string alsa_in_device = "default";
    std::vector<std::string> excluded_apps; // Max 32; kept out of crossfeed.
    uint32_t sample_rate = 48000;
    uint32_t buffer_frames = 256;
};

class Config {
public:
    static std::string get_config_dir();
    static std::string get_state_file_path();
    static std::string get_socket_path();

    static bool is_valid_app_name(const std::string& name);
    static bool load_state(ConfigState& state);
    static bool save_state(const ConfigState& state);
};

} // namespace crossfeed
