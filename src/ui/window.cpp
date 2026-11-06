// Window chrome and controls: header bar, application menu, preset shelf,
// studio tiles, status strip, stopped view and the tray indicator.
// Definitions for members declared in src/gui_app.hpp.
#include "../gui_app.hpp"

namespace crossfeed {

void CrossfeedGuiApp::add_class(GtkWidget* widget, const char* name) {
    gtk_style_context_add_class(gtk_widget_get_style_context(widget), name);
}

GtkWidget* CrossfeedGuiApp::make_label(const char* text, const char* style) {
    GtkWidget* label = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    gtk_label_set_line_wrap(GTK_LABEL(label), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(label), 60);
    if (style) add_class(label, style);
    return label;
}

GtkWidget* CrossfeedGuiApp::make_card() {
    GtkWidget* card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    add_class(card, "cf-card");
    return card;
}

void CrossfeedGuiApp::install_style() {
    // Keep native controls, fonts, titlebar buttons and desktop colors.
    // Scoped selectors avoid styling dialogs or unrelated GTK applications.
    static const char* css = R"CSS(
        .crossfeed-window { background-color: @theme_bg_color; }
        .crossfeed-window .cf-card {
            background-color: @theme_base_color;
            border: 1px solid alpha(@theme_fg_color, 0.10);
            border-radius: 18px;
            padding: 16px;
        }
        .crossfeed-window .cf-response {
            background-image: linear-gradient(135deg, alpha(@theme_selected_bg_color, 0.09), alpha(@theme_base_color, 0));
        }
        .crossfeed-window .cf-display { font-size: 2.3em; font-weight: 800; letter-spacing: -1px; }
        .crossfeed-window .cf-title { font-size: 1.25em; font-weight: bold; }
        .crossfeed-window .cf-heading { font-size: 0.95em; font-weight: bold; }
        .crossfeed-window .cf-eyebrow { font-size: 0.75em; font-weight: bold; letter-spacing: 1.2px; opacity: 0.7; }
        .crossfeed-window .cf-caption, .crossfeed-window .cf-summary { font-size: 0.85em; }
        .crossfeed-window .cf-summary { font-family: monospace; opacity: 0.8; }
        .crossfeed-window .cf-pill {
            border-radius: 18px; padding: 7px 12px;
            background-color: alpha(@theme_selected_bg_color, 0.14);
            font-size: 0.85em; font-weight: bold;
        }
        .crossfeed-window .cf-navigation { padding: 4px; border-radius: 24px; background: alpha(@theme_fg_color, 0.06); }
        .crossfeed-window .cf-navigation button {
            background: transparent; border: 1px solid transparent; box-shadow: none;
            min-width: 0; min-height: 0; border-radius: 20px; padding: 8px 11px; color: @theme_fg_color;
            transition: background-color 180ms ease;
        }
        .crossfeed-window .cf-navigation button:hover { background: alpha(@theme_selected_bg_color, 0.12); }
        .crossfeed-window .cf-navigation button:checked {
            background: @theme_base_color; border-color: alpha(@theme_fg_color, 0.12);
            box-shadow: 0 2px 4px alpha(black, 0.10); font-weight: bold;
        }
        .crossfeed-window .cf-presets button {
            padding: 16px; border-radius: 12px; color: @theme_fg_color;
            background: alpha(@theme_fg_color, 0.025); border: 1px solid alpha(@theme_fg_color, 0.12);
            box-shadow: none; transition: background-color 150ms ease, border-color 150ms ease;
        }
        .crossfeed-window .cf-presets button:hover, .crossfeed-window .cf-presets button:focus {
            background: alpha(#00d2ff, 0.08); border: 1.5px dashed #00d2ff;
        }
        .crossfeed-window .cf-presets button.cf-selected {
            background: alpha(@theme_selected_bg_color, 0.20); border: 2px solid @theme_selected_bg_color;
            box-shadow: inset 4px 0 @theme_selected_bg_color;
        }
        .crossfeed-window .cf-presets button.cf-selected:hover, .crossfeed-window .cf-presets button.cf-selected:focus {
            background: alpha(@theme_selected_bg_color, 0.25); border: 2px solid @theme_selected_bg_color;
            box-shadow: inset 4px 0 @theme_selected_bg_color;
        }
        .crossfeed-window .cf-reset { border-radius: 50%; padding: 10px; }
        .crossfeed-window .cf-tile {
            background: alpha(@theme_fg_color, 0.025);
            border: 1px solid alpha(@theme_fg_color, 0.08);
            border-radius: 12px; padding: 14px;
            transition: background-color 150ms ease, border-color 150ms ease;
        }
        .crossfeed-window .cf-tile:hover { border-color: alpha(@theme_selected_bg_color, 0.6); background: alpha(@theme_selected_bg_color, 0.04); }
        .crossfeed-window .cf-tile-title { font-size: 0.9em; font-weight: bold; }
        .crossfeed-window .cf-tile-badge { font-size: 0.8em; opacity: 0.65; }
        .crossfeed-window .cf-control-hint { font-size: 0.85em; opacity: 0.65; }
        .crossfeed-window .cf-step-btn {
            min-width: 24px; min-height: 28px; padding: 2px 5px;
            border-radius: 50%; font-size: 1.2em;
            background: alpha(@theme_fg_color, 0.04); border: 1px solid alpha(@theme_fg_color, 0.12);
            color: @theme_fg_color; box-shadow: none;
        }
        .crossfeed-window .cf-step-btn:hover { background: alpha(@theme_selected_bg_color, 0.20); border-color: @theme_selected_bg_color; }
        .crossfeed-window .cf-tile-spin {
            min-width: 48px; font-size: 1.45em; font-weight: bold;
            border-radius: 8px; background: transparent; border: 1px solid transparent;
            padding: 4px; color: @theme_fg_color; box-shadow: none;
        }
        .crossfeed-window .cf-tile-spin:focus { border-color: @theme_selected_bg_color; background: alpha(@theme_selected_bg_color, 0.08); }
        .crossfeed-window .cf-tile-hero .cf-tile-spin { font-size: 1.9em; }
        .crossfeed-window .cf-tile-spin button {
            min-width: 0; min-height: 0; padding: 0; margin: 0; border: none;
            background: transparent; box-shadow: none; opacity: 0; color: transparent;
            font-size: 0; -gtk-icon-source: none;
        }
        .crossfeed-window .cf-tile-scale { margin: 6px 0; }
        .crossfeed-window .cf-tile-scale trough { min-height: 5px; border-radius: 4px; background: alpha(@theme_fg_color, 0.12); }
        .crossfeed-window .cf-tile-scale highlight { min-height: 5px; border-radius: 4px; background: @theme_selected_bg_color; }
        .crossfeed-window .cf-tile-scale slider {
            min-width: 16px; min-height: 16px; margin: -6px 0; border-radius: 50%;
            background: @theme_base_color; border: 2px solid @theme_selected_bg_color;
            box-shadow: 0 1px 3px alpha(black, 0.18);
        }
        .crossfeed-window .cf-voicing-card {
            background: alpha(@theme_fg_color, 0.025);
            border: 1px solid alpha(@theme_fg_color, 0.08);
            border-radius: 14px;
            padding: 12px 14px;
            margin: 4px 0 8px 0;
        }
        .crossfeed-window .cf-voicing-tile {
            background: alpha(@theme_fg_color, 0.02);
            border: 1px solid alpha(@theme_fg_color, 0.08);
            border-radius: 10px;
            padding: 10px 12px;
            transition: all 150ms ease;
        }
        .crossfeed-window .cf-voicing-tile:hover {
            border-color: alpha(@theme_selected_bg_color, 0.5);
            background: alpha(@theme_selected_bg_color, 0.04);
        }
        .crossfeed-window .cf-voicing-badge {
            font-size: 0.72em;
            font-weight: bold;
            padding: 2px 8px;
            border-radius: 10px;
            background: alpha(@theme_selected_bg_color, 0.15);
            color: @theme_selected_bg_color;
        }
        .crossfeed-window .cf-guide-card {
            background: alpha(@theme_fg_color, 0.02);
            border: 1px solid alpha(@theme_fg_color, 0.07);
            border-radius: 12px;
            padding: 12px 14px;
            margin-top: 6px;
        }
        .crossfeed-window .cf-guide-row {
            margin: 3px 0;
            font-size: 0.85em;
            opacity: 0.85;
        }
    )CSS";
    GtkCssProvider* provider = gtk_css_provider_new();
    gtk_css_provider_load_from_data(provider, css, -1, nullptr);
    gtk_style_context_add_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(provider), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(provider);
}

std::string CrossfeedGuiApp::format_step(double val, int digits) {
    std::ostringstream ss;
    if (digits == 0) {
        ss << static_cast<long>(std::round(val));
    } else {
        ss << std::fixed << std::setprecision(digits) << val;
    }
    return ss.str();
}

GtkWidget* CrossfeedGuiApp::responsive_grid() {
    GtkWidget* flow = gtk_flow_box_new();
    gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(flow), GTK_SELECTION_NONE);
    gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(flow), TRUE);
    gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(flow), 1);
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(flow), 2);
    gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(flow), 16);
    gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(flow), 10);
    return flow;
}

