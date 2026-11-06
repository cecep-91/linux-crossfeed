// Internal GUI application header. The class is split across translation
// units (gui.cpp plus src/ui/*.cpp); tests include this header to reach the
// same widgets the production code builds. Not part of the public API —
// src/gui.hpp remains the only external GUI interface.
#pragma once

#include "ipc.hpp"
#include "config.hpp"
#include "protocol.hpp"
#include "service.hpp"
#include "version.hpp"
#include "dsp.hpp"
#include "presets.hpp"
#include "gui_response.hpp"
#include "user_presets.hpp"
#include <gtk/gtk.h>
#include <gdk/gdkkeysyms.h>
#include <libayatana-appindicator/app-indicator.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <limits.h>
#include <locale>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#if !GLIB_CHECK_VERSION(2, 74, 0)
#ifndef G_APPLICATION_DEFAULT_FLAGS
#define G_APPLICATION_DEFAULT_FLAGS G_APPLICATION_FLAGS_NONE
#endif
#endif

namespace crossfeed {

struct GuiEngineState {
    bool running = false;
    bool enabled = true;
    bool advanced_effects = true;
    bool limiter = false;
    bool legacy_voicing = true;
    bool passthrough = false;       // Engine reports unsupported-rate dry audio.
    float limiting_db = 0;
    float level_db = DEFAULT_LEVEL_DB;
    float freq_hz = DEFAULT_FREQ_HZ;
    float delay_us = DEFAULT_DELAY_US;
    float phase_apf_hz = DEFAULT_PHASE_APF_HZ;
    float center_trim_db = DEFAULT_CENTER_TRIM_DB;
    float shadow_hz = DEFAULT_SHADOW_HZ;
    float preamp_db = 0;
    bool comparison_available = true;
    bool slots[2] = {false, false};
    bool slot_active[2] = {false, false};
    FilterParams slot_params[2];
    ListeningStatus listening;
    std::string backend = "pipewire";
    std::string target = "";
    std::string requested_target = "auto";
    std::string output_state = "ready";
    uint32_t sample_rate = 48000;
    uint32_t buffer_frames = 256;
    float reported_latency_ms = 0; // 0 = backend has nothing to report.
    float match_rms_current = 0;   // Loudness-match phase-1 result.
};

class CrossfeedGuiApp {
public:
    static CrossfeedGuiApp* instance;

    GtkWidget* window = nullptr;
    GtkWidget* header_bar = nullptr;
    GtkWidget* master_switch = nullptr;
    GtkWidget* enable_box = nullptr;
    GtkWidget* main_stack = nullptr;
    GtkWidget* scrolled_window = nullptr;
    GtkWidget* controls_box = nullptr;
    GtkWidget* stopped_box = nullptr;

    // Primary Sliders
    GtkAdjustment* level_adj = nullptr;
    GtkWidget* level_scale = nullptr;
    GtkWidget* level_spin = nullptr;

    GtkAdjustment* freq_adj = nullptr;
    GtkWidget* freq_scale = nullptr;
    GtkWidget* freq_spin = nullptr;

    // Spatial effects controls
    GtkWidget* tuning_stack = nullptr;
    GtkWidget* workspace_switcher = nullptr;
    const CrossfeedPreset* hovered_preset = nullptr;
    GtkWidget* effects_switch = nullptr;
    GtkWidget* effects_desc_label = nullptr;
    GtkWidget* advanced_controls_box = nullptr;
    GtkWidget* preset_desc_label = nullptr;

    GtkAdjustment* delay_adj = nullptr;
    GtkWidget* delay_scale = nullptr;
    GtkWidget* delay_spin = nullptr;

    GtkAdjustment* phase_adj = nullptr;
    GtkWidget* phase_scale = nullptr;
    GtkWidget* phase_spin = nullptr;

    GtkAdjustment* trim_adj = nullptr;
    GtkWidget* trim_scale = nullptr;
    GtkWidget* trim_spin = nullptr;

    GtkAdjustment* shadow_adj = nullptr;
    GtkWidget* shadow_scale = nullptr;
    GtkWidget* shadow_spin = nullptr;

