// Frequency-response graph wiring: the graph always shows the prepared DSP
// state; hovering a factory preset adds a ghost curve without touching audio.
// Definitions for members declared in src/gui_app.hpp.
#include "../gui_app.hpp"
#include "../response.hpp"

namespace crossfeed {

gboolean CrossfeedGuiApp::on_preset_enter(GtkWidget* widget, GdkEventCrossing*, gpointer data) {
    auto* app = static_cast<CrossfeedGuiApp*>(data);
    app->hovered_preset = static_cast<const CrossfeedPreset*>(g_object_get_data(G_OBJECT(widget), "cf-preset"));
    app->update_response();
    return FALSE;
}

gboolean CrossfeedGuiApp::on_preset_leave(GtkWidget*, GdkEventCrossing*, gpointer data) {
    auto* app = static_cast<CrossfeedGuiApp*>(data);
    app->hovered_preset = nullptr;
    app->update_response();
    return FALSE;
}

gboolean CrossfeedGuiApp::on_preset_focus(GtkWidget* widget, GdkEventFocus*, gpointer data) {
    return on_preset_enter(widget, nullptr, data);
}

gboolean CrossfeedGuiApp::on_preset_blur(GtkWidget* widget, GdkEventFocus*, gpointer data) {
    return on_preset_leave(widget, nullptr, data);
}

void CrossfeedGuiApp::update_response() {
    if (!response_graph.widget) return;
    if (!CrossfeedDSP::valid_sample_rate(state.sample_rate)) {
        gtk_widget_hide(response_graph.widget);
        gtk_label_set_text(GTK_LABEL(response_caption), "Unsupported sample rate");
        gtk_label_set_text(GTK_LABEL(response_summary), "The engine passes audio through at this rate.");
        return;
    }
    gtk_widget_show(response_graph.widget);
    response_model.set_all_params(state.sample_rate, state.level_db, state.freq_hz,
        state.delay_us, state.phase_apf_hz, state.center_trim_db, state.shadow_hz,
        state.advanced_effects, state.enabled, false, state.legacy_voicing);
    response_model.set_preamp_db(state.preamp_db);
    auto graph_params = response_model.get_params();
    if (!state.comparison_available && !state.enabled) graph_params.trim_linear = 1;
    response_graph.update(graph_params);
    const bool a_active = preview_mode ? (state.enabled && state.slots[0] && CrossfeedDSP::same_sound(current_sound(), preview_slots[0])) : state.slot_active[0];
    const bool b_active = preview_mode ? (state.enabled && state.slots[1] && CrossfeedDSP::same_sound(current_sound(), preview_slots[1])) : state.slot_active[1];
    response_graph.ghost_label = "Alternate slot";
    if (hovered_preset) {
        const auto& p = *hovered_preset;
        CrossfeedDSP candidate;
        candidate.set_all_params(state.sample_rate, p.level_db, p.freq_hz, p.delay_us,
            p.phase_apf_hz, p.center_trim_db, p.shadow_hz, true, state.enabled,
            false, state.legacy_voicing);
        candidate.set_preamp_db(state.preamp_db);
        response_graph.ghost_label = std::string("Preview: ") + p.name;
        response_graph.update_ghost(candidate.get_params());
    } else if (a_active && state.slots[1]) {
        const auto& alt = preview_mode ? preview_slots[1] : state.slot_params[1];
        CrossfeedDSP alt_dsp;
        alt_dsp.set_all_params(state.sample_rate, alt.level_db, alt.freq_hz, alt.delay_us,
            alt.phase_apf_hz, alt.center_trim_db, alt.shadow_hz, alt.advanced_effects, true);
        alt_dsp.set_preamp_db(state.preamp_db);
        response_graph.update_ghost(alt_dsp.get_params());
    } else if (b_active && state.slots[0]) {
        const auto& alt = preview_mode ? preview_slots[0] : state.slot_params[0];
        CrossfeedDSP alt_dsp;
        alt_dsp.set_all_params(state.sample_rate, alt.level_db, alt.freq_hz, alt.delay_us,
            alt.phase_apf_hz, alt.center_trim_db, alt.shadow_hz, alt.advanced_effects, true);
        alt_dsp.set_preamp_db(state.preamp_db);
        response_graph.update_ghost(alt_dsp.get_params());
    } else {
        response_graph.clear_ghost();
    }
    char caption[80];
    std::snprintf(caption, sizeof(caption), "%s · %.1f kHz", state.enabled ? "Filter response" : "Bypassed", state.sample_rate / 1000.0);
    gtk_label_set_text(GTK_LABEL(response_caption), caption);
    if (hovered_preset) {
        std::string hint = std::string("Previewing: ") + hovered_preset->name + " (cyan curve) · click card to apply";
        gtk_label_set_text(GTK_LABEL(response_summary), hint.c_str());
    } else if (!response_graph.is_hovering) {
        const auto dc = response_at(response_graph.params, 0);
        char summary[160];
        std::snprintf(summary, sizeof(summary), "Mono at DC  %+.2f dB     ·     Side at DC  %+.2f dB     ·     Hover for values", dc.mono_db(), dc.side_db());
        gtk_label_set_text(GTK_LABEL(response_summary), summary);
    }
}

} // namespace crossfeed