gboolean CrossfeedGuiApp::on_slider_scroll_event(GtkWidget* /*widget*/, GdkEventScroll* event, gpointer user_data) {
    GtkScrolledWindow* scrolled = GTK_SCROLLED_WINDOW(user_data);
    if (!scrolled) return GDK_EVENT_STOP;

    GtkAdjustment* vadj = gtk_scrolled_window_get_vadjustment(scrolled);
    if (!vadj) return GDK_EVENT_STOP;

    double step = gtk_adjustment_get_step_increment(vadj);
    if (step <= 1.0) step = 28.0;

    double delta = 0.0;
    if (event->direction == GDK_SCROLL_UP) {
        delta = -step * 2.5;
    } else if (event->direction == GDK_SCROLL_DOWN) {
        delta = step * 2.5;
    } else if (event->direction == GDK_SCROLL_SMOOTH) {
        double dx = 0.0, dy = 0.0;
        gdk_event_get_scroll_deltas(reinterpret_cast<GdkEvent*>(event), &dx, &dy);
        delta = dy * step * 2.5;
    }

    if (delta != 0.0) {
        double val = gtk_adjustment_get_value(vadj) + delta;
        double lower = gtk_adjustment_get_lower(vadj);
        double page_size = gtk_adjustment_get_page_size(vadj);
        double upper = gtk_adjustment_get_upper(vadj) - page_size;
        if (upper < lower) upper = lower;
        if (val < lower) val = lower;
        if (val > upper) val = upper;
        gtk_adjustment_set_value(vadj, val);
    }

    return GDK_EVENT_STOP;
}

void CrossfeedGuiApp::protect_from_accidental_scroll(GtkWidget* widget, GtkWidget* scrolled_win) {
    if (!widget || !scrolled_win) return;
    gtk_widget_add_events(widget, GDK_SCROLL_MASK | GDK_SMOOTH_SCROLL_MASK);
    g_signal_connect(widget, "scroll-event", G_CALLBACK(on_slider_scroll_event), scrolled_win);
}

gboolean CrossfeedGuiApp::on_scale_button_press(GtkWidget* widget, GdkEventButton* event, gpointer user_data) {
    if (event->type == GDK_2BUTTON_PRESS) {
        auto* adj = GTK_ADJUSTMENT(user_data);
        auto* p_def = static_cast<float*>(g_object_get_data(G_OBJECT(widget), "crossfeed_default_val"));
        if (p_def && adj) {
            gtk_adjustment_set_value(adj, *p_def);
            return GDK_EVENT_STOP;
        }
    }
    return GDK_EVENT_PROPAGATE;
}

void CrossfeedGuiApp::setup_scale_double_click_reset(GtkWidget* scale, GtkAdjustment* adj, float default_val) {
    if (!scale || !adj) return;
    g_object_set_data_full(G_OBJECT(scale), "crossfeed_default_val", new float(default_val), [](gpointer p) {
        delete static_cast<float*>(p);
    });
    gtk_widget_add_events(scale, GDK_BUTTON_PRESS_MASK);
    g_signal_connect(scale, "button-press-event", G_CALLBACK(on_scale_button_press), adj);
}

void CrossfeedGuiApp::on_output_menu_auto_activate(GtkMenuItem*, gpointer data) {
    auto* app = static_cast<CrossfeedGuiApp*>(data);
    app->bridge_post([] {
        std::string r;
        IpcClient::send_command(Config::get_socket_path(), "TARGET auto", r);
        return r;
    }, [app](const std::string&) { app->refresh_from_engine(); });
}

void CrossfeedGuiApp::on_output_menu_device_activate(GtkMenuItem* item, gpointer data) {
    auto* app = static_cast<CrossfeedGuiApp*>(data);
    auto* name = static_cast<std::string*>(g_object_get_data(G_OBJECT(item), "target_sink_name"));
    if (name) {
        const std::string target = *name;
        app->bridge_post([target] {
            std::string r;
            IpcClient::send_command(Config::get_socket_path(), "TARGET " + target, r);
            return r;
        }, [app](const std::string&) { app->refresh_from_engine(); });
    }
}

void CrossfeedGuiApp::on_output_menu_select(GtkMenuItem*, gpointer data) {
    auto* app = static_cast<CrossfeedGuiApp*>(data);
    app->populate_output_menu();
}

void CrossfeedGuiApp::populate_output_menu() {
    if (!output_device_menu) return;
    GList* children = gtk_container_get_children(GTK_CONTAINER(output_device_menu));
    for (GList* l = children; l != nullptr; l = l->next) {
        gtk_widget_destroy(GTK_WIDGET(l->data));
    }
    g_list_free(children);

    if (preview_mode) {
        GtkWidget* it = gtk_menu_item_new_with_label("Auto (Preview Mode)");
        gtk_widget_set_sensitive(it, FALSE);
        gtk_menu_shell_append(GTK_MENU_SHELL(output_device_menu), it);
        gtk_widget_show_all(output_device_menu);
        return;
    }

    std::string resp;
    std::vector<std::string> sink_names;
    if (IpcClient::send_command(Config::get_socket_path(), "SINKS", resp)) {
        protocol::Json sinks;
        if (protocol::parse(resp, sinks) && sinks.type == protocol::Json::Type::Object) {
            if (const protocol::Json* list = sinks.find("sinks"); list && list->type == protocol::Json::Type::Array) {
                for (const auto& entry : list->array) {
                    const std::string name = entry.text("name", "");
                    if (!name.empty()) sink_names.push_back(name);
                }
            }
        }
    }

    std::string auto_label = (state.requested_target == "auto") ? "✓ Auto" : "Auto";
    GtkWidget* it_auto = gtk_menu_item_new_with_label(auto_label.c_str());
    gtk_widget_set_tooltip_text(it_auto, "Automatically follows output changes and returns to a reconnected DAC.");
    g_signal_connect(it_auto, "activate", G_CALLBACK(on_output_menu_auto_activate), this);
    gtk_menu_shell_append(GTK_MENU_SHELL(output_device_menu), it_auto);

    if (!sink_names.empty()) {
        gtk_menu_shell_append(GTK_MENU_SHELL(output_device_menu), gtk_separator_menu_item_new());
        for (const auto& s : sink_names) {
            std::string label = format_friendly_sink_name(s);
            if (s == state.requested_target) {
                label = "✓ " + label;
            } else {
                label = "    " + label;
            }
            GtkWidget* it = gtk_menu_item_new_with_label(label.c_str());
            auto* p_name = new std::string(s);
            g_object_set_data_full(G_OBJECT(it), "target_sink_name", p_name, [](gpointer p) {
                delete static_cast<std::string*>(p);
            });
            g_signal_connect(it, "activate", G_CALLBACK(on_output_menu_device_activate), this);
            gtk_menu_shell_append(GTK_MENU_SHELL(output_device_menu), it);
        }
    }
    gtk_widget_show_all(output_device_menu);
}

