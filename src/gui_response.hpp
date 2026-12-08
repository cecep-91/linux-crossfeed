#pragma once

#include "response.hpp"
#include <gtk/gtk.h>
#include <gdk/gdkkeysyms.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <functional>
#include <string>

namespace crossfeed {

// Shared theme-color contrast utilities (GTK-thread only; never hardcodes
// unthemed light-only or dark-only palettes).
namespace detail {

inline double relative_luminance(const GdkRGBA& c) {
    const auto lin = [](double v) {
        v = std::clamp(v, 0.0, 1.0);
        return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
    };
    return 0.2126 * lin(c.red) + 0.7152 * lin(c.green) + 0.0722 * lin(c.blue);
}

inline double contrast_ratio(const GdkRGBA& a, const GdkRGBA& b) {
    const double la = relative_luminance(a);
    const double lb = relative_luminance(b);
    return (std::max(la, lb) + 0.05) / (std::min(la, lb) + 0.05);
}

inline GdkRGBA ensure_contrast(GdkRGBA color, const GdkRGBA& bg, const GdkRGBA& fg, double min_ratio) {
    for (int i = 0; i < 16; ++i) {
        if (contrast_ratio(color, bg) >= min_ratio) break;
        color.red += 0.16 * (fg.red - color.red);
        color.green += 0.16 * (fg.green - color.green);
        color.blue += 0.16 * (fg.blue - color.blue);
    }
    return color;
}

inline GdkRGBA lookup_theme_color(GtkStyleContext* style, const char* name, const GdkRGBA& fallback) {
    GdkRGBA out{};
    if (gtk_style_context_lookup_color(style, name, &out)) return out;
    return fallback;
}

} // namespace detail

// GTK-thread-only steady-state filter frequency-response chart.
// Reuses prepared DSP coefficients (including fractional delay); repainting
// never touches the engine or the real-time audio thread.
class ResponseGraph {
public:
    static constexpr double LEFT_PAD = 54.0;
    static constexpr double RIGHT_PAD = 20.0;
    static constexpr double TOP_PAD = 30.0;
    static constexpr double BOTTOM_PAD = 28.0;

    GtkWidget* widget = nullptr;
    FilterParams params;
    struct Point { double frequency, mono, side, phase_deg, delay_us; };
    std::array<Point, 321> points{};
    bool has_ghost = false;
    std::string ghost_label = "Alternate slot";
    FilterParams ghost_params;
    std::array<Point, 321> ghost_points{};
    double upper_frequency = 20000.0;
    double lower_db = -12.0;
    double upper_db = 3.0;

    // Interactive pointer & keyboard inspection state
    bool is_hovering = false;
    bool has_focus = false;
    bool hovering_crossover = false;
    bool dragging_crossover = false;
    double focus_freq = DEFAULT_FREQ_HZ;
    std::function<void(double frequency)> crossover_callback = nullptr;
    const char* last_cursor_ = nullptr;
    double hover_x = -1.0;
    double hover_y = -1.0;
    std::function<void(double freq, double mono, double side, double phase, double delay)> hover_callback = nullptr;
    std::function<void()> hover_leave_callback = nullptr;

    GtkWidget* create() {
        widget = gtk_drawing_area_new();
        gtk_widget_set_size_request(widget, 280, 162);
        gtk_widget_set_hexpand(widget, TRUE);
        gtk_widget_set_can_focus(widget, TRUE);
        gtk_widget_add_events(widget,
            GDK_POINTER_MOTION_MASK | GDK_ENTER_NOTIFY_MASK | GDK_LEAVE_NOTIFY_MASK |
            GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK |
            GDK_KEY_PRESS_MASK | GDK_FOCUS_CHANGE_MASK);
        gtk_widget_set_has_tooltip(widget, TRUE);
        atk_object_set_name(gtk_widget_get_accessible(widget),
                            "Steady-state filter frequency response chart");
        atk_object_set_role(gtk_widget_get_accessible(widget), ATK_ROLE_CHART);
        g_signal_connect(widget, "draw", G_CALLBACK(draw), this);
        g_signal_connect(widget, "motion-notify-event", G_CALLBACK(on_motion), this);
        g_signal_connect(widget, "button-press-event", G_CALLBACK(on_press), this);
        g_signal_connect(widget, "button-release-event", G_CALLBACK(on_release), this);
        g_signal_connect(widget, "leave-notify-event", G_CALLBACK(on_leave), this);
        g_signal_connect(widget, "focus-in-event", G_CALLBACK(on_focus_in), this);
        g_signal_connect(widget, "focus-out-event", G_CALLBACK(on_focus_out), this);
        g_signal_connect(widget, "key-press-event", G_CALLBACK(on_key_press), this);
        g_signal_connect(widget, "query-tooltip", G_CALLBACK(tooltip), this);
        return widget;
    }

    void update_ghost(const FilterParams& ghost) {
        ghost_params = ghost;
        has_ghost = true;
        for (size_t i = 0; i < ghost_points.size(); ++i) {
            const double f = 20.0 * std::pow(upper_frequency / 20.0, double(i) / (ghost_points.size() - 1));
            const auto r = response_at(ghost_params, f);
            const double d = group_delay_us(ghost_params, f);
            ghost_points[i] = {f, r.mono_db(), r.side_db(), r.phase_deg(), d};
            upper_db = std::max(upper_db, std::ceil(std::max(r.mono_db(), r.side_db()) / 3.0) * 3.0);
            lower_db = std::min(lower_db, std::floor(std::min(r.mono_db(), r.side_db()) / 6.0) * 6.0);
        }
        lower_db = std::max(-60.0, lower_db);
        if (widget) gtk_widget_queue_draw(widget);
    }