    // Status display widgets
    GtkWidget* status_dot_label = nullptr;
    GtkWidget* fallback_pill = nullptr;   // Unsupported-rate dry passthrough.
    GtkWidget* preset_val_label = nullptr;
    GtkWidget* backend_val_label = nullptr;
    GtkWidget* target_val_label = nullptr;
    GtkWidget* latency_val_label = nullptr;
    GtkApplication* g_app = nullptr;

    // Header menu and presets tracking
    GtkWidget* menu_button = nullptr;
    GtkWidget* voicing_classic_ = nullptr;
    GtkWidget* voicing_flat_ = nullptr;
    std::vector<std::pair<const CrossfeedPreset*, GtkWidget*>> preset_buttons;
    guint slider_ipc_timeout_id = 0;

    // Update workers are owned and joined at destruction. The aliveness flag
    // is shared with the idle payloads: it outlives the app object, so a
    // callback queued before destruction can check it without reading freed
    // memory (quit during a check must not become a use-after-free).
    std::thread update_check_thread_;
    std::thread upgrade_thread_;
    std::shared_ptr<std::atomic<bool>> alive_flag_ = std::make_shared<std::atomic<bool>>(false);
    time_t binary_mtime_ = 0;
    ino_t binary_inode_ = 0;
    int binary_check_counter_ = 0;

    // Engine bridge: socket I/O and engine subprocess control run on one
    // worker; replies are marshalled back with g_idle_add. The GUI thread
    // never blocks on the engine. Requests are FIFO so SET transactions and
    // the polls that observe them stay ordered.
    struct BridgeRequest {
        std::function<std::string()> work;
        std::function<void(const std::string&)> reply;
        std::shared_ptr<const std::atomic<bool>> alive;
    };
    struct BridgeDelivery {
        std::shared_ptr<const std::atomic<bool>> alive;
        std::function<void(const std::string&)> reply;
        std::string result;
    };
    std::thread bridge_thread_;
    std::mutex bridge_mutex_;
    std::condition_variable bridge_cv_;
    std::deque<std::unique_ptr<BridgeRequest>> bridge_queue_;
    bool bridge_stopping_ = false;
    bool poll_in_flight_ = false;         // Main thread only.
    bool engine_action_pending_ = false;  // Main thread only.
    bool first_refresh_ = true;           // Main thread only.
    GtkWidget* stopped_start_button_ = nullptr;
    std::deque<std::unique_ptr<BridgeDelivery>> bridge_done_; // Completed work.
    guint bridge_dispatch_id = 0; // Main-thread drain timer.

    // Tray Indicator
    AppIndicator* indicator = nullptr;
    GtkWidget* tray_menu = nullptr;
    GtkWidget* tray_status_item = nullptr;
    GtkWidget* tray_toggle_item = nullptr;
    GtkWidget* tray_effects_item = nullptr;
    GtkWidget* tray_engine_item = nullptr;
    GtkWidget* output_device_menu = nullptr;
    GtkWidget* apps_menu = nullptr;
    GtkWidget* autostart_check = nullptr;
    bool quit_keeps_engine = false;  // Set once when systemd owns the engine.
    bool tray_notice_done_ = false;  // Main thread only; first-run tray hint.
    static bool systemd_available() {
        return system("systemctl --user is-system-running >/dev/null 2>&1") == 0;
    }

    ResponseGraph response_graph;
    CrossfeedDSP response_model; // GUI-owned; never shared with the engine.
    GtkWidget* response_caption = nullptr;
    GtkWidget* response_summary = nullptr;
    guint poll_timeout_id = 0;
    guint meters_poll_id = 0;       // Fast 40 ms meter poll; comparison card only.
    bool meters_in_flight_ = false; // Main thread only.
    bool preview_mode = false;
    GuiEngineState state;
    bool suppress_events = false;

