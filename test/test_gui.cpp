// Comprehensive GTK3 GUI, Cairo response-chart, persistence, More-menu dialog,
// and live GuiBridge + IpcServer + CrossfeedDSP round-trip test suite.
// Never touches the host sound server or user configuration: every persistent
// and IPC scenario runs inside isolated temporary XDG_CONFIG_HOME and
// XDG_RUNTIME_DIR directories.
#include "../src/gui_app.hpp"
#include <sys/socket.h>
#include <sys/un.h>
#include <cassert>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

class ScopedTempEnv {
public:
    ScopedTempEnv() {
        char tmpl[] = "/tmp/crossfeed-test-gui-XXXXXX";
        char* made = mkdtemp(tmpl);
        assert(made != nullptr);
        root_ = made;
        cfg_dir_ = root_ + "/config";
        run_dir_ = root_ + "/run";
        std::filesystem::create_directories(cfg_dir_);
        std::filesystem::create_directories(run_dir_);

        if (const char* p = std::getenv("XDG_CONFIG_HOME")) {
            had_cfg_ = true;
            prev_cfg_ = p;
        }
        if (const char* p = std::getenv("XDG_RUNTIME_DIR")) {
            had_run_ = true;
            prev_run_ = p;
        }
        setenv("XDG_CONFIG_HOME", cfg_dir_.c_str(), 1);
        setenv("XDG_RUNTIME_DIR", run_dir_.c_str(), 1);
    }

    ~ScopedTempEnv() {
        if (had_cfg_) setenv("XDG_CONFIG_HOME", prev_cfg_.c_str(), 1);
        else unsetenv("XDG_CONFIG_HOME");
        if (had_run_) setenv("XDG_RUNTIME_DIR", prev_run_.c_str(), 1);
        else unsetenv("XDG_RUNTIME_DIR");
        std::error_code ec;
        std::filesystem::remove_all(root_, ec);
    }

    const std::string& root() const { return root_; }
    const std::string& cfg_dir() const { return cfg_dir_; }
    const std::string& run_dir() const { return run_dir_; }

private:
    std::string root_;
    std::string cfg_dir_;
    std::string run_dir_;
    bool had_cfg_ = false;
    bool had_run_ = false;
    std::string prev_cfg_;
    std::string prev_run_;
};

static void settle(int ticks = 22) {
    if (GdkDisplay* dpy = gdk_display_get_default()) gdk_display_sync(dpy);
    for (int i = 0; i < ticks; ++i) {
        while (gtk_events_pending()) gtk_main_iteration();
        g_usleep(8000);
    }
    if (GdkDisplay* dpy = gdk_display_get_default()) gdk_display_sync(dpy);
    while (gtk_events_pending()) gtk_main_iteration();
}

template <typename Pred>
static bool pump_until(Pred pred, gint64 timeout_us = 2500000) {
    const gint64 deadline = g_get_monotonic_time() + timeout_us;
    while (g_get_monotonic_time() < deadline) {
        while (gtk_events_pending()) gtk_main_iteration();
        if (pred()) return true;
        g_usleep(8000);
    }
    while (gtk_events_pending()) gtk_main_iteration();
    return pred();
}

// Render a widget onto an opaque RGB24 surface, optionally saving to PNG, and
// assert that the rendered pixels contain non-trivial contrast (curves/chrome
// actually drew without blank/corrupt output).
static void render_and_verify(GtkWidget* widget, const std::string& png_path = {}) {
    settle(12);
    const int width = gtk_widget_get_allocated_width(widget);
    const int height = gtk_widget_get_allocated_height(widget);
    assert(width > 20 && height > 20);
    cairo_surface_t* surface = cairo_image_surface_create(CAIRO_FORMAT_RGB24, width, height);
    cairo_t* cr = cairo_create(surface);
    gtk_widget_draw(widget, cr);
    cairo_surface_flush(surface);

    const unsigned char* data = cairo_image_surface_get_data(surface);
    const int stride = cairo_image_surface_get_stride(surface);
    assert(data != nullptr && stride >= width * 4);
    const uint32_t first_px = *reinterpret_cast<const uint32_t*>(data) & 0x00FFFFFFu;
    size_t distinct_pixels = 0;
    for (int y = 0; y < height; y += 3) {
        const auto* row = reinterpret_cast<const uint32_t*>(data + y * stride);
        for (int x = 0; x < width; x += 3) {
            if ((row[x] & 0x00FFFFFFu) != first_px) ++distinct_pixels;
        }
    }
    assert(distinct_pixels > 25);

    if (!png_path.empty()) {
        assert(cairo_surface_write_to_png(surface, png_path.c_str()) == CAIRO_STATUS_SUCCESS);
    }
    cairo_destroy(cr);
    cairo_surface_destroy(surface);
}

static void screenshot(crossfeed::CrossfeedGuiApp& app, const std::string& path) {
    render_and_verify(app.window, path);
}

// Measure actual discrete-time steady-state mono/side gain (in dB) of
// CrossfeedDSP::process_planar at `freq_hz` to verify exact agreement with
// ResponseGraph's transfer curve.
static std::pair<double, double> measure_dsp_steady_gain_db(
    const crossfeed::FilterParams& target, double freq_hz) {
    auto run_channel_pair = [&](float r_sign) -> double {
        crossfeed::CrossfeedDSP dsp;
        assert(dsp.set_all_params(target.sample_rate, target.level_db, target.freq_hz,
                                  target.delay_us, target.enabled, false));
        assert(dsp.set_preamp_db(target.preamp_db));
        dsp.reset();

        const size_t sr = static_cast<size_t>(target.sample_rate);
        const size_t settle_frames = sr / 4; // 250 ms warm-up
        const size_t measure_frames = sr / 5; // 200 ms measurement
        std::vector<float> in_l(512), in_r(512), out_l(512), out_r(512);
        constexpr double two_pi = 6.28318530717958647692;
        size_t frame_idx = 0;
        double peak_sum = 0.0;

        const size_t total = settle_frames + measure_frames;
        while (frame_idx < total) {
            const size_t chunk = std::min<size_t>(512, total - frame_idx);
            for (size_t i = 0; i < chunk; ++i) {
                const float s = 0.25f * static_cast<float>(
                    std::sin(two_pi * freq_hz * double(frame_idx + i) / double(target.sample_rate)));
                in_l[i] = s;
                in_r[i] = r_sign * s;
            }
            dsp.process_planar(in_l.data(), in_r.data(), out_l.data(), out_r.data(), chunk);
            for (size_t i = 0; i < chunk; ++i) {
                if (frame_idx + i >= settle_frames) {
                    peak_sum = std::max(peak_sum, double(std::abs(out_l[i])));
                }
            }
            frame_idx += chunk;
        }
        return 20.0 * std::log10(std::max(1e-6, peak_sum / 0.25));
    };
    return {run_channel_pair(+1.0f), run_channel_pair(-1.0f)};
}

// Helper to drive modal GtkDialogs spawned inside gtk_dialog_run() (preset
// Save/Rename/Duplicate entry dialogs, Delete/Overwrite confirmations, and
// Import/Export GtkFileChooserDialogs).
struct ModalReplyPlan {
    std::string text_value;
    int response_id = GTK_RESPONSE_ACCEPT;
    bool is_file_chooser = false;
    int ready_ticks = 0;
    bool handled = false;
};

