// "Hear the difference" comparison card: bypass choice, session A/B slots,
// stereo peak meters, safety limiter, and GUI-only display preferences stored
// in gui.ini. Definitions for members declared in src/gui_app.hpp.
#include "../gui_app.hpp"

namespace crossfeed {

// GUI preferences live separately from engine state, which IPC may save.
bool CrossfeedGuiApp::load_gui_bool(const char* key) {
    GKeyFile* file = g_key_file_new();
    g_key_file_load_from_file(file, (Config::get_config_dir() + "/gui.ini").c_str(), G_KEY_FILE_NONE, nullptr);
    const bool value = g_key_file_get_boolean(file, "Interface", key, nullptr);
    g_key_file_unref(file);
    return value;
}

bool CrossfeedGuiApp::save_gui_bool(const char* key, bool value) {
    if (g_mkdir_with_parents(Config::get_config_dir().c_str(), 0700) != 0) return false;
    const std::string path = Config::get_config_dir() + "/gui.ini";
    GKeyFile* file = g_key_file_new();
    g_key_file_load_from_file(file, path.c_str(), G_KEY_FILE_NONE, nullptr);
    g_key_file_set_boolean(file, "Interface", key, value);
    const bool saved = g_key_file_save_to_file(file, path.c_str(), nullptr);
    g_key_file_unref(file);
    return saved;
}

bool CrossfeedGuiApp::load_comparison_preference() {
    return load_gui_bool("show_comparison");
}

bool CrossfeedGuiApp::save_comparison_preference(bool visible) {
    return save_gui_bool("show_comparison", visible);
}

double CrossfeedGuiApp::gain_db(float gain) { return 20.0 * std::log10(std::max(1e-6f, gain)); }

FilterParams CrossfeedGuiApp::current_sound() const {
    FilterParams p;
    p.level_db = state.level_db;
    p.freq_hz = state.freq_hz;
    p.delay_us = state.delay_us;
    p.enabled = state.enabled;
    p.limiter = state.limiter;
    p.preamp_db = state.preamp_db;
    p.sample_rate = state.sample_rate;
    return p;
}

void CrossfeedGuiApp::show_listening_error(const std::string& error) {
    GtkWidget* dialog = gtk_message_dialog_new(window ? GTK_WINDOW(window) : nullptr, GTK_DIALOG_MODAL,
        GTK_MESSAGE_ERROR, GTK_BUTTONS_CLOSE, "%s", error.c_str());
    gtk_dialog_run(GTK_DIALOG(dialog));
    gtk_widget_destroy(dialog);
}

bool CrossfeedGuiApp::listening_command(const std::string& command) {
    if (command == "METERS RESET") {
        state.listening = {};
        state.limiting_db = 0.0f;
        meters_reset_pending_ = true;
        input_meter.reset();
        output_meter.reset();
        update_ui();
        if (preview_mode) {
            return true;
        }
    }
    if (preview_mode) {
        if (command == "AB STORE A" || command == "AB STORE B") {
            const unsigned slot = command.back() == 'A' ? 0 : 1;
            preview_slots[slot] = current_sound();
            state.slot_params[slot] = current_sound();
            state.slots[slot] = true;
        } else if (command == "AB A" || command == "AB B") {
            const unsigned slot = command.back() == 'A' ? 0 : 1;
            if (!state.slots[slot]) return false;
            const auto& p = preview_slots[slot];
            state.limiter = p.limiter;
            apply_params(true, p.level_db, p.freq_hz, p.delay_us);
            return true;
        } else if (command == "AB DRY" || command == "ON") {
            ++param_edit_seq_;
            state.enabled = (command == "ON");
        }
        update_ui();
        return true;
    }
    if (command == "AB STORE A" || command == "AB STORE B") {
        const unsigned slot = command.back() == 'A' ? 0 : 1;
        state.slot_params[slot] = current_sound();
        state.slots[slot] = true;
    }
    // Flush any pending debounced slider update before a store/recall transaction.
    if (slider_ipc_timeout_id) {
        g_source_remove(slider_ipc_timeout_id);
        slider_ipc_timeout_id = 0;
        send_current_params_to_engine();
    }
    ++param_edit_seq_;
    bridge_post([command] {
        std::string response;
        IpcClient::send_command(Config::get_socket_path(), command, response);
        return response;
    }, [this](const std::string& response) {
        if (response.find("\"error\"") != std::string::npos) {
            show_listening_error(
                "The engine could not apply this action. Restart an older engine after updating, and store a slot before recalling it.");
        }
        refresh_from_engine();
    });
    return true;
}

GtkWidget* CrossfeedGuiApp::listening_button(const char* label, const char* command) {
    GtkWidget* button = gtk_button_new_with_label(label);
    g_object_set_data_full(G_OBJECT(button), "listening-command", g_strdup(command), g_free);
    g_signal_connect(button, "clicked", G_CALLBACK(+[](GtkButton* b, gpointer data) {
        auto* app = static_cast<CrossfeedGuiApp*>(data);
        app->listening_command(static_cast<const char*>(g_object_get_data(G_OBJECT(b), "listening-command")));
    }), this);
    return button;
}

void CrossfeedGuiApp::apply_meters(const std::string& resp) {
    if (meters_reset_pending_) {
        if (resp == last_meters_resp_) return; // Audio graph idle; ignore frozen pre-reset snapshot.
        meters_reset_pending_ = false;
    }
    last_meters_resp_ = resp;
    protocol::Json doc;
    if (!protocol::parse(resp, doc) || doc.type != protocol::Json::Type::Object) return;
    const gint64 now_ms = g_get_monotonic_time() / 1000;
    input_meter.update(static_cast<float>(doc.numeric("env_in_l", doc.numeric("in_l", 0))),
                       static_cast<float>(doc.numeric("env_in_r", doc.numeric("in_r", 0))), now_ms);
    output_meter.update(static_cast<float>(doc.numeric("env_out_l", doc.numeric("out_l", 0))),
                        static_cast<float>(doc.numeric("env_out_r", doc.numeric("out_r", 0))), now_ms);
    state.listening.input_clip = doc.flag("clip_in", state.listening.input_clip);
    state.listening.output_clip = doc.flag("clip_out", state.listening.output_clip);
    state.listening.input_invalid = doc.flag("input_invalid", state.listening.input_invalid);
    state.limiting_db = static_cast<float>(doc.numeric("gr_db", 0));
    if (gr_label) {
        char gr[80];
        if (state.limiting_db > 0.05f) std::snprintf(gr, sizeof(gr), "Limiting  -%.1f dB", state.limiting_db);
        else std::snprintf(gr, sizeof(gr), "No limiting");
        gtk_label_set_text(GTK_LABEL(gr_label), gr);
    }
    if (clip_notice) {
        gtk_label_set_text(GTK_LABEL(clip_notice), state.listening.output_clip
            ? "Output is too loud. Open Volume & meters and lower Output volume."
            : (state.listening.input_invalid
                ? "Bad audio data from source (fixed)"
                : "The incoming audio has clipped. Lower the volume in the source app."));
        gtk_widget_set_visible(clip_notice, !preview_mode &&
            (state.listening.input_clip || state.listening.output_clip || state.listening.input_invalid));
    }
}

void CrossfeedGuiApp::start_meters_poll() {
    if (preview_mode || meters_poll_id) return;
    meters_poll_id = g_timeout_add(40, [](gpointer data) -> gboolean {
        auto* app = static_cast<CrossfeedGuiApp*>(data);
        if (!app->show_comparison || app->suppress_events || app->meters_in_flight_) return TRUE;
        app->meters_in_flight_ = true;
        app->bridge_post([] {
            std::string resp;
            if (!IpcClient::send_command(Config::get_socket_path(), "METERS", resp)) return std::string();
            return resp;
        }, [app](const std::string& resp) {
            app->meters_in_flight_ = false;
            if (!resp.empty() && !app->preview_mode) app->apply_meters(resp);
        });
        return TRUE;
    }, this);
}

void CrossfeedGuiApp::stop_meters_poll() {
    if (meters_poll_id) {
        g_source_remove(meters_poll_id);
        meters_poll_id = 0;
    }
}

void CrossfeedGuiApp::update_listening() {
    if (!trim_label) return;
    if (preamp_adj && std::fabs(gtk_adjustment_get_value(preamp_adj) - state.preamp_db) > 0.005) {
        gtk_adjustment_set_value(preamp_adj, state.preamp_db);
    }
    std::ostringstream text;
    text.imbue(std::locale::classic());
    if (preview_mode) text << "Preview · no audio. ";
    text << std::fixed << std::setprecision(1) << "Shared Output volume: " << std::showpos << state.preamp_db
         << std::noshowpos << " dB on both options. Centered mono stays 0.0 dB when Extra delay is 0 µs.";
    gtk_label_set_text(GTK_LABEL(trim_label), text.str().c_str());

    for (unsigned i = 0; i < 4; ++i) {
        gtk_widget_set_sensitive(comparison_buttons[i], i < 2 || state.slots[i - 2]);
    }
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(comparison_buttons[state.enabled ? 1 : 0]), TRUE);
    for (unsigned i = 0; i < 2; ++i) {
        const bool active = i == (state.enabled ? 1u : 0u);
        const char* name = i == 0 ? "Original audio" : "With crossfeed";
        const std::string label = std::string(active ? "✓ " : "") + name;
        gtk_button_set_label(GTK_BUTTON(comparison_buttons[i]), label.c_str());
        if (active) add_class(comparison_buttons[i], "suggested-action");
        else remove_class(comparison_buttons[i], "suggested-action");

        const bool selected = preview_mode
            ? (state.enabled && state.slots[i] && CrossfeedDSP::same_sound(current_sound(), preview_slots[i]))
            : state.slot_active[i];
        if (selected) add_class(comparison_buttons[i + 2], "suggested-action");
        else remove_class(comparison_buttons[i + 2], "suggested-action");

        gtk_widget_set_sensitive(store_buttons[i], TRUE);
        const std::string letter = i == 0 ? "A" : "B";
        gtk_button_set_label(GTK_BUTTON(store_buttons[i]),
            (state.slots[i] ? "Replace " + letter + " with current" : "Save current as " + letter).c_str());
        if (!state.slots[i]) {
            gtk_label_set_text(GTK_LABEL(slot_labels[i]), "No settings saved yet.");
        } else {
            const auto& sp = preview_mode ? preview_slots[i] : state.slot_params[i];
            std::ostringstream sl;
            sl.imbue(std::locale::classic());
            sl << (selected ? "Playing · " : "Saved · ")
               << std::fixed << std::setprecision(1) << sp.level_db << "\xC2\xA0" "dB · "
               << std::setprecision(0) << sp.freq_hz << "\xC2\xA0Hz · "
               << sp.delay_us << "\xC2\xA0µs";
            if (sp.limiter) sl << " · Limiter";
            gtk_label_set_text(GTK_LABEL(slot_labels[i]), sl.str().c_str());
        }
        gtk_widget_set_tooltip_text(comparison_buttons[i + 2], !state.slots[i]
            ? "Choose a preset or adjust the sound, then save it here first."
            : "Listen with these saved settings.");
    }
    gtk_label_set_text(GTK_LABEL(clip_notice), state.listening.output_clip
        ? "Output is too loud. Open Volume & meters and lower Output volume."
        : (state.listening.input_invalid
            ? "Bad audio data from source (fixed)"
            : "The incoming audio has clipped. Lower the volume in the source app."));
    gtk_widget_set_visible(clip_notice, !preview_mode &&
        (state.listening.input_clip || state.listening.output_clip || state.listening.input_invalid));
    const gint64 now_ms = g_get_monotonic_time() / 1000;
    if (preview_mode) {
        input_meter.update(0.0f, 0.0f, now_ms);
        output_meter.update(0.0f, 0.0f, now_ms);
    }
    if (limiter_check && gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(limiter_check)) != state.limiter) {
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(limiter_check), state.limiter);
    }
    if (gr_label) {
        char gr[80];
        if (preview_mode) std::snprintf(gr, sizeof(gr), "Safety limiter preview - no telemetry");
        else if (state.limiting_db > 0.05f) std::snprintf(gr, sizeof(gr), "Limiting  -%.1f dB", state.limiting_db);
        else std::snprintf(gr, sizeof(gr), "No limiting");
        gtk_label_set_text(GTK_LABEL(gr_label), gr);
    }
    char peaks[220];
    std::snprintf(peaks, sizeof(peaks), "Peak hold  In %+.1f dBFS%s   ·   Out %+.1f dBFS%s",
        gain_db(state.listening.input_hold), state.listening.input_clip ? " · CLIP" : "",
        gain_db(state.listening.output_hold), state.listening.output_clip ? " · CLIP" : "");
    gtk_label_set_text(GTK_LABEL(peak_label), preview_mode ? "Preview · no audio meters" : peaks);
}