    void clear_ghost() {
        if (has_ghost) {
            has_ghost = false;
            if (widget) gtk_widget_queue_draw(widget);
        }
    }

    void update(const FilterParams& prepared) {
        params = prepared;
        upper_frequency = std::max(40.0, std::min(20000.0, double(params.sample_rate) * 0.49));
        focus_freq = std::clamp(focus_freq, 20.0, upper_frequency);
        lower_db = -12.0;
        upper_db = 3.0;
        for (size_t i = 0; i < points.size(); ++i) {
            const double f = 20.0 * std::pow(upper_frequency / 20.0, double(i) / (points.size() - 1));
            const auto r = response_at(params, f);
            const double d = group_delay_us(params, f);
            points[i] = {f, r.mono_db(), r.side_db(), r.phase_deg(), d};
            upper_db = std::max(upper_db, std::ceil(std::max(r.mono_db(), r.side_db()) / 3.0) * 3.0);
            lower_db = std::min(lower_db, std::floor(std::min(r.mono_db(), r.side_db()) / 6.0) * 6.0);
        }
        lower_db = std::max(-60.0, lower_db);
        if (widget) {
            char summary[512];
            const auto dc = response_at(params, 0);
            std::snprintf(summary, sizeof(summary),
                "Calculated steady-state filter transfer response (not a live audio spectrum), %.1f kHz sample rate. "
                "Mono sum at DC: %+.2f dB; side difference at DC: %+.2f dB; crossover %.0f Hz. "
                "Solid line: mono (L + R), dashed line: side (L - R). Use Left/Right arrows when focused to inspect frequencies. %s",
                double(params.sample_rate) / 1000.0, dc.mono_db(), dc.side_db(),
                std::clamp(double(params.freq_hz), 0.0, 99999.0),
                params.enabled ? "" : "Filter bypassed: flat transfer response.");
            atk_object_set_description(gtk_widget_get_accessible(widget), summary);
            gtk_widget_queue_draw(widget);
        }
    }

private:
    static void text(GtkWidget* w, cairo_t* cr, const char* value, double x, double y,
                     double align = 0, double scale = 0.86, PangoWeight weight = PANGO_WEIGHT_NORMAL) {
        PangoLayout* layout = gtk_widget_create_pango_layout(w, value);
        PangoAttrList* attrs = pango_attr_list_new();
        pango_attr_list_insert(attrs, pango_attr_scale_new(scale));
        if (weight != PANGO_WEIGHT_NORMAL) {
            pango_attr_list_insert(attrs, pango_attr_weight_new(weight));
        }
        pango_layout_set_attributes(layout, attrs);
        int width = 0, height = 0;
        pango_layout_get_pixel_size(layout, &width, &height);
        cairo_move_to(cr, x - width * align, y - height / 2.0);
        pango_cairo_show_layout(cr, layout);
        pango_attr_list_unref(attrs);
        g_object_unref(layout);
    }