    // Listening card state (built and driven by src/ui/listening.cpp).
    GtkWidget* trim_label = nullptr;
    GtkWidget* comparison_menu_item = nullptr;
    bool show_comparison = false;
    GtkWidget* listening_card = nullptr;
    GtkWidget* compare_expander = nullptr;
    GtkWidget* volume_expander = nullptr;
    GtkWidget* clip_notice = nullptr;
    GtkWidget* comparison_buttons[4]{};
    GtkWidget* store_buttons[2]{};
    GtkWidget* slot_labels[2]{};
    StereoMeter input_meter;   // L/R sample-peak bars with ballistics.
    StereoMeter output_meter;
    GtkWidget* gr_label = nullptr;
    GtkWidget* limiter_check = nullptr;
    GtkWidget* peak_label = nullptr;
    GtkAdjustment* preamp_adj = nullptr;
    GtkWidget* preamp_scale = nullptr;
    GtkWidget* preamp_spin = nullptr;
    FilterParams preview_slots[2];
    // Manual loudness match: accumulate rms_out^2 over ~400 ms of METERS
    // polls, per phase. Pure helpers keep the math unit-testable.
    int match_phase = 0;              // 0 idle, 1 measuring current, 2 measuring slot.
    double match_sum_sq = 0;
    int match_polls = 0;
    unsigned match_slot = 1;
    GtkWidget* match_button = nullptr;
    GtkWidget* match_status = nullptr;

    // Saved-preset library state (built and driven by src/ui/library.cpp).
    GtkWidget* library_combo = nullptr;
    GtkWidget* library_label = nullptr;
    GtkWidget* library_load_button = nullptr;
    std::vector<GtkWidget*> library_selection_actions;
    std::vector<UserPreset> user_presets;
    std::string library_error;

    // ---- gui.cpp: lifecycle, bridge, engine control, updates -------------
    explicit CrossfeedGuiApp(bool preview = false);
    ~CrossfeedGuiApp();

    static std::string get_self_executable_path();
    static gboolean on_bridge_dispatch(gpointer user_data);
    void bridge_post(std::function<std::string()> work, std::function<void(const std::string&)> reply);
    void bridge_worker_loop();
    void bridge_stop();
    void set_engine_action_pending(bool pending);
    static void parse_engine_state(const std::string& resp, GuiEngineState& out_state);
    static std::string format_friendly_sink_name(const std::string& raw);
    static void on_upgrade_restart_response(GtkDialog* dlg, gint response, gpointer);
    void start_engine();
    void stop_engine(bool wait_for_exit = true);
    void restart_engine();
    void send_current_params_to_engine();
    static gboolean on_slider_debounce_timeout(gpointer user_data);
    void update_preset_and_subtitle();
    void apply_params(bool enabled, float level_db, float freq_hz,
                      float delay_us, float phase_apf_hz, float center_trim_db,
                      float shadow_hz, bool advanced_effects);
    void reset_to_defaults();
    void toggle_enabled();
    void update_ui();
    void refresh_from_engine();
    static gboolean on_poll_timer(gpointer user_data);
    static gboolean on_switch_state_set(GtkSwitch* sw, gboolean state, gpointer user_data);
    static void on_switch_changed(GObject* object, GParamSpec* spec, gpointer user_data);
    static gboolean on_effects_state_set(GtkSwitch* sw, gboolean state, gpointer user_data);
    static void on_effects_changed(GObject* object, GParamSpec* spec, gpointer user_data);
    void apply_current_ui_params(bool en);
    static void on_any_slider_changed(GtkAdjustment* adj, gpointer user_data);
    static void on_preset_button_clicked(GtkWidget* button, gpointer user_data);
    static void on_reset_defaults_clicked(GtkWidget* widget, gpointer user_data);
    void run_gui_upgrade();
    static void on_check_updates_clicked(GtkWidget* widget, gpointer user_data);
    static void on_about_clicked(GtkWidget* widget, gpointer user_data);
    static void on_start_engine_clicked(GtkWidget* button, gpointer user_data);
    static void on_restart_engine_clicked(GtkWidget* button, gpointer user_data);
    static void on_stop_engine_clicked(GtkWidget* button, gpointer user_data);
    static void on_tray_show_window(GtkWidget* item, gpointer user_data);
    static void on_tray_toggle(GtkWidget* item, gpointer user_data);
    static void on_tray_toggle_effects(GtkCheckMenuItem* item, gpointer user_data);
    static void on_tray_engine_action(GtkWidget* item, gpointer user_data);
    static void on_app_quit(GtkWidget* item, gpointer user_data);

