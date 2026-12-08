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
    GtkWidget* menu() const { return menu_; }

    // Creates the indicator and menu. Main thread only; call once, not in
    // preview mode.
    void build();

    // Status refresh from the GUI thread; each is a no-op before build().
    void apply_stopped();
    void apply_running(const GuiEngineState& state);
    void set_action_pending(bool pending);

    // Presents the main window while preserving opt-in card visibility.
    void show_window();

    // First run only: notify that closing the window keeps audio playing.
    void maybe_notify();

private:
    static void on_show_window(GtkWidget* item, gpointer user_data);
    static void on_toggle(GtkWidget* item, gpointer user_data);
    static void on_engine_action(GtkWidget* item, gpointer user_data);

    CrossfeedGuiApp& app_;
    AppIndicator* indicator_ = nullptr;
    GtkWidget* menu_ = nullptr;
    GtkWidget* status_item_ = nullptr;
    GtkWidget* toggle_item_ = nullptr;
    GtkWidget* engine_item_ = nullptr;
    bool action_pending_ = false;
    bool notice_done_ = false; // Main thread only.
};

} // namespace crossfeed