    static gboolean draw(GtkWidget* w, cairo_t* cr, gpointer data) {
        auto& graph = *static_cast<ResponseGraph*>(data);
        const double width = gtk_widget_get_allocated_width(w);
        const double height = gtk_widget_get_allocated_height(w);
        constexpr double left = LEFT_PAD, right = RIGHT_PAD, top = TOP_PAD, bottom = BOTTOM_PAD;
        const double plot_width = width - left - right;
        const double plot_height = height - top - bottom;
        if (plot_width <= 8 || plot_height <= 8) return FALSE;

        GtkStyleContext* style = gtk_widget_get_style_context(w);
        GdkRGBA fg{};
        gtk_style_context_get_color(style, GTK_STATE_FLAG_NORMAL, &fg);

        GdkRGBA base_fallback{1.0 - fg.red, 1.0 - fg.green, 1.0 - fg.blue, 1.0};
        GdkRGBA background = detail::lookup_theme_color(
            style, "theme_base_color",
            detail::lookup_theme_color(style, "theme_bg_color", base_fallback));

        GdkRGBA accent = detail::lookup_theme_color(style, "theme_selected_bg_color", fg);
        accent = detail::ensure_contrast(accent, background, fg, 3.2);

        // Theme-derived comparison curve color (uses GTK semantic warning/success
        // tokens when present, falling back to a theme-derived rotated blend).
        GdkRGBA ghost_seed{
            std::clamp(0.35 * fg.red + 0.65 * (1.0 - accent.red), 0.0, 1.0),
            std::clamp(0.55 * fg.green + 0.45 * accent.blue, 0.0, 1.0),
            std::clamp(0.45 * fg.blue + 0.55 * accent.green, 0.0, 1.0),
            1.0
        };
        GdkRGBA ghost_col = detail::lookup_theme_color(
            style, "warning_color",
            detail::lookup_theme_color(style, "success_color", ghost_seed));
        ghost_col = detail::ensure_contrast(ghost_col, background, fg, 3.6);

        const GdkRGBA border_col = detail::lookup_theme_color(style, "borders", fg);

        const auto x_of = [&](double f) {
            const double clamped = std::clamp(f, 20.0, graph.upper_frequency);
            return left + std::log(clamped / 20.0) / std::log(graph.upper_frequency / 20.0) * plot_width;
        };
        const auto y_of = [&](double db) {
            return top + (graph.upper_db - db) / (graph.upper_db - graph.lower_db) * plot_height;
        };
        const auto ink = [&](const GdkRGBA& c, double alpha) {
            cairo_set_source_rgba(cr, c.red, c.green, c.blue, alpha);
        };

        // 1. Top legend (encodes series with BOTH line style and text label).
        const bool compact_legend = plot_width < 390;
        for (int series = 0; series < 2; ++series) {
            const double lx = left + series * (compact_legend ? 124.0 : 156.0);
            ink(series == 0 ? accent : fg, graph.has_ghost ? 0.44 : 1.0);
            const double dash[] = {5.0, 4.0};
            cairo_set_dash(cr, dash, series ? 2 : 0, 0);
            cairo_set_line_width(cr, series == 0 ? 2.4 : 1.8);
            cairo_move_to(cr, lx, 11.0);
            cairo_line_to(cr, lx + 22.0, 11.0);
            cairo_stroke(cr);
            cairo_set_dash(cr, nullptr, 0, 0);
            ink(fg, graph.has_ghost ? 0.52 : 0.88);
            const char* lbl = series
                ? (compact_legend ? "Side (L−R)" : "Side diff · L − R")
                : (graph.has_ghost ? "Active Mono" : (compact_legend ? "Mono (L+R)" : "Mono sum · L + R"));
            text(w, cr, lbl, lx + 28.0, 11.0, 0.0, 0.85, series == 0 ? PANGO_WEIGHT_SEMIBOLD : PANGO_WEIGHT_NORMAL);
        }
        if (graph.has_ghost && plot_width >= 330) {
            const double lx = left + (compact_legend ? 248.0 : 312.0);
            ink(ghost_col, 1.0);
            const double gdash[] = {4.0, 3.0};
            cairo_set_dash(cr, gdash, 2, 0);
            cairo_set_line_width(cr, 2.2);
            cairo_move_to(cr, lx, 11.0);
            cairo_line_to(cr, lx + 20.0, 11.0);
            cairo_stroke(cr);
            cairo_set_dash(cr, nullptr, 0, 0);
            ink(ghost_col, 0.96);
            text(w, cr, graph.ghost_label.c_str(), lx + 26.0, 11.0, 0.0, 0.85, PANGO_WEIGHT_SEMIBOLD);
        }

        // 2. Recessed plot well + visible keyboard focus frame.
        ink(fg, 0.025);
        rounded_rect(cr, left, top, plot_width, plot_height, 7.0);
        cairo_fill(cr);

        // 3. Horizontal dB gridlines and 0 dB unity reference.
        const double span_db = graph.upper_db - graph.lower_db;
        const double db_step = span_db <= 16.0 ? 3.0 : (span_db <= 32.0 ? 6.0 : 12.0);
        for (double db = std::floor(graph.upper_db / db_step) * db_step; db >= graph.lower_db - 0.01; db -= db_step) {
            const double gy = y_of(db);
            if (gy < top - 0.5 || gy > top + plot_height + 0.5) continue;
            const bool is_unity = std::abs(db) < 0.01;
            ink(fg, is_unity ? 0.30 : 0.09);
            cairo_set_line_width(cr, is_unity ? 1.25 : 1.0);
            cairo_move_to(cr, left, gy);
            cairo_line_to(cr, width - right, gy);
            cairo_stroke(cr);

            char label[32];
            if (is_unity) std::snprintf(label, sizeof(label), "0 dB");
            else if (db > 0.0) std::snprintf(label, sizeof(label), "+%.0f dB", db);
            else std::snprintf(label, sizeof(label), "%.0f dB", db);
            ink(fg, is_unity ? 0.90 : 0.70);
            text(w, cr, label, left - 8.0, gy, 1.0, 0.82, is_unity ? PANGO_WEIGHT_SEMIBOLD : PANGO_WEIGHT_NORMAL);
        }

        // 4. Logarithmic frequency gridlines and Hz / kHz axis labels.
        const double frequencies[] = {20, 50, 100, 200, 500, 1000, 2000, 5000, 10000, 20000};
        double last_label_right = -100.0;
        for (double f : frequencies) {
            if (f > graph.upper_frequency + 0.01) continue;
            const double fx = x_of(f);
            const bool is_decade = (f == 100.0 || f == 1000.0 || f == 10000.0);
            ink(fg, is_decade ? 0.14 : 0.075);
            cairo_set_line_width(cr, 1.0);
            cairo_move_to(cr, fx, top);
            cairo_line_to(cr, fx, height - bottom);
            cairo_stroke(cr);

            if (fx - last_label_right < 42.0) continue;
            char label[24];
            if (f == 20.0 && plot_width >= 420.0) std::snprintf(label, sizeof(label), "20 Hz");
            else if (f == 1000.0 && plot_width >= 460.0) std::snprintf(label, sizeof(label), "1 kHz");
            else if (f >= 1000.0) std::snprintf(label, sizeof(label), "%.0fk", f / 1000.0);
            else std::snprintf(label, sizeof(label), "%.0f", f);
            ink(fg, is_decade ? 0.82 : 0.68);
            text(w, cr, label, fx, height - 11.0, 0.5, 0.82);
            last_label_right = fx;
        }

        // 5. Clipped transfer-response curves & crossover marker inside plot well.
        cairo_save(cr);
        rounded_rect(cr, left, top, plot_width, plot_height, 7.0);
        cairo_clip(cr);

        // Shaded low-frequency crossfeed blend envelope between Mono and Side.
        if (graph.params.enabled) {
            cairo_new_path(cr);
            for (size_t i = 0; i < graph.points.size(); ++i) {
                const double px = x_of(graph.points[i].frequency);
                const double py = y_of(graph.points[i].mono);
                if (i == 0) cairo_move_to(cr, px, py);
                else cairo_line_to(cr, px, py);
            }
            for (size_t i = graph.points.size(); i > 0; --i) {
                const auto& pt = graph.points[i - 1];
                cairo_line_to(cr, x_of(pt.frequency), y_of(pt.side));
            }
            cairo_close_path(cr);
            ink(accent, graph.has_ghost ? 0.04 : 0.12);
            cairo_fill(cr);
        }

        // Active Side (dashed) then Mono (solid) curves.
        const double active_mono_alpha = graph.has_ghost ? 0.36 : 1.0;
        const double active_side_alpha = graph.has_ghost ? 0.24 : 0.78;
        for (int series : {1, 0}) {
            ink(series == 0 ? accent : fg, series == 0 ? active_mono_alpha : active_side_alpha);
            cairo_set_line_width(cr, series == 0 ? 2.5 : 1.85);
            const double dash[] = {5.0, 4.0};
            cairo_set_dash(cr, dash, series ? 2 : 0, 0);
            bool first = true;
            for (const auto& p : graph.points) {
                const double px = x_of(p.frequency);
                const double py = y_of(series ? p.side : p.mono);
                if (first) cairo_move_to(cr, px, py);
                else cairo_line_to(cr, px, py);
                first = false;
            }
            cairo_stroke(cr);
            cairo_set_dash(cr, nullptr, 0, 0);
        }

        // Comparison / preview ghost curves.
        if (graph.has_ghost) {
            ink(ghost_col, 0.96);
            cairo_set_line_width(cr, 2.35);
            const double ghost_dash_mono[] = {5.0, 3.0};
            cairo_set_dash(cr, ghost_dash_mono, 2, 0);
            bool first = true;
            for (const auto& p : graph.ghost_points) {
                if (first) cairo_move_to(cr, x_of(p.frequency), y_of(p.mono));
                else cairo_line_to(cr, x_of(p.frequency), y_of(p.mono));
                first = false;
            }
            cairo_stroke(cr);

            ink(ghost_col, 0.60);
            cairo_set_line_width(cr, 1.65);
            const double ghost_dash_side[] = {3.0, 3.0};
            cairo_set_dash(cr, ghost_dash_side, 2, 0);
            first = true;
            for (const auto& p : graph.ghost_points) {
                if (first) cairo_move_to(cr, x_of(p.frequency), y_of(p.side));
                else cairo_line_to(cr, x_of(p.frequency), y_of(p.side));
                first = false;
            }
            cairo_stroke(cr);
            cairo_set_dash(cr, nullptr, 0, 0);
        }

        // Draggable crossover marker connected to freq_adj.
        const double cutoff_x = x_of(graph.params.freq_hz);
        const bool marker_hot = graph.hovering_crossover || graph.dragging_crossover;
        ink(accent, marker_hot ? 0.85 : 0.42);
        cairo_set_line_width(cr, marker_hot ? 1.6 : 1.1);
        cairo_set_dash(cr, nullptr, 0, 0);
        cairo_move_to(cr, cutoff_x, top);
        cairo_line_to(cr, cutoff_x, height - bottom);
        cairo_stroke(cr);

        const double handle_y = top + 10.0;
        if (marker_hot) {
            ink(accent, 0.24);
            cairo_arc(cr, cutoff_x, handle_y, graph.dragging_crossover ? 11.0 : 9.5, 0, 6.2831853);
            cairo_fill(cr);
        }
        ink(accent, 1.0);
        cairo_arc(cr, cutoff_x, handle_y, graph.dragging_crossover ? 6.5 : (marker_hot ? 5.8 : 4.8), 0, 6.2831853);
        cairo_fill_preserve(cr);
        ink(background, 0.92);
        cairo_set_line_width(cr, 1.5);
        cairo_stroke(cr);

        // Subtle crossover frequency tag (always readable, highlighted on hover/drag).
        {
            char fpill[32];
            std::snprintf(fpill, sizeof(fpill), "fc %.0f Hz", graph.params.freq_hz);
            PangoLayout* fl = gtk_widget_create_pango_layout(w, fpill);
            PangoAttrList* fa = pango_attr_list_new();
            pango_attr_list_insert(fa, pango_attr_scale_new(0.78));
            pango_attr_list_insert(fa, pango_attr_weight_new(marker_hot ? PANGO_WEIGHT_BOLD : PANGO_WEIGHT_SEMIBOLD));
            pango_layout_set_attributes(fl, fa);
            int tw = 0, th = 0;
            pango_layout_get_pixel_size(fl, &tw, &th);
            const bool flip_left = (cutoff_x + tw + 22.0 > width - right);
            const double px = flip_left ? cutoff_x - tw - 14.0 : cutoff_x + 10.0;
            const double py = top + 3.0;
            ink(background, marker_hot ? 0.92 : 0.78);
            rounded_rect(cr, px - 5.0, py, tw + 10.0, th + 4.0, 5.0);
            cairo_fill_preserve(cr);
            ink(accent, marker_hot ? 0.65 : 0.28);
            cairo_set_line_width(cr, 1.0);
            cairo_stroke(cr);
            ink(fg, marker_hot ? 0.96 : 0.78);
            cairo_move_to(cr, px, py + 2.0);
            pango_cairo_show_layout(cr, fl);
            pango_attr_list_unref(fa);
            g_object_unref(fl);
        }

        // Interactive cursor crosshair & intersection markers (pointer hover OR keyboard focus).
        const bool pointer_active = graph.is_hovering && graph.hover_x >= left && graph.hover_x <= width - right;
        const bool cursor_active = pointer_active || graph.has_focus;
        double cursor_freq = graph.focus_freq;
        double cursor_x = x_of(cursor_freq);
        if (pointer_active) {
            cursor_x = graph.hover_x;
            cursor_freq = 20.0 * std::pow(graph.upper_frequency / 20.0,
                std::clamp((graph.hover_x - left) / plot_width, 0.0, 1.0));
        }

        if (cursor_active) {
            const auto hr = response_at(graph.params, cursor_freq);

            ink(accent, 0.50);
            cairo_set_line_width(cr, 1.2);
            const double hair_dash[] = {2.5, 2.5};
            cairo_set_dash(cr, hair_dash, 2, 0);
            cairo_move_to(cr, cursor_x, top);
            cairo_line_to(cr, cursor_x, height - bottom);
            cairo_stroke(cr);
            cairo_set_dash(cr, nullptr, 0, 0);

            ink(accent, 1.0);
            cairo_arc(cr, cursor_x, y_of(hr.mono_db()), 4.2, 0, 6.2831853);
            cairo_fill_preserve(cr);
            ink(background, 0.90);
            cairo_set_line_width(cr, 1.2);
            cairo_stroke(cr);

            ink(fg, 0.95);
            cairo_arc(cr, cursor_x, y_of(hr.side_db()), 3.6, 0, 6.2831853);
            cairo_fill_preserve(cr);
            ink(background, 0.90);
            cairo_set_line_width(cr, 1.2);
            cairo_stroke(cr);
        }
        cairo_restore(cr);

        // Plot border (draws crisp accent focus ring when keyboard-focused).
        if (graph.has_focus || gtk_widget_has_focus(w)) {
            ink(accent, 0.85);
            cairo_set_line_width(cr, 1.8);
        } else {
            ink(border_col, detail::contrast_ratio(border_col, background) >= 1.3 ? 0.45 : 0.14);
            cairo_set_line_width(cr, 1.0);
        }
        rounded_rect(cr, left, top, plot_width, plot_height, 7.0);
        cairo_stroke(cr);

        // Floating HUD readout pill (auto-positions to avoid legend collision on narrow widths).
        if (cursor_active) {
            const auto hr = response_at(graph.params, cursor_freq);
            char badge[128];
            if (graph.params.enabled) {
                if (plot_width < 430.0) {
                    std::snprintf(badge, sizeof(badge), "%.0f Hz · M %+.1f · S %+.1f dB",
                                  cursor_freq, hr.mono_db(), hr.side_db());
                } else {
                    std::snprintf(badge, sizeof(badge), "%.0f Hz · M %+.1f dB · S %+.1f dB · Δθ %+.0f°",
                                  cursor_freq, hr.mono_db(), hr.side_db(), hr.phase_deg());
                }
            } else {
                std::snprintf(badge, sizeof(badge), "%.0f Hz · Bypassed (%+.1f dB)",
                              cursor_freq, hr.mono_db());
            }
            PangoLayout* bl = gtk_widget_create_pango_layout(w, badge);
            PangoAttrList* ba = pango_attr_list_new();
            pango_attr_list_insert(ba, pango_attr_scale_new(0.82));
            pango_attr_list_insert(ba, pango_attr_family_new("monospace"));
            pango_layout_set_attributes(bl, ba);
            int bw = 0, bh = 0;
            pango_layout_get_pixel_size(bl, &bw, &bh);
            const bool place_inside_bottom = (plot_width < 430.0);
            const double bx = width - right - bw - (place_inside_bottom ? 20.0 : 14.0);
            const double by = place_inside_bottom
                ? (top + plot_height - bh - 10.0)
                : (11.0 - bh / 2.0 - 2.0);
            ink(background, 0.92);
            rounded_rect(cr, bx, by, bw + 14.0, bh + 4.0, 7.0);
            cairo_fill_preserve(cr);
            ink(accent, 0.40);
            cairo_set_line_width(cr, 1.0);
            cairo_stroke(cr);
            ink(fg, 0.94);
            cairo_move_to(cr, bx + 7.0, by + 2.0);
            pango_cairo_show_layout(cr, bl);
            pango_attr_list_unref(ba);
            g_object_unref(bl);
        }
        return FALSE;
    }

