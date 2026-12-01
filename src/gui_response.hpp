#pragma once

#include "response.hpp"
#include <gtk/gtk.h>
#include <array>
#include <cstdio>
#include <functional>
#include <string>

namespace crossfeed {

// GTK-thread-only chart. Coefficients and curve points are cached on parameter
// changes; repainting never touches the engine or the real-time audio thread.
class ResponseGraph {
public:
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

    // Real-time interactive cursor state
    bool is_hovering = false;
    bool hovering_crossover = false;
    bool dragging_crossover = false;
    std::function<void(double frequency)> crossover_callback = nullptr;
    const char* last_cursor_ = nullptr;
    double hover_x = -1.0;
    double hover_y = -1.0;
    std::function<void(double freq, double mono, double side, double phase, double delay)> hover_callback = nullptr;
    std::function<void()> hover_leave_callback = nullptr;

    GtkWidget* create() {
        widget = gtk_drawing_area_new();
        gtk_widget_set_size_request(widget, 280, 150);
        gtk_widget_set_hexpand(widget, TRUE);
        gtk_widget_add_events(widget, GDK_POINTER_MOTION_MASK | GDK_ENTER_NOTIFY_MASK | GDK_LEAVE_NOTIFY_MASK | GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK);
        gtk_widget_set_has_tooltip(widget, TRUE);
        atk_object_set_name(gtk_widget_get_accessible(widget), "Frequency response");
        g_signal_connect(widget, "draw", G_CALLBACK(draw), this);
        g_signal_connect(widget, "motion-notify-event", G_CALLBACK(on_motion), this);
        g_signal_connect(widget, "button-press-event", G_CALLBACK(on_press), this);
        g_signal_connect(widget, "button-release-event", G_CALLBACK(on_release), this);
        g_signal_connect(widget, "leave-notify-event", G_CALLBACK(on_leave), this);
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
        upper_frequency = std::min(20000.0, double(params.sample_rate) * 0.49);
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
            char summary[256];
            const auto dc = response_at(params, 0);
            std::snprintf(summary, sizeof(summary),
                "Calculated steady-state response, %.1f kHz sample rate. Mono at DC: %.2f dB; side: %.2f dB. Solid line: mono, dashed line: side. %s",
                params.sample_rate / 1000.0, dc.mono_db(), dc.side_db(), params.enabled ? "" : "Filter bypassed: flat response.");
            atk_object_set_description(gtk_widget_get_accessible(widget), summary);
            gtk_widget_queue_draw(widget);
        }
    }

private:
    static void text(GtkWidget* w, cairo_t* cr, const char* value, double x, double y, double align = 0) {
        PangoLayout* layout = gtk_widget_create_pango_layout(w, value);
        PangoAttrList* attrs = pango_attr_list_new();
        pango_attr_list_insert(attrs, pango_attr_scale_new(0.88));
        pango_layout_set_attributes(layout, attrs);
        int width, height;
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
        constexpr double left = 54, right = 20, top = 28, bottom = 27;
        const double plot_width = width - left - right, plot_height = height - top - bottom;
        if (plot_width <= 0 || plot_height <= 0) return FALSE;
        GtkStyleContext* style = gtk_widget_get_style_context(w);
        GdkRGBA fg, accent, background;
        gtk_style_context_get_color(style, GTK_STATE_FLAG_NORMAL, &fg);
        if (!gtk_style_context_lookup_color(style, "theme_selected_bg_color", &accent)) accent = fg;
        double bg_lum = 0.1;
        const auto luminance = [](const GdkRGBA& c) {
            const auto linear = [](double v) { return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4); };
            return 0.2126 * linear(c.red) + 0.7152 * linear(c.green) + 0.0722 * linear(c.blue);
        };
        // Selection backgrounds can be too dark to use as a thin line on dark
        // themes. Move toward the theme foreground until contrast reaches 3:1.
        if (gtk_style_context_lookup_color(style, "theme_base_color", &background)) {
            bg_lum = luminance(background);
            for (int i = 0; i < 12; ++i) {
                const double a = luminance(accent);
                if ((std::max(a, bg_lum) + 0.05) / (std::min(a, bg_lum) + 0.05) >= 3.0) break;
                accent.red += 0.15 * (fg.red - accent.red);
                accent.green += 0.15 * (fg.green - accent.green);
                accent.blue += 0.15 * (fg.blue - accent.blue);
            }
        } else {
            background = {bg_lum, bg_lum, bg_lum, 1.0};
        }
        // Theme-adaptive preview curve color for >=4.5:1 contrast on both light and dark surfaces.
        const GdkRGBA ghost_col = (bg_lum >= 0.35)
            ? GdkRGBA{0.0, 0.45, 0.62, 1.0}
            : GdkRGBA{0.0, 0.85, 1.0, 1.0};
        const auto x = [&](double f) { return left + std::log(f / 20.0) / std::log(graph.upper_frequency / 20.0) * plot_width; };
        const auto y = [&](double db) { return top + (graph.upper_db - db) / (graph.upper_db - graph.lower_db) * plot_height; };
        const auto ink = [&](const GdkRGBA& c, double alpha) { cairo_set_source_rgba(cr, c.red, c.green, c.blue, alpha); };
        // Legend uses both line patterns and text, including in high-contrast themes.
        for (int series = 0; series < 2; ++series) {
            const double lx = left + series * 146;
            ink(series == 0 ? accent : fg, graph.has_ghost ? 0.40 : 1.0);
            const double dash[] = {5, 4};
            cairo_set_dash(cr, dash, series ? 2 : 0, 0);
            cairo_set_line_width(cr, 2);
            cairo_move_to(cr, lx, 10); cairo_line_to(cr, lx + 22, 10); cairo_stroke(cr);
            cairo_set_dash(cr, nullptr, 0, 0);
            ink(fg, graph.has_ghost ? 0.45 : 0.85);
            text(w, cr, series ? "Side · L − R" : (graph.has_ghost ? "Active Mono" : "Mono · L + R"), lx + 30, 10);
        }
        if (graph.has_ghost && plot_width >= 340) {
            const double lx = left + 280;
            ink(ghost_col, 1.0);
            const double gdash[] = {4, 3};
            cairo_set_dash(cr, gdash, 2, 0);
            cairo_set_line_width(cr, 2.2);
            cairo_move_to(cr, lx, 10); cairo_line_to(cr, lx + 22, 10); cairo_stroke(cr);
            cairo_set_dash(cr, nullptr, 0, 0);
            ink(ghost_col, 0.95);
            text(w, cr, graph.ghost_label.c_str(), lx + 30, 10);
        }
        const double db_step = graph.lower_db < -24 ? 12 : 6;
        for (double db = std::floor(graph.upper_db / db_step) * db_step; db >= graph.lower_db; db -= db_step) {
            ink(fg, db == 0 ? 0.28 : 0.10);
            cairo_set_line_width(cr, 1);
            cairo_move_to(cr, left, y(db)); cairo_line_to(cr, width - right, y(db)); cairo_stroke(cr);
            char label[32]; std::snprintf(label, sizeof(label), "%.0f dB", db);
            ink(fg, 0.72); text(w, cr, label, left - 9, y(db), 1);
        }
        const double frequencies[] = {20, 50, 100, 200, 500, 1000, 2000, 5000, 10000, 20000};
        double last_label = -100;
        for (double f : frequencies) {
            if (f > graph.upper_frequency + 0.01) continue;
            const double fx = x(f);
            ink(fg, 0.08);
            cairo_move_to(cr, fx, top); cairo_line_to(cr, fx, height - bottom); cairo_stroke(cr);
            if (fx - last_label < 44) continue;
            char label[24];
            if (f >= 1000) std::snprintf(label, sizeof(label), "%.0fk", f / 1000);
            else std::snprintf(label, sizeof(label), "%.0f", f);
            ink(fg, 0.72); text(w, cr, label, fx, height - 10, 0.5);
            last_label = fx;
        }
        cairo_save(cr);
        cairo_rectangle(cr, left, top, plot_width, plot_height); cairo_clip(cr);
        // Subtle shaded blend zone between Mono and Side highlights low-frequency crossfeed separation.
        if (graph.params.enabled) {
            cairo_new_path(cr);
            for (size_t i = 0; i < graph.points.size(); ++i) {
                const double px = x(graph.points[i].frequency);
                const double py = y(graph.points[i].mono);
                if (i == 0) cairo_move_to(cr, px, py);
                else cairo_line_to(cr, px, py);
            }
            for (size_t i = graph.points.size(); i > 0; --i) {
                const auto& pt = graph.points[i - 1];
                cairo_line_to(cr, x(pt.frequency), y(pt.side));
            }
            cairo_close_path(cr);
            ink(accent, graph.has_ghost ? 0.04 : 0.11);
            cairo_fill(cr);
        }
        // Draw active curves first (dimmed when hovering preview)
        const double active_mono_alpha = graph.has_ghost ? 0.35 : 1.0;
        const double active_side_alpha = graph.has_ghost ? 0.22 : 0.72;
        for (int series : {1, 0}) {
            ink(series == 0 ? accent : fg, series == 0 ? active_mono_alpha : active_side_alpha);
            cairo_set_line_width(cr, series == 0 ? 2.5 : 1.8);
            const double dash[] = {5, 4};
            cairo_set_dash(cr, dash, series ? 2 : 0, 0);
            bool first = true;
            for (const auto& p : graph.points) {
                if (first) cairo_move_to(cr, x(p.frequency), y(series ? p.side : p.mono));
                else cairo_line_to(cr, x(p.frequency), y(series ? p.side : p.mono));
                first = false;
            }
            cairo_stroke(cr);
            cairo_set_dash(cr, nullptr, 0, 0);
        }
        // Draw theme-contrasting preview/ghost curves on top.
        if (graph.has_ghost) {
            ink(ghost_col, 0.96);
            cairo_set_line_width(cr, 2.4);
            const double ghost_dash_mono[] = {5, 3};
            cairo_set_dash(cr, ghost_dash_mono, 2, 0);
            bool first = true;
            for (const auto& p : graph.ghost_points) {
                if (first) cairo_move_to(cr, x(p.frequency), y(p.mono));
                else cairo_line_to(cr, x(p.frequency), y(p.mono));
                first = false;
            }
            cairo_stroke(cr);

            ink(ghost_col, 0.58);
            cairo_set_line_width(cr, 1.6);
            const double ghost_dash_side[] = {3, 3};
            cairo_set_dash(cr, ghost_dash_side, 2, 0);
            first = true;
            for (const auto& p : graph.ghost_points) {
                if (first) cairo_move_to(cr, x(p.frequency), y(p.side));
                else cairo_line_to(cr, x(p.frequency), y(p.side));
                first = false;
            }
            cairo_stroke(cr);
            cairo_set_dash(cr, nullptr, 0, 0);
        }
        // Crossover handle edits the same adjustment as the native slider.
        const double cutoff_x = x(graph.params.freq_hz);
        const bool marker_hot = graph.hovering_crossover || graph.dragging_crossover;
        ink(accent, marker_hot ? 0.85 : 0.38);
        cairo_set_line_width(cr, marker_hot ? 1.5 : 1.0);
        cairo_set_dash(cr, nullptr, 0, 0);
        cairo_move_to(cr, cutoff_x, top); cairo_line_to(cr, cutoff_x, height - bottom);
        cairo_stroke(cr);
        if (marker_hot) {
            ink(accent, 0.24);
            cairo_arc(cr, cutoff_x, top + 8, graph.dragging_crossover ? 11 : 10, 0, 6.2831853);
            cairo_fill(cr);
        }
        ink(accent, 1.0);
        cairo_arc(cr, cutoff_x, top + 8, graph.dragging_crossover ? 6.5 : (graph.hovering_crossover ? 6 : 5), 0, 6.2831853);
        cairo_fill_preserve(cr);
        ink(background, 0.90);
        cairo_set_line_width(cr, 1.5);
        cairo_stroke(cr);
        if (marker_hot) {
            char fpill[24];
            std::snprintf(fpill, sizeof(fpill), "%.0f Hz", graph.params.freq_hz);
            PangoLayout* fl = gtk_widget_create_pango_layout(w, fpill);
            PangoAttrList* fa = pango_attr_list_new();
            pango_attr_list_insert(fa, pango_attr_scale_new(0.82));
            pango_attr_list_insert(fa, pango_attr_weight_new(PANGO_WEIGHT_BOLD));
            pango_layout_set_attributes(fl, fa);
            int tw = 0, th = 0;
            pango_layout_get_pixel_size(fl, &tw, &th);
            const bool flip_left = (cutoff_x + tw + 22 > width - right);
            const double px = flip_left ? cutoff_x - tw - 18 : cutoff_x + 12;
            const double py = top + 2;
            ink(background, 0.90);
            rounded_rect(cr, px - 5, py, tw + 10, th + 4, 6);
            cairo_fill_preserve(cr);
            ink(accent, 0.55);
            cairo_set_line_width(cr, 1.0);
            cairo_stroke(cr);
            ink(fg, 0.95);
            cairo_move_to(cr, px, py + 2);
            pango_cairo_show_layout(cr, fl);
            pango_attr_list_unref(fa);
            g_object_unref(fl);
        }
        // Interactive hover crosshair & intersection markers
        if (graph.is_hovering && graph.hover_x >= left && graph.hover_x <= width - right) {
            const double hf = 20.0 * std::pow(graph.upper_frequency / 20.0,
                std::clamp((graph.hover_x - left) / plot_width, 0.0, 1.0));
            const auto hr = response_at(graph.params, hf);

            // Vertical cursor line
            ink(accent, 0.45);
            cairo_set_line_width(cr, 1.2);
            const double hair_dash[] = {2, 2};
            cairo_set_dash(cr, hair_dash, 2, 0);
            cairo_move_to(cr, graph.hover_x, top);
            cairo_line_to(cr, graph.hover_x, height - bottom);
            cairo_stroke(cr);
            cairo_set_dash(cr, nullptr, 0, 0);

            // Curve intersection dots
            ink(accent, 1.0);
            cairo_arc(cr, graph.hover_x, y(hr.mono_db()), 4.0, 0, 6.2831853);
            cairo_fill(cr);

            ink(fg, 0.95);
            cairo_arc(cr, graph.hover_x, y(hr.side_db()), 3.5, 0, 6.2831853);
            cairo_fill(cr);
        }
        cairo_restore(cr);

