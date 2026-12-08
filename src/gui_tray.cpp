#include "gui_tray.hpp"
#include "gui_app.hpp"
#include "config.hpp"
#include <iomanip>
#include <locale>
#include <sstream>

namespace crossfeed {

GuiTray::GuiTray(CrossfeedGuiApp& app) : app_(app) {}

GuiTray::~GuiTray() {
    if (indicator_) {
        g_object_unref(indicator_);
        indicator_ = nullptr;
    } else if (menu_) {
        g_object_ref_sink(menu_);
        gtk_widget_destroy(menu_);
        g_object_unref(menu_);
    }
    menu_ = nullptr;
}

void GuiTray::build() {
    if (indicator_) return;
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

    gtk_menu_shell_append(GTK_MENU_SHELL(menu_), gtk_separator_menu_item_new());

    GtkWidget* item_show = gtk_menu_item_new_with_label("Show Window");
    g_signal_connect(item_show, "activate", G_CALLBACK(on_show_window), this);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu_), item_show);

    toggle_item_ = gtk_menu_item_new_with_label("Toggle Bypass");
    g_signal_connect(toggle_item_, "activate", G_CALLBACK(on_toggle), this);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu_), toggle_item_);

    // Presets submenu
    GtkWidget* item_presets = gtk_menu_item_new_with_label("Presets");
    GtkWidget* presets_menu = gtk_menu_new();
    gtk_menu_item_set_submenu(GTK_MENU_ITEM(item_presets), presets_menu);

    for (const auto& preset : g_presets) {
        std::ostringstream ss;
        ss.imbue(std::locale::classic());
        ss << preset.name << " (" << std::fixed << std::setprecision(0) << preset.freq_hz << " Hz, "
           << std::setprecision(1) << preset.level_db << " dB";
        if (preset.delay_us > 0.5f) {
            ss << ", +" << std::setprecision(0) << preset.delay_us << " µs";
        }
        ss << ")";
        GtkWidget* it = gtk_menu_item_new_with_label(ss.str().c_str());
        g_object_set_data(G_OBJECT(it), "cf-app", &app_);
        g_signal_connect(it, "activate", G_CALLBACK(CrossfeedGuiApp::on_preset_button_clicked),
                         const_cast<CrossfeedPreset*>(&preset));
        gtk_menu_shell_append(GTK_MENU_SHELL(presets_menu), it);
    }

    gtk_menu_shell_append(GTK_MENU_SHELL(menu_), item_presets);

    GtkWidget* item_updates = gtk_menu_item_new_with_label("Check for Updates...");
    g_signal_connect(item_updates, "activate", G_CALLBACK(CrossfeedGuiApp::on_check_updates_clicked), &app_);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu_), item_updates);

    gtk_menu_shell_append(GTK_MENU_SHELL(menu_), gtk_separator_menu_item_new());

    engine_item_ = gtk_menu_item_new_with_label("Stop Engine");
    g_signal_connect(engine_item_, "activate", G_CALLBACK(on_engine_action), this);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu_), engine_item_);

    gtk_menu_shell_append(GTK_MENU_SHELL(menu_), gtk_separator_menu_item_new());

    GtkWidget* item_quit = gtk_menu_item_new_with_label("Quit Crossfeed");
    g_signal_connect(item_quit, "activate", G_CALLBACK(CrossfeedGuiApp::on_app_quit), &app_);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu_), item_quit);

    gtk_widget_show_all(menu_);
    app_indicator_set_menu(indicator_, GTK_MENU(menu_));
}

void GuiTray::set_action_pending(bool pending) {
    action_pending_ = pending;
    if (engine_item_) {
        gtk_widget_set_sensitive(engine_item_, !pending);
        if (pending) {
            gtk_menu_item_set_label(GTK_MENU_ITEM(engine_item_),
                                    app_.state.running ? "Stopping Engine…" : "Starting Engine…");
        }
    }
}

void GuiTray::apply_stopped() {
    if (indicator_) {
        app_indicator_set_icon_full(indicator_, "audio-volume-muted", "Crossfeed stopped");
    }
    if (status_item_) {
        gtk_menu_item_set_label(GTK_MENU_ITEM(status_item_), "Crossfeed: Stopped");
    }
    if (engine_item_ && !action_pending_) {
        gtk_widget_set_sensitive(engine_item_, TRUE);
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
        } else if (state.passthrough) {
            app_indicator_set_icon_full(indicator_, "audio-volume-muted", "Crossfeed passthrough (unsupported sample rate)");
        } else if (state.enabled) {
            app_indicator_set_icon_full(indicator_, "audio-headphones", "Crossfeed active");
        } else {
            app_indicator_set_icon_full(indicator_, "audio-volume-muted", "Crossfeed bypassed");
        }
    }
    if (status_item_) {
        std::ostringstream t_stat;
        t_stat.imbue(std::locale::classic());
        if (state.output_state == "waiting") {
            t_stat << "Crossfeed: Waiting for output";
        } else if (state.output_state == "reconnecting") {
            t_stat << "Crossfeed: Reconnecting output";
        } else if (state.passthrough) {
            t_stat << "Crossfeed: Passthrough (" << std::fixed << std::setprecision(1)
                   << (state.sample_rate / 1000.0) << " kHz unsupported)";
        } else {
            t_stat << "Crossfeed: " << (state.enabled ? "Active (" : "Bypassed (")
                   << std::fixed << std::setprecision(1) << state.level_db << " dB, "
                   << std::setprecision(0) << state.freq_hz << " Hz";
            if (state.delay_us > 0.5f) {
                t_stat << ", +" << std::setprecision(0) << state.delay_us << " µs";
            }
            t_stat << ")";
        }
        gtk_menu_item_set_label(GTK_MENU_ITEM(status_item_), t_stat.str().c_str());
    }
    if (engine_item_ && !action_pending_) {
        gtk_widget_set_sensitive(engine_item_, TRUE);
        gtk_menu_item_set_label(GTK_MENU_ITEM(engine_item_), "Stop Engine");
    }
    if (toggle_item_) {
        gtk_widget_set_sensitive(toggle_item_, TRUE);
        gtk_menu_item_set_label(GTK_MENU_ITEM(toggle_item_), state.enabled ? "Bypass Filter" : "Enable Filter");
    }
}

void GuiTray::maybe_notify() {
    if (app_.preview_mode || notice_done_ || !indicator_ || !app_.g_app) return;
    notice_done_ = true;
    if (CrossfeedGuiApp::load_gui_bool("tray_notice_shown")) return;
    GNotification* note = g_notification_new("Crossfeed is running in the tray");
    g_notification_set_body(note,
        "Closing the window hides it; your audio keeps playing. "
        "Quit from the tray menu when you are done listening.");
    g_notification_set_priority(note, G_NOTIFICATION_PRIORITY_LOW);
    g_application_send_notification(G_APPLICATION(app_.g_app), "crossfeed-tray-hint", note);
    g_object_unref(note);
    (void)CrossfeedGuiApp::save_gui_bool("tray_notice_shown", true);
}

void GuiTray::show_window() {
    if (app_.window) {
        gtk_widget_show_all(app_.window);
        gtk_window_present(GTK_WINDOW(app_.window));
        app_.refresh_from_engine();
    }
}

void GuiTray::on_show_window(GtkWidget* /*item*/, gpointer user_data) {
    static_cast<GuiTray*>(user_data)->show_window();
}

void GuiTray::on_toggle(GtkWidget* /*item*/, gpointer user_data) {
    static_cast<GuiTray*>(user_data)->app_.toggle_enabled();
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