void CrossfeedGuiApp::populate_apps_menu() {
    if (!apps_menu) return;
    GList* children = gtk_container_get_children(GTK_CONTAINER(apps_menu));
    for (GList* l = children; l != nullptr; l = l->next) gtk_widget_destroy(GTK_WIDGET(l->data));
    g_list_free(children);
    if (preview_mode) {
        GtkWidget* it = gtk_menu_item_new_with_label("Applications (Preview Mode)");
        gtk_widget_set_sensitive(it, FALSE);
        gtk_menu_shell_append(GTK_MENU_SHELL(apps_menu), it);
        gtk_widget_show_all(apps_menu);
        return;
    }
    std::string resp;
    bridge_post([] {
        std::string r;
        IpcClient::send_command(Config::get_socket_path(), "APPS", r);
        return r;
    }, [this](const std::string& response) {
        protocol::Json doc;
        if (!protocol::parse(response, doc) || doc.type != protocol::Json::Type::Object) return;
        const protocol::Json* apps = doc.find("apps");
        if (!apps || apps->type != protocol::Json::Type::Array) return;
        GList* children = gtk_container_get_children(GTK_CONTAINER(apps_menu));
        for (GList* l = children; l != nullptr; l = l->next) gtk_widget_destroy(GTK_WIDGET(l->data));
        g_list_free(children);

        // 1. Whole system status header
        GtkWidget* sys_hdr = gtk_menu_item_new_with_label("✓ Whole System Audio: Filtered by Default");
        gtk_widget_set_sensitive(sys_hdr, FALSE);
        gtk_widget_set_tooltip_text(sys_hdr,
            "Crossfeed is the system default audio sink. All application audio streams route\n"
            "through crossfeed automatically unless explicitly unchecked below.");
        gtk_menu_shell_append(GTK_MENU_SHELL(apps_menu), sys_hdr);

        // 2. Action to process all apps
        GtkWidget* reset_all = gtk_menu_item_new_with_label("Route All Streams (Whole System)");
        g_signal_connect(reset_all, "activate", G_CALLBACK(+[](GtkMenuItem*, gpointer data) {
            auto* app = static_cast<CrossfeedGuiApp*>(data);
            app->bridge_post([] {
                std::string r;
                if (IpcClient::send_command(Config::get_socket_path(), "APPS", r)) {
                    protocol::Json d;
                    if (protocol::parse(r, d)) {
                        if (const auto* arr = d.find("apps")) {
                            for (const auto& a : arr->array) {
                                if (a.flag("excluded", false)) {
                                    std::string dummy;
                                    IpcClient::send_command(Config::get_socket_path(), "INCLUDE " + a.text("name"), dummy);
                                }
                            }
                        }
                    }
                }
                return r;
            }, [app](const std::string&) { app->populate_apps_menu(); });
        }), this);
        gtk_menu_shell_append(GTK_MENU_SHELL(apps_menu), reset_all);

        gtk_menu_shell_append(GTK_MENU_SHELL(apps_menu), gtk_separator_menu_item_new());

        bool any = false;
        for (const auto& entry : apps->array) {
            const std::string name = entry.text("name", "");
            if (name.empty()) continue;
            any = true;
            const bool excluded = entry.flag("excluded", false);
            GtkWidget* item = gtk_check_menu_item_new_with_label(name.c_str());
            gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(item), !excluded);
            gtk_widget_set_tooltip_text(item, excluded
                ? "Excluded: this app plays directly without crossfeed."
                : "Processed: this app plays through crossfeed (default).");
            auto* name_copy = new std::string(name);
            g_object_set_data_full(G_OBJECT(item), "app_name", name_copy, [](gpointer p) {
                delete static_cast<std::string*>(p);
            });
            g_signal_connect(item, "toggled", G_CALLBACK(+[](GtkCheckMenuItem* item, gpointer data) {
                auto* app = static_cast<CrossfeedGuiApp*>(data);
                if (app->suppress_events) return;
                auto* name = static_cast<std::string*>(g_object_get_data(G_OBJECT(item), "app_name"));
                if (!name) return;
                // Checked = processed (include); unchecked = excluded.
                const std::string command = gtk_check_menu_item_get_active(item)
                    ? "INCLUDE " + *name : "EXCLUDE " + *name;
                app->bridge_post([command] {
                    std::string r;
                    IpcClient::send_command(Config::get_socket_path(), command, r);
                    return r;
                }, nullptr);
            }), this);
            gtk_menu_shell_append(GTK_MENU_SHELL(apps_menu), item);
        }
        if (!any) {
            GtkWidget* it = gtk_menu_item_new_with_label("No active playback streams detected");
            gtk_widget_set_sensitive(it, FALSE);
            gtk_menu_shell_append(GTK_MENU_SHELL(apps_menu), it);
        }
        gtk_widget_show_all(apps_menu);
    });
    GtkWidget* loading = gtk_menu_item_new_with_label("Loading…");
    gtk_widget_set_sensitive(loading, FALSE);
    gtk_menu_shell_append(GTK_MENU_SHELL(apps_menu), loading);
    gtk_widget_show_all(apps_menu);
}

gboolean CrossfeedGuiApp::on_window_delete(GtkWidget* widget, GdkEvent* /*event*/, gpointer data) {
    auto* app = static_cast<CrossfeedGuiApp*>(data);
    if (app->preview_mode) { on_app_quit(nullptr, app); return TRUE; }
    // HIDE TO SYSTEM TRAY on window close! Do not exit!
    gtk_widget_hide(widget);
    return TRUE;
}

gboolean CrossfeedGuiApp::on_window_key_press(GtkWidget* /*widget*/, GdkEventKey* event, gpointer user_data) {
    auto* app = static_cast<CrossfeedGuiApp*>(user_data);
    if (!app) return GDK_EVENT_PROPAGATE;

    GtkWidget* focus = gtk_window_get_focus(GTK_WINDOW(app->window));

    guint state = event->state & gtk_accelerator_get_default_mod_mask();

    // Escape: Hide to tray
    if (event->keyval == GDK_KEY_Escape && state == 0) {
        if (app->preview_mode) on_app_quit(nullptr, app);
        else gtk_widget_hide(app->window);
        return GDK_EVENT_STOP;
    }

    // Ctrl+W: Hide to tray
    if ((event->keyval == GDK_KEY_w || event->keyval == GDK_KEY_W) && (state & GDK_CONTROL_MASK)) {
        if (app->preview_mode) on_app_quit(nullptr, app);
        else gtk_widget_hide(app->window);
        return GDK_EVENT_STOP;
    }

    // Ctrl+Q: Quit application
    if ((event->keyval == GDK_KEY_q || event->keyval == GDK_KEY_Q) && (state & GDK_CONTROL_MASK)) {
        on_app_quit(nullptr, app);
        return GDK_EVENT_STOP;
    }

    // Ctrl+R: Reset to defaults
    if ((event->keyval == GDK_KEY_r || event->keyval == GDK_KEY_R) && (state & GDK_CONTROL_MASK)) {
        app->reset_to_defaults();
        return GDK_EVENT_STOP;
    }

    // Space or Ctrl+B: Toggle bypass (instant A/B testing)
    if (((event->keyval == GDK_KEY_b || event->keyval == GDK_KEY_B) && (state & GDK_CONTROL_MASK)) ||
        (event->keyval == GDK_KEY_space && state == 0 && !focus)) {
        app->toggle_enabled();
        return GDK_EVENT_STOP;
    }

    // Ctrl+1 .. Ctrl+N: select factory presets. The range follows the preset
    // table so the shortcut list can never drift from the About dialog.
    constexpr size_t preset_count = sizeof(g_presets) / sizeof(g_presets[0]);
    if ((state & GDK_CONTROL_MASK) && event->keyval >= GDK_KEY_1 && event->keyval < GDK_KEY_1 + preset_count) {
        size_t idx = event->keyval - GDK_KEY_1;
        const auto& p = g_presets[idx];
        bool en = app->master_switch ? gtk_switch_get_active(GTK_SWITCH(app->master_switch)) : app->state.enabled;
        app->apply_params(en, p.level_db, p.freq_hz, p.delay_us, p.phase_apf_hz, p.center_trim_db, p.shadow_hz, true);
        return GDK_EVENT_STOP;
    }

    return GDK_EVENT_PROPAGATE;
}