    static void rounded_rect(cairo_t* cr, double x, double y, double w, double h, double r) {
        if (w < 2 * r) r = w / 2;
        if (h < 2 * r) r = h / 2;
        cairo_new_sub_path(cr);
        cairo_arc(cr, x + w - r, y + r, r, -1.5707963, 0);
        cairo_arc(cr, x + w - r, y + h - r, r, 0, 1.5707963);
        cairo_arc(cr, x + r, y + h - r, r, 1.5707963, 3.1415926);
        cairo_arc(cr, x + r, y + r, r, 3.1415926, 4.7123889);
        cairo_close_path(cr);
    }

    void set_cursor_name(GtkWidget* w, const char* name) {
        if (name == last_cursor_) return;
        last_cursor_ = name;
        GdkWindow* gwin = gtk_widget_get_window(w);
        if (!gwin) return;
        GdkCursor* cursor = name ? gdk_cursor_new_from_name(gtk_widget_get_display(w), name) : nullptr;
        gdk_window_set_cursor(gwin, cursor);
        if (cursor) g_object_unref(cursor);
    }

    void emit_focus_readout() {
        if (hover_callback) {
            const auto r = response_at(params, focus_freq);
            const double d = group_delay_us(params, focus_freq);
            hover_callback(focus_freq, r.mono_db(), r.side_db(), r.phase_deg(), d);
        }
    }

public:
    static gboolean on_press(GtkWidget* w, GdkEventButton* event, gpointer data) {
        auto& graph = *static_cast<ResponseGraph*>(data);
        const double plot_width = gtk_widget_get_allocated_width(w) - (LEFT_PAD + RIGHT_PAD);
        if (event->button != 1 || plot_width <= 0 || !graph.crossover_callback) return FALSE;
        const double cutoff_x = LEFT_PAD + std::log(graph.params.freq_hz / 20.0) /
            std::log(graph.upper_frequency / 20.0) * plot_width;
        if (std::abs(event->x - cutoff_x) > 14.0 || event->y < 24.0 ||
            event->y > gtk_widget_get_allocated_height(w) - BOTTOM_PAD) return FALSE;
        gtk_widget_grab_focus(w);
        graph.dragging_crossover = true;
        gtk_widget_queue_draw(w);
        return TRUE;
    }