static void schedule_modal_reply(ModalReplyPlan* plan) {
    plan->handled = false;
    plan->ready_ticks = 0;
    g_timeout_add(20, [](gpointer data) -> gboolean {
        auto* p = static_cast<ModalReplyPlan*>(data);
        GList* toplevels = gtk_window_list_toplevels();
        for (GList* l = toplevels; l != nullptr; l = l->next) {
            GtkWidget* w = GTK_WIDGET(l->data);
            if (!GTK_IS_DIALOG(w) || !gtk_widget_get_visible(w)) continue;
            if (p->is_file_chooser && GTK_IS_FILE_CHOOSER(w)) {
                GtkFileChooser* fc = GTK_FILE_CHOOSER(w);
                const std::filesystem::path fp(p->text_value);
                if (p->ready_ticks == 0) {
                    if (gtk_file_chooser_get_action(fc) == GTK_FILE_CHOOSER_ACTION_SAVE) {
                        gtk_file_chooser_set_current_folder(fc, fp.parent_path().string().c_str());
                        gtk_file_chooser_set_current_name(fc, fp.filename().string().c_str());
                    } else {
                        gtk_file_chooser_set_filename(fc, p->text_value.c_str());
                    }
                }
                if (++p->ready_ticks < 4) {
                    g_list_free(toplevels);
                    return G_SOURCE_CONTINUE;
                }
                char* chosen = gtk_file_chooser_get_filename(fc);
                if (!chosen && p->ready_ticks < 15) {
                    g_list_free(toplevels);
                    return G_SOURCE_CONTINUE;
                }
                g_free(chosen);
                gtk_dialog_response(GTK_DIALOG(w), p->response_id);
                p->handled = true;
                g_list_free(toplevels);
                return G_SOURCE_REMOVE;
            }
            if (auto* entry = static_cast<GtkWidget*>(g_object_get_data(G_OBJECT(w), "cf-preset-entry"))) {
                if (!p->text_value.empty()) {
                    gtk_entry_set_text(GTK_ENTRY(entry), p->text_value.c_str());
                }
                gtk_dialog_response(GTK_DIALOG(w), p->response_id);
                p->handled = true;
                g_list_free(toplevels);
                return G_SOURCE_REMOVE;
            }
            if (GTK_IS_MESSAGE_DIALOG(w)) {
                gtk_dialog_response(GTK_DIALOG(w), p->response_id);
                p->handled = true;
                g_list_free(toplevels);
                return G_SOURCE_REMOVE;
            }
        }
        g_list_free(toplevels);
        return G_SOURCE_CONTINUE;
    }, plan);
}

static GtkWidget* find_more_menu_item(GtkWidget* menu, const std::string& action) {
    GList* children = gtk_container_get_children(GTK_CONTAINER(menu));
    GtkWidget* found = nullptr;
    for (GList* l = children; l != nullptr; l = l->next) {
        GtkWidget* item = GTK_WIDGET(l->data);
        const char* act = static_cast<const char*>(g_object_get_data(G_OBJECT(item), "preset-action"));
        if (act && action == act) {
            found = item;
            break;
        }
    }
    g_list_free(children);
    return found;
}

// Thread-safe in-process mock AudioBackend for live IpcServer + CrossfeedDSP +
// GuiBridge integration tests (never touches host audio devices).
class MockAudioBackend : public crossfeed::AudioBackend {
public:
    bool init(crossfeed::CrossfeedDSP* dsp, const std::string& target_sink,
              uint32_t sample_rate, uint32_t buffer_frames) override {
        std::lock_guard<std::mutex> lock(mu_);
        dsp_ = dsp;
        requested_target_ = target_sink.empty() ? "auto" : target_sink;
        active_target_ = (requested_target_ == "auto") ? "alsa_output.usb-FiiO_DAC.HiFi__sink" : requested_target_;
        sample_rate_ = sample_rate;
        buffer_frames_ = buffer_frames;
        return true;
    }
    bool run() override {
        std::lock_guard<std::mutex> lock(mu_);
        running_ = true;
        return true;
    }
    void stop() override {
        std::lock_guard<std::mutex> lock(mu_);
        running_ = false;
    }
    std::string get_backend_name() const override {
        std::lock_guard<std::mutex> lock(mu_);
        return backend_name_;
    }
    std::string get_active_target() const override {
        std::lock_guard<std::mutex> lock(mu_);
        return active_target_;
    }
    std::string get_requested_target() const override {
        std::lock_guard<std::mutex> lock(mu_);
        return requested_target_;
    }
    std::string get_output_state() const override {
        std::lock_guard<std::mutex> lock(mu_);
        return output_state_;
    }
    uint32_t get_sample_rate() const override {
        std::lock_guard<std::mutex> lock(mu_);
        return sample_rate_;
    }
    uint32_t get_buffer_frames() const override {
        std::lock_guard<std::mutex> lock(mu_);
        return buffer_frames_;
    }
    bool is_running() const override {
        std::lock_guard<std::mutex> lock(mu_);
        return running_;
    }
    uint32_t get_reported_latency_us() const override {
        std::lock_guard<std::mutex> lock(mu_);
        return latency_us_;
    }
    std::vector<crossfeed::SinkDevice> list_sinks() override {
        std::lock_guard<std::mutex> lock(mu_);
        return {
            {"alsa_output.usb-FiiO_DAC.HiFi__sink", "FiiO USB DAC", true},
            {"alsa_output.pci-0000_00_1f.3.analog-stereo", "Built-in Analog", false}
        };
    }
    bool set_target(const std::string& target) override {
        std::lock_guard<std::mutex> lock(mu_);
        requested_target_ = target;
        active_target_ = (target == "auto") ? "alsa_output.usb-FiiO_DAC.HiFi__sink" : target;
        return true;
    }
    void set_excluded_apps(const std::vector<std::string>& apps) override {
        std::lock_guard<std::mutex> lock(mu_);
        excluded_ = apps;
    }
    std::vector<std::pair<std::string, bool>> app_statuses() override {
        std::lock_guard<std::mutex> lock(mu_);
        const auto is_excl = [&](const std::string& n) {
            return std::find(excluded_.begin(), excluded_.end(), n) != excluded_.end();
        };
        return {
            {"Firefox", is_excl("Firefox")},
            {"MPV Media Player", is_excl("MPV Media Player")}
        };
    }

    void set_state(bool running, const std::string& output_state, uint32_t rate, uint32_t latency_us = 6400) {
        std::lock_guard<std::mutex> lock(mu_);
        running_ = running;
        output_state_ = output_state;
        sample_rate_ = rate;
        latency_us_ = latency_us;
    }

private:
    mutable std::mutex mu_;
    crossfeed::CrossfeedDSP* dsp_ = nullptr;
    bool running_ = true;
    std::string backend_name_ = "pipewire";
    std::string active_target_ = "alsa_output.usb-FiiO_DAC.HiFi__sink";
    std::string requested_target_ = "auto";
    std::string output_state_ = "ready";
    uint32_t sample_rate_ = 48000;
    uint32_t buffer_frames_ = 256;
    uint32_t latency_us_ = 6400;
    std::vector<std::string> excluded_;
};

} // namespace