        // Floating HUD pill when hovering
        if (graph.is_hovering && graph.hover_x >= left && graph.hover_x <= width - right) {
            const double hf = 20.0 * std::pow(graph.upper_frequency / 20.0,
                std::clamp((graph.hover_x - left) / plot_width, 0.0, 1.0));
            const auto hr = response_at(graph.params, hf);
            char badge[128];
            if (graph.params.enabled) {
                std::snprintf(badge, sizeof(badge), "%.0f Hz · M %+.1f dB · S %+.1f dB · Δθ %+.0f°",
                    hf, hr.mono_db(), hr.side_db(), hr.phase_deg());
            } else {
                std::snprintf(badge, sizeof(badge), "%.0f Hz · Bypassed", hf);
            }
            PangoLayout* bl = gtk_widget_create_pango_layout(w, badge);
            PangoAttrList* ba = pango_attr_list_new();
            pango_attr_list_insert(ba, pango_attr_scale_new(0.84));
            pango_layout_set_attributes(bl, ba);
            int bw = 0, bh = 0;
            pango_layout_get_pixel_size(bl, &bw, &bh);
            const double bx = width - right - bw - 8;
            const double by = 10.0 - bh / 2.0 - 2.0;
            ink(background, 0.90);
            rounded_rect(cr, bx, by, bw + 14, bh + 4, 8);
            cairo_fill_preserve(cr);
            ink(fg, 0.16);
            cairo_set_line_width(cr, 1.0);
            cairo_stroke(cr);
            ink(fg, 0.92);
            cairo_move_to(cr, bx + 7, by + 2);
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

public:
    static gboolean on_press(GtkWidget* w, GdkEventButton* event, gpointer data) {
        auto& graph = *static_cast<ResponseGraph*>(data);
        const double plot_width = gtk_widget_get_allocated_width(w) - 74.0;
        if (event->button != 1 || plot_width <= 0 || !graph.crossover_callback) return FALSE;
        const double cutoff_x = 54.0 + std::log(graph.params.freq_hz / 20.0) /
            std::log(graph.upper_frequency / 20.0) * plot_width;
        if (std::abs(event->x - cutoff_x) > 14 || event->y < 28 ||
            event->y > gtk_widget_get_allocated_height(w) - 27) return FALSE;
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
        constexpr double left = 54, right = 20, top = 28, bottom = 27;
        const double width = gtk_widget_get_allocated_width(w);
        const double height = gtk_widget_get_allocated_height(w);
        const double plot_width = width - left - right;
        const bool in_plot = plot_width > 0 && event->x >= left && event->x <= width - right &&
                             event->y >= top && event->y <= height - bottom;
        const double cutoff_x = plot_width > 0
            ? left + std::log(graph.params.freq_hz / 20.0) / std::log(graph.upper_frequency / 20.0) * plot_width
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
                std::clamp((event->x - left) / plot_width, 0.0, 1.0));
            graph.crossover_callback(std::clamp(frequency, double(MIN_FREQ_HZ), double(MAX_FREQ_HZ)));
        }
        if (graph.hover_callback && plot_width > 0 && event->x >= left && event->x <= width - right) {
            const double f = 20.0 * std::pow(graph.upper_frequency / 20.0,
                std::clamp((event->x - left) / plot_width, 0.0, 1.0));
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
        if (graph.hover_leave_callback) {
            graph.hover_leave_callback();
        }
        gtk_widget_queue_draw(w);
        return FALSE;
    }

