#include "config.hpp"
#include "dsp.hpp"
#include "protocol.hpp"
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <iostream>
#include <sys/stat.h>
#include <unistd.h>

namespace crossfeed {

std::string Config::get_config_dir() {
    const char* xdg_config = std::getenv("XDG_CONFIG_HOME");
    if (xdg_config && *xdg_config) {
        return std::string(xdg_config) + "/pipewire-crossfeed";
    }
    const char* home = std::getenv("HOME");
    if (home && *home) {
        return std::string(home) + "/.config/pipewire-crossfeed";
    }
    return "/tmp/pipewire-crossfeed-" + std::to_string(getuid());
}

std::string Config::get_state_file_path() {
    return get_config_dir() + "/state.json";
}

std::string Config::get_socket_path() {
    const char* runtime_dir = std::getenv("XDG_RUNTIME_DIR");
    if (runtime_dir && *runtime_dir) {
        return std::string(runtime_dir) + "/crossfeed.sock";
    }
    return get_config_dir() + "/crossfeed.sock";
}

static void ensure_dir(const std::string& path) {
    mkdir(path.c_str(), 0755);
}

// Accepts the routing port-name alphabet (see is_valid_port_name in
// pipewire_backend.cpp) plus commas for ALSA device names such as
// hw:Loopback,1,1. Quotes, backslashes, and control characters are rejected
// so saved JSON can never be corrupted. Duplicated here so config stays
// linkable without PipeWire headers.
static bool safe_config_string(const std::string& value) {
    if (value.empty() || value.length() > 256) return false;
    for (char c : value) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\' || std::iscntrl(u)) return false;
        if (!std::isalnum(u) && c != '_' && c != '-' && c != '.' && c != ':' && c != ',' && c != ' ')
            return false;
    }
    return true;
}

bool Config::load_state(ConfigState& state) {
    std::string path = get_state_file_path();
    std::ifstream file(path);
    if (!file.is_open()) {
        return false;
    }

    std::stringstream buffer;
    buffer << file.rdbuf();
    std::string content = buffer.str();

    // One strict parse; absent or wrong-typed fields keep their defaults.
    protocol::Json doc;
    if (!protocol::parse(content, doc) || doc.type != protocol::Json::Type::Object) return true;

    state.enabled = doc.flag("enabled", state.enabled);

    // Numeric fields clamp to their DSP ranges at load, like preamp; the DSP
    // revalidates (including the rate ceiling) when they are applied.
    const auto float_field = [&](const char* key, float& target, float low, float high) {
        if (const protocol::Json* field = doc.find(key); field && field->type == protocol::Json::Type::Number) {
            const float value = static_cast<float>(field->number);
            if (std::isfinite(value)) target = std::clamp(value, low, high);
        }
    };
    float_field("preamp_db", state.preamp_db, -24.0f, 12.0f);
    float_field("level_db", state.level_db, MIN_LEVEL_DB, MAX_LEVEL_DB);
    float_field("freq_hz", state.freq_hz, MIN_FREQ_HZ, MAX_FREQ_HZ);
    float_field("delay_us", state.delay_us, MIN_DELAY_US, MAX_DELAY_US);
    float_field("phase_apf_hz", state.phase_apf_hz, MIN_PHASE_APF_HZ, MAX_PHASE_APF_HZ);
    float_field("center_trim_db", state.center_trim_db, MIN_CENTER_TRIM_DB, MAX_CENTER_TRIM_DB);
    float_field("shadow_hz", state.shadow_hz, MIN_SHADOW_HZ, MAX_SHADOW_HZ);

    state.advanced_effects = doc.flag("advanced_effects", state.advanced_effects);
    state.limiter = doc.flag("limiter", state.limiter);
    state.legacy_voicing = doc.flag("legacy_voicing", state.legacy_voicing);

    if (const std::string value = doc.text("backend", ""); !value.empty()) state.backend = value;
    if (const std::string value = doc.text("target_sink", ""); !value.empty()) state.target_sink = value;
    if (const std::string value = doc.text("alsa_in_device", ""); !value.empty()) state.alsa_in_device = value;
    state.excluded_apps.clear();
    if (const protocol::Json* apps = doc.find("excluded_apps"); apps && apps->type == protocol::Json::Type::Array) {
        for (const auto& entry : apps->array) {
            if (entry.type != protocol::Json::Type::String || entry.string.empty()) continue;
            if (state.excluded_apps.size() >= 32) break;
            if (safe_config_string(entry.string) &&
                std::find(state.excluded_apps.begin(), state.excluded_apps.end(), entry.string) ==
                    state.excluded_apps.end())
                state.excluded_apps.push_back(entry.string);
        }
    }

    const auto uint_field = [&](const char* key, uint32_t& target, uint32_t limit) {
        if (const protocol::Json* field = doc.find(key); field && field->type == protocol::Json::Type::Number) {
            const double value = field->number;
            if (value >= 1 && value <= limit && value == static_cast<double>(static_cast<uint32_t>(value)))
                target = static_cast<uint32_t>(value);
        }
    };
    if (const protocol::Json* field = doc.find("sample_rate"); field && field->type == protocol::Json::Type::Number) {
        const double value = field->number;
        if (value >= 1 && CrossfeedDSP::valid_sample_rate(static_cast<float>(value)) &&
            value == static_cast<double>(static_cast<uint32_t>(value)))
            state.sample_rate = static_cast<uint32_t>(value);
    }
    uint_field("buffer_frames", state.buffer_frames, 65536);

    return true;
}

