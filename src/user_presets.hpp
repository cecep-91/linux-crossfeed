#pragma once
#include "config.hpp"
#include "dsp.hpp"
#include <algorithm>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <locale>
#include <sstream>
#include <string>
#include <vector>
#include <unistd.h>

namespace crossfeed {
struct UserPreset { std::string name; FilterParams params; };

// Portable, bounded text format. Names are quoted; numeric fields use the C locale.
// Import parses into a temporary collection so malformed files never partially apply.
class UserPresets {
public:
    static std::string path() { return Config::get_config_dir() + "/presets.crossfeed"; }
    static bool valid_utf8(const std::string& s) {
        size_t i = 0;
        while (i < s.size()) {
            const unsigned char c0 = static_cast<unsigned char>(s[i]);
            if (c0 < 0x80) {
                ++i;
            } else if ((c0 & 0xE0) == 0xC0) {
                if (i + 1 >= s.size()) return false;
                const unsigned char c1 = static_cast<unsigned char>(s[i + 1]);
                if ((c1 & 0xC0) != 0x80 || c0 < 0xC2) return false;
                i += 2;
            } else if ((c0 & 0xF0) == 0xE0) {
                if (i + 2 >= s.size()) return false;
                const unsigned char c1 = static_cast<unsigned char>(s[i + 1]);
                const unsigned char c2 = static_cast<unsigned char>(s[i + 2]);
                if ((c1 & 0xC0) != 0x80 || (c2 & 0xC0) != 0x80) return false;
                if (c0 == 0xE0 && c1 < 0xA0) return false; // Overlong 3-byte
                if (c0 == 0xED && c1 >= 0xA0) return false; // UTF-16 surrogates
                i += 3;
            } else if ((c0 & 0xF8) == 0xF0) {
                if (i + 3 >= s.size()) return false;
                const unsigned char c1 = static_cast<unsigned char>(s[i + 1]);
                const unsigned char c2 = static_cast<unsigned char>(s[i + 2]);
                const unsigned char c3 = static_cast<unsigned char>(s[i + 3]);
                if ((c1 & 0xC0) != 0x80 || (c2 & 0xC0) != 0x80 || (c3 & 0xC0) != 0x80) return false;
                if (c0 == 0xF0 && c1 < 0x90) return false; // Overlong 4-byte
                if (c0 > 0xF4 || (c0 == 0xF4 && c1 >= 0x90)) return false; // > U+10FFFF
                i += 4;
            } else {
                return false;
            }
        }
        return true;
    }
    static bool valid_name(const std::string& name) {
        if (name.empty() || name.size() > 80 || name.find_first_not_of(' ') == std::string::npos) return false;
        for (unsigned char c : name) if (c < 32 || c == 127) return false;
        return valid_utf8(name);
    }
    static bool valid_params(const FilterParams& p) {
        return std::isfinite(p.level_db) && p.level_db >= MIN_LEVEL_DB && p.level_db <= MAX_LEVEL_DB &&
            std::isfinite(p.freq_hz) && p.freq_hz >= MIN_FREQ_HZ && p.freq_hz <= MAX_FREQ_HZ &&
            std::isfinite(p.delay_us) && p.delay_us >= MIN_DELAY_US && p.delay_us <= MAX_DELAY_US &&
            std::isfinite(p.preamp_db) && p.preamp_db >= -24 && p.preamp_db <= 12;
    }
    static std::string encode(const std::vector<UserPreset>& presets) {
        std::ostringstream out;
        out.imbue(std::locale::classic());
        // Version 3 stores the simplified complementary parameters + limiter.
        out << "CROSSFEED_PRESETS 3\n" << std::setprecision(9);
        for (const auto& entry : presets) {
            const auto& p = entry.params;
            out << std::quoted(entry.name) << ' ' << p.level_db << ' ' << p.freq_hz << ' '
                << p.delay_us << ' ' << p.preamp_db << ' ' << int(p.limiter) << '\n';
        }
        return out.str();
    }
    static bool decode(const std::string& text, std::vector<UserPreset>& output, std::string& error) {
        if (text.size() > 65536) { error = "Preset file exceeds 64 KiB."; return false; }
        std::istringstream input(text); input.imbue(std::locale::classic());
        std::string line;
        const bool got_header = static_cast<bool>(std::getline(input, line));
        if (got_header && !line.empty() && line.back() == '\r') line.pop_back();
        int version = 0;
        if (got_header && line == "CROSSFEED_PRESETS 3") version = 3;
        else if (got_header && line == "CROSSFEED_PRESETS 2") version = 2;
        else if (got_header && line == "CROSSFEED_PRESETS 1") version = 1;
        if (version == 0) {
            error = "Unsupported preset format. Expected CROSSFEED_PRESETS 1, 2, or 3."; return false;
        }
        std::vector<UserPreset> parsed;
        while (std::getline(input, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const size_t first_non_ws = line.find_first_not_of(" \t");
            if (first_non_ws == std::string::npos) continue;
            if (line[first_non_ws] != '"') {
                error = "Invalid preset name or parameter values."; return false;
            }
            UserPreset entry;
            std::istringstream row(line); row.imbue(std::locale::classic());
            auto& p = entry.params;
            bool ok = false;
            if (version == 3) {
                int limiter = 0;
                ok = static_cast<bool>(row >> std::quoted(entry.name) >> p.level_db >> p.freq_hz >>
                    p.delay_us >> p.preamp_db >> limiter);
                if (ok && (limiter != 0 && limiter != 1)) ok = false;
                p.limiter = limiter != 0;
            } else {
                // Backward-compatible import of v1/v2 preset files.
                float legacy_phase = 0, legacy_trim = 0, legacy_shadow = 0;
                int advanced = 0, legacy = 1;
                ok = static_cast<bool>(row >> std::quoted(entry.name) >> p.level_db >> p.freq_hz >>
                    p.delay_us >> legacy_phase >> legacy_trim >> legacy_shadow >> advanced >>
                    p.preamp_db);
                if (ok && version == 2) ok = static_cast<bool>(row >> legacy);
                if (ok && (!std::isfinite(legacy_phase) || legacy_phase < 200.0f || legacy_phase > 4000.0f ||
                           !std::isfinite(legacy_trim) || legacy_trim < -6.0f || legacy_trim > 0.0f ||
                           !std::isfinite(legacy_shadow) || legacy_shadow < 1000.0f || legacy_shadow > 8000.0f ||
                           !std::isfinite(p.delay_us) || p.delay_us < 0.0f || p.delay_us > 800.0f ||
                           (advanced != 0 && advanced != 1) || (legacy != 0 && legacy != 1))) {
                    ok = false;
                }
                p.delay_us = advanced ? std::clamp(p.delay_us, MIN_DELAY_US, MAX_DELAY_US) : 0.0f;
                p.limiter = false;
            }
            if (!ok || !valid_name(entry.name) || !valid_params(p)) {
                error = "Invalid preset name or parameter values."; return false;
            }
            row >> std::ws;
            if (!row.eof()) { error = "Unexpected trailing preset data."; return false; }
            for (const auto& previous : parsed) if (previous.name == entry.name) {
                error = "Duplicate preset name in file."; return false;
            }
            parsed.push_back(entry);
            if (parsed.size() > 128) { error = "At most 128 presets are supported."; return false; }
        }
        output = std::move(parsed);
        return true;
    }
    static bool load(const std::string& filename, std::vector<UserPreset>& output, std::string& error) {
        std::error_code ec;
        if (std::filesystem::is_directory(filename, ec)) {
            error = "Could not open preset file."; return false;
        }
        std::ifstream file(filename, std::ios::binary);
        if (!file) { error = "Could not open preset file."; return false; }
        std::string text(65537, '\0');
        file.read(text.data(), static_cast<std::streamsize>(text.size()));
        if (file.bad()) { error = "Could not read preset file."; return false; }
        text.resize(static_cast<size_t>(file.gcount()));
        return decode(text, output, error);
    }
    static bool save(const std::string& filename, const std::vector<UserPreset>& presets, std::string& error) {
        if (filename.empty()) { error = "Could not create preset file."; return false; }
        if (presets.size() > 128) { error = "At most 128 presets are supported."; return false; }
        for (size_t i = 0; i < presets.size(); ++i) {
            if (!valid_name(presets[i].name) || !valid_params(presets[i].params)) {
                error = "Invalid preset name or parameter values."; return false;
            }
            for (size_t j = 0; j < i; ++j) {
                if (presets[j].name == presets[i].name) {
                    error = "Duplicate preset name in file."; return false;
                }
            }
        }
        std::vector<UserPreset> checked;
        const auto text = encode(presets);
        if (!decode(text, checked, error)) return false;
        std::error_code ec;
        const auto parent = std::filesystem::path(filename).parent_path();
        if (!parent.empty()) std::filesystem::create_directories(parent, ec);
        if (ec) { error = "Could not create preset directory."; return false; }
        std::string temporary = filename + ".tmp-XXXXXX";
        int fd = mkstemp(temporary.data());
        if (fd < 0) { error = "Could not create preset file."; return false; }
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
        const bool ok = complete && closed && rename(temporary.c_str(), filename.c_str()) == 0;
        if (!ok) { unlink(temporary.c_str()); error = "Could not save presets atomically."; }
        return ok;
    }
};
} // namespace crossfeed