    struct UpdateCheckData {
        CrossfeedGuiApp* app = nullptr;
        std::shared_ptr<const std::atomic<bool>> alive;
        std::string current_ver;
        std::string latest_ver;
        std::string release_url;
        bool has_update = false;
        bool success = false;
        int commits_behind = 0;
    };

    // Pure helpers (unit-testable, no widget state).
    static std::string fallback_pill_text(uint32_t sample_rate);
    static std::string about_shortcuts_text();
    void maybe_notify_tray();

    // ---- src/ui/window.cpp: window, header, menus, tray, controls --------
    void build_ui(GtkApplication* app_param = nullptr);
    static void add_class(GtkWidget* widget, const char* name);
    static GtkWidget* make_label(const char* text, const char* style = nullptr);
    static GtkWidget* make_card();
    static void install_style();
    static std::string format_step(double val, int digits);
    static GtkWidget* responsive_grid();
    GtkWidget* add_studio_tile(const char* title, const char* description, const char* unit,
                               double initial, double lower, double upper, double step, int digits,
                               GtkAdjustment*& adj, GtkWidget*& scale, GtkWidget*& spin, bool hero = false);
    GtkWidget* add_control(const char* title, const char* description, const char* unit,
                           double initial, double lower, double upper, double step, int digits,
                           GtkAdjustment*& adj, GtkWidget*& scale, GtkWidget*& spin);
    static gboolean on_slider_scroll_event(GtkWidget* widget, GdkEventScroll* event, gpointer user_data);
    static void protect_from_accidental_scroll(GtkWidget* widget, GtkWidget* scrolled_win);
    static gboolean on_scale_button_press(GtkWidget* widget, GdkEventButton* event, gpointer user_data);
    static void setup_scale_double_click_reset(GtkWidget* scale, GtkAdjustment* adj, float default_val);
    static void on_output_menu_auto_activate(GtkMenuItem* item, gpointer data);
    static void on_output_menu_device_activate(GtkMenuItem* item, gpointer data);
    static void on_output_menu_select(GtkMenuItem* item, gpointer data);
    void populate_output_menu();
    void populate_apps_menu();
    static gboolean on_window_delete(GtkWidget* widget, GdkEvent* event, gpointer data);
    static gboolean on_window_key_press(GtkWidget* widget, GdkEventKey* event, gpointer user_data);
    void build_tray();

    // ---- src/ui/listening.cpp: A/B audition, meters, preferences ---------
    static float match_db_delta(float rms_a, float rms_b);
    static bool load_comparison_preference();
    static bool save_comparison_preference(bool visible);
    static bool load_tray_notice_shown();
    static bool save_tray_notice_shown(bool shown);
    static double gain_db(float gain);
    FilterParams current_sound() const;
    void show_listening_error(const std::string& error);
    bool listening_command(const std::string& command);
    GtkWidget* listening_button(const char* label, const char* command);
    void apply_meters(const std::string& resp);
    void start_meters_poll();
    void stop_meters_poll();
    void match_begin(unsigned slot);
    void match_feed(float rms_out);
    void update_listening();
    GtkWidget* build_listening();

    // ---- src/ui/library.cpp: saved user presets ---------------------------
    void refresh_library(int selected = -1);
    bool save_library(const std::vector<UserPreset>& next, int selected = -1);
    std::string ask_preset_name(const char* title, const std::string& initial);
    bool confirm_preset(const std::string& message);
    void library_action(const std::string& action);
    GtkWidget* build_library();

    // ---- src/ui/response.cpp: frequency-response graph wiring -------------
    static gboolean on_preset_enter(GtkWidget* widget, GdkEventCrossing* event, gpointer data);
    static gboolean on_preset_leave(GtkWidget* widget, GdkEventCrossing* event, gpointer data);
    static gboolean on_preset_focus(GtkWidget* widget, GdkEventFocus* event, gpointer data);
    static gboolean on_preset_blur(GtkWidget* widget, GdkEventFocus* event, gpointer data);
    void update_response();
};

} // namespace crossfeed