    static gboolean on_release(GtkWidget* w, GdkEventButton* event, gpointer data) {
        auto& graph = *static_cast<ResponseGraph*>(data);
        if (event->button != 1 || !graph.dragging_crossover) return FALSE;
        graph.dragging_crossover = false;
        gtk_widget_queue_draw(w);
        return TRUE;
    }

    static gboolean on_motion(GtkWidget* w, GdkEventMotion* event, gpointer data) {
        auto& graph = *static_cast<ResponseGraph*>(data);
        graph.is_hovering = true;
        graph.hover_x = event->x;
        graph.hover_y = event->y;
        const double width = gtk_widget_get_allocated_width(w);
        const double height = gtk_widget_get_allocated_height(w);
        const double plot_width = width - LEFT_PAD - RIGHT_PAD;
        const bool in_plot = plot_width > 0 && event->x >= LEFT_PAD && event->x <= width - RIGHT_PAD &&
                             event->y >= 24.0 && event->y <= height - BOTTOM_PAD;
        const double cutoff_x = plot_width > 0
            ? LEFT_PAD + std::log(graph.params.freq_hz / 20.0) / std::log(graph.upper_frequency / 20.0) * plot_width
            : -100.0;
        graph.hovering_crossover = in_plot && std::abs(event->x - cutoff_x) <= 14.0;
        if (graph.dragging_crossover || graph.hovering_crossover) {
            graph.set_cursor_name(w, "col-resize");
        } else if (in_plot) {
            graph.set_cursor_name(w, "crosshair");
        } else {
            graph.set_cursor_name(w, nullptr);
        }
        if (graph.dragging_crossover && plot_width > 0 && graph.crossover_callback) {
            const double frequency = 20.0 * std::pow(graph.upper_frequency / 20.0,
                std::clamp((event->x - LEFT_PAD) / plot_width, 0.0, 1.0));
            const double clamped = std::clamp(frequency, double(MIN_FREQ_HZ), double(MAX_FREQ_HZ));
            graph.focus_freq = std::clamp(clamped, 20.0, graph.upper_frequency);
            graph.crossover_callback(clamped);
        }
        if (graph.hover_callback && plot_width > 0 && event->x >= LEFT_PAD && event->x <= width - RIGHT_PAD) {
            const double f = 20.0 * std::pow(graph.upper_frequency / 20.0,
                std::clamp((event->x - LEFT_PAD) / plot_width, 0.0, 1.0));
            graph.focus_freq = f;
            const auto r = response_at(graph.params, f);
            const double d = group_delay_us(graph.params, f);
            graph.hover_callback(f, r.mono_db(), r.side_db(), r.phase_deg(), d);
        }
        gtk_widget_queue_draw(w);
        return FALSE;
    }

