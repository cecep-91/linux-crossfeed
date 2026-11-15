#include "gui_tray.hpp"
#include "gui_app.hpp"
#include "config.hpp"
#include <iomanip>
#include <sstream>

namespace crossfeed {

GuiTray::GuiTray(CrossfeedGuiApp& app) : app_(app) {}

GuiTray::~GuiTray() {
    if (indicator_) g_object_unref(indicator_);
}

void GuiTray::build() {
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    indicator_ = app_indicator_new("pipewire-crossfeed", "audio-headphones", APP_INDICATOR_CATEGORY_APPLICATION_STATUS);
#pragma GCC diagnostic pop
    app_indicator_set_status(indicator_, APP_INDICATOR_STATUS_ACTIVE);
    app_indicator_set_title(indicator_, "Crossfeed");

    menu_ = gtk_menu_new();

    status_item_ = gtk_menu_item_new_with_label("Crossfeed: Initializing...");
    gtk_widget_set_sensitive(status_item_, FALSE);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu_), status_item_);

    GtkWidget* sep1 = gtk_separator_menu_item_new();
    gtk_menu_shell_append(GTK_MENU_SHELL(menu_), sep1);

    GtkWidget* item_show = gtk_menu_item_new_with_label("Show Window");
    g_signal_connect(item_show, "activate", G_CALLBACK(on_show_window), this);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu_), item_show);

    toggle_item_ = gtk_menu_item_new_with_label("Toggle Bypass");
    g_signal_connect(toggle_item_, "activate", G_CALLBACK(on_toggle), this);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu_), toggle_item_);

    effects_item_ = gtk_check_menu_item_new_with_label("All Spatial Effects");
    gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(effects_item_), TRUE);
    g_signal_connect(effects_item_, "toggled", G_CALLBACK(on_toggle_effects), this);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu_), effects_item_);

    // Presets submenu
    GtkWidget* item_presets = gtk_menu_item_new_with_label("Presets");
    GtkWidget* presets_menu = gtk_menu_new();
    gtk_menu_item_set_submenu(GTK_MENU_ITEM(item_presets), presets_menu);

    for (const auto& preset : g_presets) {
        std::ostringstream ss;
        ss << preset.name << " (" << std::fixed << std::setprecision(0) << preset.freq_hz << " Hz, "
           << std::setprecision(1) << preset.level_db << " dB, "
           << std::setprecision(0) << preset.delay_us << " µs)";
        GtkWidget* it = gtk_menu_item_new_with_label(ss.str().c_str());
        g_signal_connect(it, "activate", G_CALLBACK(CrossfeedGuiApp::on_preset_button_clicked), const_cast<CrossfeedPreset*>(&preset));
        gtk_menu_shell_append(GTK_MENU_SHELL(presets_menu), it);
    }

    gtk_menu_shell_append(GTK_MENU_SHELL(menu_), item_presets);

    GtkWidget* item_updates = gtk_menu_item_new_with_label("Check for Updates...");
    g_signal_connect(item_updates, "activate", G_CALLBACK(CrossfeedGuiApp::on_check_updates_clicked), &app_);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu_), item_updates);

    GtkWidget* sep2 = gtk_separator_menu_item_new();
    gtk_menu_shell_append(GTK_MENU_SHELL(menu_), sep2);

    engine_item_ = gtk_menu_item_new_with_label("Stop Engine");
    g_signal_connect(engine_item_, "activate", G_CALLBACK(on_engine_action), this);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu_), engine_item_);

    GtkWidget* sep3 = gtk_separator_menu_item_new();
    gtk_menu_shell_append(GTK_MENU_SHELL(menu_), sep3);

    GtkWidget* item_quit = gtk_menu_item_new_with_label("Quit Crossfeed");
    g_signal_connect(item_quit, "activate", G_CALLBACK(CrossfeedGuiApp::on_app_quit), &app_);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu_), item_quit);

    gtk_widget_show_all(menu_);
    app_indicator_set_menu(indicator_, GTK_MENU(menu_));
}

void GuiTray::apply_stopped() {
    if (indicator_) {
        app_indicator_set_icon_full(indicator_, "audio-volume-muted", "Crossfeed stopped");
    }
    if (status_item_) {
        gtk_menu_item_set_label(GTK_MENU_ITEM(status_item_), "Crossfeed: Stopped");
    }
    if (engine_item_) {
        gtk_menu_item_set_label(GTK_MENU_ITEM(engine_item_), "Start Engine");
    }
    if (toggle_item_) {
        gtk_widget_set_sensitive(toggle_item_, FALSE);
    }
}

