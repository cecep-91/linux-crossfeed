// GUI application glue: construction, engine bridge, engine lifecycle, the
// periodic UI refresh, update checks/upgrades and run_gui(). Window chrome
// lives in src/ui/window.cpp, the A/B card in src/ui/listening.cpp, the saved
// library in src/ui/library.cpp and the response graph wiring in
// src/ui/response.cpp.
#include "gui.hpp"
#include "gui_app.hpp"
#include <cmath>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>

namespace crossfeed {

namespace {

int spawn_self_sync(const std::vector<const char*>& args, bool silence_output = true) {
    const pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        if (silence_output) {
            const int null_fd = open("/dev/null", O_RDWR);
            if (null_fd >= 0) {
                dup2(null_fd, STDOUT_FILENO);
                dup2(null_fd, STDERR_FILENO);
                close(null_fd);
            }
        }
        execv(args[0], const_cast<char* const*>(args.data()));
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

std::string capture_self_output(const std::vector<const char*>& args) {
    int fds[2];
    if (pipe(fds) != 0) return {};
    const pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return {};
    }
    if (pid == 0) {
        close(fds[0]);
        dup2(fds[1], STDOUT_FILENO);
        close(fds[1]);
        const int null_fd = open("/dev/null", O_WRONLY);
        if (null_fd >= 0) {
            dup2(null_fd, STDERR_FILENO);
            close(null_fd);
        }
        execv(args[0], const_cast<char* const*>(args.data()));
        _exit(127);
    }
    close(fds[1]);
    std::string out;
    char buf[512];
    ssize_t n = 0;
    while ((n = read(fds[0], buf, sizeof(buf))) > 0) {
        out.append(buf, static_cast<size_t>(n));
    }
    close(fds[0]);
    int status = 0;
    (void)waitpid(pid, &status, 0);
    return out;
}

} // namespace

CrossfeedGuiApp* CrossfeedGuiApp::instance = nullptr;

CrossfeedGuiApp::CrossfeedGuiApp(bool preview) : tray_(*this), preview_mode(preview) {
    instance = this;
    if (!preview) show_comparison = load_comparison_preference();
    std::error_code library_ec;
    if (!preview && std::filesystem::exists(UserPresets::path(), library_ec)) {
        UserPresets::load(UserPresets::path(), user_presets, library_error);
        for (const auto& preset : user_presets) if (!g_utf8_validate(preset.name.c_str(), -1, nullptr)) {
            user_presets.clear(); library_error = "Preset library contains an invalid UTF-8 name."; break;
        }
    }
    if (preview) {
        const auto& p = g_presets[0];
        state.running = true;
        state.level_db = p.level_db; state.freq_hz = p.freq_hz;
        state.delay_us = p.delay_us;
        state.target = "Preview output";
    }
    if (!preview) {
        std::string exe = get_self_executable_path();
        struct stat st;
        if (stat(exe.c_str(), &st) == 0) {
            binary_mtime_ = st.st_mtime;
            binary_inode_ = st.st_ino;
        }
    }
}

CrossfeedGuiApp::~CrossfeedGuiApp() {
    alive_flag_->store(true, std::memory_order_release);
    stop_meters_poll();
    bridge_stop(); // Joins in-flight engine requests first.
    if (update_check_thread_.joinable()) update_check_thread_.join();
    if (upgrade_thread_.joinable()) upgrade_thread_.join();
    if (slider_ipc_timeout_id) g_source_remove(slider_ipc_timeout_id);
    if (poll_timeout_id) g_source_remove(poll_timeout_id);
    instance = nullptr;
}

std::string CrossfeedGuiApp::get_self_executable_path() {
    char buf[PATH_MAX];
    ssize_t len = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (len > 0) {
        buf[len] = '\0';
        std::string path(buf);
        const std::string deleted_suffix = " (deleted)";
        if (path.size() >= deleted_suffix.size() &&
            path.compare(path.size() - deleted_suffix.size(), deleted_suffix.size(), deleted_suffix) == 0) {
            path.erase(path.size() - deleted_suffix.size());
        }
        return path;
    }
    return "crossfeed";
}

void CrossfeedGuiApp::set_engine_action_pending(bool pending) {
    engine_action_pending_ = pending;
    if (stopped_start_button_) {
        gtk_widget_set_sensitive(stopped_start_button_, !pending);
        gtk_button_set_label(GTK_BUTTON(stopped_start_button_),
            pending ? "Starting engine…" : "Start Crossfeed Engine");
    }
}

// Parse a STATUS reply into the GUI state. Pure; runs on the main thread.
void CrossfeedGuiApp::parse_engine_state(const std::string& resp, GuiEngineState& out_state) {
    protocol::Json doc;
    if (!protocol::parse(resp, doc) || doc.type != protocol::Json::Type::Object) {
        out_state.running = false;
        return;
    }
    out_state.running = doc.text("status") == "running";
    out_state.enabled = doc.flag("enabled", out_state.enabled);
    out_state.level_db = static_cast<float>(doc.numeric("level_db", out_state.level_db));
    out_state.freq_hz = static_cast<float>(doc.numeric("freq_hz", out_state.freq_hz));
    out_state.delay_us = static_cast<float>(doc.numeric("delay_us", out_state.delay_us));
    out_state.limiter = doc.flag("limiter", out_state.limiter);
    out_state.passthrough = doc.flag("passthrough", false);
    out_state.preamp_db = static_cast<float>(doc.numeric("preamp_db", 0));
    out_state.slots[0] = doc.flag("slot_a", false);
    out_state.slots[1] = doc.flag("slot_b", false);
    out_state.slot_active[0] = doc.flag("slot_a_active", false);
    out_state.slot_active[1] = doc.flag("slot_b_active", false);
    const auto load_slot = [&](unsigned index, const char* prefix) {
        const std::string base = prefix;
        auto& slot = out_state.slot_params[index];
        slot.level_db = static_cast<float>(doc.numeric(base + "_level_db", slot.level_db));
        slot.freq_hz = static_cast<float>(doc.numeric(base + "_freq_hz", slot.freq_hz));
        slot.delay_us = static_cast<float>(doc.numeric(base + "_delay_us", slot.delay_us));
        slot.limiter = doc.flag(base + "_limiter", false);
        slot.enabled = true;
    };
    if (out_state.slots[0]) load_slot(0, "slot_a");
    if (out_state.slots[1]) load_slot(1, "slot_b");
    out_state.listening.input_peak = static_cast<float>(doc.numeric("input_peak", 0));
    out_state.listening.output_peak = static_cast<float>(doc.numeric("output_peak", 0));
    out_state.listening.input_hold = static_cast<float>(doc.numeric("input_hold", 0));
    out_state.listening.output_hold = static_cast<float>(doc.numeric("output_hold", 0));
    out_state.listening.input_clip = doc.flag("input_clip", false);
    out_state.listening.output_clip = doc.flag("output_clip", false);
    out_state.listening.input_invalid = doc.flag("input_invalid", false);
    out_state.limiting_db = static_cast<float>(doc.numeric("limiting", 0));
    out_state.backend = doc.text("backend");
    out_state.target = doc.text("target");
    out_state.requested_target = doc.text("requested_target");
    out_state.output_state = doc.text("output_state");
    out_state.sample_rate = static_cast<uint32_t>(doc.numeric("sample_rate", out_state.sample_rate));
    out_state.buffer_frames = static_cast<uint32_t>(doc.numeric("buffer_frames", out_state.buffer_frames));
    out_state.reported_latency_ms = static_cast<float>(doc.numeric("latency_ms", 0));
}

std::string CrossfeedGuiApp::format_friendly_sink_name(const std::string& raw) {
    if (raw.empty() || raw == "auto") return "Auto";
    if (raw == "crossfeed" || raw == "Crossfeed") return "Crossfeed Virtual Sink";

    std::string s = raw;
    if (s.rfind("alsa_output.", 0) == 0) s = s.substr(12);

    std::string lower = s;
    for (char& c : lower) c = std::tolower(static_cast<unsigned char>(c));

    if (lower.find("usb") != std::string::npos) {
        if (lower.find("fiio") != std::string::npos) return "FiiO USB DAC";
        if (lower.find("topping") != std::string::npos) return "Topping USB DAC";
        if (lower.find("dragonfly") != std::string::npos || lower.find("audioquest") != std::string::npos) return "AudioQuest DragonFly DAC";
        if (lower.find("focusrite") != std::string::npos) return "Focusrite Audio Interface";
        if (lower.find("schiit") != std::string::npos) return "Schiit Audio DAC";
        if (lower.find("motu") != std::string::npos) return "MOTU Audio Interface";
        if (lower.find("rme") != std::string::npos) return "RME Audio Interface";
        return "USB Audio DAC";
    }
    if (lower.find("bluetooth") != std::string::npos || lower.find("bluez") != std::string::npos) return "Bluetooth Audio";
    if (lower.find("headphone") != std::string::npos) return "Headphones";
    if (lower.find("speaker") != std::string::npos) return "Speakers";
    if (lower.find("hdmi") != std::string::npos) {
        size_t hpos = lower.find("hdmi");
        if (hpos + 4 < lower.size() && std::isdigit(lower[hpos + 4])) {
            return "HDMI / DisplayPort " + std::string(1, lower[hpos + 4]);
        }
        return "HDMI / DisplayPort Audio";
    }

    size_t pos = s.find("HiFi__");
    if (pos != std::string::npos) {
        std::string sub = s.substr(pos + 6);
        size_t end = sub.find("__sink");
        if (end != std::string::npos) sub = sub.substr(0, end);
        return sub;
    }

    size_t end = s.find("__sink");
    if (end != std::string::npos) s = s.substr(0, end);
    return s;
}

void CrossfeedGuiApp::restart_after_upgrade() {
    if (preview_mode) return;
    bridge_post([] {
        std::string resp;
        if (IpcClient::send_command(Config::get_socket_path(), "STOP", resp)) {
            bool stopped = false;
            for (int i = 0; i < 20 && !stopped; ++i) {
                usleep(100000);
                std::string probe;
                stopped = !IpcClient::send_command(Config::get_socket_path(), "PING", probe);
            }
            if (!stopped) return std::string("running");
        }
        return std::string("ok");
    }, [this](const std::string& status) {
        if (status == "running") {
            GtkWidget* warn = gtk_message_dialog_new(
                window ? GTK_WINDOW(window) : nullptr, GTK_DIALOG_MODAL,
                GTK_MESSAGE_WARNING, GTK_BUTTONS_OK, "Engine Still Running");
            gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(warn),
                "The upgraded engine could not be stopped cleanly. The restart was "
                "cancelled so no half-updated audio runs. Run 'crossfeed stop' and "
                "reopen Crossfeed.");
            g_signal_connect(warn, "response", G_CALLBACK(gtk_widget_destroy), nullptr);
            gtk_widget_show_all(warn);
            return;
        }
        std::string exe = get_self_executable_path();
        char* const argv[] = { strdup(exe.c_str()), strdup("gui"), nullptr };
        execv(exe.c_str(), argv);
        _exit(0);
    });
}

