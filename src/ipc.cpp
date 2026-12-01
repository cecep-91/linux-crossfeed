#include "ipc.hpp"
#include "presets.hpp"
#include "protocol.hpp"
#include "version.hpp"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <fcntl.h>
#include <iomanip>
#include <iostream>
#include <locale>
#include <poll.h>
#include <sstream>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>

namespace crossfeed {

static bool parse_classic_float(const std::string& s, float& out) {
    if (s.empty()) return false;
    for (unsigned char c : s) {
        if (std::isspace(c)) return false;
    }
    std::istringstream iss(s);
    iss.imbue(std::locale::classic());
    double v = 0.0;
    iss >> v;
    if (iss.fail() || !iss.eof() || !std::isfinite(v)) return false;
    out = static_cast<float>(v);
    return std::isfinite(out);
}

static void sync_config_from_requested(ConfigState* config, const CrossfeedDSP* dsp) {
    const auto req = dsp->get_requested_params();
    config->enabled = req.enabled;
    config->limiter = req.limiter;
    config->level_db = req.level_db;
    config->freq_hz = req.freq_hz;
    config->delay_us = req.delay_us;
    config->preamp_db = req.preamp_db;
}

IpcServer::IpcServer(CrossfeedDSP* dsp, AudioBackend* backend, ConfigState* config)
    : dsp_(dsp), backend_(backend), config_(config) {}

IpcServer::~IpcServer() {
    stop();
}

bool IpcServer::start(const std::string& socket_path) {
    socket_path_ = socket_path;

    server_fd_ = socket(AF_UNIX, SOCK_STREAM, 0);
    if (server_fd_ < 0) {
        return false;
    }

    int flags = fcntl(server_fd_, F_GETFL, 0);
    fcntl(server_fd_, F_SETFL, flags | O_NONBLOCK);

    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, socket_path_.c_str(), sizeof(addr.sun_path) - 1);

