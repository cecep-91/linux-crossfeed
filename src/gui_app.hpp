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
#include "gui_bridge.hpp"
#include "gui_tray.hpp"
#include "user_presets.hpp"
#include <gtk/gtk.h>
#include <gdk/gdkkeysyms.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <limits.h>
#include <locale>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <unistd.h>
#include <utility>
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
    bool limiter = false;
    bool passthrough = false;       // Engine reports unsupported-rate dry audio.
    float limiting_db = 0;
    float level_db = DEFAULT_LEVEL_DB;
    float freq_hz = DEFAULT_FREQ_HZ;
    float delay_us = DEFAULT_DELAY_US;
    float preamp_db = 0;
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
};

class CrossfeedGuiApp {
public:
    static CrossfeedGuiApp* instance;

    GtkWidget* window = nullptr;
    GtkWidget* header_bar = nullptr;
    GtkWidget* master_switch = nullptr;
    GtkWidget* enable_label = nullptr;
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

    GtkAdjustment* delay_adj = nullptr;
    GtkWidget* delay_scale = nullptr;
    GtkWidget* delay_spin = nullptr;

    GtkWidget* tuning_stack = nullptr;
    GtkWidget* workspace_switcher = nullptr;
    const CrossfeedPreset* hovered_preset = nullptr;
    GtkWidget* preset_desc_label = nullptr;
    GtkWidget* preset_combo = nullptr;
    GtkWidget* preset_state_badge = nullptr;
    GtkWidget* mode_badge_label = nullptr;
    GtkWidget* reset_button_ = nullptr;

    // Preset dirty/modified lineage tracking (GUI thread only).
    std::string base_preset_name_ = "Jan Meier";
    std::string active_user_preset_name_;
    FilterParams active_user_preset_params_;
    bool has_active_user_preset_ = false;

    // Status display widgets
    GtkWidget* status_dot_label = nullptr;
    GtkWidget* fallback_pill = nullptr;   // Unsupported-rate dry passthrough.
    GtkWidget* preset_val_label = nullptr;
    GtkWidget* backend_val_label = nullptr;
    GtkWidget* target_val_label = nullptr;
    GtkWidget* latency_val_label = nullptr;
    GtkWidget* status_restart_button_ = nullptr;
    GtkWidget* status_stop_button_ = nullptr;
    GtkApplication* g_app = nullptr;

    // Header menu and presets tracking
    GtkWidget* menu_button = nullptr;
    std::vector<std::pair<const CrossfeedPreset*, GtkWidget*>> preset_buttons;
    guint slider_ipc_timeout_id = 0;
    uint64_t param_edit_seq_ = 0; // Monotonic UI edit counter preventing stale poll snap-back.

    // Update workers are owned and joined at destruction.
    // alive_flag_ is true while this CrossfeedGuiApp is alive and set to false
    // at the start of ~CrossfeedGuiApp() so stale idle/bridge replies drop.
    std::thread update_check_thread_;
    std::thread upgrade_thread_;
    bool update_check_in_flight_ = false; // Main thread only.
    bool upgrade_in_flight_ = false;      // Main thread only.
    std::shared_ptr<std::atomic<bool>> alive_flag_ = std::make_shared<std::atomic<bool>>(true);
    time_t binary_mtime_ = 0;
    ino_t binary_inode_ = 0;
    int binary_check_counter_ = 0;
    bool update_banner_shown_ = false;
    GtkWidget* update_banner_ = nullptr;

    // Engine bridge: socket I/O and engine subprocess control run on one
    // worker; replies are marshalled back with an on-demand 20 ms drain timer.
    GuiBridge bridge_;
    bool poll_in_flight_ = false;         // Main thread only.
    bool engine_action_pending_ = false;  // Main thread only.
    bool first_refresh_ = true;           // Main thread only.
    GtkWidget* stopped_start_button_ = nullptr;

    // Tray Indicator (owned by GuiTray; menus below are the window's own).
    GuiTray tray_;
    GtkWidget* output_device_menu = nullptr;
    GtkWidget* apps_menu = nullptr;
    GtkWidget* autostart_check = nullptr;
    bool quit_keeps_engine = false;  // Set once when systemd owns the engine.

    ResponseGraph response_graph;
    CrossfeedDSP response_model; // GUI-owned; never shared with the engine.
    GtkWidget* response_caption = nullptr;
    GtkWidget* response_summary = nullptr;
    guint poll_timeout_id = 0;
    guint meters_poll_id = 0;       // Fast 40 ms meter poll; comparison card only.
    bool meters_in_flight_ = false; // Main thread only.
    bool meters_reset_pending_ = false;
    std::string last_meters_resp_;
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