std::string CrossfeedGuiApp::safe_release_url(const std::string& candidate) {
    static constexpr const char* kPrefix = "https://github.com/cecep-91/linux-crossfeed/";
    static constexpr const char* kFallback = "https://github.com/cecep-91/linux-crossfeed/releases";
    if (candidate.rfind(kPrefix, 0) != 0) return kFallback;
    for (unsigned char c : candidate) {
        if (std::isspace(c) || std::iscntrl(c)) return kFallback;
    }
    return candidate;
}

void CrossfeedGuiApp::start_engine() {
    if (preview_mode) { state.running = true; update_ui(); return; }
    set_engine_action_pending(true);
    if (service_installed()) {
        quit_keeps_engine = true;
        bridge_post([] {
            int res = system("systemctl --user start crossfeed.service 2>/dev/null");
            if (res == 0) {
                for (int i = 0; i < 20; ++i) {
                    std::string resp;
                    if (IpcClient::send_command(Config::get_socket_path(), "PING", resp) && resp == "PONG")
                        return std::string("started");
                    usleep(150000);
                }
            }
            const std::string exe = get_self_executable_path();
            spawn_self_sync({exe.c_str(), "start", nullptr});
            for (int i = 0; i < 20; ++i) {
                std::string resp;
                if (IpcClient::send_command(Config::get_socket_path(), "PING", resp) && resp == "PONG")
                    return std::string("started");
                usleep(150000);
            }
            return std::string("timeout");
        }, [this](const std::string&) {
            set_engine_action_pending(false);
            refresh_from_engine();
        });
        return;
    }
    bridge_post([] {
        const std::string exe = get_self_executable_path();
        spawn_self_sync({exe.c_str(), "start", nullptr});
        for (int i = 0; i < 20; ++i) {
            std::string resp;
            if (IpcClient::send_command(Config::get_socket_path(), "PING", resp) && resp == "PONG")
                return std::string("started");
            usleep(150000);
        }
        return std::string("timeout");
    }, [this](const std::string&) {
        set_engine_action_pending(false);
        refresh_from_engine();
    });
}