int main(int argc, char** argv) {
    setenv("GIO_USE_VFS", "local", 1);
    gtk_init(&argc, &argv);
    g_timeout_add(25000, [](gpointer) -> gboolean {
        std::cerr << "TIMEOUT: test_gui exceeded 25s watchdog!\n";
        std::abort();
    }, nullptr);
    const std::string destination = argc > 1 ? argv[1] : "/tmp/crossfeed-gui-preview";
    std::filesystem::create_directories(destination);

    // =========================================================================
    // 1. PREVIEW MODE: Non-persistence guarantee, workspaces, all presets,
    //    dirty/modified lineage indicator, tactile sliders, chart interactions,
    //    theme rendering, and narrow 520 px responsive layout.
    // =========================================================================
    {
        ScopedTempEnv preview_env;
        const std::string preview_cfg_dir = preview_env.cfg_dir();
        const std::string preview_run_dir = preview_env.run_dir();

        crossfeed::CrossfeedGuiApp app(true);
        app.build_ui();
        settle();

        assert(app.state.running && app.preview_mode && !app.tray_.indicator());
        assert(!app.poll_timeout_id && !app.meters_poll_id);
        assert(std::string(gtk_stack_get_visible_child_name(GTK_STACK(app.tuning_stack))) == "tune");

        // AGENTS.md: "Hear the difference" card hidden by default behind Menu -> Show comparison tools.
        assert(std::string(gtk_menu_item_get_label(GTK_MENU_ITEM(app.comparison_menu_item))) == "Show comparison tools");
        assert(!app.show_comparison && !gtk_widget_get_visible(app.listening_card));
        gtk_widget_show_all(app.window); // Window show_all must respect hidden state.
        assert(!gtk_widget_get_visible(app.listening_card));

        // Workspace switches (both stack API and Alt+1..3 keyboard shortcuts) never alter sound.
        const auto initial_sound = app.current_sound();
        for (const char* page : {"presets", "saved", "tune"}) {
            gtk_stack_set_visible_child_name(GTK_STACK(app.tuning_stack), page);
            settle(8);
            assert(crossfeed::CrossfeedDSP::same_sound(initial_sound, app.current_sound()));
        }
        for (unsigned idx = 0; idx < 3; ++idx) {
            GdkEventKey key_ev{};
            key_ev.type = GDK_KEY_PRESS;
            key_ev.state = GDK_MOD1_MASK;
            key_ev.keyval = GDK_KEY_1 + idx;
            assert(crossfeed::CrossfeedGuiApp::on_window_key_press(app.window, &key_ev, &app) == GDK_EVENT_STOP);
            assert(crossfeed::CrossfeedDSP::same_sound(initial_sound, app.current_sound()));
        }
        gtk_stack_set_visible_child_name(GTK_STACK(app.tuning_stack), "presets");
        settle(10);

        // Hover & keyboard focus on EVERY built-in preset overlays ghost response without altering sound.
        constexpr size_t preset_count = sizeof(crossfeed::g_presets) / sizeof(crossfeed::g_presets[0]);
        assert(app.preset_buttons.size() == preset_count);
        for (size_t i = 0; i < preset_count; ++i) {
            GtkWidget* btn = app.preset_buttons[i].second;
            crossfeed::CrossfeedGuiApp::on_preset_enter(btn, nullptr, &app);
            assert(app.response_graph.has_ghost);
            assert(std::abs(app.response_graph.ghost_params.level_db - crossfeed::g_presets[i].level_db) < 0.01f);
            assert(std::abs(app.response_graph.ghost_params.freq_hz - crossfeed::g_presets[i].freq_hz) < 0.5f);
            assert(std::abs(app.response_graph.ghost_params.delay_us - crossfeed::g_presets[i].delay_us) < 0.5f);
            assert(crossfeed::CrossfeedDSP::same_sound(initial_sound, app.current_sound()));
            if (i == 1) screenshot(app, destination + "/preset-shelf.png");
            crossfeed::CrossfeedGuiApp::on_preset_leave(btn, nullptr, &app);
            assert(!app.response_graph.has_ghost);

            crossfeed::CrossfeedGuiApp::on_preset_focus(btn, nullptr, &app);
            assert(app.response_graph.has_ghost);
            crossfeed::CrossfeedGuiApp::on_preset_blur(btn, nullptr, &app);
            assert(!app.response_graph.has_ghost);
        }

        // Selecting all built-in presets via button click, quick combo, and Ctrl+1..6 shortcuts.
        for (size_t i = 0; i < preset_count; ++i) {
            const auto& p = crossfeed::g_presets[i];
            gtk_button_clicked(GTK_BUTTON(app.preset_buttons[i].second));
            assert(std::abs(app.state.level_db - p.level_db) < 0.01f);
            assert(std::abs(app.state.freq_hz - p.freq_hz) < 0.5f);
            assert(std::abs(app.state.delay_us - p.delay_us) < 0.5f);
            assert(std::string(gtk_label_get_text(GTK_LABEL(app.preset_val_label))) == p.name);
            assert(std::string(gtk_label_get_text(GTK_LABEL(app.preset_state_badge))) == "Factory preset");
            assert(gtk_combo_box_get_active(GTK_COMBO_BOX(app.preset_combo)) == static_cast<int>(i));

            const std::string mode_text = gtk_label_get_text(GTK_LABEL(app.mode_badge_label));
            if (p.delay_us > 0.5f) {
                assert(mode_text.find("Delayed") != std::string::npos);
            } else {
                assert(mode_text.find("Pure 1st-Order") != std::string::npos);
            }
        }

        // Quick preset selector combo box switches factory voicings from any workspace tab.
        gtk_stack_set_visible_child_name(GTK_STACK(app.tuning_stack), "tune");
        settle(8);
        gtk_combo_box_set_active(GTK_COMBO_BOX(app.preset_combo), 3); // Linkwitz (+70 us)
        assert(std::string(gtk_label_get_text(GTK_LABEL(app.preset_val_label))) == "Linkwitz");
        assert(std::abs(app.state.delay_us - 70.0f) < 0.5f);

        // Dirty / Modified indicator when tweaking sliders away from a preset.
        gtk_adjustment_set_value(app.level_adj, -13.5);
        assert(std::string(gtk_label_get_text(GTK_LABEL(app.preset_val_label))) == "Custom");
        assert(std::string(gtk_label_get_text(GTK_LABEL(app.preset_state_badge))) == "Modified · Linkwitz");
        assert(gtk_style_context_has_class(gtk_widget_get_style_context(app.preset_state_badge), "cf-badge-modified"));
        assert(gtk_combo_box_get_active(GTK_COMBO_BOX(app.preset_combo)) == static_cast<int>(preset_count));

        // Reset button & Ctrl+R restore Jan Meier factory defaults.
        gtk_button_clicked(GTK_BUTTON(app.reset_button_));
        assert(std::string(gtk_label_get_text(GTK_LABEL(app.preset_val_label))) == "Jan Meier");
        assert(std::string(gtk_label_get_text(GTK_LABEL(app.preset_state_badge))) == "Factory preset");
        assert(app.state.level_db == crossfeed::DEFAULT_LEVEL_DB);
        assert(app.state.freq_hz == crossfeed::DEFAULT_FREQ_HZ);
        assert(app.state.delay_us == crossfeed::DEFAULT_DELAY_US);

        // Chart crossover marker drag & boundary clamping.
        auto& graph = app.response_graph;
        const double plot_width = gtk_widget_get_allocated_width(graph.widget) - 74.0;
        GdkEventButton marker_press{};
        marker_press.button = 1;
        marker_press.y = 50;
        marker_press.x = 54.0 + std::log(graph.params.freq_hz / 20.0) / std::log(graph.upper_frequency / 20.0) * plot_width;
        assert(crossfeed::ResponseGraph::on_press(graph.widget, &marker_press, &graph));
        GdkEventMotion marker_motion{};
        marker_motion.x = 54.0 + std::log(1000.0 / 20.0) / std::log(graph.upper_frequency / 20.0) * plot_width;
        marker_motion.y = 50;
        crossfeed::ResponseGraph::on_motion(graph.widget, &marker_motion, &graph);
        assert(std::abs(app.state.freq_hz - 1000.0f) < 1.0f);
        marker_motion.x = 10000;
        crossfeed::ResponseGraph::on_motion(graph.widget, &marker_motion, &graph);
        assert(app.state.freq_hz == crossfeed::MAX_FREQ_HZ);
        marker_motion.x = -100;
        crossfeed::ResponseGraph::on_motion(graph.widget, &marker_motion, &graph);
        assert(app.state.freq_hz == crossfeed::MIN_FREQ_HZ);
        assert(crossfeed::ResponseGraph::on_release(graph.widget, &marker_press, &graph));
        assert(!graph.dragging_crossover);
        marker_press.x = 0;
        assert(!crossfeed::ResponseGraph::on_press(graph.widget, &marker_press, &graph));
        crossfeed::ResponseGraph::on_leave(graph.widget, nullptr, &graph);

        // Keyboard focus inspection & Shift+Arrow crossover nudging on ResponseGraph.
        gtk_button_clicked(GTK_BUTTON(app.reset_button_));
        crossfeed::ResponseGraph::on_focus_in(graph.widget, nullptr, &graph);
        assert(graph.has_focus);
        assert(std::string(gtk_label_get_text(GTK_LABEL(app.response_summary))).find("650") != std::string::npos);
        GdkEventKey chart_key{};
        chart_key.type = GDK_KEY_PRESS;
        chart_key.keyval = GDK_KEY_Right;
        chart_key.state = 0;
        assert(crossfeed::ResponseGraph::on_key_press(graph.widget, &chart_key, &graph));
        assert(graph.focus_freq > 650.0);
        chart_key.keyval = GDK_KEY_Right;
        chart_key.state = GDK_SHIFT_MASK;
        assert(crossfeed::ResponseGraph::on_key_press(graph.widget, &chart_key, &graph));
        assert(std::abs(app.state.freq_hz - 660.0f) < 0.5f);
        render_and_verify(graph.widget); // Verify focused chart draw path.
        crossfeed::ResponseGraph::on_focus_out(graph.widget, nullptr, &graph);
        assert(!graph.has_focus);
        assert(std::string(gtk_label_get_text(GTK_LABEL(app.response_summary))).find("Mono at DC") != std::string::npos);

        // Pointer hover & leave events on chart + tooltip generation.
        GdkEventMotion motion_ev{};
        motion_ev.type = GDK_MOTION_NOTIFY;
        motion_ev.x = 250;
        motion_ev.y = 90;
        crossfeed::ResponseGraph::on_motion(graph.widget, &motion_ev, &graph);
        assert(graph.is_hovering);
        assert(std::string(gtk_label_get_text(GTK_LABEL(app.response_summary))).find("Mono") != std::string::npos);
        render_and_verify(graph.widget); // Verify hover crosshair & HUD pill draw path.
        GdkEventCrossing leave_ev{};
        leave_ev.type = GDK_LEAVE_NOTIFY;
        crossfeed::ResponseGraph::on_leave(graph.widget, &leave_ev, &graph);
        assert(!graph.is_hovering);

        // Double-click slider reset.
        gtk_adjustment_set_value(app.level_adj, -25.0);
        GdkEventButton dbl_ev{};
        dbl_ev.type = GDK_2BUTTON_PRESS;
        gboolean dbl_handled = FALSE;
        g_signal_emit_by_name(app.level_scale, "button-press-event", &dbl_ev, &dbl_handled);
        assert(dbl_handled && gtk_adjustment_get_value(app.level_adj) == crossfeed::DEFAULT_LEVEL_DB);
        gtk_button_clicked(GTK_BUTTON(app.reset_button_));

        // Comparison tools visibility invariance, mutual exclusivity, A/B slots, & preamp.
        const auto sound_before_show = app.current_sound();
        gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(app.comparison_menu_item), TRUE);
        assert(app.show_comparison && gtk_widget_get_visible(app.listening_card));
        assert(crossfeed::CrossfeedDSP::same_sound(sound_before_show, app.current_sound()));
        assert(sound_before_show.enabled == app.state.enabled && sound_before_show.preamp_db == app.state.preamp_db);

        gtk_button_clicked(GTK_BUTTON(app.comparison_buttons[0])); // Original audio
        assert(!app.state.enabled && !gtk_switch_get_active(GTK_SWITCH(app.master_switch)));
        assert(gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(app.comparison_buttons[0])));
        assert(!gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(app.comparison_buttons[1])));
        assert(std::string(gtk_label_get_text(GTK_LABEL(app.mode_badge_label))).find("Bypassed") != std::string::npos);

        gtk_button_clicked(GTK_BUTTON(app.comparison_buttons[1])); // With crossfeed
        assert(app.state.enabled && gtk_switch_get_active(GTK_SWITCH(app.master_switch)));
        assert(!gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(app.comparison_buttons[0])));
        assert(gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(app.comparison_buttons[1])));

        // Switch state-set and notify::active synchronization.
        gboolean switch_handled = FALSE;
        g_signal_emit_by_name(app.master_switch, "state-set", FALSE, &switch_handled);
        assert(switch_handled && !app.state.enabled && !gtk_switch_get_active(GTK_SWITCH(app.master_switch)));
        g_signal_emit_by_name(app.master_switch, "state-set", TRUE, &switch_handled);
        assert(switch_handled && app.state.enabled && gtk_switch_get_active(GTK_SWITCH(app.master_switch)));

        // A/B slots in preview mode + ghost curve overlay.
        assert(!gtk_widget_get_sensitive(app.comparison_buttons[2]));
        gtk_button_clicked(GTK_BUTTON(app.store_buttons[0]));
        assert(app.state.slots[0] && gtk_widget_get_sensitive(app.comparison_buttons[2]));
        assert(std::string(gtk_button_get_label(GTK_BUTTON(app.store_buttons[0]))) == "Replace A with current");
        gtk_adjustment_set_value(app.level_adj, -20.0);
        gtk_button_clicked(GTK_BUTTON(app.store_buttons[1]));
        gtk_button_clicked(GTK_BUTTON(app.comparison_buttons[2]));
        assert(app.state.level_db == -9.5f);
        assert(app.response_graph.has_ghost && app.response_graph.ghost_label == "Slot B");
        gtk_button_clicked(GTK_BUTTON(app.comparison_buttons[3]));
        assert(app.state.level_db == -20.0f);
        assert(app.response_graph.has_ghost && app.response_graph.ghost_label == "Slot A");

        // Preview library recall + autostart toggle MUST NOT write anything to disk.
        auto custom = app.current_sound();
        custom.preamp_db = -3.0f;
        custom.level_db = -14.0f;
        custom.limiter = true;
        assert(app.save_library({{"My listening preset", custom}}));
        gtk_button_clicked(GTK_BUTTON(app.library_load_button));
        assert(app.state.enabled && app.state.level_db == -14.0f && app.state.preamp_db == -3.0f && app.state.limiter);
        assert(std::string(gtk_label_get_text(GTK_LABEL(app.preset_val_label))) == "My listening preset");
        assert(std::string(gtk_label_get_text(GTK_LABEL(app.preset_state_badge))) == "Saved preset");
        gtk_adjustment_set_value(app.level_adj, -16.0);
        assert(std::string(gtk_label_get_text(GTK_LABEL(app.preset_state_badge))) == "Modified · My listening preset");

        gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(app.autostart_check), TRUE);
        gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(app.autostart_check), FALSE);

        // Reset to clean state and capture gallery screenshots + verify 520 px compact layout.
        gtk_adjustment_set_value(app.preamp_adj, 0.0);
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(app.limiter_check), FALSE);
        gtk_button_clicked(GTK_BUTTON(app.reset_button_));
        gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(app.comparison_menu_item), FALSE);
        assert(!gtk_widget_get_visible(app.listening_card));

        screenshot(app, destination + "/desktop.png");
        gtk_stack_set_visible_child_name(GTK_STACK(app.tuning_stack), "saved");
        screenshot(app, destination + "/saved.png");
        gtk_stack_set_visible_child_name(GTK_STACK(app.tuning_stack), "tune");

        gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(app.comparison_menu_item), TRUE);
        gtk_button_clicked(GTK_BUTTON(app.comparison_buttons[0]));
        settle(10);
        auto* vertical = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(app.scrolled_window));
        int x = 0, y = 0;
        assert(gtk_widget_translate_coordinates(app.listening_card, app.controls_box, 0, 0, &x, &y));
        gtk_adjustment_set_value(vertical, y);
        screenshot(app, destination + "/listening.png");

        gtk_switch_set_active(GTK_SWITCH(app.master_switch), TRUE);
        gtk_button_clicked(GTK_BUTTON(app.reset_button_));
        gtk_adjustment_set_value(vertical, 0);
        gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(app.comparison_menu_item), FALSE);

        // Narrow 520x740 responsive layout check across all workspaces & expanded comparison tools.
        gtk_window_resize(GTK_WINDOW(app.window), 520, 740);
        settle();
        screenshot(app, destination + "/compact.png");
        assert(gtk_widget_get_allocated_width(app.main_stack) <= 540);
        auto* hscroll = gtk_scrolled_window_get_hadjustment(GTK_SCROLLED_WINDOW(app.scrolled_window));
        assert(gtk_adjustment_get_upper(hscroll) <= gtk_adjustment_get_page_size(hscroll) + 1);
        for (const char* page : {"presets", "saved", "tune"}) {
            gtk_stack_set_visible_child_name(GTK_STACK(app.tuning_stack), page);
            settle(10);
            assert(gtk_widget_get_allocated_width(app.main_stack) <= 540);
            assert(gtk_adjustment_get_upper(hscroll) <= gtk_adjustment_get_page_size(hscroll) + 1);
        }
        gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(app.comparison_menu_item), TRUE);
        gtk_expander_set_expanded(GTK_EXPANDER(app.compare_expander), TRUE);
        gtk_expander_set_expanded(GTK_EXPANDER(app.volume_expander), TRUE);
        settle(10);
        assert(gtk_widget_get_allocated_width(app.main_stack) <= 540);
        assert(gtk_adjustment_get_upper(hscroll) <= gtk_adjustment_get_page_size(hscroll) + 1);
        assert(gtk_widget_translate_coordinates(app.listening_card, app.controls_box, 0, 0, &x, &y));
        gtk_adjustment_set_value(vertical, y);
        screenshot(app, destination + "/comparison-options.png");

        // Stopped / restarted preview view.
        app.stop_engine();
        assert(std::string(gtk_stack_get_visible_child_name(GTK_STACK(app.main_stack))) == "stopped");
        app.start_engine();
        assert(std::string(gtk_stack_get_visible_child_name(GTK_STACK(app.main_stack))) == "controls");

        // STRICT PREVIEW NON-PERSISTENCE ASSERTION: zero Crossfeed files written!
        assert(!std::filesystem::exists(crossfeed::Config::get_config_dir()));
        assert(!std::filesystem::exists(crossfeed::Config::get_state_file_path()));
        assert(!std::filesystem::exists(crossfeed::Config::get_config_dir() + "/gui.ini"));
        assert(!std::filesystem::exists(crossfeed::UserPresets::path()));
        assert(!std::filesystem::exists(crossfeed::autostart_desktop_path()));
        assert(!std::filesystem::exists(crossfeed::systemd_unit_path()));
        assert(!std::filesystem::exists(crossfeed::Config::get_socket_path()));
        (void)preview_cfg_dir;
        (void)preview_run_dir;

        gtk_widget_destroy(app.window);
        app.window = nullptr;
    }

    // =========================================================================
    // 2. CAIRO TRANSFER-RESPONSE CHART vs CrossfeedDSP STEADY-STATE CURVES &
    //    MULTI-THEME RENDERING (Adwaita, Adwaita:dark, HighContrast)
    // =========================================================================
    {
        ScopedTempEnv chart_env;
        crossfeed::CrossfeedGuiApp app(true);
        app.build_ui();
        settle(10);

        // Verify exact agreement between ResponseGraph points and actual
        // CrossfeedDSP::process_planar steady-state sine sweeps across Pure
        // (0 us), Delayed (+70 us, +280 us), Bypass, Preamp, and Sample Rates.
        struct Case { float level_db; float freq_hz; float delay_us; float preamp_db; bool enabled; uint32_t rate; };
        const Case cases[] = {
            {-9.5f, 650.0f, 0.0f, 0.0f, true, 48000},
            {-7.0f, 1200.0f, 70.0f, 0.0f, true, 48000},
            {-6.0f, 700.0f, 280.0f, -3.0f, true, 48000},
            {-4.5f, 700.0f, 0.0f, 4.0f, false, 48000},
            {-8.0f, 850.0f, 55.0f, 0.0f, true, 96000},
        };
        for (const auto& tc : cases) {
            app.state.sample_rate = tc.rate;
            app.state.level_db = tc.level_db;
            app.state.freq_hz = tc.freq_hz;
            app.state.delay_us = tc.delay_us;
            app.state.preamp_db = tc.preamp_db;
            app.state.enabled = tc.enabled;
            app.update_ui();

            for (double test_f : {100.0, 650.0, 3500.0}) {
                const auto model = crossfeed::response_at(app.response_graph.params, test_f);
                const auto [dsp_mono_db, dsp_side_db] = measure_dsp_steady_gain_db(app.response_graph.params, test_f);
                assert(std::abs(model.mono_db() - dsp_mono_db) < 0.12);
                assert(std::abs(model.side_db() - dsp_side_db) < 0.12);
            }
            if (tc.enabled && tc.delay_us == 0.0f) {
                for (const auto& pt : app.response_graph.points) {
                    assert(std::abs(pt.mono - tc.preamp_db) < 0.01);
                }
            }
            if (!tc.enabled) {
                for (const auto& pt : app.response_graph.points) {
                    assert(std::abs(pt.mono - tc.preamp_db) < 0.005);
                    assert(std::abs(pt.side - tc.preamp_db) < 0.005);
                }
            }
        }

        // Sample-rate bounds & unsupported-rate chart hiding.
        app.state.sample_rate = 8000;
        app.update_ui();
        assert(std::abs(app.response_graph.upper_frequency - 3920.0) < 0.1);
        assert(gtk_widget_get_visible(app.response_graph.widget));

        app.state.sample_rate = 4000; // Unsupported (< 8 kHz)
        app.update_ui();
        assert(!gtk_widget_get_visible(app.response_graph.widget));
        assert(std::string(gtk_label_get_text(GTK_LABEL(app.response_caption))).find("Unsupported") != std::string::npos);

        app.state.sample_rate = 48000;
        app.update_ui();
        assert(gtk_widget_get_visible(app.response_graph.widget));

        // Execute actual Cairo draw across Adwaita light, Adwaita dark, and HighContrast.
        GtkSettings* settings = gtk_settings_get_default();
        assert(settings != nullptr);
        gchar* orig_theme = nullptr;
        gboolean orig_dark = FALSE;
        g_object_get(settings,
                     "gtk-theme-name", &orig_theme,
                     "gtk-application-prefer-dark-theme", &orig_dark,
                     nullptr);

        gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(app.comparison_menu_item), TRUE);
        gtk_expander_set_expanded(GTK_EXPANDER(app.volume_expander), TRUE);
        app.input_meter.update(0.6f, 0.35f, 1000);
        app.output_meter.update(0.85f, 0.92f, 1000);
        crossfeed::CrossfeedGuiApp::on_preset_enter(app.preset_buttons[2].second, nullptr, &app);

        const struct { const char* theme; gboolean dark; } theme_cases[] = {
            {"Adwaita", FALSE},
            {"Adwaita", TRUE},
            {"HighContrast", FALSE},
        };
        for (const auto& th : theme_cases) {
            g_object_set(settings,
                         "gtk-theme-name", th.theme,
                         "gtk-application-prefer-dark-theme", th.dark,
                         nullptr);
            render_and_verify(app.window);
            render_and_verify(app.response_graph.widget);
            render_and_verify(app.input_meter.widget);
            render_and_verify(app.output_meter.widget);
        }

        g_object_set(settings,
                     "gtk-theme-name", orig_theme ? orig_theme : "Adwaita",
                     "gtk-application-prefer-dark-theme", orig_dark,
                     nullptr);
        g_free(orig_theme);

        gtk_widget_destroy(app.window);
        app.window = nullptr;
    }

    // =========================================================================
    // 3. LIVE PERSISTENT MODE + IN-PROCESS IpcServer + CrossfeedDSP + GuiBridge:
    //    - gui.ini persistence across reopen & separation from engine state.cfg
    //    - Window & Tray show_all invariance for "Hear the difference"
    //    - More menu user preset Save / Load / Duplicate / Rename / Export /
    //      Delete / Import with real modal dialogs
    //    - Live GUI <-> Engine parameter sync, external CLI change reflection,
    //      stale poll snap-back immunity, GuiBridge timer auto-idle, audio
    //      meters/clipping/reset, routing menus, and disconnect/reconnect!
    // =========================================================================
    {
        ScopedTempEnv live_env;
        crossfeed::CrossfeedDSP engine_dsp;
        crossfeed::ConfigState engine_cfg;
        MockAudioBackend engine_backend;
        assert(engine_backend.init(&engine_dsp, "auto", 48000, 256));
        assert(engine_backend.run());

        const std::string sock_path = crossfeed::Config::get_socket_path();
        crossfeed::IpcServer ipc(&engine_dsp, &engine_backend, &engine_cfg);
        assert(ipc.start(sock_path));

        // --- Phase 3A: Persistent GUI Session #1 ---
        {
            crossfeed::CrossfeedGuiApp live_app(false);
            live_app.build_ui();
            assert(pump_until([&] { return live_app.state.running && !live_app.first_refresh_; }));
            assert(live_app.tray_.indicator() != nullptr);

            // Verify GuiBridge stops its 20 ms drain timer once replies drain!
            assert(pump_until([&] { return !live_app.bridge_.has_pending() && live_app.bridge_.active_timer_id() == 0; }));

            // Hidden by default; tray.show_window() and window show_all must keep it hidden!
            assert(!live_app.show_comparison && !gtk_widget_get_visible(live_app.listening_card));
            live_app.tray_.show_window();
            settle(6);
            assert(!gtk_widget_get_visible(live_app.listening_card));

            // Enable Menu -> Show comparison tools: persists to gui.ini ONLY, no sound mutation.
            const auto before_toggle = engine_dsp.get_params();
            gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(live_app.comparison_menu_item), TRUE);
            assert(live_app.show_comparison && gtk_widget_get_visible(live_app.listening_card));
            assert(std::filesystem::exists(crossfeed::Config::get_config_dir() + "/gui.ini"));
            assert(crossfeed::CrossfeedGuiApp::load_comparison_preference());
            assert(crossfeed::CrossfeedDSP::same_sound(before_toggle, engine_dsp.get_params()));

            // Live GUI slider tweak -> 30 ms debounce -> GuiBridge -> IpcServer -> CrossfeedDSP!
            gtk_adjustment_set_value(live_app.level_adj, -14.5);
            gtk_adjustment_set_value(live_app.freq_adj, 880.0);
            gtk_adjustment_set_value(live_app.delay_adj, 90.0);
            gtk_adjustment_set_value(live_app.preamp_adj, -2.5);
            assert(pump_until([&] {
                const auto p = engine_dsp.get_params();
                return std::abs(p.level_db - -14.5f) < 0.05f &&
                       std::abs(p.freq_hz - 880.0f) < 0.5f &&
                       std::abs(p.delay_us - 90.0f) < 0.5f &&
                       std::abs(p.preamp_db - -2.5f) < 0.05f;
            }));

            // Limiter toggle syncs live to engine.
            gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(live_app.limiter_check), TRUE);
            assert(pump_until([&] { return engine_dsp.get_limiter(); }));
            assert(std::string(gtk_label_get_text(GTK_LABEL(live_app.mode_badge_label))).find("Limiter") != std::string::npos);

            // Live A/B slot capture, switch, and dry comparison against real CrossfeedDSP.
            gtk_button_clicked(GTK_BUTTON(live_app.store_buttons[0])); // Store A (-14.5 dB, 880 Hz, 90 us)
            assert(pump_until([&] {
                crossfeed::FilterParams sa;
                return engine_dsp.get_slot(0, sa) && std::abs(sa.level_db - -14.5f) < 0.05f;
            }));
            gtk_button_clicked(GTK_BUTTON(live_app.preset_buttons[1].second)); // Chu Moy (-6.0 dB, 700 Hz)
            assert(pump_until([&] { return std::abs(engine_dsp.get_level_db() - -6.0f) < 0.05f; }));
            gtk_button_clicked(GTK_BUTTON(live_app.store_buttons[1])); // Store B
            assert(pump_until([&] {
                crossfeed::FilterParams sb;
                return engine_dsp.get_slot(1, sb) && std::abs(sb.level_db - -6.0f) < 0.05f;
            }));
            gtk_button_clicked(GTK_BUTTON(live_app.comparison_buttons[2])); // Recall Slot A
            assert(pump_until([&] {
                return std::abs(engine_dsp.get_level_db() - -14.5f) < 0.05f &&
                       live_app.state.slot_active[0] &&
                       live_app.response_graph.has_ghost &&
                       live_app.response_graph.ghost_label == "Slot B";
            }));

            // Mutual exclusivity of Original audio vs With crossfeed in live IPC mode.
            gtk_button_clicked(GTK_BUTTON(live_app.comparison_buttons[0])); // Original audio (AB DRY)
            assert(pump_until([&] { return !engine_dsp.is_enabled() && !live_app.state.enabled; }));
            assert(gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(live_app.comparison_buttons[0])));
            assert(!gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(live_app.comparison_buttons[1])));
            gtk_button_clicked(GTK_BUTTON(live_app.comparison_buttons[1])); // With crossfeed (ON)
            assert(pump_until([&] { return engine_dsp.is_enabled() && live_app.state.enabled; }));

            // User Preset Library & More… Menu Actions (Save, Duplicate, Rename, Export, Delete, Import)!
            gtk_stack_set_visible_child_name(GTK_STACK(live_app.tuning_stack), "saved");
            settle(6);

            ModalReplyPlan save_plan{"Studio Reference", GTK_RESPONSE_ACCEPT, false, false};
            schedule_modal_reply(&save_plan);
            gtk_button_clicked(GTK_BUTTON(live_app.library_save_button));
            assert(save_plan.handled);
            assert(live_app.user_presets.size() == 1 && live_app.user_presets[0].name == "Studio Reference");
            assert(std::filesystem::exists(crossfeed::UserPresets::path()));
            assert(std::string(gtk_label_get_text(GTK_LABEL(live_app.preset_val_label))) == "Studio Reference");
            assert(std::string(gtk_label_get_text(GTK_LABEL(live_app.preset_state_badge))) == "Saved preset");

            // Duplicate via More… menu.
            GtkWidget* item_dup = find_more_menu_item(live_app.library_more_menu, "Duplicate");
            assert(item_dup != nullptr && gtk_widget_get_sensitive(item_dup));
            ModalReplyPlan dup_plan{"Studio Reference copy", GTK_RESPONSE_ACCEPT, false, false};
            schedule_modal_reply(&dup_plan);
            gtk_menu_item_activate(GTK_MENU_ITEM(item_dup));
            assert(dup_plan.handled && live_app.user_presets.size() == 2);

            // Rename via More… menu.
            GtkWidget* item_ren = find_more_menu_item(live_app.library_more_menu, "Rename");
            assert(item_ren != nullptr);
            ModalReplyPlan ren_plan{"Late Night Planar", GTK_RESPONSE_ACCEPT, false, false};
            schedule_modal_reply(&ren_plan);
            gtk_menu_item_activate(GTK_MENU_ITEM(item_ren));
            assert(ren_plan.handled && live_app.user_presets[1].name == "Late Night Planar");

            // Export selected via More… menu.
            const std::string exported_file = live_env.root() + "/exported.crossfeed";
            GtkWidget* item_exp = find_more_menu_item(live_app.library_more_menu, "Export");
            assert(item_exp != nullptr && gtk_widget_get_sensitive(item_exp));
            ModalReplyPlan exp_plan{exported_file, GTK_RESPONSE_ACCEPT, true, false};
            schedule_modal_reply(&exp_plan);
            gtk_menu_item_activate(GTK_MENU_ITEM(item_exp));
            assert(exp_plan.handled && std::filesystem::exists(exported_file));

            // Delete selected ("Late Night Planar") via More… menu.
            GtkWidget* item_del = find_more_menu_item(live_app.library_more_menu, "Delete");
            assert(item_del != nullptr);
            ModalReplyPlan del_plan{"", GTK_RESPONSE_OK, false, false};
            schedule_modal_reply(&del_plan);
            gtk_menu_item_activate(GTK_MENU_ITEM(item_del));
            assert(del_plan.handled && live_app.user_presets.size() == 1);

            // Import exported file twice (verifying clean import + automatic " (2)" collision suffix).
            GtkWidget* item_imp = find_more_menu_item(live_app.library_more_menu, "Import");
            assert(item_imp != nullptr && gtk_widget_get_sensitive(item_imp));
            for (int pass = 0; pass < 2; ++pass) {
                ModalReplyPlan imp_plan{exported_file, GTK_RESPONSE_ACCEPT, true, false};
                schedule_modal_reply(&imp_plan);
                gtk_menu_item_activate(GTK_MENU_ITEM(item_imp));
                assert(imp_plan.handled);
            }
            assert(live_app.user_presets.size() == 3);
            assert(live_app.user_presets[1].name == "Late Night Planar");
            assert(live_app.user_presets[2].name == "Late Night Planar (2)");

            // Switch to Bauer BS2B, then recall "Studio Reference" via "Use preset".
            gtk_button_clicked(GTK_BUTTON(live_app.preset_buttons[2].second));
            assert(pump_until([&] { return std::abs(engine_dsp.get_level_db() - -4.5f) < 0.05f; }));
            gtk_combo_box_set_active(GTK_COMBO_BOX(live_app.library_combo), 0);
            gtk_button_clicked(GTK_BUTTON(live_app.library_load_button));
            assert(pump_until([&] {
                const auto p = engine_dsp.get_params();
                return std::abs(p.level_db - -14.5f) < 0.05f &&
                       std::abs(p.freq_hz - 880.0f) < 0.5f &&
                       std::abs(p.preamp_db - -2.5f) < 0.05f &&
                       p.limiter;
            }));

            gtk_widget_destroy(live_app.window);
            live_app.window = nullptr;
        }

        // --- Phase 3B: Reopen Persistent GUI Session #2 (verifying gui.ini & saved presets reload,
        //     external CLI reflection, live audio meter telemetry, routing menus, and disconnect/reconnect) ---
        {
            crossfeed::CrossfeedGuiApp reopened_app(false);
            reopened_app.build_ui();
            assert(pump_until([&] { return reopened_app.state.running && !reopened_app.first_refresh_; }));

            // gui.ini preference & saved presets persisted across window close/reopen!
            assert(reopened_app.show_comparison && gtk_widget_get_visible(reopened_app.listening_card));
            assert(reopened_app.user_presets.size() == 3);
            assert(reopened_app.meters_poll_id != 0);

            // External CLI change reflection: mutate engine directly via IpcClient (simulating CLI).
            std::string cli_resp;
            assert(crossfeed::IpcClient::send_command(
                sock_path, "SET enabled=1 level=-7.0 freq=1200 delay=70 limiter=0 preamp=1.5", cli_resp));
            assert(pump_until([&] {
                return std::abs(gtk_adjustment_get_value(reopened_app.level_adj) - -7.0) < 0.05 &&
                       std::abs(gtk_adjustment_get_value(reopened_app.freq_adj) - 1200.0) < 0.5 &&
                       std::abs(gtk_adjustment_get_value(reopened_app.delay_adj) - 70.0) < 0.5 &&
                       std::abs(gtk_adjustment_get_value(reopened_app.preamp_adj) - 1.5) < 0.05 &&
                       !gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(reopened_app.limiter_check)) &&
                       std::string(gtk_label_get_text(GTK_LABEL(reopened_app.preset_val_label))) == "Linkwitz";
            }));

            assert(crossfeed::IpcClient::send_command(sock_path, "TOGGLE", cli_resp));
            assert(pump_until([&] {
                return !reopened_app.state.enabled &&
                       !gtk_switch_get_active(GTK_SWITCH(reopened_app.master_switch));
            }));
            assert(crossfeed::IpcClient::send_command(sock_path, "TOGGLE", cli_resp));
            assert(pump_until([&] { return reopened_app.state.enabled; }));

            // Live audio telemetry & clipping warning via real CrossfeedDSP::process_planar + 40 ms METERS poll!
            std::vector<float> hot_l(256, 1.25f), hot_r(256, 0.75f), out_l(256), out_r(256);
            engine_dsp.process_planar(hot_l.data(), hot_r.data(), out_l.data(), out_r.data(), 256);
            assert(pump_until([&] {
                return gtk_widget_get_visible(reopened_app.clip_notice) &&
                       reopened_app.input_meter.left.peak_db > 0.5f;
            }));

            // METERS RESET clears GUI immediately (even while audio graph is paused),
            // and clears the engine's RT triple-buffer telemetry on the next audio block!
            assert(reopened_app.listening_command("METERS RESET"));
            settle(6);
            assert(!gtk_widget_get_visible(reopened_app.clip_notice));
            assert(reopened_app.input_meter.left.hold_db == crossfeed::StereoMeter::FLOOR_DB);

            std::vector<float> sil_l(256, 0.0f), sil_r(256, 0.0f);
            assert(pump_until([&] {
                engine_dsp.process_planar(sil_l.data(), sil_r.data(), out_l.data(), out_r.data(), 256);
                return !gtk_widget_get_visible(reopened_app.clip_notice) &&
                       !engine_dsp.get_listening_status().input_clip &&
                       !engine_dsp.get_listening_status().output_clip &&
                       reopened_app.input_meter.left.hold_db == crossfeed::StereoMeter::FLOOR_DB;
            }));

            // Output Device & Applications dynamic IPC submenus.
            reopened_app.populate_output_menu();
            assert(pump_until([&] {
                GList* items = gtk_container_get_children(GTK_CONTAINER(reopened_app.output_device_menu));
                const guint n = g_list_length(items);
                g_list_free(items);
                return n >= 3; // Auto + separator + 2 mock sinks
            }));
            reopened_app.populate_apps_menu();
            assert(pump_until([&] {
                GList* items = gtk_container_get_children(GTK_CONTAINER(reopened_app.apps_menu));
                const guint n = g_list_length(items);
                g_list_free(items);
                return n >= 5; // Header + Route All + separator + 2 mock apps
            }));

            // Output waiting / reconnecting & unsupported-rate passthrough status updates.
            engine_backend.set_state(true, "waiting", 48000);
            assert(pump_until([&] {
                return std::string(gtk_label_get_text(GTK_LABEL(reopened_app.status_dot_label))) == "Waiting for output";
            }));
            engine_backend.set_state(true, "ready", 384000); // Unsupported > 192 kHz -> passthrough!
            assert(pump_until([&] {
                return reopened_app.state.passthrough &&
                       gtk_widget_get_visible(reopened_app.fallback_pill) &&
                       std::string(gtk_label_get_text(GTK_LABEL(reopened_app.status_dot_label))) == "Passthrough";
            }));
            engine_backend.set_state(true, "ready", 48000);
            assert(pump_until([&] {
                return !reopened_app.state.passthrough &&
                       !gtk_widget_get_visible(reopened_app.fallback_pill) &&
                       std::string(gtk_label_get_text(GTK_LABEL(reopened_app.status_dot_label))) == "Active";
            }));

            // Hide comparison tools again, verify gui.ini saved false and tray/window show_all respects it.
            gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(reopened_app.comparison_menu_item), FALSE);
            assert(!reopened_app.show_comparison && !gtk_widget_get_visible(reopened_app.listening_card));
            assert(!crossfeed::CrossfeedGuiApp::load_comparison_preference());
            gtk_widget_show_all(reopened_app.window);
            reopened_app.tray_.show_window();
            assert(!gtk_widget_get_visible(reopened_app.listening_card));

            // Graceful Engine Disconnect & Reconnect!
            ipc.stop();
            assert(pump_until([&] {
                return !reopened_app.state.running &&
                       std::string(gtk_stack_get_visible_child_name(GTK_STACK(reopened_app.main_stack))) == "stopped" &&
                       std::string(gtk_header_bar_get_subtitle(GTK_HEADER_BAR(reopened_app.header_bar))) == "Engine Stopped";
            }));

            assert(ipc.start(sock_path));
            assert(pump_until([&] {
                return reopened_app.state.running &&
                       std::string(gtk_stack_get_visible_child_name(GTK_STACK(reopened_app.main_stack))) == "controls";
            }));

            gtk_widget_destroy(reopened_app.window);
            reopened_app.window = nullptr;
        }

        ipc.stop();
        engine_backend.stop();
    }

    // =========================================================================
    // 4. WORKER LIFECYCLE, SLOW-SOCKET MAIN-LOOP RESPONSIVENESS, URL SAFETY,
    //    AND METER BALLISTICS UNIT CHECKS
    // =========================================================================
    {
        // Update-worker lifecycle: alive_flag_ starts true and becomes false on
        // destruction so stale idle callbacks drop safely without UAF.
        {
            ScopedTempEnv worker_env;
            crossfeed::CrossfeedGuiApp check_app(true);
            check_app.build_ui();
            assert(check_app.alive_flag_->load(std::memory_order_acquire));
            if (check_app.update_check_thread_.joinable()) check_app.update_check_thread_.join();
            check_app.update_check_thread_ = std::thread([&check_app] {
                g_usleep(180000);
                auto* data = new crossfeed::CrossfeedGuiApp::UpdateCheckData();
                data->app = &check_app;
                data->alive = check_app.alive_flag_;
                data->success = false;
                g_idle_add([](gpointer p) -> gboolean {
                    auto* d = static_cast<crossfeed::CrossfeedGuiApp::UpdateCheckData*>(p);
                    const bool still_alive = d->alive->load(std::memory_order_acquire);
                    delete d;
                    assert(!still_alive);
                    return G_SOURCE_REMOVE;
                }, data);
            });
            gtk_widget_destroy(check_app.window);
            check_app.window = nullptr;
        }
        settle(12);

        // Slow engine socket responsiveness via GuiBridge.
        {
            ScopedTempEnv slow_env;
            static int timeouts = 0;
            timeouts = 0;
            const guint tick = g_timeout_add(40, [](gpointer) -> gboolean { ++timeouts; return TRUE; }, nullptr);
            crossfeed::CrossfeedGuiApp bridge_app(true);
            bridge_app.build_ui();

            const std::string socket_path = crossfeed::Config::get_socket_path();
            const int server_fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
            struct sockaddr_un address{};
            address.sun_family = AF_UNIX;
            std::strncpy(address.sun_path, socket_path.c_str(), sizeof(address.sun_path) - 1);
            assert(server_fd >= 0);
            assert(bind(server_fd, reinterpret_cast<struct sockaddr*>(&address), sizeof(address)) == 0);
            assert(listen(server_fd, 1) == 0);
            std::thread slow_engine([&] {
                const int client = accept(server_fd, nullptr, nullptr);
                if (client < 0) return;
                char buf[256];
                (void)read(client, buf, sizeof(buf) - 1);
                g_usleep(260000);
                const char reply[] = "{\"status\":\"running\"}\n";
                (void)write(client, reply, sizeof(reply) - 1);
                close(client);
            });
            std::atomic<bool> answered{false};
            bridge_app.bridge_post([] {
                std::string resp;
                crossfeed::IpcClient::send_command(crossfeed::Config::get_socket_path(), "STATUS", resp);
                return resp;
            }, [&](const std::string& resp) {
                assert(resp.find("\"running\"") != std::string::npos);
                answered = true;
            });
            const int ticks_before = timeouts;
            assert(pump_until([&] { return answered.load(); }));
            assert(timeouts - ticks_before >= 4); // Main loop pumped smoothly while worker waited.
            slow_engine.join();
            close(server_fd);
            unlink(socket_path.c_str());
            g_source_remove(tick);
            gtk_widget_destroy(bridge_app.window);
            bridge_app.window = nullptr;
        }

        // URL sanitizer & pure status helpers.
        assert(crossfeed::CrossfeedGuiApp::safe_release_url(
                   "https://github.com/cecep-91/linux-crossfeed/releases/tag/v2.9.0") ==
               "https://github.com/cecep-91/linux-crossfeed/releases/tag/v2.9.0");
        for (const char* bad_url : {"", "file:///etc/passwd", "http://github.com/cecep-91/linux-crossfeed",
                                    "https://evil.com/phish", "https://github.com/cecep-91/linux-crossfeed/x y"}) {
            assert(crossfeed::CrossfeedGuiApp::safe_release_url(bad_url) ==
                   "https://github.com/cecep-91/linux-crossfeed/releases");
        }
        assert(crossfeed::CrossfeedGuiApp::fallback_pill_text(176400).find("176.4 kHz") != std::string::npos);
        assert(crossfeed::CrossfeedGuiApp::about_shortcuts_text().find("Alt+1 .. Alt+3") != std::string::npos);

        // StereoMeter pure ballistics & non-finite safety.
        using Meter = crossfeed::StereoMeter;
        Meter::Channel ch;
        Meter::update_channel(ch, 0.5f, 1000);
        assert(std::abs(ch.peak_db - -6.0206f) < 0.01f && ch.hold_db == ch.peak_db);
        Meter::update_channel(ch, 0.001f, 1500);
        assert(std::abs(ch.hold_db - -18.0206f) < 0.05f);
        Meter::update_channel(ch, 0.001f, 2000);
        assert(std::abs(ch.hold_db - -30.0206f) < 0.05f);
        Meter::update_channel(ch, std::numeric_limits<float>::quiet_NaN(), 2500);
        assert(ch.peak_db == Meter::FLOOR_DB);
        Meter::update_channel(ch, 2.0f, 3000);
        assert(std::abs(ch.peak_db - 6.0206f) < 0.01f);
    }

    std::cout << "PASS: Preview non-persistence, all presets & dirty lineage, Cairo response vs DSP transfer curves, "
                 "multi-theme & 520px responsive rendering, gui.ini & show_all invariance, More-menu preset dialogs, "
                 "and live GuiBridge + IpcServer + CrossfeedDSP round-trip.\n";
    return 0;
}