void CrossfeedGuiApp::build_tray() {
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    indicator = app_indicator_new("pipewire-crossfeed", "audio-headphones", APP_INDICATOR_CATEGORY_APPLICATION_STATUS);
#pragma GCC diagnostic pop
    app_indicator_set_status(indicator, APP_INDICATOR_STATUS_ACTIVE);
    app_indicator_set_title(indicator, "Crossfeed");

    tray_menu = gtk_menu_new();

    tray_status_item = gtk_menu_item_new_with_label("Crossfeed: Initializing...");
    gtk_widget_set_sensitive(tray_status_item, FALSE);
    gtk_menu_shell_append(GTK_MENU_SHELL(tray_menu), tray_status_item);

    GtkWidget* sep1 = gtk_separator_menu_item_new();
    gtk_menu_shell_append(GTK_MENU_SHELL(tray_menu), sep1);

    GtkWidget* item_show = gtk_menu_item_new_with_label("Show Window");
    g_signal_connect(item_show, "activate", G_CALLBACK(on_tray_show_window), this);
    gtk_menu_shell_append(GTK_MENU_SHELL(tray_menu), item_show);

    tray_toggle_item = gtk_menu_item_new_with_label("Toggle Bypass");
    g_signal_connect(tray_toggle_item, "activate", G_CALLBACK(on_tray_toggle), this);
    gtk_menu_shell_append(GTK_MENU_SHELL(tray_menu), tray_toggle_item);

    tray_effects_item = gtk_check_menu_item_new_with_label("All Spatial Effects");
    gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(tray_effects_item), TRUE);
    g_signal_connect(tray_effects_item, "toggled", G_CALLBACK(on_tray_toggle_effects), this);
    gtk_menu_shell_append(GTK_MENU_SHELL(tray_menu), tray_effects_item);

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
        g_signal_connect(it, "activate", G_CALLBACK(on_preset_button_clicked), const_cast<CrossfeedPreset*>(&preset));
        gtk_menu_shell_append(GTK_MENU_SHELL(presets_menu), it);
    }

    gtk_menu_shell_append(GTK_MENU_SHELL(tray_menu), item_presets);

    GtkWidget* item_updates = gtk_menu_item_new_with_label("Check for Updates...");
    g_signal_connect(item_updates, "activate", G_CALLBACK(on_check_updates_clicked), this);
    gtk_menu_shell_append(GTK_MENU_SHELL(tray_menu), item_updates);

    GtkWidget* sep2 = gtk_separator_menu_item_new();
    gtk_menu_shell_append(GTK_MENU_SHELL(tray_menu), sep2);

    tray_engine_item = gtk_menu_item_new_with_label("Stop Engine");
    g_signal_connect(tray_engine_item, "activate", G_CALLBACK(on_tray_engine_action), this);
    gtk_menu_shell_append(GTK_MENU_SHELL(tray_menu), tray_engine_item);

    GtkWidget* sep3 = gtk_separator_menu_item_new();
    gtk_menu_shell_append(GTK_MENU_SHELL(tray_menu), sep3);

    GtkWidget* item_quit = gtk_menu_item_new_with_label("Quit Crossfeed");
    g_signal_connect(item_quit, "activate", G_CALLBACK(on_app_quit), this);
    gtk_menu_shell_append(GTK_MENU_SHELL(tray_menu), item_quit);

    gtk_widget_show_all(tray_menu);
    app_indicator_set_menu(indicator, GTK_MENU(tray_menu));
}

GtkWidget* CrossfeedGuiApp::add_studio_tile(const char* title, const char* description, const char* unit,
                                            double initial, double lower, double upper, double step, int digits,
                                            GtkAdjustment*& adj, GtkWidget*& scale, GtkWidget*& spin, bool hero) {
    GtkWidget* tile = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    add_class(tile, "cf-tile");
    if (hero) add_class(tile, "cf-tile-hero");

    // 1. Header: title on left, unit badge on right
    GtkWidget* header_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget* title_label = make_label(title, "cf-tile-title");
    gtk_box_pack_start(GTK_BOX(header_row), title_label, TRUE, TRUE, 0);

    GtkWidget* badge = make_label(unit, "cf-tile-badge");
    gtk_box_pack_end(GTK_BOX(header_row), badge, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(tile), header_row, FALSE, FALSE, 0);

    // Tooltip
    std::string tip = std::string(title) + ": " + description +
                      "\n• Click the number to type an exact value" +
                      "\n• Click − / + to step by " + format_step(step, digits) + " " + unit +
                      "\n• Double-click slider to reset (default: " + format_step(initial, digits) + " " + unit + ")";
    gtk_widget_set_tooltip_text(tile, tip.c_str());

    adj = gtk_adjustment_new(initial, lower, upper, step, step * 5, 0);
    spin = gtk_spin_button_new(adj, step, digits);
    gtk_spin_button_set_numeric(GTK_SPIN_BUTTON(spin), TRUE);
    gtk_spin_button_set_update_policy(GTK_SPIN_BUTTON(spin), GTK_UPDATE_IF_VALID);
    gtk_entry_set_alignment(GTK_ENTRY(spin), 0.5);
    gtk_entry_set_width_chars(GTK_ENTRY(spin), 3);
    gtk_entry_set_max_width_chars(GTK_ENTRY(spin), 6);
    atk_object_set_name(gtk_widget_get_accessible(spin), title);
    add_class(spin, "cf-tile-spin");

    // Auto-select text on click/focus for instantaneous typing
    g_signal_connect(spin, "focus-in-event", G_CALLBACK(+[](GtkWidget* w, GdkEventFocus*, gpointer) -> gboolean {
        gtk_editable_select_region(GTK_EDITABLE(w), 0, -1);
        return GDK_EVENT_PROPAGATE;
    }), nullptr);

    GtkWidget* editor_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_halign(editor_row, GTK_ALIGN_CENTER);

    GtkWidget* btn_minus = gtk_button_new_with_label("−");
    add_class(btn_minus, "cf-step-btn");
    gtk_widget_set_tooltip_text(btn_minus, "Decrease value (step)");
    g_signal_connect(btn_minus, "clicked", G_CALLBACK(+[](GtkButton*, gpointer user_data) {
        auto* a = static_cast<GtkAdjustment*>(user_data);
        double cur = gtk_adjustment_get_value(a);
        double s = gtk_adjustment_get_step_increment(a);
        double l = gtk_adjustment_get_lower(a);
        gtk_adjustment_set_value(a, std::max(l, cur - s));
    }), adj);

    GtkWidget* btn_plus = gtk_button_new_with_label("+");
    add_class(btn_plus, "cf-step-btn");
    gtk_widget_set_tooltip_text(btn_plus, "Increase value (step)");
    g_signal_connect(btn_plus, "clicked", G_CALLBACK(+[](GtkButton*, gpointer user_data) {
        auto* a = static_cast<GtkAdjustment*>(user_data);
        double cur = gtk_adjustment_get_value(a);
        double s = gtk_adjustment_get_step_increment(a);
        double u = gtk_adjustment_get_upper(a);
        gtk_adjustment_set_value(a, std::min(u, cur + s));
    }), adj);

    gtk_box_pack_start(GTK_BOX(editor_row), btn_minus, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(editor_row), spin, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(editor_row), btn_plus, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(tile), editor_row, FALSE, FALSE, 0);

    // 3. Slim Visual Range Bar
    scale = gtk_scale_new(GTK_ORIENTATION_HORIZONTAL, adj);
    gtk_scale_set_draw_value(GTK_SCALE(scale), FALSE);
    gtk_scale_set_digits(GTK_SCALE(scale), digits);
    atk_object_set_name(gtk_widget_get_accessible(scale), title);
    add_class(scale, "cf-tile-scale");

    setup_scale_double_click_reset(scale, adj, initial);
    protect_from_accidental_scroll(scale, scrolled_window);
    protect_from_accidental_scroll(spin, scrolled_window);
    protect_from_accidental_scroll(tile, scrolled_window);

    gtk_box_pack_start(GTK_BOX(tile), scale, FALSE, FALSE, 0);
    GtkWidget* hint = make_label(description, "cf-control-hint");
    gtk_label_set_max_width_chars(GTK_LABEL(hint), 24);
    gtk_box_pack_start(GTK_BOX(tile), hint, FALSE, FALSE, 0);

    g_signal_connect(adj, "value-changed", G_CALLBACK(on_any_slider_changed), this);
    return tile;
}

GtkWidget* CrossfeedGuiApp::add_control(const char* title, const char* description, const char* unit,
                                        double initial, double lower, double upper, double step, int digits,
                                        GtkAdjustment*& adj, GtkWidget*& scale, GtkWidget*& spin) {
    GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    add_class(box, "cf-control");
    gtk_widget_set_size_request(box, 275, -1);
    GtkWidget* row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget* label = make_label(title, "cf-heading");
    gtk_box_pack_start(GTK_BOX(row), label, TRUE, TRUE, 0);
    adj = gtk_adjustment_new(initial, lower, upper, step, step * 5, 0);
    spin = gtk_spin_button_new(adj, step, digits);
    gtk_entry_set_width_chars(GTK_ENTRY(spin), 5);
    atk_object_set_name(gtk_widget_get_accessible(spin), title);
    gtk_box_pack_end(GTK_BOX(row), make_label(unit, "dim-label"), FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(row), spin, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), row, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), make_label(description, "dim-label"), FALSE, FALSE, 0);
    scale = gtk_scale_new(GTK_ORIENTATION_HORIZONTAL, adj);
    gtk_scale_set_draw_value(GTK_SCALE(scale), FALSE);
    gtk_scale_set_digits(GTK_SCALE(scale), digits);
    atk_object_set_name(gtk_widget_get_accessible(scale), title);
    std::string tip = std::string(description) + " Double-click the slider to reset.";
    gtk_widget_set_tooltip_text(scale, tip.c_str());
    setup_scale_double_click_reset(scale, adj, initial);
    protect_from_accidental_scroll(scale, scrolled_window);
    protect_from_accidental_scroll(spin, scrolled_window);
    gtk_box_pack_start(GTK_BOX(box), scale, FALSE, FALSE, 0);
    g_signal_connect(adj, "value-changed", G_CALLBACK(on_any_slider_changed), this);
    return box;
}