void CrossfeedGuiApp::stop_engine(bool wait_for_exit) {
    if (preview_mode) { state.running = false; update_ui(); return; }
    set_engine_action_pending(true);
    if (service_installed()) {
        quit_keeps_engine = true;
        bridge_post([] {
            int res = system("systemctl --user stop crossfeed.service 2>/dev/null");
            if (res != 0) {
                std::string resp;
                IpcClient::send_command(Config::get_socket_path(), "STOP", resp);
            }
            return std::string("stopped");
        }, [this](const std::string&) {
            set_engine_action_pending(false);
            refresh_from_engine();
        });
        return;
    }
    bridge_post([wait_for_exit] {
        std::string resp;
        IpcClient::send_command(Config::get_socket_path(), "STOP", resp);
        if (wait_for_exit) {
            for (int i = 0; i < 20; ++i) {
                if (!IpcClient::send_command(Config::get_socket_path(), "PING", resp))
                    return std::string("stopped");
                usleep(100000);
            }
        }
        return std::string("stopped");
    }, [this](const std::string&) {
        set_engine_action_pending(false);
        refresh_from_engine();
    });
}

void CrossfeedGuiApp::restart_engine() {
    if (preview_mode) { update_ui(); return; }
    set_engine_action_pending(true);
    bridge_post([] {
        std::string resp;
        IpcClient::send_command(Config::get_socket_path(), "STOP", resp);
        for (int i = 0; i < 10; ++i) {
            if (!IpcClient::send_command(Config::get_socket_path(), "PING", resp)) break;
            usleep(100000);
        }
        const std::string exe = get_self_executable_path();
        spawn_self_sync({exe.c_str(), "start", nullptr});
        return std::string("restarted");
    }, [this](const std::string&) {
        set_engine_action_pending(false);
        refresh_from_engine();
    });
}

void CrossfeedGuiApp::send_current_params_to_engine() {
    if (preview_mode) return;
    bool en = master_switch ? gtk_switch_get_active(GTK_SWITCH(master_switch)) : state.enabled;
    float lvl = static_cast<float>(gtk_adjustment_get_value(level_adj));
    float frq = static_cast<float>(gtk_adjustment_get_value(freq_adj));
    float del = delay_adj ? static_cast<float>(gtk_adjustment_get_value(delay_adj)) : state.delay_us;

    std::ostringstream ss;
    ss.imbue(std::locale::classic());
    ss << std::fixed << std::setprecision(1);
    ss << "SET enabled=" << (en ? "1" : "0")
       << " level=" << lvl
       << std::setprecision(0)
       << " freq=" << frq
       << std::setprecision(1)
       << " delay=" << del
       << " limiter=" << (state.limiter ? "1" : "0")
       << std::setprecision(2) << " preamp=" << state.preamp_db;
    const std::string command = ss.str();
    bridge_post([command] {
        std::string resp;
        IpcClient::send_command(Config::get_socket_path(), command, resp);
        return resp;
    }, [this](const std::string& resp) {
        if (!resp.empty()) {
            parse_engine_state(resp, state);
        }
        update_ui();
    });
}

gboolean CrossfeedGuiApp::on_slider_debounce_timeout(gpointer user_data) {
    auto* app = static_cast<CrossfeedGuiApp*>(user_data);
    app->slider_ipc_timeout_id = 0;
    app->send_current_params_to_engine();
    return G_SOURCE_REMOVE;
}

