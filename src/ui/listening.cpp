// A/B audition card: bypass choice, session slots, meters, loudness match,
// safety limiter and the GUI-only display preferences. Definitions for the
// members declared in src/gui_app.hpp; this file used to be included directly
// into the class body as gui_listening.inc.
#include "../gui_app.hpp"

namespace crossfeed {

float CrossfeedGuiApp::match_db_delta(float rms_a, float rms_b) {
    if (rms_a <= 0.0f || rms_b <= 0.0f || !std::isfinite(rms_a) || !std::isfinite(rms_b))
        return 0.0f; // Not enough signal to compare.
    return 20.0f * std::log10(rms_b / rms_a); // dB to add to preamp.
}

// GUI preferences live separately from engine state, which IPC may save.
bool CrossfeedGuiApp::load_comparison_preference() {
    GKeyFile* file = g_key_file_new();
    g_key_file_load_from_file(file, (Config::get_config_dir() + "/gui.ini").c_str(), G_KEY_FILE_NONE, nullptr);
    const bool visible = g_key_file_get_boolean(file, "Interface", "show_comparison", nullptr);
    g_key_file_unref(file);
    return visible;
}

bool CrossfeedGuiApp::save_comparison_preference(bool visible) {
    if (g_mkdir_with_parents(Config::get_config_dir().c_str(), 0700) != 0) return false;
    const std::string path = Config::get_config_dir() + "/gui.ini";
    GKeyFile* file = g_key_file_new();
    g_key_file_load_from_file(file, path.c_str(), G_KEY_FILE_NONE, nullptr);
    g_key_file_set_boolean(file, "Interface", "show_comparison", visible);
    const bool saved = g_key_file_save_to_file(file, path.c_str(), nullptr);
    g_key_file_unref(file);
    return saved;
}

bool CrossfeedGuiApp::load_tray_notice_shown() {
    GKeyFile* file = g_key_file_new();
    g_key_file_load_from_file(file, (Config::get_config_dir() + "/gui.ini").c_str(), G_KEY_FILE_NONE, nullptr);
    const bool shown = g_key_file_get_boolean(file, "Interface", "tray_notice_shown", nullptr);
    g_key_file_unref(file);
    return shown;
}

bool CrossfeedGuiApp::save_tray_notice_shown(bool shown) {
    if (g_mkdir_with_parents(Config::get_config_dir().c_str(), 0700) != 0) return false;
    const std::string path = Config::get_config_dir() + "/gui.ini";
    GKeyFile* file = g_key_file_new();
    g_key_file_load_from_file(file, path.c_str(), G_KEY_FILE_NONE, nullptr);
    g_key_file_set_boolean(file, "Interface", "tray_notice_shown", shown);
    const bool saved = g_key_file_save_to_file(file, path.c_str(), nullptr);
    g_key_file_unref(file);
    return saved;
}

double CrossfeedGuiApp::gain_db(float gain) { return 20 * std::log10(std::max(1e-6f, gain)); }

FilterParams CrossfeedGuiApp::current_sound() const {
    FilterParams p;
    p.level_db = state.level_db; p.freq_hz = state.freq_hz;
    p.delay_us = state.delay_us; p.phase_apf_hz = state.phase_apf_hz;
    p.center_trim_db = state.center_trim_db; p.shadow_hz = state.shadow_hz;
    p.advanced_effects = state.advanced_effects; p.enabled = state.enabled;
    p.preamp_db = state.preamp_db; p.sample_rate = state.sample_rate;
    return p;
}

void CrossfeedGuiApp::show_listening_error(const std::string& error) {
    GtkWidget* dialog = gtk_message_dialog_new(GTK_WINDOW(window), GTK_DIALOG_MODAL,
        GTK_MESSAGE_ERROR, GTK_BUTTONS_CLOSE, "%s", error.c_str());
    gtk_dialog_run(GTK_DIALOG(dialog)); gtk_widget_destroy(dialog);
}

bool CrossfeedGuiApp::listening_command(const std::string& command) {
    if (preview_mode) {
        if (command == "AB STORE A" || command == "AB STORE B") {
            unsigned slot = command.back() == 'A' ? 0 : 1;
            preview_slots[slot] = current_sound();
            state.slot_params[slot] = current_sound();
            state.slots[slot] = true;
        } else if (command == "AB A" || command == "AB B") {
            unsigned slot = command.back() == 'A' ? 0 : 1;
            if (!state.slots[slot]) return false;
            const auto& p = preview_slots[slot];
            apply_params(true, p.level_db, p.freq_hz, p.delay_us, p.phase_apf_hz,
                         p.center_trim_db, p.shadow_hz, p.advanced_effects);
        } else if (command == "AB DRY" || command == "ON") {
            state.enabled = command == "ON";
        }
        update_ui(); return true;
    }
    if (command == "AB STORE A" || command == "AB STORE B") {
        unsigned slot = command.back() == 'A' ? 0 : 1;
        state.slot_params[slot] = current_sound();
        state.slots[slot] = true;
    }
    // Flush a pending slider update before a store/recall transaction.
    if (slider_ipc_timeout_id) {
        g_source_remove(slider_ipc_timeout_id); slider_ipc_timeout_id = 0;
        send_current_params_to_engine();
    }
    bridge_post([command] {
        std::string response;
        IpcClient::send_command(Config::get_socket_path(), command, response);
        return response;
    }, [this](const std::string& response) {
        if (response.find("\"error\"") != std::string::npos)
            show_listening_error("The engine could not apply this action. Restart an older engine after updating, and store a slot before recalling it.");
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

// Fast meter telemetry: one METERS round-trip at a time, values applied
// straight to the ballistics state; labels refresh without a UI rebuild.
void CrossfeedGuiApp::apply_meters(const std::string& resp) {
    protocol::Json doc;
    if (!protocol::parse(resp, doc) || doc.type != protocol::Json::Type::Object) return;
    const gint64 now_ms = g_get_monotonic_time() / 1000;
    // Engine-decayed envelopes catch transients the 40 ms poll would otherwise
    // miss between blocks; per-block peaks remain the fallback for engines
    // that do not publish envelope fields.
    input_meter.update(static_cast<float>(doc.numeric("env_in_l", doc.numeric("in_l", 0))),
                       static_cast<float>(doc.numeric("env_in_r", doc.numeric("in_r", 0))), now_ms);
    output_meter.update(static_cast<float>(doc.numeric("env_out_l", doc.numeric("out_l", 0))),
                        static_cast<float>(doc.numeric("env_out_r", doc.numeric("out_r", 0))), now_ms);
    state.listening.input_clip = doc.flag("clip_in", state.listening.input_clip);
    state.listening.output_clip = doc.flag("clip_out", state.listening.output_clip);
    state.listening.input_invalid = doc.flag("input_invalid", state.listening.input_invalid);
    state.limiting_db = static_cast<float>(doc.numeric("gr_db", 0));
    match_feed(static_cast<float>(doc.numeric("rms_out", 0)));
    if (gr_label) {
        char gr[80];
        if (state.limiting_db > 0.05f) std::snprintf(gr, sizeof(gr), "Limiting  -%.1f dB", state.limiting_db);
        else std::snprintf(gr, sizeof(gr), "No limiting");
        gtk_label_set_text(GTK_LABEL(gr_label), gr);
    }
    gtk_label_set_text(GTK_LABEL(clip_notice), state.listening.output_clip ?
        "Output is too loud. Open Volume & meters and lower Output volume." :
        state.listening.input_invalid ? "Bad audio data from source (fixed)" :
        "The incoming audio has clipped. Lower the volume in the source app.");
    gtk_widget_set_visible(clip_notice, !preview_mode &&
        (state.listening.input_clip || state.listening.output_clip || state.listening.input_invalid));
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

// One-shot loudness match state machine (main thread only).
void CrossfeedGuiApp::match_begin(unsigned slot) {
    if (match_phase != 0) return;
    match_slot = slot;
    match_phase = 1;
    match_sum_sq = 0;
    match_polls = 0;
    if (match_button) gtk_widget_set_sensitive(match_button, FALSE);
    if (match_status) gtk_label_set_text(GTK_LABEL(match_status), "Measuring current sound…");
}

// Called from apply_meters with each METERS reply's rms_out.
void CrossfeedGuiApp::match_feed(float rms_out) {
    if (match_phase == 0) return;
    match_sum_sq += static_cast<double>(rms_out) * rms_out;
    ++match_polls;
    if (match_polls < 10) return;  // ~400 ms at the 40 ms meter poll.
    const double mean = match_sum_sq / match_polls;
    const float rms = static_cast<float>(std::sqrt(mean));
    if (match_phase == 1) {
        state.match_rms_current = rms;
        match_phase = 2;
        match_sum_sq = 0;
        match_polls = 0;
        if (match_status) gtk_label_set_text(GTK_LABEL(match_status), "Measuring saved slot…");
        listening_command(match_slot == 0 ? "AB A" : "AB B");
        return;
    }
    // Phase 2 done: adjust the shared preamp so the slot matches current.
    const float delta = match_db_delta(state.match_rms_current, rms);
    match_phase = 0;
    if (match_button) gtk_widget_set_sensitive(match_button, TRUE);
    if (delta == 0.0f) {
        if (match_status) gtk_label_set_text(GTK_LABEL(match_status),
            "Not enough signal to compare. Play audio and try again.");
        return;
    }
    const float preamp = std::clamp(state.preamp_db + delta, -24.0f, 12.0f);
    char message[128];
    std::snprintf(message, sizeof(message), "Matched: output volume %+.1f dB (adjusted %+.1f dB).",
                  preamp, preamp - state.preamp_db);
    state.preamp_db = preamp;
    gtk_adjustment_set_value(preamp_adj, preamp);
    if (match_status) gtk_label_set_text(GTK_LABEL(match_status), message);
    std::ostringstream cmd;
    cmd.imbue(std::locale::classic());
    cmd << "SET preamp=" << preamp;
    bridge_post([command = cmd.str()] {
        std::string resp;
        IpcClient::send_command(Config::get_socket_path(), command, resp);
        return resp;
    }, nullptr);
}

void CrossfeedGuiApp::update_listening() {
    if (!trim_label) return;
    gtk_adjustment_set_value(preamp_adj, state.preamp_db);
    std::ostringstream text;
    if (!preview_mode && !state.comparison_available) text << "Restart Crossfeed after updating so original audio follows output trim.";
    else {
        if (preview_mode) text << "Preview · no audio. ";
        text << std::fixed << std::setprecision(1) << "Output trim: "
             << (state.advanced_effects ? state.center_trim_db : 0.0f) << " dB on both options.";
        if (!state.advanced_effects) text << " Pure mode bypasses the trim stage.";
    }
    gtk_label_set_text(GTK_LABEL(trim_label), text.str().c_str());
    const bool available = preview_mode || state.comparison_available;
    for (unsigned i = 0; i < 4; ++i)
        gtk_widget_set_sensitive(comparison_buttons[i], available && (i < 2 || state.slots[i - 2]));
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(comparison_buttons[state.enabled ? 1 : 0]), TRUE);
    for (unsigned i = 0; i < 2; ++i) {
        const bool active = i == (state.enabled ? 1u : 0u);
        const char* name = i == 0 ? "Original audio" : "With crossfeed";
        const std::string label = std::string(active ? "✓ " : "") + name;
        gtk_button_set_label(GTK_BUTTON(comparison_buttons[i]), label.c_str());
        GtkStyleContext* style = gtk_widget_get_style_context(comparison_buttons[i]);
        if (active) gtk_style_context_add_class(style, "suggested-action");
        else gtk_style_context_remove_class(style, "suggested-action");
        const bool selected = preview_mode ? (state.enabled && state.slots[i] && CrossfeedDSP::same_sound(current_sound(), preview_slots[i])) : state.slot_active[i];
        gtk_widget_set_sensitive(store_buttons[i], available);
        const std::string letter = i == 0 ? "A" : "B";
        gtk_button_set_label(GTK_BUTTON(store_buttons[i]),
            (state.slots[i] ? "Replace " + letter + " with current" : "Save current as " + letter).c_str());
        gtk_label_set_text(GTK_LABEL(slot_labels[i]), !state.slots[i] ? "No settings saved yet." :
            selected ? "Saved · these settings are playing." : "Saved for this session.");
        gtk_widget_set_tooltip_text(comparison_buttons[i + 2], !state.slots[i] ?
            "Choose a preset or adjust the sound, then save it here first." : "Listen with these saved settings.");
    }
    gtk_label_set_text(GTK_LABEL(clip_notice), state.listening.output_clip ?
        "Output is too loud. Open Volume & meters and lower Output volume." :
        state.listening.input_invalid ? "Bad audio data from source (fixed)" :
        "The incoming audio has clipped. Lower the volume in the source app.");
    gtk_widget_set_visible(clip_notice, !preview_mode &&
        (state.listening.input_clip || state.listening.output_clip || state.listening.input_invalid));
    const gint64 now_ms = g_get_monotonic_time() / 1000;
    if (preview_mode) {
        input_meter.update(0.0f, 0.0f, now_ms);
        output_meter.update(0.0f, 0.0f, now_ms);
    }
    if (limiter_check && gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(limiter_check)) != state.limiter)
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(limiter_check), state.limiter);
    if (gr_label) {
        char gr[80];
        if (preview_mode) std::snprintf(gr, sizeof(gr), "Safety limiter preview - no telemetry");
        else if (state.limiting_db > 0.05f)
            std::snprintf(gr, sizeof(gr), "Limiting  -%.1f dB", state.limiting_db);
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
    gtk_box_pack_start(GTK_BOX(card), make_label("A/B Audition", "cf-heading"), FALSE, FALSE, 0);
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
        gtk_widget_set_tooltip_text(button, i == 0 ?
            "Bypass crossfeed (Original audio). Output trim and volume still apply." :
            "Active crossfeed processing.");
        g_object_set_data_full(G_OBJECT(button), "listening-command", g_strdup(commands[i]), g_free);
        g_signal_connect(button, "toggled", G_CALLBACK(+[](GtkToggleButton* b, gpointer data) {
            auto* app = static_cast<CrossfeedGuiApp*>(data);
            if (!app->suppress_events && gtk_toggle_button_get_active(b)) {
                if (!app->listening_command(static_cast<const char*>(g_object_get_data(G_OBJECT(b), "listening-command"))))
                    app->update_ui(); // Restore the confirmed selection if the action failed.
            }
        }), this);
        gtk_box_pack_start(GTK_BOX(choices), button, TRUE, TRUE, 0);
    }
    gtk_box_pack_start(GTK_BOX(card), choices, FALSE, FALSE, 0);
    trim_label = make_label("", "dim-label");
    gtk_box_pack_start(GTK_BOX(card), trim_label, FALSE, FALSE, 0);

    compare_expander = gtk_expander_new("A/B Quick Slots");
    gtk_widget_set_tooltip_text(compare_expander, "Store current settings into session slots A and B for fast A/B comparison.");
    GtkWidget* comparison = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_margin_top(comparison, 8);
    GtkWidget* slots = responsive_grid();
    for (unsigned i = 0; i < 2; ++i) {
        GtkWidget* column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
        gtk_box_pack_start(GTK_BOX(column), make_label(i == 0 ? "Slot A" : "Slot B", "cf-heading"), FALSE, FALSE, 0);
        slot_labels[i] = make_label("No settings saved yet.", "dim-label");
        gtk_box_pack_start(GTK_BOX(column), slot_labels[i], FALSE, FALSE, 0);
        store_buttons[i] = listening_button(i == 0 ? "Save current as A" : "Save current as B", i == 0 ? "AB STORE A" : "AB STORE B");
        gtk_widget_set_tooltip_text(store_buttons[i], "Remember current settings in this slot. Preamp stays shared.");
        comparison_buttons[i + 2] = listening_button(i == 0 ? "Listen to A" : "Listen to B", i == 0 ? "AB A" : "AB B");
        gtk_box_pack_start(GTK_BOX(column), store_buttons[i], FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(column), comparison_buttons[i + 2], FALSE, FALSE, 0);
        gtk_container_add(GTK_CONTAINER(slots), column);
    }
    gtk_box_pack_start(GTK_BOX(comparison), slots, FALSE, FALSE, 0);
    match_button = listening_button("Match loudness", "MATCH-BEGIN");
    gtk_widget_set_tooltip_text(match_button,
        "Measures the current sound, then the saved slot you listen to, and adjusts the\n"
        "shared Output volume so the slot matches within about half a dB. One-shot and\n"
        "manual; audio keeps playing during both measurements.");
    g_signal_connect(match_button, "clicked", G_CALLBACK(+[](GtkButton*, gpointer data) {
        auto* app = static_cast<CrossfeedGuiApp*>(data);
        app->match_begin(app->state.slots[0] ? 0u : 1u);  // Prefer slot A when stored.
    }), this);
    gtk_box_pack_start(GTK_BOX(comparison), match_button, FALSE, FALSE, 0);
    match_status = make_label("", "dim-label");
    gtk_box_pack_start(GTK_BOX(comparison), match_status, FALSE, FALSE, 0);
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
    meter("Input · sample peak", input_meter);
    meter("Output · sample peak", output_meter);
    gtk_box_pack_start(GTK_BOX(volume), meter_row, FALSE, FALSE, 0);
    gr_label = make_label("", "dim-label");
    gtk_box_pack_start(GTK_BOX(volume), gr_label, FALSE, FALSE, 0);
    peak_label = make_label("", "dim-label");
    gtk_box_pack_start(GTK_BOX(volume), peak_label, FALSE, FALSE, 0);
    GtkWidget* clear = listening_button("Clear peak readings", "METERS RESET");
    gtk_widget_set_tooltip_text(clear, "Clear the highest recorded levels and clipping warnings. This does not change the sound.");
    gtk_widget_set_halign(clear, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(volume), clear, FALSE, FALSE, 0);
    GtkWidget* preamp = add_control("Output volume", "Changes both listening options equally. Lower it if the output clips.", "dB",
        0, -24, 12, .5, 1, preamp_adj, preamp_scale, preamp_spin);
    // Preamp has a dedicated transaction and stays shared across A/B slots.
    g_signal_handlers_disconnect_by_func(preamp_adj, reinterpret_cast<gpointer>(on_any_slider_changed), this);
    g_signal_connect(preamp_adj, "value-changed", G_CALLBACK(+[](GtkAdjustment* adjustment, gpointer data) {
        auto* app = static_cast<CrossfeedGuiApp*>(data);
        if (app->suppress_events) return;
        app->state.preamp_db = gtk_adjustment_get_value(adjustment);
        if (!app->preview_mode) {
            std::ostringstream cmd; cmd.imbue(std::locale::classic());
            cmd << "SET preamp=" << app->state.preamp_db;
            app->listening_command(cmd.str());
        } else app->update_ui();
    }), this);
    gtk_box_pack_start(GTK_BOX(volume), preamp, FALSE, FALSE, 0);
    limiter_check = gtk_check_button_new_with_label("Safety limiter");
    gtk_widget_set_tooltip_text(limiter_check,
        "Hold the output at -0.1 dBFS with a 5 ms stereo-linked lookahead limiter.\nPrevents digital clipping when raising volume. Check the GR readout above when it works.");
    atk_object_set_name(gtk_widget_get_accessible(limiter_check), "Safety limiter");
    g_signal_connect(limiter_check, "toggled", G_CALLBACK(+[](GtkToggleButton* button, gpointer data) {
        auto* app = static_cast<CrossfeedGuiApp*>(data);
        if (app->suppress_events) return;
        const bool active = gtk_toggle_button_get_active(button);
        if (app->preview_mode) {
            app->state.limiter = active;
            app->update_ui();
            return;
        }
        // Dedicated transaction, like preamp: never bundled with sliders.
        app->listening_command(std::string("SET limiter=") + (active ? "1" : "0"));
    }), this);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(limiter_check), FALSE);
    gtk_box_pack_start(GTK_BOX(volume), limiter_check, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(volume_expander), volume);
    gtk_box_pack_start(GTK_BOX(card), volume_expander, FALSE, FALSE, 0);
    clip_notice = make_label("", "dim-label");
    gtk_widget_set_no_show_all(clip_notice, TRUE);
    gtk_box_pack_start(GTK_BOX(card), clip_notice, FALSE, FALSE, 0);
    gtk_widget_show_all(card);
    gtk_widget_set_no_show_all(card, TRUE); // Window/tray show_all must not expose opt-in tools.
    gtk_widget_set_visible(card, show_comparison);
    return card;
}

} // namespace crossfeed