bool Config::save_state(const ConfigState& state) {
    ensure_dir(get_config_dir());
    std::string path = get_state_file_path();
    std::string tmp_path = path + ".tmp";

    std::ofstream file(tmp_path);
    if (!file.is_open()) {
        return false;
    }

    // Reject malformed device/backend strings by falling back to defaults, so
    // one bad value can never corrupt the saved state for every other field.
    const std::string backend = safe_config_string(state.backend) ? state.backend : "auto";
    const std::string target_sink = safe_config_string(state.target_sink) ? state.target_sink : "auto";
    const std::string alsa_in = safe_config_string(state.alsa_in_device) ? state.alsa_in_device : "default";
    std::string excluded_json = "[";
    for (size_t i = 0; i < state.excluded_apps.size() && i < 32; ++i) {
        if (!safe_config_string(state.excluded_apps[i])) continue;
        if (excluded_json.size() > 1) excluded_json += ",";
        excluded_json += "\"" + protocol::escape(state.excluded_apps[i]) + "\"";
    }
    excluded_json += "]";

    file << "{\n"
         << "  \"enabled\": " << (state.enabled ? "true" : "false") << ",\n"
         << "  \"preamp_db\": " << state.preamp_db << ",\n"
         << "  \"level_db\": " << state.level_db << ",\n"
         << "  \"freq_hz\": " << state.freq_hz << ",\n"
         << "  \"delay_us\": " << state.delay_us << ",\n"
         << "  \"phase_apf_hz\": " << state.phase_apf_hz << ",\n"
         << "  \"center_trim_db\": " << state.center_trim_db << ",\n"
         << "  \"shadow_hz\": " << state.shadow_hz << ",\n"
         << "  \"advanced_effects\": " << (state.advanced_effects ? "true" : "false") << ",\n"
         << "  \"limiter\": " << (state.limiter ? "true" : "false") << ",\n"
         << "  \"legacy_voicing\": " << (state.legacy_voicing ? "true" : "false") << ",\n"
         << "  \"backend\": \"" << backend << "\",\n"
         << "  \"target_sink\": \"" << target_sink << "\",\n"
         << "  \"alsa_in_device\": \"" << alsa_in << "\",\n"
         << "  \"excluded_apps\": " << excluded_json << ",\n"
         << "  \"sample_rate\": " << state.sample_rate << ",\n"
         << "  \"buffer_frames\": " << state.buffer_frames << "\n"
         << "}\n";

    file.close();
    rename(tmp_path.c_str(), path.c_str());
    return true;
}

} // namespace crossfeed