void CrossfeedGuiApp::update_preset_and_subtitle() {
    const auto* active_p = detect_active_preset(state.level_db, state.freq_hz, state.delay_us);

    for (auto& item : preset_buttons) {
        if (active_p && item.first == active_p) {
            gtk_style_context_add_class(gtk_widget_get_style_context(item.second), "cf-selected");
        } else {
            gtk_style_context_remove_class(gtk_widget_get_style_context(item.second), "cf-selected");
        }
    }

    if (preset_desc_label) {
        if (active_p) {
            gtk_label_set_text(GTK_LABEL(preset_desc_label), active_p->description);
        } else {
            gtk_label_set_text(GTK_LABEL(preset_desc_label), "Custom complementary crossfeed curve");
        }
    }

    if (preset_val_label) {
        gtk_label_set_text(GTK_LABEL(preset_val_label), active_p ? active_p->name : "Custom");
    }

    std::ostringstream sub;
    sub.imbue(std::locale::classic());
    sub << std::fixed << std::setprecision(1);
    if (state.enabled) {
        std::string preset_badge = active_p ? std::string(active_p->name) : "Custom";
        sub << preset_badge << " (" << state.level_db << " dB, "
            << std::setprecision(0) << state.freq_hz << " Hz)";
        if (!state.target.empty()) {
            sub << " · " << format_friendly_sink_name(state.target);
        }
    } else {
        sub << "Original audio · crossfeed off";
        if (!state.target.empty()) {
            sub << " · " << format_friendly_sink_name(state.target);
        }
    }
    if (state.output_state == "waiting") sub.str("Waiting for output");
    else if (state.output_state == "reconnecting") sub.str("Reconnecting output…");
    else if (state.output_state == "user_default") sub.str("User moved default output");
    gtk_header_bar_set_subtitle(GTK_HEADER_BAR(header_bar), preview_mode ? "Preview · audio is disconnected" : sub.str().c_str());
}

void CrossfeedGuiApp::apply_params(bool enabled, float level_db, float freq_hz, float delay_us) {
    if (slider_ipc_timeout_id != 0) {
        g_source_remove(slider_ipc_timeout_id);
        slider_ipc_timeout_id = 0;
    }

    state.enabled = enabled;
    state.level_db = level_db;
    state.freq_hz = freq_hz;
    state.delay_us = delay_us;

    std::ostringstream ss;
    ss.imbue(std::locale::classic());
    ss << std::fixed << std::setprecision(1);
    ss << "SET enabled=" << (enabled ? "1" : "0")
       << " level=" << level_db
       << std::setprecision(0)
       << " freq=" << freq_hz
       << std::setprecision(1)
       << " delay=" << delay_us
       << " limiter=" << (state.limiter ? "1" : "0")
       << std::setprecision(2) << " preamp=" << state.preamp_db;
    const std::string command = ss.str();
    if (!preview_mode) {
        bridge_post([command] {
            std::string resp;
            IpcClient::send_command(Config::get_socket_path(), command, resp);
            return resp;
        }, [this](const std::string& resp) {
            if (!resp.empty()) {
                parse_engine_state(resp, state);
            }
            update_ui();
        });
    }
    update_ui();
}

void CrossfeedGuiApp::reset_to_defaults() {
    apply_params(true, DEFAULT_LEVEL_DB, DEFAULT_FREQ_HZ, DEFAULT_DELAY_US);
}

void CrossfeedGuiApp::toggle_enabled() {
    if (preview_mode) { state.enabled = !state.enabled; update_ui(); return; }
    if (slider_ipc_timeout_id != 0) {
        g_source_remove(slider_ipc_timeout_id);
        slider_ipc_timeout_id = 0;
    }
    bridge_post([] {
        std::string resp;
        IpcClient::send_command(Config::get_socket_path(), "TOGGLE", resp);
        return resp;
    }, [this](const std::string&) { refresh_from_engine(); });
}

std::string CrossfeedGuiApp::fallback_pill_text(uint32_t sample_rate) {
    std::ostringstream text;
    text.imbue(std::locale::classic());
    text << "Passthrough · " << std::fixed << std::setprecision(1)
         << (sample_rate / 1000.0) << " kHz unsupported";
    return text.str();
}

std::string CrossfeedGuiApp::about_shortcuts_text() {
    constexpr size_t preset_count = sizeof(g_presets) / sizeof(g_presets[0]);
    std::string text = "Keyboard Shortcuts:\n"
        "• Ctrl+B: Toggle bypass (A/B test)\n"
        "• Ctrl+1 .. Ctrl+" + std::to_string(preset_count) + ": Select Presets\n"
        "• Ctrl+R: Reset to Defaults\n"
        "• Escape / Ctrl+W: Hide window to tray\n"
        "• Ctrl+Q: Quit Crossfeed";
    return text;
}