void CrossfeedGuiApp::build_ui(GtkApplication* app_param) {
    g_app = app_param;
    if (g_app) {
        window = gtk_application_window_new(g_app);
        g_application_hold(G_APPLICATION(g_app));
    } else {
        window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    }
    gtk_window_set_title(GTK_WINDOW(window), "Crossfeed");
    add_class(window, "crossfeed-window");
    install_style();
    gtk_window_set_default_size(GTK_WINDOW(window), 940, 850);
    gtk_window_set_resizable(GTK_WINDOW(window), TRUE);
    gtk_window_set_position(GTK_WINDOW(window), GTK_WIN_POS_CENTER);
    gtk_window_set_icon_name(GTK_WINDOW(window), "audio-headphones");

    // Intercept delete-event to hide window to tray instead of quitting
    g_signal_connect(window, "delete-event", G_CALLBACK(on_window_delete), this);
    g_signal_connect(window, "key-press-event", G_CALLBACK(on_window_key_press), this);

    // Header bar
    header_bar = gtk_header_bar_new();
    gtk_header_bar_set_show_close_button(GTK_HEADER_BAR(header_bar), TRUE);
    gtk_header_bar_set_title(GTK_HEADER_BAR(header_bar), "Crossfeed");
    gtk_header_bar_set_subtitle(GTK_HEADER_BAR(header_bar), "Initializing...");
    gtk_window_set_titlebar(GTK_WINDOW(window), header_bar);

    // Header bar menu button (☰)
    menu_button = gtk_menu_button_new();
    GtkWidget* menu_icon = gtk_image_new_from_icon_name("open-menu-symbolic", GTK_ICON_SIZE_BUTTON);
    gtk_button_set_image(GTK_BUTTON(menu_button), menu_icon);
    gtk_widget_set_tooltip_text(menu_button, "Menu");

    GtkWidget* app_menu = gtk_menu_new();

    GtkWidget* m_reset = gtk_menu_item_new_with_label("Reset to Defaults (Ctrl+R)");
    g_signal_connect(m_reset, "activate", G_CALLBACK(on_reset_defaults_clicked), this);
    gtk_menu_shell_append(GTK_MENU_SHELL(app_menu), m_reset);

    // Presets are featured prominently in the primary workspace "Presets" tab.

    GtkWidget* m_output_item = gtk_menu_item_new_with_label("Output Device");
    GtkWidget* m_output_menu = gtk_menu_new();
    gtk_menu_item_set_submenu(GTK_MENU_ITEM(m_output_item), m_output_menu);
    g_signal_connect(m_output_item, "select", G_CALLBACK(on_output_menu_select), this);
    output_device_menu = m_output_menu;
    gtk_menu_shell_append(GTK_MENU_SHELL(app_menu), m_output_item);

    GtkWidget* m_apps_item = gtk_menu_item_new_with_label("Applications");
    apps_menu = gtk_menu_new();
    gtk_menu_item_set_submenu(GTK_MENU_ITEM(m_apps_item), apps_menu);
    g_signal_connect(m_apps_item, "select", G_CALLBACK(+[](GtkMenuItem*, gpointer data) {
        static_cast<CrossfeedGuiApp*>(data)->populate_apps_menu();
    }), this);
    gtk_menu_shell_append(GTK_MENU_SHELL(app_menu), m_apps_item);

    autostart_check = gtk_check_menu_item_new_with_label("Start with the desktop");
    gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(autostart_check), autostart_enabled());
    gtk_widget_set_tooltip_text(autostart_check,
        "Start the Crossfeed GUI automatically when you log in.\n"
        "Uses a standard XDG autostart entry; preview mode never installs it.");
    g_signal_connect(autostart_check, "toggled", G_CALLBACK(+[](GtkCheckMenuItem* item, gpointer data) {
        auto* app = static_cast<CrossfeedGuiApp*>(data);
        if (app->suppress_events || app->preview_mode) return;
        const bool enable = gtk_check_menu_item_get_active(item);
        bool ok = false;
        if (enable) {
            ok = write_file_if(autostart_desktop_path(),
                  "[Desktop Entry]\nType=Application\nName=Crossfeed\n"
                  "Comment=Headphone crossfeed audio engine\n"
                  "Exec=crossfeed gui\nTerminal=false\nCategories=Audio;AudioVideo;\n");
        } else {
            std::error_code ec;
            std::filesystem::remove(std::filesystem::path(autostart_desktop_path()), ec);
            ok = !ec;
        }
        if (!ok || (enable && !autostart_enabled()) || (!enable && autostart_enabled())) {
            app->show_listening_error(enable
                ? "Could not create the autostart entry."
                : "Could not remove the autostart entry.");
        }
    }), this);
    gtk_menu_shell_append(GTK_MENU_SHELL(app_menu), autostart_check);

    comparison_menu_item = gtk_check_menu_item_new_with_label("A/B Audition Tools");
    gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(comparison_menu_item), show_comparison);
    g_signal_connect(comparison_menu_item, "toggled", G_CALLBACK(+[](GtkCheckMenuItem* item, gpointer data) {
        auto* app = static_cast<CrossfeedGuiApp*>(data);
        app->show_comparison = gtk_check_menu_item_get_active(item);
        gtk_widget_set_visible(app->listening_card, app->show_comparison);
        if (app->show_comparison) app->start_meters_poll();
        else app->stop_meters_poll();
        if (!app->preview_mode && !save_comparison_preference(app->show_comparison))
            app->show_listening_error("Could not save this display preference. It will apply until the window is closed.");
    }), this);
    gtk_menu_shell_append(GTK_MENU_SHELL(app_menu), comparison_menu_item);

    gtk_menu_shell_append(GTK_MENU_SHELL(app_menu), gtk_separator_menu_item_new());

    GtkWidget* m_update_item = gtk_menu_item_new_with_label("Check for Updates...");
    g_signal_connect(m_update_item, "activate", G_CALLBACK(on_check_updates_clicked), this);
    gtk_menu_shell_append(GTK_MENU_SHELL(app_menu), m_update_item);

    GtkWidget* m_about = gtk_menu_item_new_with_label("About Crossfeed");
    g_signal_connect(m_about, "activate", G_CALLBACK(on_about_clicked), this);
    gtk_menu_shell_append(GTK_MENU_SHELL(app_menu), m_about);

    gtk_menu_shell_append(GTK_MENU_SHELL(app_menu), gtk_separator_menu_item_new());

    GtkWidget* m_quit = gtk_menu_item_new_with_label("Quit Crossfeed (Ctrl+Q)");
    g_signal_connect(m_quit, "activate", G_CALLBACK(on_app_quit), this);
    gtk_menu_shell_append(GTK_MENU_SHELL(app_menu), m_quit);

    gtk_widget_show_all(app_menu);
    gtk_menu_button_set_popup(GTK_MENU_BUTTON(menu_button), app_menu);

    gtk_header_bar_pack_end(GTK_HEADER_BAR(header_bar), menu_button);

    // Master bypass switch in header bar
    master_switch = gtk_switch_new();
    gtk_widget_set_valign(master_switch, GTK_ALIGN_CENTER);
    gtk_widget_set_halign(master_switch, GTK_ALIGN_CENTER);
    gtk_widget_set_tooltip_text(master_switch, "Enable crossfeed or hear the original audio (Ctrl+B). Both use the same active output trim and output volume.");
    g_signal_connect(master_switch, "state-set", G_CALLBACK(on_switch_state_set), this);
    g_signal_connect(master_switch, "notify::active", G_CALLBACK(on_switch_changed), this);
    atk_object_set_name(gtk_widget_get_accessible(master_switch), "Enable crossfeed");
    enable_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start(GTK_BOX(enable_box), make_label("Crossfeed", "dim-label"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(enable_box), master_switch, FALSE, FALSE, 0);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header_bar), enable_box);

    // Stack container for running vs stopped views
    main_stack = gtk_stack_new();
    gtk_stack_set_transition_type(GTK_STACK(main_stack), GTK_STACK_TRANSITION_TYPE_CROSSFADE);
    gtk_container_add(GTK_CONTAINER(window), main_stack);

    // A scrollable, theme-aware dashboard. Flow boxes collapse to one column
    // on small windows; native controls retain keyboard and theme behavior.
    scrolled_window = gtk_scrolled_window_new(nullptr, nullptr);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scrolled_window), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    controls_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
    gtk_container_set_border_width(GTK_CONTAINER(controls_box), 24);
    gtk_container_add(GTK_CONTAINER(scrolled_window), controls_box);

    // A persistent response sits above a task-based editor. Changing pages
    // only changes the workspace, never the sound or engine state.
    tuning_stack = gtk_stack_new();
    gtk_stack_set_homogeneous(GTK_STACK(tuning_stack), FALSE);
    gtk_stack_set_transition_type(GTK_STACK(tuning_stack), GTK_STACK_TRANSITION_TYPE_CROSSFADE);
    gtk_stack_set_transition_duration(GTK_STACK(tuning_stack), 180);
    gtk_stack_set_interpolate_size(GTK_STACK(tuning_stack), TRUE);

    GtkWidget* presets = make_card();
    gtk_box_pack_start(GTK_BOX(presets), make_label("Find your starting point", "cf-title"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(presets), make_label("Hover or focus to preview the curve. Choose a preset to apply it.", "dim-label"), FALSE, FALSE, 0);
    GtkWidget* preset_grid = responsive_grid();
    add_class(preset_grid, "cf-presets");
    const char* characters[] = {"Natural · relaxed", "Classic · analog", "Blended · intimate", "Wide · spacious", "Near-field · focused", "Diffuse · IEM"};
    for (size_t i = 0; i < (sizeof(g_presets) / sizeof(g_presets[0])); ++i) {
        const auto& preset = g_presets[i];
        GtkWidget* button = gtk_button_new();
        GtkWidget* contents = gtk_box_new(GTK_ORIENTATION_VERTICAL, 7);
        gtk_box_pack_start(GTK_BOX(contents), make_label(characters[i], "cf-eyebrow"), FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(contents), make_label(preset.name, "cf-title"), FALSE, FALSE, 0);
        std::ostringstream values;
        values << preset.level_db << " dB blend   /   " << preset.freq_hz << " Hz";
        gtk_box_pack_start(GTK_BOX(contents), make_label(values.str().c_str(), "cf-caption"), FALSE, FALSE, 0);
        gtk_container_add(GTK_CONTAINER(button), contents);
        std::string tip = std::string(preset.description) + "\nApply: Ctrl+" + std::to_string(i + 1);
        gtk_widget_set_tooltip_text(button, tip.c_str());
        atk_object_set_name(gtk_widget_get_accessible(button), preset.name);
        g_object_set_data(G_OBJECT(button), "cf-preset", const_cast<CrossfeedPreset*>(&preset));
        gtk_widget_add_events(button, GDK_ENTER_NOTIFY_MASK | GDK_LEAVE_NOTIFY_MASK);
        g_signal_connect(button, "enter-notify-event", G_CALLBACK(on_preset_enter), this);
        g_signal_connect(button, "leave-notify-event", G_CALLBACK(on_preset_leave), this);
        g_signal_connect(button, "focus-in-event", G_CALLBACK(on_preset_focus), this);
        g_signal_connect(button, "focus-out-event", G_CALLBACK(on_preset_blur), this);
        g_signal_connect(button, "clicked", G_CALLBACK(on_preset_button_clicked), const_cast<CrossfeedPreset*>(&preset));
        gtk_container_add(GTK_CONTAINER(preset_grid), button);
        preset_buttons.emplace_back(&preset, button);
    }
    gtk_box_pack_start(GTK_BOX(presets), preset_grid, FALSE, FALSE, 0);
    gtk_stack_add_titled(GTK_STACK(tuning_stack), presets, "presets", "Presets");
    GtkWidget* library = make_card();
    gtk_box_pack_start(GTK_BOX(library), make_label("Your own collection", "cf-title"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(library), make_label("Keep a sound you love. Recall it whenever you like.", "dim-label"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(library), build_library(), FALSE, FALSE, 0);
    gtk_stack_add_titled(GTK_STACK(tuning_stack), library, "saved", "Saved");

    // 3. DSP Controls Card (Hero Knobs + Spatial Rack)
    GtkWidget* dsp_card = make_card();
    GtkWidget* dsp_header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_box_pack_start(GTK_BOX(dsp_header), make_label("Make it yours", "cf-title"), TRUE, TRUE, 0);

    GtkWidget* eff_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start(GTK_BOX(eff_box), make_label("Spatial Effects", "dim-label"), FALSE, FALSE, 0);
    effects_switch = gtk_switch_new();
    gtk_widget_set_valign(effects_switch, GTK_ALIGN_CENTER);
    gtk_widget_set_halign(effects_switch, GTK_ALIGN_CENTER);
    atk_object_set_name(gtk_widget_get_accessible(effects_switch), "Enable spatial effects");
    gtk_widget_set_tooltip_text(effects_switch, "Off: Pure crossfeed (blend & crossover only).\nOn: Adds interaural delay (ITD), all-pass phase rotation, head shadow, and center trim.");
    g_signal_connect(effects_switch, "state-set", G_CALLBACK(on_effects_state_set), this);
    g_signal_connect(effects_switch, "notify::active", G_CALLBACK(on_effects_changed), this);
    gtk_box_pack_start(GTK_BOX(eff_box), effects_switch, FALSE, FALSE, 0);

    gtk_box_pack_start(GTK_BOX(dsp_card), dsp_header, FALSE, FALSE, 0);

    effects_desc_label = make_label("", "dim-label"); // initialized for update_ui

    gtk_box_pack_start(GTK_BOX(dsp_card), make_label("Bring the channels together, then choose where they blend.", "dim-label"), FALSE, FALSE, 0);
    // Primary crossfeed controls remain available in both processing modes.
    GtkWidget* primary_box = responsive_grid();
    gtk_widget_set_margin_top(primary_box, 4);
    gtk_widget_set_margin_bottom(primary_box, 8);

    GtkWidget* k_blend = add_studio_tile("Crossfeed blend", "How much of each channel reaches the opposite ear", "dB",
        DEFAULT_LEVEL_DB, MIN_LEVEL_DB, MAX_LEVEL_DB, 0.5, 1, level_adj, level_scale, level_spin, true);
    GtkWidget* k_freq = add_studio_tile("Crossover", "The frequency region shared between ears", "Hz",
        DEFAULT_FREQ_HZ, MIN_FREQ_HZ, MAX_FREQ_HZ, 10, 0, freq_adj, freq_scale, freq_spin, true);
    gtk_container_add(GTK_CONTAINER(primary_box), k_blend);
    gtk_container_add(GTK_CONTAINER(primary_box), k_freq);
    gtk_box_pack_start(GTK_BOX(dsp_card), primary_box, FALSE, FALSE, 0);

    // Psychoacoustics & Tuning Guide card to meaningfully utilize screen space
    GtkWidget* guide_card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    add_class(guide_card, "cf-guide-card");
    GtkWidget* guide_header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start(GTK_BOX(guide_header), make_label("Acoustic Principles & Tuning Guide", "cf-heading"), TRUE, TRUE, 0);
    GtkWidget* guide_badge = make_label("Psychoacoustics", "cf-voicing-badge");
    gtk_box_pack_end(GTK_BOX(guide_header), guide_badge, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(guide_card), guide_header, FALSE, FALSE, 0);

    GtkWidget* row_cross = make_label("• Crossover (Hz): Head diffraction boundary (~650–700 Hz cutoff for ~21 cm ear spacing).", "cf-guide-row");
    gtk_label_set_max_width_chars(GTK_LABEL(row_cross), 45);
    GtkWidget* row_blend = make_label("• Blend (dB): Opposing-ear crosstalk amount (−6 dB near-field to −9.5 dB standard 30° triangle).", "cf-guide-row");
    gtk_label_set_max_width_chars(GTK_LABEL(row_blend), 45);
    gtk_box_pack_start(GTK_BOX(guide_card), row_cross, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(guide_card), row_blend, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(dsp_card), guide_card, FALSE, FALSE, 4);

    gtk_stack_add_titled(GTK_STACK(tuning_stack), dsp_card, "tune", "Tune");
    GtkWidget* spatial_card = make_card();
    GtkWidget* spatial_header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_box_pack_start(GTK_BOX(spatial_header), make_label("Build a sense of space", "cf-title"), TRUE, TRUE, 0);
    gtk_box_pack_end(GTK_BOX(spatial_header), eff_box, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(spatial_card), spatial_header, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(spatial_card), effects_desc_label, FALSE, FALSE, 0);

    // Dedicated Voicing Architecture Section with rich acoustic explanation
    GtkWidget* voicing_card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    add_class(voicing_card, "cf-voicing-card");

    GtkWidget* voicing_header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start(GTK_BOX(voicing_header), make_label("Acoustic Voicing Architecture", "cf-heading"), TRUE, TRUE, 0);
    GtkWidget* v_badge = make_label("Acoustic Target", "cf-voicing-badge");
    gtk_box_pack_end(GTK_BOX(voicing_header), v_badge, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(voicing_card), voicing_header, FALSE, FALSE, 0);

    GtkWidget* voicing_grid = responsive_grid();
    gtk_widget_set_margin_top(voicing_grid, 4);

    // Analog Circuit Voicing Option
    GtkWidget* classic_tile = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    add_class(classic_tile, "cf-voicing-tile");
    GtkWidget* classic_radio = gtk_radio_button_new_with_label(nullptr, "Analog Voicing (Classic Circuit)");
    add_class(classic_radio, "cf-heading");
    gtk_box_pack_start(GTK_BOX(classic_tile), classic_radio, FALSE, FALSE, 0);
    GtkWidget* classic_desc = make_label("Authentic analog circuit filter for the active preset (Bauer, Meier, Chu Moy, etc.) with natural direct low-shelf and speaker-like staging.", "dim-label");
    gtk_label_set_max_width_chars(GTK_LABEL(classic_desc), 30);
    gtk_widget_set_margin_start(classic_desc, 24);
    gtk_box_pack_start(GTK_BOX(classic_tile), classic_desc, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(voicing_grid), classic_tile);

    // Flat Mono Studio Reference Option
    GtkWidget* flat_tile = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    add_class(flat_tile, "cf-voicing-tile");
    GtkWidget* flat_radio = gtk_radio_button_new_with_label_from_widget(
        GTK_RADIO_BUTTON(classic_radio), "Flat Mono (Studio Reference)");
    add_class(flat_radio, "cf-heading");
    gtk_box_pack_start(GTK_BOX(flat_tile), flat_radio, FALSE, FALSE, 0);
    GtkWidget* flat_desc = make_label("Flat direct path (0 dB) with crossfeed capped at −16.2 dB. Mono sum stays within ±1.5 dB without comb dips.", "dim-label");
    gtk_label_set_max_width_chars(GTK_LABEL(flat_desc), 30);
    gtk_widget_set_margin_start(flat_desc, 24);
    gtk_box_pack_start(GTK_BOX(flat_tile), flat_desc, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(voicing_grid), flat_tile);

    gtk_box_pack_start(GTK_BOX(voicing_card), voicing_grid, FALSE, FALSE, 2);
    gtk_box_pack_start(GTK_BOX(spatial_card), voicing_card, FALSE, FALSE, 4);

    gtk_widget_set_tooltip_text(classic_radio,
        "Authentic analog circuit filter for the active preset (Bauer, Meier, Chu Moy, etc.) with natural direct low-shelf and speaker-like staging.");
    gtk_widget_set_tooltip_text(flat_radio,
        "Reshaped cross path: the mono (L+R) response stays within about 1.5 dB of flat\n"
        "from 100 Hz to 10 kHz, with blend capped near -16 dB for transparent studio monitoring.");
    atk_object_set_name(gtk_widget_get_accessible(classic_radio), "Classic voicing");
    atk_object_set_name(gtk_widget_get_accessible(flat_radio), "Flat mono voicing");

    g_signal_connect(classic_radio, "toggled", G_CALLBACK(+[](GtkToggleButton* button, gpointer data) {
        auto* app = static_cast<CrossfeedGuiApp*>(data);
        if (app->suppress_events || !gtk_toggle_button_get_active(button)) return;
        app->state.legacy_voicing = true;
        app->update_response();
        if (app->preview_mode) { app->update_ui(); return; }
        app->listening_command("SET legacy=1");
    }), this);
    g_signal_connect(flat_radio, "toggled", G_CALLBACK(+[](GtkToggleButton* button, gpointer data) {
        auto* app = static_cast<CrossfeedGuiApp*>(data);
        if (app->suppress_events || !gtk_toggle_button_get_active(button)) return;
        app->state.legacy_voicing = false;
        app->update_response();
        if (app->preview_mode) { app->update_ui(); return; }
        app->listening_command("SET legacy=0");
    }), this);
    voicing_classic_ = classic_radio;
    voicing_flat_ = flat_radio;

    // 4 Spatial Studio Tiles in a perfectly balanced 2x2 grid
    advanced_controls_box = responsive_grid();
    gtk_widget_set_margin_top(advanced_controls_box, 6);

    GtkWidget* k_delay = add_studio_tile("Cross-ear delay", "Time shift between the direct and crossfeed paths", "µs",
        DEFAULT_DELAY_US, MIN_DELAY_US, MAX_DELAY_US, 10, 0, delay_adj, delay_scale, delay_spin, false);
    GtkWidget* k_phase = add_studio_tile("Phase rotation", "Shape how the direct and crossfeed paths combine", "Hz",
        DEFAULT_PHASE_APF_HZ, MIN_PHASE_APF_HZ, MAX_PHASE_APF_HZ, 50, 0, phase_adj, phase_scale, phase_spin, false);
    GtkWidget* k_shadow = add_studio_tile("Head shadow", "Roll off higher frequencies in the shadow path", "Hz",
        DEFAULT_SHADOW_HZ, MIN_SHADOW_HZ, MAX_SHADOW_HZ, 100, 0, shadow_adj, shadow_scale, shadow_spin, false);
    GtkWidget* k_trim = add_studio_tile("Output trim", "Lower both the processed and original audio", "dB",
        DEFAULT_CENTER_TRIM_DB, MIN_CENTER_TRIM_DB, MAX_CENTER_TRIM_DB, 0.5, 1, trim_adj, trim_scale, trim_spin, false);

    gtk_container_add(GTK_CONTAINER(advanced_controls_box), k_delay);
    gtk_container_add(GTK_CONTAINER(advanced_controls_box), k_phase);
    gtk_container_add(GTK_CONTAINER(advanced_controls_box), k_shadow);
    gtk_container_add(GTK_CONTAINER(advanced_controls_box), k_trim);

    gtk_box_pack_start(GTK_BOX(spatial_card), advanced_controls_box, FALSE, FALSE, 0);
    gtk_stack_add_titled(GTK_STACK(tuning_stack), spatial_card, "spatial", "Spatial");
    // Present the navigation in listening order, independent of construction.
    gtk_container_child_set(GTK_CONTAINER(tuning_stack), dsp_card, "position", 0, nullptr);
    gtk_container_child_set(GTK_CONTAINER(tuning_stack), spatial_card, "position", 1, nullptr);
    gtk_stack_set_visible_child_name(GTK_STACK(tuning_stack), "tune");
    g_signal_connect(tuning_stack, "notify::visible-child", G_CALLBACK(+[](GObject*, GParamSpec*, gpointer data) {
        auto* app = static_cast<CrossfeedGuiApp*>(data);
        app->hovered_preset = nullptr;
        app->update_response();
    }), this);

    // 4. Frequency Response Card
    GtkWidget* graph_card = make_card();
    add_class(graph_card, "cf-response");
    GtkWidget* graph_header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    GtkWidget* identity = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_box_pack_start(GTK_BOX(identity), make_label("HEADPHONE LISTENING / CROSSFEED", "cf-eyebrow"), FALSE, FALSE, 0);
    preset_val_label = make_label("", "cf-display");
    gtk_box_pack_start(GTK_BOX(identity), preset_val_label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(graph_header), identity, TRUE, TRUE, 0);
    GtkWidget* reset = gtk_button_new_from_icon_name("edit-undo-symbolic", GTK_ICON_SIZE_BUTTON);
    add_class(reset, "cf-reset");
    gtk_widget_set_valign(reset, GTK_ALIGN_CENTER);
    atk_object_set_name(gtk_widget_get_accessible(reset), "Reset all settings");
    gtk_widget_set_tooltip_text(reset, "Reset all settings (Ctrl+R)");
    g_signal_connect(reset, "clicked", G_CALLBACK(on_reset_defaults_clicked), this);
    gtk_box_pack_end(GTK_BOX(graph_header), reset, FALSE, FALSE, 0);
    response_caption = make_label("Calculated · 48 kHz", "dim-label");
    add_class(response_caption, "cf-caption");

    gtk_box_pack_start(GTK_BOX(graph_card), graph_header, FALSE, FALSE, 0);
    preset_desc_label = make_label("", "dim-label");
    gtk_box_pack_start(GTK_BOX(graph_card), preset_desc_label, FALSE, FALSE, 0);
    GtkWidget* chart_heading = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start(GTK_BOX(chart_heading), response_caption, TRUE, TRUE, 0);
    gtk_box_pack_end(GTK_BOX(chart_heading), make_label("Drag the crossover marker ↔", "cf-caption"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(graph_card), chart_heading, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(graph_card), response_graph.create(), FALSE, FALSE, 0);
    response_graph.crossover_callback = [this](double frequency) {
        gtk_adjustment_set_value(freq_adj, frequency);
    };
    response_summary = make_label("", "dim-label");
    add_class(response_summary, "cf-summary");
    gtk_box_pack_start(GTK_BOX(graph_card), response_summary, FALSE, FALSE, 0);

    response_graph.hover_callback = [this](double freq, double mono_db, double side_db, double phase_deg, double delay_us) {
        char summary[256];
        if (state.enabled) {
            std::snprintf(summary, sizeof(summary),
                "▶ %.0f Hz   ·   Mono %+.2f dB   ·   Side %+.2f dB   ·   Phase Δθ %+.1f°   ·   Delay %.0f µs",
                freq, mono_db, side_db, phase_deg, delay_us);
        } else {
            std::snprintf(summary, sizeof(summary),
                "▶ %.0f Hz   ·   Bypassed (%+.2f dB)   ·   Phase Δθ 0.0°", freq, mono_db);
        }
        gtk_label_set_text(GTK_LABEL(response_summary), summary);
    };

    response_graph.hover_leave_callback = [this]() {
        if (!CrossfeedDSP::valid_sample_rate(state.sample_rate)) return;
        const auto dc = response_at(response_graph.params, 0);
        char summary[160];
        std::snprintf(summary, sizeof(summary),
            "Mono at DC  %+.2f dB     ·     Side at DC  %+.2f dB     ·     Hover for values",
            dc.mono_db(), dc.side_db());
        gtk_label_set_text(GTK_LABEL(response_summary), summary);
    };
    gtk_widget_set_tooltip_text(graph_card, "Steady-state frequency response of the filter. Solid line: Mono (L+R); Dashed line: Side (L-R). Hover curve for exact values.");
    gtk_box_pack_start(GTK_BOX(controls_box), graph_card, FALSE, FALSE, 0);
    workspace_switcher = gtk_stack_switcher_new();
    gtk_stack_switcher_set_stack(GTK_STACK_SWITCHER(workspace_switcher), GTK_STACK(tuning_stack));
    add_class(workspace_switcher, "cf-navigation");
    gtk_widget_set_halign(workspace_switcher, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(controls_box), workspace_switcher, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(controls_box), tuning_stack, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(controls_box), build_listening(), FALSE, FALSE, 0);

    // 5. Unified Status & Actions Strip
    GtkWidget* status_card = make_card();
    GtkWidget* status_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);

    status_dot_label = make_label("Active", "cf-pill");
    gtk_widget_set_valign(status_dot_label, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(status_row), status_dot_label, FALSE, FALSE, 0);

    // Dry-fallback pill: shown only while the engine reports an unsupported
    // rate and passes audio through unprocessed.
    fallback_pill = make_label("", "cf-pill");
    gtk_widget_set_no_show_all(fallback_pill, TRUE);
    gtk_widget_set_valign(fallback_pill, GTK_ALIGN_CENTER);
    gtk_widget_set_tooltip_text(fallback_pill,
        "The engine cannot process this sample rate, so audio passes through unprocessed.\n"
        "No gain is applied; processing resumes automatically at a supported rate.");
    gtk_box_pack_start(GTK_BOX(status_row), fallback_pill, FALSE, FALSE, 0);

    GtkWidget* info_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
    gtk_widget_set_valign(info_box, GTK_ALIGN_CENTER);

    target_val_label = make_label("", "cf-heading");
    gtk_label_set_line_wrap(GTK_LABEL(target_val_label), FALSE);
    gtk_label_set_ellipsize(GTK_LABEL(target_val_label), PANGO_ELLIPSIZE_MIDDLE);
    gtk_box_pack_start(GTK_BOX(info_box), target_val_label, FALSE, FALSE, 0);
    gtk_label_set_max_width_chars(GTK_LABEL(target_val_label), 24);


    backend_val_label = make_label("", "dim-label");
    gtk_label_set_line_wrap(GTK_LABEL(backend_val_label), FALSE);
    gtk_label_set_ellipsize(GTK_LABEL(backend_val_label), PANGO_ELLIPSIZE_END);
    gtk_box_pack_start(GTK_BOX(info_box), backend_val_label, FALSE, FALSE, 0);


    latency_val_label = make_label("", "dim-label");
    gtk_label_set_line_wrap(GTK_LABEL(latency_val_label), FALSE);
    gtk_label_set_ellipsize(GTK_LABEL(latency_val_label), PANGO_ELLIPSIZE_END);

    gtk_box_pack_start(GTK_BOX(status_row), info_box, TRUE, TRUE, 0);

    GtkWidget* actions_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget* restart = gtk_button_new_with_label("Restart");
    add_class(restart, "flat");
    gtk_widget_set_tooltip_text(restart, "Restart audio engine service");
    g_signal_connect(restart, "clicked", G_CALLBACK(on_restart_engine_clicked), this);
    gtk_box_pack_start(GTK_BOX(actions_box), restart, FALSE, FALSE, 0);

    GtkWidget* stop = gtk_button_new_with_label("Stop");
    add_class(stop, "flat");
    gtk_widget_set_tooltip_text(stop, "Stop audio engine service");
    g_signal_connect(stop, "clicked", G_CALLBACK(on_stop_engine_clicked), this);
    gtk_box_pack_start(GTK_BOX(actions_box), stop, FALSE, FALSE, 0);

    gtk_box_pack_end(GTK_BOX(status_row), actions_box, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(status_card), status_row, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(status_card), latency_val_label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(controls_box), status_card, FALSE, FALSE, 0);
    gtk_stack_add_named(GTK_STACK(main_stack), scrolled_window, "controls");

    // ================= STOPPED VIEW =================
    stopped_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 16);
    gtk_widget_set_valign(stopped_box, GTK_ALIGN_CENTER);
    gtk_widget_set_halign(stopped_box, GTK_ALIGN_CENTER);
    gtk_widget_set_margin_start(stopped_box, 30);
    gtk_widget_set_margin_end(stopped_box, 30);
    gtk_widget_set_margin_top(stopped_box, 30);
    gtk_widget_set_margin_bottom(stopped_box, 30);

    GtkWidget* icon = gtk_image_new_from_icon_name("audio-headphones", GTK_ICON_SIZE_DIALOG);
    gtk_box_pack_start(GTK_BOX(stopped_box), icon, FALSE, FALSE, 0);

    GtkWidget* msg_title = gtk_label_new(nullptr);
    gtk_label_set_markup(GTK_LABEL(msg_title), "<span size='large' weight='bold'>Crossfeed Engine Stopped</span>");
    gtk_box_pack_start(GTK_BOX(stopped_box), msg_title, FALSE, FALSE, 0);

    GtkWidget* msg_sub = gtk_label_new("The audio filter engine is currently inactive.\nClick below to start the background daemon\n(supports PipeWire and PulseAudio on any init system).");
    gtk_label_set_justify(GTK_LABEL(msg_sub), GTK_JUSTIFY_CENTER);
    gtk_label_set_line_wrap(GTK_LABEL(msg_sub), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(msg_sub), 38);
    gtk_style_context_add_class(gtk_widget_get_style_context(msg_sub), "dim-label");
    gtk_box_pack_start(GTK_BOX(stopped_box), msg_sub, FALSE, FALSE, 0);

    GtkWidget* start_btn = gtk_button_new_with_label("Start Crossfeed Engine");
    stopped_start_button_ = start_btn;
    gtk_widget_set_size_request(start_btn, 220, 42);
    gtk_style_context_add_class(gtk_widget_get_style_context(start_btn), "suggested-action");
    g_signal_connect(start_btn, "clicked", G_CALLBACK(on_start_engine_clicked), this);
    gtk_box_pack_start(GTK_BOX(stopped_box), start_btn, FALSE, FALSE, 8);

    gtk_stack_add_named(GTK_STACK(main_stack), stopped_box, "stopped");

    // Build Tray Icon and Menu
    if (!preview_mode) build_tray();

    // Ensure all constructed child widgets in window hierarchy are visible
    gtk_widget_show_all(window);

    // Async initial refresh; it auto-starts the engine when none runs.
    refresh_from_engine();

    // Refresh settings and meter telemetry every 200 ms.
    if (!preview_mode) poll_timeout_id = g_timeout_add(200, on_poll_timer, this);
}

} // namespace crossfeed