    if (bind(server_fd_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        bool claimed = false;
        if (errno == EADDRINUSE) {
            std::string probe;
            bool live = false;
            for (int attempt = 0; attempt < 5 && !live; ++attempt) {
                if (IpcClient::send_command(socket_path_, "PING", probe) && probe == "PONG") live = true;
                else std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            if (!live) {
                unlink(socket_path_.c_str());
                claimed = bind(server_fd_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0;
            }
        }
        if (!claimed) {
            close(server_fd_);
            server_fd_ = -1;
            return false;
        }
    }

    chmod(socket_path_.c_str(), 0600);

    if (listen(server_fd_, 16) < 0) {
        close(server_fd_);
        server_fd_ = -1;
        unlink(socket_path_.c_str());
        return false;
    }

    running_.store(true);
    server_thread_ = std::thread(&IpcServer::run_loop, this);
    return true;
}

void IpcServer::stop() {
    if (running_.load()) {
        running_.store(false);
        if (server_thread_.joinable()) {
            server_thread_.join();
        }
    }
    if (server_fd_ >= 0) {
        close(server_fd_);
        server_fd_ = -1;
    }
    if (!socket_path_.empty()) {
        unlink(socket_path_.c_str());
        socket_path_.clear();
    }
}

void IpcServer::run_loop() {
    while (running_.load()) {
        struct pollfd pfd{};
        pfd.fd = server_fd_;
        pfd.events = POLLIN;

        int ret = poll(&pfd, 1, 200);
        if (ret > 0 && (pfd.revents & POLLIN)) {
            int client_fd = accept(server_fd_, nullptr, nullptr);
            if (client_fd >= 0) {
                struct timeval tv{};
                tv.tv_sec = 0;
                tv.tv_usec = 500000;
                setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
                setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

                std::string request;
                bool bad_request = false;
                char buf[512];
                while (true) {
                    const ssize_t n = read(client_fd, buf, sizeof(buf));
                    if (n <= 0) break;
                    request.append(buf, static_cast<size_t>(n));
                    if (request.find('\n') != std::string::npos) break;
                    if (request.size() > 4096) {
                        bad_request = true;
                        break;
                    }
                }
                if (!request.empty()) {
                    const size_t newline = request.find('\n');
                    if (newline != std::string::npos) request.resize(newline);
                    if (request.size() > 4096) bad_request = true;
                    std::string reply;
                    if (bad_request) {
                        reply = "{\"error\":\"bad_request\"}\n";
                    } else {
                        while (!request.empty() && (request.back() == '\r' || request.back() == ' ')) {
                            request.pop_back();
                        }
                        reply = handle_command(request) + "\n";
                    }
                    ssize_t w = send(client_fd, reply.data(), reply.size(), MSG_NOSIGNAL);
                    (void)w;
                }
                close(client_fd);
            }
        }
    }
}

static std::string build_status_json(CrossfeedDSP* dsp, AudioBackend* backend) {
    const auto params = dsp->get_params();
    const auto* p = detect_active_preset(params.level_db, params.freq_hz, params.delay_us);

    const auto listening = dsp->get_listening_status();
    const double limiting_db =
        listening.limiter_gain < 1.0f ? -20.0 * std::log10(static_cast<double>(listening.limiter_gain)) : 0.0;
    FilterParams a, b;
    const bool slot_a = dsp->get_slot(0, a), slot_b = dsp->get_slot(1, b);
    std::ostringstream ss;
    ss.imbue(std::locale::classic());
    ss << "{\n"
       << "  \"status\": \"" << (backend && backend->is_running() ? "running" : "stopped") << "\",\n"
       << "  \"enabled\": " << (params.enabled ? "true" : "false") << ",\n"
       << "  \"preset\": \"" << protocol::escape(p ? p->name : "Custom") << "\",\n"
       << std::fixed << std::setprecision(1)
       << "  \"level_db\": " << params.level_db << ",\n"
       << std::setprecision(0)
       << "  \"freq_hz\": " << params.freq_hz << ",\n"
       << std::setprecision(1)
       << "  \"delay_us\": " << params.delay_us << ",\n"
       << "  \"limiter\": " << (params.limiter ? "true" : "false") << ",\n"
       << "  \"backend\": \"" << protocol::escape(backend ? backend->get_backend_name() : "unknown") << "\",\n"
       << "  \"target\": \"" << protocol::escape(backend ? backend->get_active_target() : "") << "\",\n"
       << "  \"requested_target\": \"" << protocol::escape(backend ? backend->get_requested_target() : "") << "\",\n"
       << "  \"output_state\": \"" << protocol::escape(backend ? backend->get_output_state() : "ready") << "\",\n"
       << "  \"sample_rate\": " << (backend ? backend->get_sample_rate() : 48000) << ",\n"
       << "  \"passthrough\": "
       << ((backend && backend->is_running() && !CrossfeedDSP::valid_sample_rate(backend->get_sample_rate())) ? "true" : "false") << ",\n"
       << "  \"buffer_frames\": " << (backend ? backend->get_buffer_frames() : 256) << ",\n"
       << "  \"latency_ms\": " << std::setprecision(2)
       << (backend ? backend->get_reported_latency_us() / 1000.0 : 0.0) << ",\n"
       << "  \"preamp_db\": " << params.preamp_db << ",\n"
       << "  \"slot_a\": " << (slot_a ? "true" : "false") << ",\n"
       << "  \"slot_b\": " << (slot_b ? "true" : "false") << ",\n"
       << "  \"slot_a_active\": " << (params.enabled && slot_a && CrossfeedDSP::same_sound(params, a) ? "true" : "false") << ",\n"
       << "  \"slot_b_active\": " << (params.enabled && slot_b && CrossfeedDSP::same_sound(params, b) ? "true" : "false") << ",\n";
    if (slot_a) {
        ss << std::fixed << std::setprecision(1)
           << "  \"slot_a_level_db\": " << a.level_db << ",\n"
           << std::setprecision(0)
           << "  \"slot_a_freq_hz\": " << a.freq_hz << ",\n"
           << std::setprecision(1)
           << "  \"slot_a_delay_us\": " << a.delay_us << ",\n"
           << "  \"slot_a_limiter\": " << (a.limiter ? "true" : "false") << ",\n";
    }
    if (slot_b) {
        ss << std::fixed << std::setprecision(1)
           << "  \"slot_b_level_db\": " << b.level_db << ",\n"
           << std::setprecision(0)
           << "  \"slot_b_freq_hz\": " << b.freq_hz << ",\n"
           << std::setprecision(1)
           << "  \"slot_b_delay_us\": " << b.delay_us << ",\n"
           << "  \"slot_b_limiter\": " << (b.limiter ? "true" : "false") << ",\n";
    }
    ss << std::setprecision(6)
       << "  \"input_peak\": " << listening.input_peak << ",\n"
       << "  \"output_peak\": " << listening.output_peak << ",\n"
       << "  \"input_hold\": " << listening.input_hold << ",\n"
       << "  \"output_hold\": " << listening.output_hold << ",\n"
       << "  \"input_clip\": " << (listening.input_clip ? "true" : "false") << ",\n"
       << "  \"output_clip\": " << (listening.output_clip ? "true" : "false") << ",\n"
       << std::setprecision(2)
       << "  \"limiting\": " << limiting_db << ",\n"
       << "  \"input_invalid\": " << (listening.input_invalid ? "true" : "false") << "\n"
       << "}";
    return ss.str();
}

std::string IpcServer::handle_command(const std::string& cmd) {
    if (cmd == "HELLO") {
        std::ostringstream ss;
        ss.imbue(std::locale::classic());
        ss << "{\"proto\":1,\"engine\":\"" << CROSSFEED_VERSION_STRING << "\"}";
        return ss.str();
    }
    if (cmd == "STATUS") {
        return build_status_json(dsp_, backend_);
    } else if (cmd == "TOGGLE") {
        dsp_->set_enabled(!dsp_->is_enabled());
        config_->enabled = dsp_->is_enabled();
        Config::save_state(*config_);
        return build_status_json(dsp_, backend_);
    } else if (cmd == "ON") {
        dsp_->set_enabled(true);
        config_->enabled = dsp_->is_enabled();
        Config::save_state(*config_);
        return build_status_json(dsp_, backend_);
    } else if (cmd == "OFF") {
        dsp_->set_enabled(false);
        config_->enabled = dsp_->is_enabled();
        Config::save_state(*config_);
        return build_status_json(dsp_, backend_);
    } else if (cmd.rfind("PRESET ", 0) == 0) {
        std::string p_name = cmd.substr(7);
        while (!p_name.empty() && (p_name.front() == ' ' || p_name.front() == '\t')) p_name.erase(p_name.begin());
        while (!p_name.empty() && (p_name.back() == ' ' || p_name.back() == '\t' || p_name.back() == '\r' || p_name.back() == '\n')) p_name.pop_back();
        const auto* p = find_preset(p_name);
        if (p) {
            const auto old = dsp_->get_params();
            if (!dsp_->set_all_params(old.sample_rate, p->level_db, p->freq_hz,
                                      p->delay_us, old.enabled, old.limiter))
                return "{\"error\":\"invalid_parameters\"}";
            sync_config_from_requested(config_, dsp_);
            Config::save_state(*config_);
            return build_status_json(dsp_, backend_);
        } else {
            return "{\"error\": \"unknown_preset\"}";
        }
    } else if (cmd.rfind("SET ", 0) == 0) {
        // Parse the entire transaction first against pristine requested values
        // so a temporary rate clamp never permanently overwrites user targets.
        auto params = dsp_->get_requested_params();
        std::istringstream iss(cmd.substr(4));
        iss.imbue(std::locale::classic());
        std::string token;
        bool changed = false;
        while (iss >> token) {
            const size_t eq = token.find('=');
            if (eq == std::string::npos) return "{\"error\":\"invalid_parameters\"}";
            const std::string k = token.substr(0, eq), v = token.substr(eq + 1);
            float* field = nullptr;
            if (k == "level" || k == "level_db") field = &params.level_db;
            else if (k == "freq" || k == "freq_hz") field = &params.freq_hz;
            else if (k == "delay" || k == "delay_us") field = &params.delay_us;
            else if (k == "preamp" || k == "preamp_db") field = &params.preamp_db;
            if (field) {
                float value = 0.0f;
                if (!parse_classic_float(v, value)) return "{\"error\":\"invalid_number\"}";
                *field = value;
            } else {
                const bool yes = v == "true" || v == "1" || v == "on";
                const bool no = v == "false" || v == "0" || v == "off";
                if (!yes && !no) return "{\"error\":\"invalid_boolean\"}";
                if (k == "enabled") params.enabled = yes;
                else if (k == "limiter" || k == "safety") params.limiter = yes;
                else return "{\"error\":\"unknown_parameter\"}";
            }
            changed = true;
        }
        if (changed) {
            if (!dsp_->set_snapshot(params))
                return "{\"error\":\"invalid_parameters\"}";
            sync_config_from_requested(config_, dsp_);
            Config::save_state(*config_);
        }
        return build_status_json(dsp_, backend_);
    } else if (cmd == "AB STORE A" || cmd == "AB STORE B") {
        dsp_->store_slot(cmd.back() == 'A' ? 0 : 1);
        return build_status_json(dsp_, backend_);
    } else if (cmd == "AB A" || cmd == "AB B" || cmd == "AB DRY") {
        if (cmd == "AB DRY") dsp_->set_enabled(false);
        else if (!dsp_->recall_slot(cmd.back() == 'A' ? 0 : 1)) return "{\"error\":\"empty_slot\"}";
        sync_config_from_requested(config_, dsp_);
        Config::save_state(*config_);
        return build_status_json(dsp_, backend_);
    } else if (cmd == "METERS") {
        const auto m = dsp_->get_listening_status();
        const double gr_db =
            m.limiter_gain < 1.0f ? -20.0 * std::log10(static_cast<double>(m.limiter_gain)) : 0.0;
        std::ostringstream ss;
        ss.imbue(std::locale::classic());
        ss << std::fixed << std::setprecision(4)
           << "{\"in_l\":" << m.in_l << ",\"in_r\":" << m.in_r
           << ",\"out_l\":" << m.out_l << ",\"out_r\":" << m.out_r
           << ",\"env_in_l\":" << m.env_in_l << ",\"env_in_r\":" << m.env_in_r
           << ",\"env_out_l\":" << m.env_out_l << ",\"env_out_r\":" << m.env_out_r
           << ",\"hold_in_l\":" << m.hold_in_l << ",\"hold_in_r\":" << m.hold_in_r
           << ",\"hold_out_l\":" << m.hold_out_l << ",\"hold_out_r\":" << m.hold_out_r
           << ",\"rms_out\":" << m.rms_out
           << ",\"tp_in\":" << m.tp_in << ",\"tp_out\":" << m.tp_out
           << ",\"clip_in\":" << (m.input_clip ? "true" : "false")
           << ",\"clip_out\":" << (m.output_clip ? "true" : "false")
           << ",\"input_invalid\":" << (m.input_invalid ? "true" : "false")
           << ",\"gr_db\":" << std::setprecision(2) << gr_db << "}";
        return ss.str();
    } else if (cmd == "METERS RESET") {
        dsp_->reset_meters();
        return build_status_json(dsp_, backend_);
    } else if (cmd == "SINKS") {
        std::ostringstream ss;
        ss.imbue(std::locale::classic());
        ss << "{\"sinks\": [";
        if (backend_) {
            auto sinks = backend_->list_sinks();
            for (size_t i = 0; i < sinks.size(); ++i) {
                if (i > 0) ss << ", ";
                ss << "{\"name\": \"" << protocol::escape(sinks[i].name) << "\", "
                   << "\"description\": \"" << protocol::escape(sinks[i].description) << "\", "
                   << "\"default\": " << (sinks[i].is_default ? "true" : "false") << "}";
            }
        }
        ss << "], \"active\": \"" << protocol::escape(backend_ ? backend_->get_active_target() : "") << "\"}";
        return ss.str();
    } else if (cmd.rfind("TARGET ", 0) == 0) {
        std::string tgt = cmd.substr(7);
        while (!tgt.empty() && (tgt.front() == ' ' || tgt.front() == '\t')) tgt.erase(tgt.begin());
        while (!tgt.empty() && (tgt.back() == ' ' || tgt.back() == '\t' || tgt.back() == '\r' || tgt.back() == '\n')) tgt.pop_back();
        if (backend_ && backend_->set_target(tgt)) {
            config_->target_sink = tgt.empty() ? "auto" : tgt;
            Config::save_state(*config_);
            return build_status_json(dsp_, backend_);
        } else {
            return "{\"error\":\"failed_to_set_target\"}";
        }
    } else if (cmd == "STOP") {
        if (stop_callback_) stop_callback_();
        return "{\"status\":\"stopping\"}";
    } else if (cmd == "APPS") {
        std::ostringstream ss;
        ss.imbue(std::locale::classic());
        ss << "{\"apps\": [";
        if (backend_) {
            const auto apps = backend_->app_statuses();
            for (size_t i = 0; i < apps.size(); ++i) {
                if (i) ss << ", ";
                ss << "{\"name\": \"" << protocol::escape(apps[i].first)
                   << "\", \"excluded\": " << (apps[i].second ? "true" : "false") << "}";
            }
        }
        ss << "]}";
        return ss.str();
    } else if (cmd.rfind("EXCLUDE ", 0) == 0 || cmd.rfind("INCLUDE ", 0) == 0) {
        const bool exclude = cmd.rfind("EXCLUDE ", 0) == 0;
        std::string name = cmd.substr(8);
        while (!name.empty() && (name.front() == ' ' || name.front() == '\t')) name.erase(name.begin());
        if (!Config::is_valid_app_name(name))
            return "{\"error\":\"invalid_app_name\"}";
        auto& apps = config_->excluded_apps;
        apps.erase(std::remove(apps.begin(), apps.end(), name), apps.end());
        if (exclude && apps.size() < 32) apps.push_back(name);
        if (backend_) backend_->set_excluded_apps(apps);
        Config::save_state(*config_);
        std::ostringstream ss;
        ss.imbue(std::locale::classic());
        ss << "{\"excluded\": [";
        for (size_t i = 0; i < apps.size(); ++i) {
            if (i) ss << ", ";
            ss << "\"" << protocol::escape(apps[i]) << "\"";
        }
        ss << "]}";
        return ss.str();
    } else if (cmd == "PING") {
        return "PONG";
    }

    return "{\"error\":\"unknown command\"}";
}

bool IpcClient::send_command(const std::string& socket_path, const std::string& cmd, std::string& response) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return false;

    struct timeval tv{};
    tv.tv_sec = 0;
    tv.tv_usec = 300000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, socket_path.c_str(), sizeof(addr.sun_path) - 1);

    if (connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        close(fd);
        return false;
    }

    std::string to_send = cmd + "\n";
    if (write(fd, to_send.data(), to_send.size()) <= 0) {
        close(fd);
        return false;
    }

    char buf[4096];
    std::string res;
    ssize_t n = 0;
    while ((n = read(fd, buf, sizeof(buf) - 1)) > 0) {
        buf[n] = '\0';
        res.append(buf);
    }
    close(fd);

    while (!res.empty() && (res.back() == '\r' || res.back() == '\n' || res.back() == ' ')) {
        res.pop_back();
    }
    response = res;
    return true;
}

} // namespace crossfeed