    static gboolean on_leave(GtkWidget* w, GdkEventCrossing*, gpointer data) {
        auto& graph = *static_cast<ResponseGraph*>(data);
        graph.is_hovering = false;
        graph.hovering_crossover = false;
        graph.hover_x = -1.0;
        graph.hover_y = -1.0;
        graph.set_cursor_name(w, nullptr);
        if (graph.has_focus) {
            graph.emit_focus_readout();
        } else if (graph.hover_leave_callback) {
            graph.hover_leave_callback();
        }
        gtk_widget_queue_draw(w);
        return FALSE;
    }

    static gboolean on_focus_in(GtkWidget* w, GdkEventFocus*, gpointer data) {
        auto& graph = *static_cast<ResponseGraph*>(data);
        graph.has_focus = true;
        graph.focus_freq = std::clamp(double(graph.params.freq_hz), 20.0, graph.upper_frequency);
        if (!graph.is_hovering) {
            graph.emit_focus_readout();
        }
        gtk_widget_queue_draw(w);
        return FALSE;
    }

    static gboolean on_focus_out(GtkWidget* w, GdkEventFocus*, gpointer data) {
        auto& graph = *static_cast<ResponseGraph*>(data);
        graph.has_focus = false;
        graph.dragging_crossover = false;
        if (!graph.is_hovering && graph.hover_leave_callback) {
            graph.hover_leave_callback();
        }
        gtk_widget_queue_draw(w);
        return FALSE;
    }

    static gboolean on_key_press(GtkWidget* w, GdkEventKey* event, gpointer data) {
        auto& graph = *static_cast<ResponseGraph*>(data);
        const guint mods = event->state & gtk_accelerator_get_default_mod_mask();
        const bool shift = (mods & GDK_SHIFT_MASK) != 0;
        const bool ctrl = (mods & GDK_CONTROL_MASK) != 0;

        if (shift && graph.crossover_callback &&
            (event->keyval == GDK_KEY_Left || event->keyval == GDK_KEY_Right)) {
            const double delta = (ctrl ? 50.0 : 10.0) * (event->keyval == GDK_KEY_Right ? 1.0 : -1.0);
            const double next = std::clamp(double(graph.params.freq_hz) + delta,
                                           double(MIN_FREQ_HZ), double(MAX_FREQ_HZ));
            graph.focus_freq = std::clamp(next, 20.0, graph.upper_frequency);
            graph.crossover_callback(next);
            graph.emit_focus_readout();
            gtk_widget_queue_draw(w);
            return TRUE;
        }

        double next_freq = graph.focus_freq;
        if (event->keyval == GDK_KEY_Left) {
            next_freq *= std::pow(2.0, ctrl ? -1.0 / 3.0 : -1.0 / 12.0);
        } else if (event->keyval == GDK_KEY_Right) {
            next_freq *= std::pow(2.0, ctrl ? 1.0 / 3.0 : 1.0 / 12.0);
        } else if (event->keyval == GDK_KEY_Home) {
            next_freq = 20.0;
        } else if (event->keyval == GDK_KEY_End) {
            next_freq = graph.upper_frequency;
        } else {
            return FALSE;
        }

        graph.focus_freq = std::clamp(next_freq, 20.0, graph.upper_frequency);
        graph.emit_focus_readout();
        gtk_widget_queue_draw(w);
        return TRUE;
    }