GtkWidget* CrossfeedGuiApp::build_listening() {
    listening_card = make_card();
    GtkWidget* card = listening_card;

    GtkWidget* header_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start(GTK_BOX(header_row), make_label("Hear the difference", "cf-title"), TRUE, TRUE, 0);
    gtk_box_pack_end(GTK_BOX(header_row), make_pill("Level-matched A/B", "cf-voicing-badge"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(card), header_row, FALSE, FALSE, 0);

    GtkWidget* choices = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_box_set_homogeneous(GTK_BOX(choices), TRUE);
    add_class(choices, "linked");
    const char* labels[] = {"Original audio", "With crossfeed"};
    const char* commands[] = {"AB DRY", "ON"};
    for (unsigned i = 0; i < 2; ++i) {
        GtkWidget* button = gtk_radio_button_new_with_label_from_widget(
            i == 0 ? nullptr : GTK_RADIO_BUTTON(comparison_buttons[0]), labels[i]);
        comparison_buttons[i] = button;
        gtk_toggle_button_set_mode(GTK_TOGGLE_BUTTON(button), FALSE);
        atk_object_set_name(gtk_widget_get_accessible(button), labels[i]);
        gtk_widget_set_tooltip_text(button, i == 0
            ? "Bypass crossfeed (Original audio). Shared Output volume still applies."
            : "Active crossfeed processing.");
        g_object_set_data_full(G_OBJECT(button), "listening-command", g_strdup(commands[i]), g_free);
        g_signal_connect(button, "toggled", G_CALLBACK(+[](GtkToggleButton* b, gpointer data) {
            auto* app = static_cast<CrossfeedGuiApp*>(data);
            if (!app->suppress_events && gtk_toggle_button_get_active(b)) {
                if (!app->listening_command(static_cast<const char*>(g_object_get_data(G_OBJECT(b), "listening-command"))))
                    app->update_ui();
            }
        }), this);
        gtk_box_pack_start(GTK_BOX(choices), button, TRUE, TRUE, 0);
    }
    gtk_box_pack_start(GTK_BOX(card), choices, FALSE, FALSE, 0);
    trim_label = make_label("", "dim-label");
    gtk_box_pack_start(GTK_BOX(card), trim_label, FALSE, FALSE, 0);

    compare_expander = gtk_expander_new("A/B Quick Slots");
    gtk_widget_set_tooltip_text(compare_expander,
        "Store current settings into session slots A and B for instant A/B comparison.");
    GtkWidget* comparison = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_margin_top(comparison, 8);
    GtkWidget* slots = responsive_grid();
    for (unsigned i = 0; i < 2; ++i) {
        GtkWidget* column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
        add_class(column, "cf-slot-card");
        gtk_box_pack_start(GTK_BOX(column), make_label(i == 0 ? "Slot A" : "Slot B", "cf-heading"), FALSE, FALSE, 0);
        slot_labels[i] = make_label("No settings saved yet.", "dim-label");
        gtk_box_pack_start(GTK_BOX(column), slot_labels[i], FALSE, FALSE, 0);
        store_buttons[i] = listening_button(
            i == 0 ? "Save current as A" : "Save current as B",
            i == 0 ? "AB STORE A" : "AB STORE B");
        gtk_widget_set_tooltip_text(store_buttons[i],
            "Remember current settings in this session slot. Output volume stays shared.");
        comparison_buttons[i + 2] = listening_button(
            i == 0 ? "Listen to A" : "Listen to B",
            i == 0 ? "AB A" : "AB B");
        gtk_box_pack_start(GTK_BOX(column), store_buttons[i], FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(column), comparison_buttons[i + 2], FALSE, FALSE, 0);
        gtk_container_add(GTK_CONTAINER(slots), column);
    }
    gtk_box_pack_start(GTK_BOX(comparison), slots, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(compare_expander), comparison);
    gtk_box_pack_start(GTK_BOX(card), compare_expander, FALSE, FALSE, 0);

    volume_expander = gtk_expander_new("Volume & meters");
    GtkWidget* volume = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_margin_top(volume, 10);
    GtkWidget* meter_row = responsive_grid();
    auto meter = [&](const char* label, StereoMeter& bar) {
        GtkWidget* column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
        gtk_box_pack_start(GTK_BOX(column), make_label(label, "dim-label"), FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(column), bar.create(label), FALSE, FALSE, 0);
        gtk_container_add(GTK_CONTAINER(meter_row), column);
    };
    meter("Input · peak", input_meter);
    meter("Output · peak", output_meter);
    gtk_box_pack_start(GTK_BOX(volume), meter_row, FALSE, FALSE, 0);
    gr_label = make_label("", "dim-label");
    gtk_box_pack_start(GTK_BOX(volume), gr_label, FALSE, FALSE, 0);
    peak_label = make_label("", "dim-label");
    gtk_box_pack_start(GTK_BOX(volume), peak_label, FALSE, FALSE, 0);
    GtkWidget* clear = listening_button("Clear peak readings", "METERS RESET");
    gtk_widget_set_tooltip_text(clear,
        "Clear the highest recorded levels and clipping warnings. This does not change the sound.");
    gtk_widget_set_halign(clear, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(volume), clear, FALSE, FALSE, 0);

    GtkWidget* preamp = add_control(
        "Output volume",
        "Changes both listening options equally. Lower it if the output clips.",
        "dB", 0, -24, 12, 0.5, 1, preamp_adj, preamp_scale, preamp_spin);
    g_signal_handlers_disconnect_by_func(preamp_adj, reinterpret_cast<gpointer>(on_any_slider_changed), this);
    g_signal_connect(preamp_adj, "value-changed", G_CALLBACK(+[](GtkAdjustment* adjustment, gpointer data) {
        auto* app = static_cast<CrossfeedGuiApp*>(data);
        if (app->suppress_events) return;
        ++app->param_edit_seq_;
        app->state.preamp_db = static_cast<float>(gtk_adjustment_get_value(adjustment));
        app->update_preset_and_subtitle();
        app->update_response();
        app->suppress_events = true;
        app->update_listening();
        app->suppress_events = false;
        app->schedule_param_sync();
    }), this);
    gtk_box_pack_start(GTK_BOX(volume), preamp, FALSE, FALSE, 0);

    limiter_check = gtk_check_button_new_with_label("Safety limiter (-0.1 dBFS lookahead ceiling)");
    gtk_widget_set_tooltip_text(limiter_check,
        "Hold the output at -0.1 dBFS with a 5 ms stereo-linked 4x-ISP lookahead limiter.\n"
        "Prevents digital clipping when raising volume. Check the GR readout above when active.");
    atk_object_set_name(gtk_widget_get_accessible(limiter_check), "Safety limiter");
    g_signal_connect(limiter_check, "toggled", G_CALLBACK(+[](GtkToggleButton* button, gpointer data) {
        auto* app = static_cast<CrossfeedGuiApp*>(data);
        if (app->suppress_events) return;
        const bool active = gtk_toggle_button_get_active(button);
        app->state.limiter = active;
        if (!app->preview_mode) {
            app->listening_command(std::string("SET limiter=") + (active ? "1" : "0"));
        }
        app->update_ui();
    }), this);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(limiter_check), FALSE);
    gtk_box_pack_start(GTK_BOX(volume), limiter_check, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(volume_expander), volume);
    gtk_box_pack_start(GTK_BOX(card), volume_expander, FALSE, FALSE, 0);

    clip_notice = make_label("", "cf-warning-banner");
    gtk_widget_set_no_show_all(clip_notice, TRUE);
    gtk_box_pack_start(GTK_BOX(card), clip_notice, FALSE, FALSE, 0);

    gtk_widget_show_all(card);
    gtk_widget_set_no_show_all(card, TRUE); // Window/tray show_all must NEVER expose opt-in comparison tools.
    gtk_widget_set_visible(card, show_comparison);
    if (show_comparison && !preview_mode) start_meters_poll();
    return card;
}

} // namespace crossfeed