void CrossfeedGuiApp::update_ui() {
    suppress_events = true;

    if (!state.running) {
        gtk_header_bar_set_subtitle(GTK_HEADER_BAR(header_bar), "Engine Stopped");
        gtk_widget_hide(enable_box);
        gtk_stack_set_visible_child_name(GTK_STACK(main_stack), "stopped");
        if (fallback_pill) gtk_widget_hide(fallback_pill);

        tray_.apply_stopped();
    } else {
        gtk_widget_show(enable_box);
        if (master_switch) {
            if (gtk_switch_get_active(GTK_SWITCH(master_switch)) != state.enabled) {
                gtk_switch_set_active(GTK_SWITCH(master_switch), state.enabled);
            }
            if (gtk_switch_get_state(GTK_SWITCH(master_switch)) != state.enabled) {
                gtk_switch_set_state(GTK_SWITCH(master_switch), state.enabled);
            }
        }
        gtk_stack_set_visible_child_name(GTK_STACK(main_stack), "controls");
        tray_.maybe_notify();

        if (std::fabs(gtk_adjustment_get_value(level_adj) - state.level_db) > 0.05) {
            gtk_adjustment_set_value(level_adj, state.level_db);
        }
        if (std::fabs(gtk_adjustment_get_value(freq_adj) - state.freq_hz) > 1.0) {
            gtk_adjustment_set_value(freq_adj, state.freq_hz);
        }
        if (delay_adj && std::fabs(gtk_adjustment_get_value(delay_adj) - state.delay_us) > 1.0) {
            gtk_adjustment_set_value(delay_adj, state.delay_us);
        }

        update_response();
        update_preset_and_subtitle();

        if (enable_label) {
            GtkStyleContext* es = gtk_widget_get_style_context(enable_label);
            if (state.enabled) gtk_style_context_remove_class(es, "dim-label");
            else gtk_style_context_add_class(es, "dim-label");
        }
        if (status_dot_label) {
            GtkStyleContext* sc = gtk_widget_get_style_context(status_dot_label);
            gtk_style_context_remove_class(sc, "cf-pill-ok");
            gtk_style_context_remove_class(sc, "cf-pill-warn");
            gtk_style_context_remove_class(sc, "cf-pill-muted");
            if (state.output_state == "waiting") {
                gtk_label_set_text(GTK_LABEL(status_dot_label), "Waiting for output");
                gtk_style_context_add_class(sc, "cf-pill-warn");
            } else if (state.output_state == "reconnecting") {
                gtk_label_set_text(GTK_LABEL(status_dot_label), "Reconnecting");
                gtk_style_context_add_class(sc, "cf-pill-warn");
            } else if (state.output_state == "user_default") {
                gtk_label_set_text(GTK_LABEL(status_dot_label), "User moved default output");
                gtk_style_context_add_class(sc, "cf-pill-warn");
            } else if (state.passthrough) {
                gtk_label_set_text(GTK_LABEL(status_dot_label), "Passthrough");
                gtk_style_context_add_class(sc, "cf-pill-warn");
            } else if (state.enabled) {
                gtk_label_set_text(GTK_LABEL(status_dot_label), preview_mode ? "Preview" : "Active");
                gtk_style_context_add_class(sc, "cf-pill-ok");
            } else {
                gtk_label_set_text(GTK_LABEL(status_dot_label), "Original audio");
                gtk_style_context_add_class(sc, "cf-pill-muted");
            }
        }
        if (fallback_pill) {
            gtk_widget_set_visible(fallback_pill, state.passthrough);
            if (state.passthrough) {
                gtk_label_set_text(GTK_LABEL(fallback_pill), fallback_pill_text(state.sample_rate).c_str());
            }
        }
        if (backend_val_label) {
            gtk_label_set_text(GTK_LABEL(backend_val_label), state.backend.c_str());
        }
        if (target_val_label) {
            std::string friendly = format_friendly_sink_name(state.target);
            gtk_label_set_text(GTK_LABEL(target_val_label), friendly.c_str());
            const bool unavailable = state.output_state == "waiting" || state.output_state == "reconnecting";
            if (unavailable) {
                const bool automatic = state.requested_target.empty() || state.requested_target == "auto";
                const std::string label = automatic ? "Looking for an audio output" : format_friendly_sink_name(state.requested_target);
                gtk_label_set_text(GTK_LABEL(target_val_label), label.c_str());
            }
            gtk_widget_set_tooltip_text(target_val_label, unavailable ?
                "Crossfeed will reconnect automatically when the output is available. No engine restart is needed." :
                (state.target.empty() ? "Auto Default Physical Sink" : state.target.c_str()));
        }
        if (latency_val_label) {
            std::ostringstream lat;
            lat.imbue(std::locale::classic());
            if (state.reported_latency_ms > 0.0f) {
                lat << "Path latency ~" << std::fixed << std::setprecision(1)
                    << state.reported_latency_ms << " ms (reported) · "
                    << state.buffer_frames << " frames @ " << (state.sample_rate / 1000.0) << " kHz";
            } else {
                float ms = (state.sample_rate > 0) ? (static_cast<float>(state.buffer_frames) * 1000.0f / state.sample_rate) : 5.3f;
                lat << state.buffer_frames << " frames (" << std::fixed << std::setprecision(1) << ms << " ms @ " << (state.sample_rate / 1000.0) << " kHz)";
            }
            gtk_label_set_text(GTK_LABEL(latency_val_label), lat.str().c_str());
            gtk_widget_set_tooltip_text(latency_val_label, "Reported stream/graph latency where the server provides it, plus the audio block duration. This is not an end-to-end hardware-latency measurement.");
        }

        tray_.apply_running(state);
    }

    update_listening();
    suppress_events = false;
}

void CrossfeedGuiApp::refresh_from_engine() {
    if (preview_mode) { update_ui(); return; }
    bridge_post([] {
        std::string resp;
        if (!IpcClient::send_command(Config::get_socket_path(), "STATUS", resp)) return std::string();
        return resp;
    }, [this](const std::string& resp) {
        if (resp.empty()) {
            state.running = false;
        } else {
            parse_engine_state(resp, state);
        }
        if (first_refresh_) {
            first_refresh_ = false;
            if (!state.running) {
                start_engine();
                return;
            }
        }
        update_ui();
    });
}