    static gboolean tooltip(GtkWidget* w, gint x, gint, gboolean keyboard, GtkTooltip* tip, gpointer data) {
        auto& graph = *static_cast<ResponseGraph*>(data);
        const double width = gtk_widget_get_allocated_width(w) - (LEFT_PAD + RIGHT_PAD);
        if (keyboard || width <= 0) {
            gtk_tooltip_set_text(tip,
                "Calculated steady-state filter frequency response (not live audio). "
                "Solid: mono sum (L + R). Dashed: side difference (L − R). "
                "Hover or focus and use Left/Right arrows to inspect values; Shift+Left/Right or drag fc to adjust crossover.");
        } else {
            const double f = 20.0 * std::pow(graph.upper_frequency / 20.0,
                                             std::clamp((x - LEFT_PAD) / width, 0.0, 1.0));
            const auto r = response_at(graph.params, f);
            const double d = group_delay_us(graph.params, f);
            char label[280];
            if (graph.params.enabled) {
                std::snprintf(label, sizeof(label),
                    "%.0f Hz (steady-state filter)\nMono sum: %+.2f dB\nSide diff: %+.2f dB\nPhase Δθ: %+.1f°\nGroup delay: %.0f µs",
                    f, r.mono_db(), r.side_db(), r.phase_deg(), d);
            } else {
                std::snprintf(label, sizeof(label),
                    "%.0f Hz\nFilter bypassed (%+.2f dB flat)", f, r.mono_db());
            }
            gtk_tooltip_set_text(tip, label);
        }
        return TRUE;
    }
};

// Sample-peak meter with real ballistics: two channel bars, dB ticks at
// -6/-12/-18/-24/-36/-60, peak-hold markers decaying at 24 dB/s (~2.5 s across
// the 60 dB window), and numeric dBFS labels. GTK-thread only.
class StereoMeter {
public:
    struct Channel {
        float peak_db = -60.0f;   // Current block peak.
        float hold_db = -60.0f;   // Decaying peak hold.
        gint64 hold_ms = 0;       // When the hold was last matched.
    };

    GtkWidget* widget = nullptr;
    Channel left, right;
    static constexpr float FLOOR_DB = -60.0f;
    static constexpr float HOLD_DECAY_DB_PER_S = 24.0f; // ~2.5 s over the window.

    // Pure state transition, unit-tested without GTK: convert a linear peak
    // to dB, latch the hold, and decay it based on elapsed wall time. Overs
    // past 0 dBFS stay visible as positive values instead of clamping.
    static void update_channel(Channel& channel, float linear_peak, gint64 now_ms) {
        float db = FLOOR_DB;
        if (linear_peak > 0.0f && std::isfinite(linear_peak))
            db = std::max(FLOOR_DB, 20.0f * std::log10(linear_peak));
        channel.peak_db = db;
        if (db >= channel.hold_db) {
            channel.hold_db = db;
            channel.hold_ms = now_ms;
        } else if (channel.hold_db > FLOOR_DB && now_ms > channel.hold_ms) {
            const float elapsed_s = static_cast<float>(now_ms - channel.hold_ms) / 1000.0f;
            channel.hold_db = std::max(FLOOR_DB, channel.hold_db - HOLD_DECAY_DB_PER_S * elapsed_s);
            channel.hold_ms = now_ms;
        }
    }

    void update(float left_peak, float right_peak, gint64 now_ms) {
        update_channel(left, left_peak, now_ms);
        update_channel(right, right_peak, now_ms);
        if (widget) gtk_widget_queue_draw(widget);
    }

    void reset() {
        left = Channel{};
        right = Channel{};
        if (widget) gtk_widget_queue_draw(widget);
    }

    GtkWidget* create(const char* name) {
        widget = gtk_drawing_area_new();
        gtk_widget_set_size_request(widget, 210, 62);
        gtk_widget_set_hexpand(widget, TRUE);
        atk_object_set_name(gtk_widget_get_accessible(widget), name);
        atk_object_set_role(gtk_widget_get_accessible(widget), ATK_ROLE_LEVEL_BAR);
        g_signal_connect(widget, "draw", G_CALLBACK(draw), this);
        return widget;
    }

private:
    static void rounded_rect(cairo_t* cr, double x, double y, double w, double h, double r) {
        if (w < 2 * r) r = w / 2;
        if (h < 2 * r) r = h / 2;
        cairo_new_sub_path(cr);
        cairo_arc(cr, x + w - r, y + r, r, -1.5707963, 0);
        cairo_arc(cr, x + w - r, y + h - r, r, 0, 1.5707963);
        cairo_arc(cr, x + r, y + h - r, r, 1.5707963, 3.1415926);
        cairo_arc(cr, x + r, y + r, r, 3.1415926, 4.7123889);
        cairo_close_path(cr);
    }