void GuiTray::apply_running(const GuiEngineState& state) {
    if (indicator_) {
        if (state.output_state == "waiting" || state.output_state == "reconnecting") {
            app_indicator_set_icon_full(indicator_, "audio-volume-muted", "Crossfeed reconnecting output");
        } else if (state.enabled) {
            app_indicator_set_icon_full(indicator_, "audio-headphones", "Crossfeed active");
        } else {
            app_indicator_set_icon_full(indicator_, "audio-volume-muted", "Crossfeed bypassed");
        }
    }
    if (status_item_) {
        std::ostringstream t_stat;
        t_stat << "Crossfeed: " << (state.enabled ? "Active (" : "Bypassed (")
               << std::fixed << std::setprecision(1) << state.level_db << " dB, "
               << std::setprecision(0) << state.freq_hz << " Hz, "
               << (state.advanced_effects ? "All Effects)" : "Pure Crossfeed)");
        if (state.output_state == "waiting") t_stat.str("Crossfeed: Waiting for output");
        else if (state.output_state == "reconnecting") t_stat.str("Crossfeed: Reconnecting output");
        gtk_menu_item_set_label(GTK_MENU_ITEM(status_item_), t_stat.str().c_str());
    }
    if (engine_item_) {
        gtk_menu_item_set_label(GTK_MENU_ITEM(engine_item_), "Stop Engine");
    }
    if (toggle_item_) {
        gtk_widget_set_sensitive(toggle_item_, TRUE);
        gtk_menu_item_set_label(GTK_MENU_ITEM(toggle_item_), state.enabled ? "Bypass Filter" : "Enable Filter");
    }
    if (effects_item_) {
        gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(effects_item_), state.advanced_effects);
        gtk_widget_set_sensitive(effects_item_, state.enabled);
    }
}

void GuiTray::maybe_notify() {
    // First run only: tell the user audio keeps playing from the tray.
    if (app_.preview_mode || notice_done_ || !indicator_ || !app_.g_app) return;
    notice_done_ = true;
    if (load_notice_shown()) return;
    GNotification* note = g_notification_new("Crossfeed is running in the tray");
    g_notification_set_body(note,
        "Closing the window hides it; your audio keeps playing. "
        "Quit from the tray menu when you are done listening.");
    g_notification_set_priority(note, G_NOTIFICATION_PRIORITY_LOW);
    g_application_send_notification(G_APPLICATION(app_.g_app), "crossfeed-tray-hint", note);
    g_object_unref(note);
    // A failed preference save only means the hint may reappear next launch.
    (void)save_notice_shown(true);
}

gboolean GuiTray::load_notice_shown() {
    GKeyFile* file = g_key_file_new();
    g_key_file_load_from_file(file, (Config::get_config_dir() + "/gui.ini").c_str(), G_KEY_FILE_NONE, nullptr);
    const gboolean shown = g_key_file_get_boolean(file, "Interface", "tray_notice_shown", nullptr);
    g_key_file_unref(file);
    return shown;
}

bool GuiTray::save_notice_shown(bool shown) {
    if (g_mkdir_with_parents(Config::get_config_dir().c_str(), 0700) != 0) return false;
    const std::string path = Config::get_config_dir() + "/gui.ini";
    GKeyFile* file = g_key_file_new();
    g_key_file_load_from_file(file, path.c_str(), G_KEY_FILE_NONE, nullptr);
    g_key_file_set_boolean(file, "Interface", "tray_notice_shown", shown);
    const bool saved = g_key_file_save_to_file(file, path.c_str(), nullptr);
    g_key_file_unref(file);
    return saved;
}

void GuiTray::on_show_window(GtkWidget* /*item*/, gpointer user_data) {
    auto* tray = static_cast<GuiTray*>(user_data);
    CrossfeedGuiApp& app = tray->app_;
    if (app.window) {
        gtk_widget_show_all(app.window);
        gtk_window_present(GTK_WINDOW(app.window));
        app.refresh_from_engine();
    }
}

void GuiTray::on_toggle(GtkWidget* /*item*/, gpointer user_data) {
    static_cast<GuiTray*>(user_data)->app_.toggle_enabled();
}

void GuiTray::on_toggle_effects(GtkCheckMenuItem* item, gpointer user_data) {
    auto* tray = static_cast<GuiTray*>(user_data);
    CrossfeedGuiApp& app = tray->app_;
    if (app.suppress_events) return;
    const gboolean active = gtk_check_menu_item_get_active(item);
    app.state.advanced_effects = active;
    const bool en = app.master_switch ? gtk_switch_get_active(GTK_SWITCH(app.master_switch)) : app.state.enabled;
    app.apply_current_ui_params(en);
}

void GuiTray::on_engine_action(GtkWidget* /*item*/, gpointer user_data) {
    CrossfeedGuiApp& app = static_cast<GuiTray*>(user_data)->app_;
    if (app.state.running) {
        app.stop_engine();
    } else {
        app.start_engine();
    }
}

} // namespace crossfeed
