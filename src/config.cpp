#include "config.hpp"
#include "dsp.hpp"
#include "protocol.hpp"
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <locale>
#include <sstream>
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

static bool ensure_dir(const std::string& path) {
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    return !ec;
}

bool Config::is_valid_app_name(const std::string& name) {
    return !name.empty() && name.size() <= 64 &&
           name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 _-.+()") ==
               std::string::npos;
}

// Accepts the routing port-name alphabet (see is_valid_port_name in
// pipewire_backend.cpp) plus commas for ALSA device names such as
// hw:Loopback,1,1. Quotes, backslashes, and control characters are rejected
// so saved JSON can never be corrupted.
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

static bool valid_backend_name(const std::string& value) {
    return value == "auto" || value == "pipewire" || value == "pulse" || value == "alsa";
}

bool Config::load_state(ConfigState& state) {
    std::string path = get_state_file_path();
    std::error_code ec;
    if (std::filesystem::is_directory(path, ec)) {
        return false;
    }
    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) {
        return false;
    }

    // Cap read size to 64 KiB so a corrupt or special file never causes OOM.
    std::string content(65537, '\0');
    file.read(content.data(), static_cast<std::streamsize>(content.size()));
    const auto read_bytes = static_cast<size_t>(file.gcount());
    if (file.bad() || read_bytes > 65536) {
        return true; // File existed; keep safe defaults for unreadable/oversized content.
    }
    content.resize(read_bytes);

    // One strict parse; absent, removed legacy, or wrong-typed fields keep defaults.
    protocol::Json doc;
    if (!protocol::parse(content, doc) || doc.type != protocol::Json::Type::Object) return true;

    state.enabled = doc.flag("enabled", state.enabled);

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

    state.limiter = doc.flag("limiter", state.limiter);

    if (const std::string value = doc.text("backend", ""); valid_backend_name(value)) state.backend = value;
    if (const std::string value = doc.text("target_sink", ""); safe_config_string(value)) state.target_sink = value;
    if (const std::string value = doc.text("alsa_in_device", ""); safe_config_string(value)) state.alsa_in_device = value;
    state.excluded_apps.clear();
    if (const protocol::Json* apps = doc.find("excluded_apps"); apps && apps->type == protocol::Json::Type::Array) {
        for (const auto& entry : apps->array) {
            if (entry.type != protocol::Json::Type::String || entry.string.empty()) continue;
            if (state.excluded_apps.size() >= 32) break;
            if (Config::is_valid_app_name(entry.string) &&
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
    if (!ensure_dir(get_config_dir())) return false;
    std::string path = get_state_file_path();

    // Reject malformed device/backend/numeric values by falling back to safe
    // defaults/bounds so one bad value can never corrupt the saved JSON.
    const std::string backend = valid_backend_name(state.backend) ? state.backend : "auto";
    const std::string target_sink = safe_config_string(state.target_sink) ? state.target_sink : "auto";
    const std::string alsa_in = safe_config_string(state.alsa_in_device) ? state.alsa_in_device : "default";
    const auto sanitize_float = [](float val, float low, float high, float def) {
        return std::isfinite(val) ? std::clamp(val, low, high) : def;
    };
    const float preamp_db = sanitize_float(state.preamp_db, -24.0f, 12.0f, 0.0f);
    const float level_db = sanitize_float(state.level_db, MIN_LEVEL_DB, MAX_LEVEL_DB, DEFAULT_LEVEL_DB);
    const float freq_hz = sanitize_float(state.freq_hz, MIN_FREQ_HZ, MAX_FREQ_HZ, DEFAULT_FREQ_HZ);
    const float delay_us = sanitize_float(state.delay_us, MIN_DELAY_US, MAX_DELAY_US, DEFAULT_DELAY_US);
    const uint32_t sample_rate = CrossfeedDSP::valid_sample_rate(static_cast<float>(state.sample_rate))
        ? state.sample_rate : 48000u;
    const uint32_t buffer_frames = (state.buffer_frames >= 1 && state.buffer_frames <= 65536)
        ? state.buffer_frames : 256u;

    std::string excluded_json = "[";
    for (size_t i = 0; i < state.excluded_apps.size() && i < 32; ++i) {
        if (!Config::is_valid_app_name(state.excluded_apps[i])) continue;
        if (excluded_json.size() > 1) excluded_json += ",";
        excluded_json += "\"" + protocol::escape(state.excluded_apps[i]) + "\"";
    }
    excluded_json += "]";

    std::ostringstream ss;
    ss.imbue(std::locale::classic());
    ss << "{\n"
       << "  \"enabled\": " << (state.enabled ? "true" : "false") << ",\n"
       << "  \"preamp_db\": " << preamp_db << ",\n"
       << "  \"level_db\": " << level_db << ",\n"
       << "  \"freq_hz\": " << freq_hz << ",\n"
       << "  \"delay_us\": " << delay_us << ",\n"
       << "  \"limiter\": " << (state.limiter ? "true" : "false") << ",\n"
       << "  \"backend\": \"" << backend << "\",\n"
       << "  \"target_sink\": \"" << target_sink << "\",\n"
       << "  \"alsa_in_device\": \"" << alsa_in << "\",\n"
       << "  \"excluded_apps\": " << excluded_json << ",\n"
       << "  \"sample_rate\": " << sample_rate << ",\n"
       << "  \"buffer_frames\": " << buffer_frames << "\n"
       << "}\n";
    const std::string text = ss.str();
    if (text.size() > 65536) return false;

    std::string tmp_path = path + ".tmp-XXXXXX";
    const int fd = mkstemp(tmp_path.data());
    if (fd < 0) return false;
    size_t offset = 0;
    while (offset < text.size()) {
        const ssize_t n = write(fd, text.data() + offset, text.size() - offset);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        offset += static_cast<size_t>(n);
    }
    const bool complete = offset == text.size() && fsync(fd) == 0;
    const bool closed = close(fd) == 0;
    const bool ok = complete && closed && rename(tmp_path.c_str(), path.c_str()) == 0;
    if (!ok) unlink(tmp_path.c_str());
    return ok;
}

} // namespace crossfeed