    static gboolean tooltip(GtkWidget* w, gint x, gint, gboolean keyboard, GtkTooltip* tip, gpointer data) {
        auto& graph = *static_cast<ResponseGraph*>(data);
        const double width = gtk_widget_get_allocated_width(w) - 74.0;
        if (keyboard || width <= 0) {
            gtk_tooltip_set_text(tip, "Calculated filter response. Solid: mono (L + R). Dashed: side (L − R). Hover over a frequency for exact values. Drag the crossover marker to adjust its frequency, or use the Crossover slider.");
        } else {
            const double f = 20.0 * std::pow(graph.upper_frequency / 20.0, std::clamp((x - 54.0) / width, 0.0, 1.0));
            const auto r = response_at(graph.params, f);
            const double d = group_delay_us(graph.params, f);
            char label[256];
            if (graph.params.enabled) {
                std::snprintf(label, sizeof(label), "%.0f Hz\nMono: %+.2f dB\nSide: %+.2f dB\nPhase Δθ: %+.1f°\nGroup delay: %.0f µs",
                              f, r.mono_db(), r.side_db(), r.phase_deg(), d);
            } else {
                std::snprintf(label, sizeof(label), "%.0f Hz\nFilter bypassed (%+.2f dB)", f, r.mono_db());
            }
            gtk_tooltip_set_text(tip, label);
        }
        return TRUE;
    }
};

