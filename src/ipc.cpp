#include "ipc.hpp"
#include "presets.hpp"
#include "protocol.hpp"
#include "version.hpp"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <iomanip>
#include <iostream>
#include <locale>
#include <poll.h>
#include <sstream>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace crossfeed {

static bool fill_sockaddr_un(const std::string& path, struct sockaddr_un& addr) {
    if (path.empty() || path.size() >= sizeof(addr.sun_path) ||
        path.find('\0') != std::string::npos) {
        return false;
    }
    addr = {};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, path.data(), path.size());
    return true;
}

static bool is_unix_socket_file(const std::string& path) {
    struct stat st{};
    return lstat(path.c_str(), &st) == 0 && S_ISSOCK(st.st_mode);
}

static double safe_finite(double v, double fallback = 0.0) {
    return std::isfinite(v) ? v : fallback;
}

static double gain_reduction_db(float limiter_gain) {
    if (!std::isfinite(limiter_gain) || limiter_gain >= 1.0f) return 0.0;
    const double clamped = std::max(1e-6, static_cast<double>(limiter_gain));
    return -20.0 * std::log10(clamped);
}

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
    stop();

    struct sockaddr_un addr{};
    if (!fill_sockaddr_un(socket_path, addr)) {
        return false;
    }

    server_fd_ = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (server_fd_ < 0) {
        return false;
    }

    if (bind(server_fd_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        bool claimed = false;
        if (errno == EADDRINUSE && is_unix_socket_file(socket_path)) {
            std::string probe;
            bool live = false;
            for (int attempt = 0; attempt < 5 && !live; ++attempt) {
                if (IpcClient::send_command(socket_path, "PING", probe) && probe == "PONG") live = true;
                else if (attempt + 1 < 5) std::this_thread::sleep_for(std::chrono::milliseconds(25));
            }
            if (!live && is_unix_socket_file(socket_path)) {
                unlink(socket_path.c_str());
                claimed = bind(server_fd_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0;
            }
        }
        if (!claimed) {
            close(server_fd_);
            server_fd_ = -1;
            return false;
        }
    }

    if (chmod(socket_path.c_str(), 0600) < 0 || listen(server_fd_, 128) < 0) {
        close(server_fd_);
        server_fd_ = -1;
        if (is_unix_socket_file(socket_path)) unlink(socket_path.c_str());
        return false;
    }

    wake_fd_ = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (wake_fd_ < 0) {
        close(server_fd_);
        server_fd_ = -1;
        if (is_unix_socket_file(socket_path)) unlink(socket_path.c_str());
        return false;
    }

    socket_path_ = socket_path;
    running_.store(true, std::memory_order_release);
    server_thread_ = std::thread(&IpcServer::run_loop, this);
    return true;
}

void IpcServer::stop() {
    running_.store(false, std::memory_order_release);
    if (wake_fd_ >= 0) {
        const uint64_t one = 1;
        (void)write(wake_fd_, &one, sizeof(one));
    }
    if (server_thread_.joinable()) {
        server_thread_.join();
    }
    if (wake_fd_ >= 0) {
        close(wake_fd_);
        wake_fd_ = -1;
    }
    if (server_fd_ >= 0) {
        close(server_fd_);
        server_fd_ = -1;
    }
    if (!socket_path_.empty()) {
        if (is_unix_socket_file(socket_path_)) {
            unlink(socket_path_.c_str());
        }
        socket_path_.clear();
    }
}

void IpcServer::run_loop() {
    static constexpr size_t kMaxClients = 64;
    static constexpr size_t kMaxFrameBytes = 4096;
    static constexpr auto kClientTimeout = std::chrono::milliseconds(500);

    struct ClientConn {
        int fd = -1;
        bool writing = false;
        bool done = false;
        std::string rx;
        std::string tx;
        size_t tx_offset = 0;
        std::chrono::steady_clock::time_point deadline;
    };

    std::vector<ClientConn> clients;
    std::vector<pollfd> pfds;

    auto flush_client = [](ClientConn& c) {
        while (c.tx_offset < c.tx.size()) {
            const ssize_t w = send(
                c.fd, c.tx.data() + c.tx_offset, c.tx.size() - c.tx_offset, MSG_NOSIGNAL);
            if (w > 0) {
                c.tx_offset += static_cast<size_t>(w);
                continue;
            }
            if (w < 0 && errno == EINTR) continue;
            if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
            c.done = true;
            return;
        }
        c.done = true;
    };

    while (running_.load(std::memory_order_acquire)) {
        pfds.clear();
        pfds.reserve(2 + clients.size());
        pfds.push_back({wake_fd_, POLLIN, 0});
        pfds.push_back({server_fd_, static_cast<short>(clients.size() < kMaxClients ? POLLIN : 0), 0});
        for (const auto& c : clients) {
            pfds.push_back({c.fd, static_cast<short>(c.writing ? POLLOUT : POLLIN), 0});
        }

        int timeout_ms = -1;
        if (!clients.empty()) {
            const auto now = std::chrono::steady_clock::now();
            auto earliest = clients[0].deadline;
            for (size_t i = 1; i < clients.size(); ++i) {
                if (clients[i].deadline < earliest) earliest = clients[i].deadline;
            }
            if (earliest <= now) {
                timeout_ms = 0;
            } else {
                const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(earliest - now).count();
                timeout_ms = static_cast<int>(std::clamp<long long>(rem + 1, 1, 500));
            }
        }

        const int ret = poll(pfds.data(), static_cast<nfds_t>(pfds.size()), timeout_ms);
        if (ret < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pfds[0].revents & POLLIN) {
            uint64_t val = 0;
            (void)read(wake_fd_, &val, sizeof(val));
            if (!running_.load(std::memory_order_acquire)) break;
        }

        const auto now = std::chrono::steady_clock::now();

        for (size_t i = 0; i < clients.size(); ++i) {
            auto& c = clients[i];
            const short revents = pfds[2 + i].revents;

            if (!c.writing && (revents & (POLLIN | POLLHUP | POLLERR))) {
                char buf[512];
                bool eof = false;
                while (true) {
                    const ssize_t n = read(c.fd, buf, sizeof(buf));
                    if (n > 0) {
                        c.rx.append(buf, static_cast<size_t>(n));
                        if (c.rx.find('\n') != std::string::npos ||
                            c.rx.find('\0') != std::string::npos ||
                            c.rx.size() > kMaxFrameBytes) {
                            break;
                        }
                        continue;
                    }
                    if (n == 0) {
                        eof = true;
                        break;
                    }
                    if (errno == EINTR) continue;
                    if (errno != EAGAIN && errno != EWOULDBLOCK) eof = true;
                    break;
                }

                const size_t nl = c.rx.find('\n');
                if (nl != std::string::npos) {
                    std::string frame = c.rx.substr(0, nl);
                    if (frame.size() > kMaxFrameBytes || frame.find('\0') != std::string::npos) {
                        c.tx = "{\"error\":\"bad_request\"}\n";
                    } else {
                        while (!frame.empty() &&
                               (frame.back() == '\r' || frame.back() == ' ' || frame.back() == '\t')) {
                            frame.pop_back();
                        }
                        if (frame.empty()) {
                            c.tx = "{\"error\":\"bad_request\"}\n";
                        } else {
                            c.tx = handle_command(frame) + "\n";
                        }
                    }
                    c.rx.clear();
                    c.writing = true;
                    flush_client(c);
                } else if (c.rx.size() > kMaxFrameBytes || c.rx.find('\0') != std::string::npos) {
                    c.rx.clear();
                    c.tx = "{\"error\":\"bad_request\"}\n";
                    c.writing = true;
                    flush_client(c);
                } else if (eof) {
                    if (c.rx.empty()) {
                        c.done = true;
                    } else {
                        // Never execute an unterminated/truncated command frame.
                        c.rx.clear();
                        c.tx = "{\"error\":\"bad_request\"}\n";
                        c.writing = true;
                        flush_client(c);
                    }
                }
            } else if (c.writing && (revents & (POLLOUT | POLLHUP | POLLERR))) {
                flush_client(c);
            }

            if (!c.done && now >= c.deadline) {
                c.done = true;
            }
        }

        clients.erase(
            std::remove_if(clients.begin(), clients.end(), [](ClientConn& c) {
                if (!c.done) return false;
                if (c.fd >= 0) close(c.fd);
                return true;
            }),
            clients.end());

        if ((pfds[1].revents & POLLIN) && running_.load(std::memory_order_acquire)) {
            while (clients.size() < kMaxClients) {
                const int client_fd = accept4(server_fd_, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
                if (client_fd < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                ClientConn conn;
                conn.fd = client_fd;
                conn.deadline = std::chrono::steady_clock::now() + kClientTimeout;
                clients.push_back(std::move(conn));
            }
        }
    }

    for (auto& c : clients) {
        if (c.fd >= 0) close(c.fd);
    }
}

static std::string build_status_json(CrossfeedDSP* dsp, AudioBackend* backend) {
    const auto params = dsp->get_params();
    const auto* p = detect_active_preset(params.level_db, params.freq_hz, params.delay_us);

    const auto listening = dsp->get_listening_status();
    const double limiting_db = gain_reduction_db(listening.limiter_gain);
    FilterParams a, b;
    const bool slot_a = dsp->get_slot(0, a), slot_b = dsp->get_slot(1, b);
    std::ostringstream ss;
    ss.imbue(std::locale::classic());
    ss << "{\n"
       << "  \"status\": \"" << (backend && backend->is_running() ? "running" : "stopped") << "\",\n"
       << "  \"enabled\": " << (params.enabled ? "true" : "false") << ",\n"
       << "  \"preset\": \"" << protocol::escape(p ? p->name : "Custom") << "\",\n"
       << std::fixed << std::setprecision(1)
       << "  \"level_db\": " << safe_finite(params.level_db) << ",\n"
       << std::setprecision(0)
       << "  \"freq_hz\": " << safe_finite(params.freq_hz) << ",\n"
       << std::setprecision(1)
       << "  \"delay_us\": " << safe_finite(params.delay_us) << ",\n"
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
       << "  \"preamp_db\": " << safe_finite(params.preamp_db) << ",\n"
       << "  \"slot_a\": " << (slot_a ? "true" : "false") << ",\n"
       << "  \"slot_b\": " << (slot_b ? "true" : "false") << ",\n"
       << "  \"slot_a_active\": " << (params.enabled && slot_a && CrossfeedDSP::same_sound(params, a) ? "true" : "false") << ",\n"
       << "  \"slot_b_active\": " << (params.enabled && slot_b && CrossfeedDSP::same_sound(params, b) ? "true" : "false") << ",\n";
    if (slot_a) {
        ss << std::fixed << std::setprecision(1)
           << "  \"slot_a_level_db\": " << safe_finite(a.level_db) << ",\n"
           << std::setprecision(0)
           << "  \"slot_a_freq_hz\": " << safe_finite(a.freq_hz) << ",\n"
           << std::setprecision(1)
           << "  \"slot_a_delay_us\": " << safe_finite(a.delay_us) << ",\n"
           << "  \"slot_a_limiter\": " << (a.limiter ? "true" : "false") << ",\n";
    }
    if (slot_b) {
        ss << std::fixed << std::setprecision(1)
           << "  \"slot_b_level_db\": " << safe_finite(b.level_db) << ",\n"
           << std::setprecision(0)
           << "  \"slot_b_freq_hz\": " << safe_finite(b.freq_hz) << ",\n"
           << std::setprecision(1)
           << "  \"slot_b_delay_us\": " << safe_finite(b.delay_us) << ",\n"
           << "  \"slot_b_limiter\": " << (b.limiter ? "true" : "false") << ",\n";
    }
    ss << std::setprecision(6)
       << "  \"input_peak\": " << safe_finite(listening.input_peak) << ",\n"
       << "  \"output_peak\": " << safe_finite(listening.output_peak) << ",\n"
       << "  \"input_hold\": " << safe_finite(listening.input_hold) << ",\n"
       << "  \"output_hold\": " << safe_finite(listening.output_hold) << ",\n"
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
    } else if (cmd == "PRESET" || cmd.rfind("PRESET ", 0) == 0) {
        std::string p_name = cmd.size() > 7 ? cmd.substr(7) : std::string();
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
    } else if (cmd == "SET" || cmd.rfind("SET ", 0) == 0) {
        if (cmd.size() <= 4) return "{\"error\":\"invalid_parameters\"}";
        // Parse the entire transaction first against pristine requested values
        // so a temporary rate clamp never permanently overwrites user targets.
        auto params = dsp_->get_requested_params();
        std::istringstream iss(cmd.substr(4));
        iss.imbue(std::locale::classic());
        std::string token;
        bool changed = false;
        while (iss >> token) {
            const size_t eq = token.find('=');
            if (eq == std::string::npos || eq == 0) return "{\"error\":\"invalid_parameters\"}";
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
        if (!changed) return "{\"error\":\"invalid_parameters\"}";
        if (!dsp_->set_snapshot(params))
            return "{\"error\":\"invalid_parameters\"}";
        sync_config_from_requested(config_, dsp_);
        Config::save_state(*config_);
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
        const double gr_db = gain_reduction_db(m.limiter_gain);
        std::ostringstream ss;
        ss.imbue(std::locale::classic());
        ss << std::fixed << std::setprecision(4)
           << "{\"in_l\":" << safe_finite(m.in_l) << ",\"in_r\":" << safe_finite(m.in_r)
           << ",\"out_l\":" << safe_finite(m.out_l) << ",\"out_r\":" << safe_finite(m.out_r)
           << ",\"env_in_l\":" << safe_finite(m.env_in_l) << ",\"env_in_r\":" << safe_finite(m.env_in_r)
           << ",\"env_out_l\":" << safe_finite(m.env_out_l) << ",\"env_out_r\":" << safe_finite(m.env_out_r)
           << ",\"hold_in_l\":" << safe_finite(m.hold_in_l) << ",\"hold_in_r\":" << safe_finite(m.hold_in_r)
           << ",\"hold_out_l\":" << safe_finite(m.hold_out_l) << ",\"hold_out_r\":" << safe_finite(m.hold_out_r)
           << ",\"rms_out\":" << safe_finite(m.rms_out)
           << ",\"tp_in\":" << safe_finite(m.tp_in) << ",\"tp_out\":" << safe_finite(m.tp_out)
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
    } else if (cmd == "TARGET" || cmd.rfind("TARGET ", 0) == 0) {
        std::string tgt = cmd.size() > 7 ? cmd.substr(7) : std::string();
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
    } else if (cmd == "EXCLUDE" || cmd == "INCLUDE" ||
               cmd.rfind("EXCLUDE ", 0) == 0 || cmd.rfind("INCLUDE ", 0) == 0) {
        const bool exclude = cmd.rfind("EXCLUDE", 0) == 0;
        std::string name = cmd.size() > 8 ? cmd.substr(8) : std::string();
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
    struct sockaddr_un addr{};
    if (!fill_sockaddr_un(socket_path, addr)) return false;

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;

    struct timeval tv{};
    tv.tv_sec = 0;
    tv.tv_usec = 500000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    bool connected = false;
    for (int attempt = 0; attempt < 15; ++attempt) {
        if (connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0) {
            connected = true;
            break;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN && attempt + 1 < 15) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }
        break;
    }
    if (!connected) {
        close(fd);
        return false;
    }

    const std::string to_send = cmd + "\n";
    size_t sent = 0;
    while (sent < to_send.size()) {
        const ssize_t w = send(fd, to_send.data() + sent, to_send.size() - sent, MSG_NOSIGNAL);
        if (w > 0) {
            sent += static_cast<size_t>(w);
            continue;
        }
        if (w < 0 && errno == EINTR) continue;
        close(fd);
        return false;
    }

    static constexpr size_t kMaxResponseBytes = 262144;
    char buf[4096];
    std::string res;
    bool read_error = false;
    while (true) {
        const ssize_t n = read(fd, buf, sizeof(buf));
        if (n > 0) {
            res.append(buf, static_cast<size_t>(n));
            if (res.size() > kMaxResponseBytes) {
                read_error = true;
                break;
            }
            continue;
        }
        if (n == 0) break;
        if (errno == EINTR) continue;
        read_error = true;
        break;
    }
    close(fd);

    if (read_error || res.empty()) return false;

    while (!res.empty() && (res.back() == '\r' || res.back() == '\n' || res.back() == ' ')) {
        res.pop_back();
    }
    if (res.empty()) return false;
    response = std::move(res);
    return true;
}

} // namespace crossfeed
