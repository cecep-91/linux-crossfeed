#pragma once

// systemd user-unit and XDG autostart management for the crossfeed engine.
// Pure file/command helpers, usable from CLI and GUI alike; never touches a
// live sound server. Unit content is a single template so tests can pin it.
#include "config.hpp"
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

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

inline std::string user_config_root() {
    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    if (xdg && *xdg) return std::string(xdg);
    const char* home = std::getenv("HOME");
    if (home && *home) return std::string(home) + "/.config";
    return {};
}

inline std::string systemd_unit_path() {
    const std::string root = user_config_root();
    return root.empty() ? std::string() : root + "/systemd/user/crossfeed.service";
}

inline std::string autostart_desktop_path() {
    const std::string root = user_config_root();
    return root.empty() ? std::string() : root + "/autostart/crossfeed.desktop";
}

inline bool write_file_if(const std::string& path, const std::string& content) {
    if (path.empty() || content.size() > 65536) return false;
    std::error_code ec;
    const auto parent = std::filesystem::path(path).parent_path();
    if (!parent.empty()) std::filesystem::create_directories(parent, ec);
    if (ec) return false;
    std::string tmp_path = path + ".tmp-XXXXXX";
    const int fd = mkstemp(tmp_path.data());
    if (fd < 0) return false;
    (void)fchmod(fd, 0644);
    size_t offset = 0;
    while (offset < content.size()) {
        const ssize_t n = write(fd, content.data() + offset, content.size() - offset);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        offset += static_cast<size_t>(n);
    }
    const bool complete = offset == content.size() && fsync(fd) == 0;
    const bool closed = close(fd) == 0;
    const bool ok = complete && closed && std::rename(tmp_path.c_str(), path.c_str()) == 0;
    if (!ok) unlink(tmp_path.c_str());
    return ok;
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
    const std::string path = systemd_unit_path();
    if (path.empty()) return false;
    std::error_code ec;
    return std::filesystem::exists(path, ec);
}

inline bool autostart_enabled() {
    const std::string path = autostart_desktop_path();
    if (path.empty()) return false;
    std::error_code ec;
    return std::filesystem::exists(path, ec);
}

} // namespace crossfeed
