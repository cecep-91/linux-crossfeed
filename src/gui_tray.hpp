// Tray indicator controller: owns the AppIndicator, its menu, and the
// first-run notice. Menu actions forward to CrossfeedGuiApp; status updates
// arrive from update_ui via apply_stopped()/apply_running().
#pragma once

#include <gtk/gtk.h>
#include <libayatana-appindicator/app-indicator.h>

namespace crossfeed {

class CrossfeedGuiApp;
struct GuiEngineState;

class GuiTray {
public:
    explicit GuiTray(CrossfeedGuiApp& app);
    ~GuiTray();

    AppIndicator* indicator() const { return indicator_; }

    // Creates the indicator and menu. Main thread only; call once, not in
    // preview mode.
    void build();

    // Status refresh from the GUI thread; each is a no-op before build().
    void apply_stopped();
    void apply_running(const GuiEngineState& state);

    // First run only: notify that closing the window keeps audio playing.
    void maybe_notify();

private:
    static gboolean load_notice_shown();
    static bool save_notice_shown(bool shown);

    static void on_show_window(GtkWidget* item, gpointer user_data);
    static void on_toggle(GtkWidget* item, gpointer user_data);
    static void on_toggle_effects(GtkCheckMenuItem* item, gpointer user_data);
    static void on_engine_action(GtkWidget* item, gpointer user_data);

    CrossfeedGuiApp& app_;
    AppIndicator* indicator_ = nullptr;
    GtkWidget* menu_ = nullptr;
    GtkWidget* status_item_ = nullptr;
    GtkWidget* toggle_item_ = nullptr;
    GtkWidget* effects_item_ = nullptr;
    GtkWidget* engine_item_ = nullptr;
    bool notice_done_ = false; // Main thread only.
};

} // namespace crossfeed
