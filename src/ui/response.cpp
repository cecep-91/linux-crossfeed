// Frequency-response graph wiring: the graph always shows the prepared DSP
// steady-state filter transfer state (never a live audio spectrum); hovering
// or focusing a factory preset overlays a ghost curve without touching audio.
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
        gtk_label_set_text(GTK_LABEL(response_caption), "Unsupported sample rate · dry passthrough");
        gtk_label_set_text(GTK_LABEL(response_summary),
                           "The engine passes audio through unscaled until a supported 8–192 kHz rate arrives.");
        return;
    }
    gtk_widget_show(response_graph.widget);
    response_model.set_all_params(state.sample_rate, state.level_db, state.freq_hz,
                                  state.delay_us, state.enabled, state.limiter);
    response_model.set_preamp_db(state.preamp_db);
    const auto graph_params = response_model.get_params();
    response_graph.update(graph_params);

    const bool a_active = preview_mode
        ? (state.enabled && state.slots[0] && CrossfeedDSP::same_sound(current_sound(), preview_slots[0]))
        : state.slot_active[0];
    const bool b_active = preview_mode
        ? (state.enabled && state.slots[1] && CrossfeedDSP::same_sound(current_sound(), preview_slots[1]))
        : state.slot_active[1];

    const auto show_ghost = [&](const std::string& label, float level_db, float freq_hz,
                                float delay_us, bool enabled, bool limiter) {
        response_model.set_all_params(state.sample_rate, level_db, freq_hz, delay_us, enabled, limiter);
        response_graph.ghost_label = label;
        response_graph.update_ghost(response_model.get_params());
    };

    if (hovered_preset) {
        const auto& p = *hovered_preset;
        show_ghost(std::string("Preview: ") + p.name, p.level_db, p.freq_hz, p.delay_us,
                   state.enabled, state.limiter);
    } else if (a_active && state.slots[1]) {
        const auto& alt = preview_mode ? preview_slots[1] : state.slot_params[1];
        show_ghost("Slot B", alt.level_db, alt.freq_hz, alt.delay_us, true, alt.limiter);
    } else if (b_active && state.slots[0]) {
        const auto& alt = preview_mode ? preview_slots[0] : state.slot_params[0];
        show_ghost("Slot A", alt.level_db, alt.freq_hz, alt.delay_us, true, alt.limiter);
    } else {
        response_graph.clear_ghost();
    }

    char caption[128];
    std::snprintf(caption, sizeof(caption),
                  "%s · %.1f kHz (steady-state model, not live audio)",
                  state.enabled ? "Filter frequency response" : "Bypassed flat response",
                  state.sample_rate / 1000.0);
    gtk_label_set_text(GTK_LABEL(response_caption), caption);

    if (hovered_preset) {
        const std::string hint = std::string("Previewing ") + hovered_preset->name +
                                 " (dashed overlay) · click or press Enter to apply";
        gtk_label_set_text(GTK_LABEL(response_summary), hint.c_str());
    } else if (!response_graph.is_hovering && !response_graph.has_focus) {
        update_response_summary();
    }
}

void CrossfeedGuiApp::update_response_summary() {
    if (!response_summary) return;
    const auto dc = response_at(response_graph.params, 0);
    const double itd = group_delay_us(response_graph.params, 100.0);
    char summary[224];
    std::snprintf(summary, sizeof(summary),
        "Mono at DC %+.2f\xC2\xA0" "dB · Side at DC %+.2f\xC2\xA0" "dB · LF ITD ~%.0f\xC2\xA0µs · Hover or focus chart",
        dc.mono_db(), dc.side_db(), itd);
    gtk_label_set_text(GTK_LABEL(response_summary), summary);
}

} // namespace crossfeed