    // Saved-preset library state (built and driven by src/ui/library.cpp).
    GtkWidget* library_combo = nullptr;
    GtkWidget* library_label = nullptr;
    GtkWidget* library_preview_label = nullptr;
    GtkWidget* library_load_button = nullptr;
    GtkWidget* library_save_button = nullptr;
    GtkWidget* library_more_button = nullptr;
    GtkWidget* library_more_menu = nullptr;
    std::vector<GtkWidget*> library_selection_actions;
    std::vector<UserPreset> user_presets;
    std::string library_error;

    // ---- gui.cpp: lifecycle, bridge, engine control, updates -------------
    explicit CrossfeedGuiApp(bool preview = false);
    ~CrossfeedGuiApp();

    static std::string get_self_executable_path();
    void bridge_post(std::function<std::string()> work, std::function<void(const std::string&)> reply) {
        bridge_.post(alive_flag_, std::move(work), std::move(reply));
    }
    void bridge_stop() { bridge_.stop(); }
    void set_engine_action_pending(bool pending);
    static void parse_engine_state(const std::string& resp, GuiEngineState& out_state);
    static std::string format_friendly_sink_name(const std::string& raw);
    static std::string safe_release_url(const std::string& candidate);
    void restart_after_upgrade();
    void start_engine();
    void stop_engine(bool wait_for_exit = true);
    void restart_engine();
    void schedule_param_sync();
    void send_current_params_to_engine();
    static gboolean on_slider_debounce_timeout(gpointer user_data);
    void update_preset_and_subtitle();
    void apply_params(bool enabled, float level_db, float freq_hz, float delay_us);
    void reset_to_defaults();
    void toggle_enabled();
    void update_ui();
    void refresh_from_engine();
    static gboolean on_poll_timer(gpointer user_data);
    static gboolean on_switch_state_set(GtkSwitch* sw, gboolean state, gpointer user_data);
    static void on_switch_changed(GObject* object, GParamSpec* spec, gpointer user_data);
    void apply_current_ui_params(bool en);
    static void on_any_slider_changed(GtkAdjustment* adj, gpointer user_data);
    static void on_preset_button_clicked(GtkWidget* button, gpointer user_data);
    static void on_preset_combo_changed(GtkComboBox* combo, gpointer user_data);
    static void on_reset_defaults_clicked(GtkWidget* widget, gpointer user_data);
    void run_gui_upgrade();
    static void on_check_updates_clicked(GtkWidget* widget, gpointer user_data);
    static void on_about_clicked(GtkWidget* widget, gpointer user_data);
    static void on_start_engine_clicked(GtkWidget* button, gpointer user_data);
    static void on_restart_engine_clicked(GtkWidget* button, gpointer user_data);
    static void on_stop_engine_clicked(GtkWidget* button, gpointer user_data);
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

    // ---- src/ui/window.cpp: window, header, menus, tray, controls --------
    void build_ui(GtkApplication* app_param = nullptr);
    static void add_class(GtkWidget* widget, const char* name);
    static void remove_class(GtkWidget* widget, const char* name);
    static GtkWidget* make_label(const char* text, const char* style = nullptr);
    static GtkWidget* make_pill(const char* text, const char* style = "cf-pill");
    static GtkWidget* make_card();
    static void install_style();
    static std::string format_step(double val, int digits);
    static GtkWidget* responsive_grid(int max_columns = 2);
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

    // ---- src/ui/listening.cpp: A/B audition, meters, preferences ---------
    static bool load_gui_bool(const char* key);
    static bool save_gui_bool(const char* key, bool value);
    static bool load_comparison_preference();
    static bool save_comparison_preference(bool visible);
    static double gain_db(float gain);
    FilterParams current_sound() const;
    void show_listening_error(const std::string& error);
    bool listening_command(const std::string& command);
    GtkWidget* listening_button(const char* label, const char* command);
    void apply_meters(const std::string& resp);
    void start_meters_poll();
    void stop_meters_poll();
    void update_listening();
    GtkWidget* build_listening();

    // ---- src/ui/library.cpp: saved user presets ---------------------------
    void update_library_preview();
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
    void update_response_summary();
    void update_response();
};

} // namespace crossfeed