gboolean CrossfeedGuiApp::on_poll_timer(gpointer user_data) {
    auto* app = static_cast<CrossfeedGuiApp*>(user_data);

    // Surface an unobtrusive reload banner if the binary changed on disk; never
    // interrupt live playback by killing the engine automatically.
    if (!app->preview_mode && !app->update_banner_shown_ && ++app->binary_check_counter_ >= 10) {
        app->binary_check_counter_ = 0;
        const std::string exe = get_self_executable_path();
        struct stat st;
        if (stat(exe.c_str(), &st) == 0 && app->binary_mtime_ != 0) {
            if (st.st_mtime != app->binary_mtime_ || st.st_ino != app->binary_inode_) {
                app->update_banner_shown_ = true;
                if (app->update_banner_) gtk_widget_show(app->update_banner_);
            }
        }
    }

    if (!app->suppress_events && app->slider_ipc_timeout_id == 0 && !app->poll_in_flight_) {
        app->poll_in_flight_ = true;
        app->bridge_post([] {
            std::string resp;
            if (!IpcClient::send_command(Config::get_socket_path(), "STATUS", resp)) return std::string();
            return resp;
        }, [app](const std::string& resp) {
            app->poll_in_flight_ = false;
            if (app->suppress_events) return;
            if (resp.empty()) {
                app->state.running = false;
            } else {
                parse_engine_state(resp, app->state);
            }
            app->update_ui();
        });
    }
    return TRUE;
}

gboolean CrossfeedGuiApp::on_switch_state_set(GtkSwitch* sw, gboolean state, gpointer user_data) {
    auto* app = static_cast<CrossfeedGuiApp*>(user_data);
    if (app->suppress_events) return FALSE;
    gtk_switch_set_state(sw, state);
    gtk_switch_set_active(sw, state);
    if (app->state.enabled != state) {
        app->apply_current_ui_params(state);
    }
    return TRUE;
}

void CrossfeedGuiApp::on_switch_changed(GObject* object, GParamSpec*, gpointer user_data) {
    auto* app = static_cast<CrossfeedGuiApp*>(user_data);
    if (app->suppress_events) return;
    gboolean val = gtk_switch_get_active(GTK_SWITCH(object));
    if (app->state.enabled != val) {
        gtk_switch_set_state(GTK_SWITCH(object), val);
        app->apply_current_ui_params(val);
    }
}

void CrossfeedGuiApp::apply_current_ui_params(bool en) {
    float lvl = static_cast<float>(gtk_adjustment_get_value(level_adj));
    float frq = static_cast<float>(gtk_adjustment_get_value(freq_adj));
    float del = delay_adj ? static_cast<float>(gtk_adjustment_get_value(delay_adj)) : state.delay_us;
    apply_params(en, lvl, frq, del);
}

void CrossfeedGuiApp::on_any_slider_changed(GtkAdjustment* /*adj*/, gpointer user_data) {
    auto* app = static_cast<CrossfeedGuiApp*>(user_data);
    if (app->suppress_events) return;

    app->state.level_db = static_cast<float>(gtk_adjustment_get_value(app->level_adj));
    app->state.freq_hz = static_cast<float>(gtk_adjustment_get_value(app->freq_adj));
    if (app->delay_adj) app->state.delay_us = static_cast<float>(gtk_adjustment_get_value(app->delay_adj));

    app->update_preset_and_subtitle();
    app->update_response();
    app->suppress_events = true;
    app->update_listening();
    app->suppress_events = false;

    if (!app->preview_mode && app->slider_ipc_timeout_id == 0) {
        app->slider_ipc_timeout_id = g_timeout_add(30, on_slider_debounce_timeout, app);
    }
}

void CrossfeedGuiApp::on_preset_button_clicked(GtkWidget* /*button*/, gpointer user_data) {
    auto* app = instance;
    auto* preset = static_cast<const CrossfeedPreset*>(user_data);
    bool en = app->master_switch ? gtk_switch_get_active(GTK_SWITCH(app->master_switch)) : app->state.enabled;
    app->apply_params(en, preset->level_db, preset->freq_hz, preset->delay_us);
}

void CrossfeedGuiApp::on_reset_defaults_clicked(GtkWidget* /*widget*/, gpointer user_data) {
    auto* app = static_cast<CrossfeedGuiApp*>(user_data);
    app->reset_to_defaults();
}

void CrossfeedGuiApp::run_gui_upgrade() {
    if (preview_mode || upgrade_in_flight_) return;
    GtkWidget* prog_dlg = gtk_message_dialog_new(
        window ? GTK_WINDOW(window) : nullptr,
        GTK_DIALOG_MODAL,
        GTK_MESSAGE_INFO,
        GTK_BUTTONS_NONE,
        "Upgrading Crossfeed..."
    );
    gtk_message_dialog_format_secondary_text(
        GTK_MESSAGE_DIALOG(prog_dlg),
        "Downloading and installing the latest release. Please wait a moment..."
    );
    gtk_widget_show_all(prog_dlg);

    if (upgrade_thread_.joinable()) upgrade_thread_.join();
    upgrade_in_flight_ = true;
    upgrade_thread_ = std::thread([this, prog_dlg, alive = alive_flag_]() {
        const std::string exe = get_self_executable_path();
        const int exit_code = spawn_self_sync({exe.c_str(), "upgrade", "--json", nullptr});
        const bool ok = (exit_code == 0);

        struct UpgradeResult {
            CrossfeedGuiApp* app;
            GtkWidget* prog_dlg;
            std::shared_ptr<const std::atomic<bool>> alive;
            bool ok;
        };

        auto* res = new UpgradeResult{this, prog_dlg, alive, ok};
        g_idle_add([](gpointer p) -> gboolean {
            auto* r = static_cast<UpgradeResult*>(p);
            if (r->alive->load(std::memory_order_acquire)) {
                delete r;
                return G_SOURCE_REMOVE;
            }
            r->app->upgrade_in_flight_ = false;
            gtk_widget_destroy(r->prog_dlg);

            if (r->ok) {
                r->app->restart_after_upgrade();
            } else {
                GtkWidget* err_dlg = gtk_message_dialog_new(
                    r->app->window ? GTK_WINDOW(r->app->window) : nullptr,
                    GTK_DIALOG_MODAL,
                    GTK_MESSAGE_ERROR,
                    GTK_BUTTONS_OK,
                    "Upgrade Failed"
                );
                gtk_message_dialog_format_secondary_text(
                    GTK_MESSAGE_DIALOG(err_dlg),
                    "An error occurred during upgrade. Run 'crossfeed upgrade' in your terminal to view detailed logs."
                );
                g_signal_connect(err_dlg, "response", G_CALLBACK(gtk_widget_destroy), nullptr);
                gtk_widget_show_all(err_dlg);
            }

            delete r;
            return G_SOURCE_REMOVE;
        }, res);
    });
}