    static gboolean draw(GtkWidget* w, cairo_t* cr, gpointer data) {
        auto& meter = *static_cast<StereoMeter*>(data);
        GtkStyleContext* style = gtk_widget_get_style_context(w);
        GdkRGBA fg{};
        gtk_style_context_get_color(style, GTK_STATE_FLAG_NORMAL, &fg);
        GdkRGBA bg_fallback{1.0 - fg.red, 1.0 - fg.green, 1.0 - fg.blue, 1.0};
        GdkRGBA bg = detail::lookup_theme_color(style, "theme_base_color", bg_fallback);
        GdkRGBA accent = detail::ensure_contrast(
            detail::lookup_theme_color(style, "theme_selected_bg_color", fg), bg, fg, 2.8);
        GdkRGBA warn_col = detail::ensure_contrast(
            detail::lookup_theme_color(style, "warning_color", accent), bg, fg, 2.8);
        GdkRGBA err_col = detail::ensure_contrast(
            detail::lookup_theme_color(style, "error_color", warn_col), bg, fg, 2.8);

        const double width = gtk_widget_get_allocated_width(w);
        const double left_pad = 20.0, right_pad = 58.0, top = 6.0;
        const double bar_w = width - left_pad - right_pad;
        const double bar_h = 9.0;
        const double gap = 7.0;
        if (bar_w <= 10.0) return FALSE;

        const auto x_of = [&](float db) -> double {
            const float frac = std::clamp((db - FLOOR_DB) / (0.0f - FLOOR_DB), 0.0f, 1.0f);
            return left_pad + frac * bar_w;
        };

        const struct { const char* label; StereoMeter::Channel* ch; double y; } rows[] = {
            {"L", &meter.left, top},
            {"R", &meter.right, top + bar_h + gap}
        };

        const auto draw_text = [&](const char* str, double tx, double ty, double scale, PangoWeight weight, bool monospace, double align_x) {
            PangoLayout* layout = gtk_widget_create_pango_layout(w, str);
            PangoAttrList* attrs = pango_attr_list_new();
            pango_attr_list_insert(attrs, pango_attr_scale_new(scale));
            pango_attr_list_insert(attrs, pango_attr_weight_new(weight));
            if (monospace) pango_attr_list_insert(attrs, pango_attr_family_new("monospace"));
            pango_layout_set_attributes(layout, attrs);
            int tw = 0, th = 0;
            pango_layout_get_pixel_size(layout, &tw, &th);
            cairo_move_to(cr, tx - tw * align_x, ty - th / 2.0);
            pango_cairo_show_layout(cr, layout);
            pango_attr_list_unref(attrs);
            g_object_unref(layout);
        };

        // Theme-derived calibrated gradient across full meter span (-60..0 dB).
        cairo_pattern_t* bar_grad = cairo_pattern_create_linear(left_pad, 0, left_pad + bar_w, 0);
        cairo_pattern_add_color_stop_rgba(bar_grad, 0.0, accent.red, accent.green, accent.blue, 0.92);
        cairo_pattern_add_color_stop_rgba(bar_grad, 0.88, accent.red, accent.green, accent.blue, 0.95);
        cairo_pattern_add_color_stop_rgba(bar_grad, 0.94, warn_col.red, warn_col.green, warn_col.blue, 0.96);
        cairo_pattern_add_color_stop_rgba(bar_grad, 0.99, err_col.red, err_col.green, err_col.blue, 0.98);
        cairo_pattern_add_color_stop_rgba(bar_grad, 1.0, err_col.red, err_col.green, err_col.blue, 1.0);

        for (const auto& row : rows) {
            cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.82);
            draw_text(row.label, 2.0, row.y + bar_h * 0.5, 0.86, PANGO_WEIGHT_BOLD, false, 0.0);

            cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.10);
            rounded_rect(cr, left_pad, row.y, bar_w, bar_h, 3.0);
            cairo_fill(cr);

            cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.16);
            cairo_set_line_width(cr, 1.0);
            rounded_rect(cr, left_pad, row.y, bar_w, bar_h, 3.0);
            cairo_stroke(cr);

            if (row.ch->peak_db > FLOOR_DB) {
                const double fill_w = std::max(4.0, x_of(row.ch->peak_db) - left_pad);
                cairo_save(cr);
                rounded_rect(cr, left_pad, row.y, fill_w, bar_h, 3.0);
                cairo_clip(cr);
                cairo_set_source(cr, bar_grad);
                cairo_rectangle(cr, left_pad, row.y, fill_w, bar_h);
                cairo_fill(cr);
                cairo_restore(cr);
            }

            if (row.ch->hold_db > FLOOR_DB) {
                const double hx = std::clamp(x_of(row.ch->hold_db), left_pad, left_pad + bar_w);
                cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.92);
                cairo_set_line_width(cr, 2.0);
                cairo_move_to(cr, hx, row.y - 1.0);
                cairo_line_to(cr, hx, row.y + bar_h + 1.0);
                cairo_stroke(cr);
            }

            char num[24];
            if (row.ch->peak_db <= -58.0f) {
                std::snprintf(num, sizeof(num), "-- dB");
            } else {
                std::snprintf(num, sizeof(num), "%+.1f dB", row.ch->peak_db);
            }
            cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.82);
            draw_text(num, left_pad + bar_w + 6.0, row.y + bar_h * 0.5, 0.80, PANGO_WEIGHT_BOLD, true, 0.0);
        }
        cairo_pattern_destroy(bar_grad);

        const double scale_y = top + 2.0 * bar_h + gap + 4.0;
        cairo_set_line_width(cr, 1.0);
        for (float db : {-60.0f, -36.0f, -24.0f, -18.0f, -12.0f, -6.0f, 0.0f}) {
            const double tx = x_of(db);
            cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.25);
            cairo_move_to(cr, tx, scale_y);
            cairo_line_to(cr, tx, scale_y + 3.0);
            cairo_stroke(cr);

            char lbl[12];
            std::snprintf(lbl, sizeof(lbl), "%.0f", db);
            cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.64);
            draw_text(lbl, tx, scale_y + 10.0, 0.72, PANGO_WEIGHT_NORMAL, false, 0.5);
        }

        return FALSE;
    }
};

} // namespace crossfeed