// Sample-peak meter with real ballistics: two channel bars, dB ticks at
// -6/-12/-18, peak-hold markers decaying at 24 dB/s (~2.5 s across the
// 60 dB window), and numeric dBFS labels. GTK-thread only.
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

    GtkWidget* create(const char* name) {
        widget = gtk_drawing_area_new();
        gtk_widget_set_size_request(widget, 220, 62);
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
        GdkRGBA fg, accent;
        gtk_style_context_get_color(style, GTK_STATE_FLAG_NORMAL, &fg);
        if (!gtk_style_context_lookup_color(style, "theme_selected_bg_color", &accent)) accent = fg;
        const double width = gtk_widget_get_allocated_width(w);

        const double left_pad = 20.0, right_pad = 56.0, top = 6.0;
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

        // Smooth calibrated linear gradient across full meter span (-60..0 dB).
        cairo_pattern_t* bar_grad = cairo_pattern_create_linear(left_pad, 0, left_pad + bar_w, 0);
        cairo_pattern_add_color_stop_rgba(bar_grad, 0.0, accent.red, accent.green, accent.blue, 0.92);
        cairo_pattern_add_color_stop_rgba(bar_grad, 0.88, accent.red, accent.green, accent.blue, 0.95);
        cairo_pattern_add_color_stop_rgba(bar_grad, 0.94, 0.92, 0.62, 0.12, 0.95);
        cairo_pattern_add_color_stop_rgba(bar_grad, 0.99, 0.90, 0.22, 0.22, 0.98);
        cairo_pattern_add_color_stop_rgba(bar_grad, 1.0, 0.90, 0.22, 0.22, 1.0);

        for (const auto& row : rows) {
            // 1. Channel label ("L" / "R")
            cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.80);
            draw_text(row.label, 2.0, row.y + bar_h * 0.5, 0.86, PANGO_WEIGHT_BOLD, false, 0.0);

            // 2. Trough (Background slot)
            cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.10);
            rounded_rect(cr, left_pad, row.y, bar_w, bar_h, 3.0);
            cairo_fill(cr);

            cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.16);
            cairo_set_line_width(cr, 1.0);
            rounded_rect(cr, left_pad, row.y, bar_w, bar_h, 3.0);
            cairo_stroke(cr);

            // 3. Calibrated gradient level bar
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

            // 4. Theme-contrast peak hold tick
            if (row.ch->hold_db > FLOOR_DB) {
                const double hx = std::clamp(x_of(row.ch->hold_db), left_pad, left_pad + bar_w);
                cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.92);
                cairo_set_line_width(cr, 2.0);
                cairo_move_to(cr, hx, row.y - 1.0);
                cairo_line_to(cr, hx, row.y + bar_h + 1.0);
                cairo_stroke(cr);
            }

            // 5. Numeric readout on the right
            char num[24];
            if (row.ch->peak_db <= -58.0f) {
                std::snprintf(num, sizeof(num), "-- dB");
            } else {
                std::snprintf(num, sizeof(num), "%+.1f dB", row.ch->peak_db);
            }
            cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.80);
            draw_text(num, left_pad + bar_w + 6.0, row.y + bar_h * 0.5, 0.80, PANGO_WEIGHT_BOLD, true, 0.0);
        }
        cairo_pattern_destroy(bar_grad);

        // Scale ticks and dB markings along the bottom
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
            cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.62);
            draw_text(lbl, tx, scale_y + 10.0, 0.72, PANGO_WEIGHT_NORMAL, false, 0.5);
        }

        return FALSE;
    }
};

} // namespace crossfeed