void CrossfeedGuiApp::on_check_updates_clicked(GtkWidget* /*widget*/, gpointer user_data) {
    auto* app = static_cast<CrossfeedGuiApp*>(user_data);
    if (!app || app->preview_mode || app->update_check_in_flight_) return;

    if (app->update_check_thread_.joinable()) app->update_check_thread_.join();
    app->update_check_in_flight_ = true;
    app->update_check_thread_ = std::thread([app, alive = app->alive_flag_]() {
        const std::string exe = get_self_executable_path();
        const std::string json_output = capture_self_output({exe.c_str(), "check-update", "--json", nullptr});

        auto* data = new UpdateCheckData();
        data->app = app;
        data->alive = alive;
        protocol::Json update;
        if (!json_output.empty() && json_output.find("\"error\"") == std::string::npos &&
            protocol::parse(json_output, update) && update.type == protocol::Json::Type::Object) {
            data->success = true;
            data->current_ver = update.text("current");
            data->latest_ver = update.text("latest");
            data->release_url = update.text("release_url");
            data->has_update = update.flag("has_update", false);
            data->commits_behind = static_cast<int>(update.numeric("git_commits_behind", 0));
        } else {
            data->success = false;
        }

        g_idle_add([](gpointer p) -> gboolean {
            auto* d = static_cast<UpdateCheckData*>(p);
            if (d->alive->load(std::memory_order_acquire)) {
                delete d;
                return G_SOURCE_REMOVE;
            }
            CrossfeedGuiApp* a = d->app;
            a->update_check_in_flight_ = false;

            if (!d->success) {
                GtkWidget* msg = gtk_message_dialog_new(
                    a->window ? GTK_WINDOW(a->window) : nullptr,
                    GTK_DIALOG_MODAL,
                    GTK_MESSAGE_WARNING,
                    GTK_BUTTONS_OK,
                    "Unable to Check for Updates"
                );
                gtk_message_dialog_format_secondary_text(
                    GTK_MESSAGE_DIALOG(msg),
                    "Could not connect to GitHub. Please verify your internet connection or visit https://github.com/cecep-91/linux-crossfeed/releases."
                );
                g_signal_connect(msg, "response", G_CALLBACK(gtk_widget_destroy), nullptr);
                gtk_widget_show_all(msg);
            } else if (d->has_update) {
                GtkWidget* dlg = gtk_dialog_new_with_buttons(
                    "Crossfeed Update Available",
                    a->window ? GTK_WINDOW(a->window) : nullptr,
                    GTK_DIALOG_MODAL,
                    "Cancel", GTK_RESPONSE_CANCEL,
                    "View Release", GTK_RESPONSE_HELP,
                    "Upgrade Now", GTK_RESPONSE_APPLY,
                    nullptr
                );
                gtk_dialog_set_default_response(GTK_DIALOG(dlg), GTK_RESPONSE_APPLY);

                GtkWidget* content = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
                gtk_container_set_border_width(GTK_CONTAINER(content), 16);
                GtkWidget* vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);

                GtkWidget* title = gtk_label_new(nullptr);
                gtk_label_set_markup(GTK_LABEL(title), "<span size='large' weight='bold'>A new version of Crossfeed is available!</span>");
                gtk_label_set_xalign(GTK_LABEL(title), 0.0);
                gtk_box_pack_start(GTK_BOX(vbox), title, FALSE, FALSE, 0);

                gchar* esc_current = g_markup_escape_text(d->current_ver.c_str(), -1);
                gchar* esc_latest = g_markup_escape_text(d->latest_ver.c_str(), -1);
                std::ostringstream desc;
                desc << "Current version: <b>" << (esc_current ? esc_current : "") << "</b>\n"
                     << "Latest release:  <b>v" << (esc_latest ? esc_latest : "") << "</b>";
                g_free(esc_current);
                g_free(esc_latest);
                if (d->commits_behind > 0) {
                    desc << "\n(" << d->commits_behind << " newer commit(s) on git branch)";
                }
                desc << "\n\nWould you like to upgrade now? The audio engine will be automatically updated and refreshed.";

                GtkWidget* body = gtk_label_new(nullptr);
                gtk_label_set_markup(GTK_LABEL(body), desc.str().c_str());
                gtk_label_set_xalign(GTK_LABEL(body), 0.0);
                gtk_box_pack_start(GTK_BOX(vbox), body, FALSE, FALSE, 0);

                gtk_box_pack_start(GTK_BOX(content), vbox, TRUE, TRUE, 0);
                gtk_widget_show_all(dlg);

                gint res = gtk_dialog_run(GTK_DIALOG(dlg));
                if (res == GTK_RESPONSE_HELP) {
                    const std::string url = safe_release_url(d->release_url);
                    gtk_show_uri_on_window(a->window ? GTK_WINDOW(a->window) : nullptr, url.c_str(), GDK_CURRENT_TIME, nullptr);
                    gtk_widget_destroy(dlg);
                } else if (res == GTK_RESPONSE_APPLY) {
                    gtk_widget_destroy(dlg);
                    a->run_gui_upgrade();
                } else {
                    gtk_widget_destroy(dlg);
                }
            } else {
                GtkWidget* msg = gtk_message_dialog_new(
                    a->window ? GTK_WINDOW(a->window) : nullptr,
                    GTK_DIALOG_MODAL,
                    GTK_MESSAGE_INFO,
                    GTK_BUTTONS_OK,
                    "Crossfeed is Up to Date"
                );
                std::string sec = "You are running Crossfeed version " + d->current_ver + ", which is the latest available release.";
                gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(msg), "%s", sec.c_str());
                g_signal_connect(msg, "response", G_CALLBACK(gtk_widget_destroy), nullptr);
                gtk_widget_show_all(msg);
            }

            delete d;
            return G_SOURCE_REMOVE;
        }, data);
    });
}

