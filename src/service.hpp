#pragma once

// systemd user-unit and XDG autostart management for the crossfeed engine.
// Pure file/command helpers, usable from CLI and GUI alike; never touches a
// live sound server. Unit content is a single template so tests can pin it.
#include "config.hpp"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/stat.h>

namespace crossfeed {

inline const char* CROSSFEED_UNIT_TEMPLATE =
    "[Unit]\n"
    "Description=Crossfeed headphone audio engine\n"
    "Documentation=https://github.com/cecep-91/linux-crossfeed\n"
    "\n"
    "[Service]\n"
    "ExecStart=%h/.local/bin/crossfeed run\n"
    "Restart=on-failure\n"
    "RestartSec=2\n"
    "\n"
    "[Install]\n"
    "WantedBy=default.target\n";

inline std::string systemd_unit_path() {
    return Config::get_config_dir().substr(0, Config::get_config_dir().find("/pipewire-crossfeed"))
        + "/systemd/user/crossfeed.service";
}

inline std::string autostart_desktop_path() {
    return Config::get_config_dir().substr(0, Config::get_config_dir().find("/pipewire-crossfeed"))
        + "/autostart/crossfeed.desktop";
}

inline bool write_file_if(const std::string& path, const std::string& content) {
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    if (ec) return false;
    std::ofstream out(path);
    if (!out.is_open()) return false;
    out << content;
    return out.good();
}

inline bool systemd_available() {
    static const int available = []() {
        if (std::system("command -v systemctl >/dev/null 2>&1") != 0) return 0;
        return (std::system("systemctl --user list-units >/dev/null 2>&1") == 0) ? 1 : 0;
    }();
    return available == 1;
}

inline bool service_installed() {
    if (!systemd_available()) return false;
    std::error_code ec;
    return std::filesystem::exists(systemd_unit_path(), ec);
}

inline bool autostart_enabled() {
    std::error_code ec;
    return std::filesystem::exists(autostart_desktop_path(), ec);
}

} // namespace crossfeed