void CrossfeedGuiApp::on_about_clicked(GtkWidget* /*widget*/, gpointer user_data) {
    auto* app = static_cast<CrossfeedGuiApp*>(user_data);
    GtkWidget* dialog = gtk_about_dialog_new();
    gtk_window_set_transient_for(GTK_WINDOW(dialog), GTK_WINDOW(app->window));
    gtk_window_set_modal(GTK_WINDOW(dialog), TRUE);
    gtk_about_dialog_set_program_name(GTK_ABOUT_DIALOG(dialog), "PipeWire Crossfeed");
    gtk_about_dialog_set_version(GTK_ABOUT_DIALOG(dialog), CROSSFEED_VERSION_STRING);
    std::string comments = "Standalone ultra-low-latency headphone crossfeed audio processor.\n"
        "Reduces headphone listening fatigue with a flat-mono complementary filter.\n\n"
        + about_shortcuts_text() +
        "\n\nEasy Upgrades:\n"
        "• Menu > Check for Updates... (in-app one-click update)\n"
        "• Terminal: 'crossfeed upgrade'";
    gtk_about_dialog_set_comments(GTK_ABOUT_DIALOG(dialog), comments.c_str());
    gtk_about_dialog_set_website(GTK_ABOUT_DIALOG(dialog), "https://github.com/cecep-91/linux-crossfeed");
    gtk_about_dialog_set_website_label(GTK_ABOUT_DIALOG(dialog), "GitHub Repository");
    gtk_about_dialog_set_license_type(GTK_ABOUT_DIALOG(dialog), GTK_LICENSE_MIT_X11);
    gtk_about_dialog_set_logo_icon_name(GTK_ABOUT_DIALOG(dialog), "audio-headphones");

    const char* authors[] = {
        "Jan Meier (Corda natural crossfeed filter)",
        "Chu Moy (HeadWize analog crossfeed)",
        "Siegfried Linkwitz (Acoustic crossfeed research)",
        "Bauer (Stereophonic-to-Binaural BS2B DSP)",
        "PipeWire Crossfeed contributors",
        nullptr
    };
    gtk_about_dialog_set_authors(GTK_ABOUT_DIALOG(dialog), authors);

    g_signal_connect(dialog, "response", G_CALLBACK(gtk_widget_destroy), nullptr);
    gtk_widget_show_all(dialog);
}

void CrossfeedGuiApp::on_start_engine_clicked(GtkWidget* /*button*/, gpointer user_data) {
    auto* app = static_cast<CrossfeedGuiApp*>(user_data);
    app->start_engine();
}

void CrossfeedGuiApp::on_restart_engine_clicked(GtkWidget* /*button*/, gpointer user_data) {
    auto* app = static_cast<CrossfeedGuiApp*>(user_data);
    app->restart_engine();
}

void CrossfeedGuiApp::on_stop_engine_clicked(GtkWidget* /*button*/, gpointer user_data) {
    auto* app = static_cast<CrossfeedGuiApp*>(user_data);
    app->stop_engine();
}

void CrossfeedGuiApp::on_app_quit(GtkWidget* /*item*/, gpointer user_data) {
    auto* app = static_cast<CrossfeedGuiApp*>(user_data);
    if (app->slider_ipc_timeout_id != 0) {
        g_source_remove(app->slider_ipc_timeout_id);
        app->slider_ipc_timeout_id = 0;
    }
    if (!app->quit_keeps_engine) app->stop_engine(false);
    if (app->g_app) {
        g_application_release(G_APPLICATION(app->g_app));
        g_application_quit(G_APPLICATION(app->g_app));
    } else {
        gtk_main_quit();
    }
}

static void on_app_activate(GApplication* g_app, gpointer user_data) {
    auto* app = static_cast<CrossfeedGuiApp*>(user_data);
    if (!app->window) {
        app->build_ui(GTK_APPLICATION(g_app));
    }
    gtk_widget_show_all(app->window);
    gtk_window_present(GTK_WINDOW(app->window));
    app->refresh_from_engine();
}

int run_gui(int argc, char** argv) {
    bool preview = false;
    for (int i = 1; i < argc; ++i) if (std::string(argv[i]) == "--preview") preview = true;
    g_set_prgname("crossfeed");
    g_set_application_name("Crossfeed");

    GtkApplication* g_app = gtk_application_new(preview ? "io.github.pipewire_crossfeed.Preview" : "io.github.pipewire_crossfeed.App", G_APPLICATION_DEFAULT_FLAGS);
    CrossfeedGuiApp app(preview);
    CrossfeedGuiApp::instance = &app;

    g_signal_connect(g_app, "activate", G_CALLBACK(on_app_activate), &app);

    int status = g_application_run(G_APPLICATION(g_app), 1, argv);
    g_object_unref(g_app);
    return status;
}

} // namespace crossfeed
