// Saved user-preset library: combo selection, rename/duplicate/delete and
// portable .crossfeed import/export in the More menu. Definitions for members
// declared in src/gui_app.hpp.
#include "../gui_app.hpp"

namespace crossfeed {

void CrossfeedGuiApp::update_library_preview() {
    if (!library_preview_label || !library_combo) return;
    const int idx = gtk_combo_box_get_active(GTK_COMBO_BOX(library_combo));
    if (idx >= 0 && idx < int(user_presets.size())) {
        const auto& p = user_presets[idx].params;
        std::ostringstream ss;
        ss.imbue(std::locale::classic());
        ss << std::fixed << std::setprecision(1) << p.level_db << "\xC2\xA0" "dB blend · "
           << std::setprecision(0) << p.freq_hz << "\xC2\xA0Hz · "
           << p.delay_us << "\xC2\xA0µs · Preamp "
           << std::showpos << std::setprecision(1) << p.preamp_db << "\xC2\xA0" "dB";
        if (p.limiter) ss << " · Limiter";
        gtk_label_set_text(GTK_LABEL(library_preview_label), ss.str().c_str());
        gtk_widget_show(library_preview_label);
    } else {
        gtk_widget_hide(library_preview_label);
    }
}

void CrossfeedGuiApp::refresh_library(int selected) {
    if (!library_combo) return;
    gtk_combo_box_text_remove_all(GTK_COMBO_BOX_TEXT(library_combo));
    for (const auto& preset : user_presets) {
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(library_combo), preset.name.c_str());
    }
    if (!user_presets.empty()) {
        gtk_combo_box_set_active(GTK_COMBO_BOX(library_combo),
            selected >= 0 && selected < int(user_presets.size()) ? selected : 0);
    }
    gtk_widget_set_sensitive(library_load_button, !user_presets.empty());
    if (!user_presets.empty()) add_class(library_load_button, "suggested-action");
    else remove_class(library_load_button, "suggested-action");

    for (auto* item : library_selection_actions) {
        const std::string action = static_cast<const char*>(g_object_get_data(G_OBJECT(item), "preset-action"));
        gtk_widget_set_sensitive(item, !user_presets.empty() && !(preview_mode && action == "Export"));
    }
    update_library_preview();
    gtk_label_set_text(GTK_LABEL(library_label), library_error.empty()
        ? (preview_mode ? "Preview library · changes are not saved to disk." : "Save your own sound or share a .crossfeed preset file.")
        : library_error.c_str());
}

bool CrossfeedGuiApp::save_library(const std::vector<UserPreset>& next, int selected) {
    std::string error;
    std::vector<UserPreset> checked;
    if (!next.empty() && !UserPresets::decode(UserPresets::encode(next), checked, error)) {
        show_listening_error(error);
        return false;
    }
    if (!preview_mode) {
        if (next.empty()) {
            std::error_code ec;
            std::filesystem::remove(UserPresets::path(), ec);
            if (ec) {
                show_listening_error("Could not remove emptied preset file.");
                return false;
            }
        } else if (!UserPresets::save(UserPresets::path(), next, error)) {
            show_listening_error(error);
            return false;
        }
    }
    user_presets = next;
    library_error.clear();
    refresh_library(selected);
    return true;
}

std::string CrossfeedGuiApp::ask_preset_name(const char* title, const std::string& initial) {
    GtkWidget* dialog = gtk_dialog_new_with_buttons(title, window ? GTK_WINDOW(window) : nullptr, GTK_DIALOG_MODAL,
        "Cancel", GTK_RESPONSE_CANCEL, "Save", GTK_RESPONSE_ACCEPT, nullptr);
    GtkWidget* entry = gtk_entry_new();
    gtk_entry_set_max_length(GTK_ENTRY(entry), 80);
    gtk_entry_set_text(GTK_ENTRY(entry), initial.c_str());
    gtk_entry_set_activates_default(GTK_ENTRY(entry), TRUE);
    atk_object_set_name(gtk_widget_get_accessible(entry), "Preset name");
    g_object_set_data(G_OBJECT(dialog), "cf-preset-entry", entry);
    gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_ACCEPT);

    GtkWidget* area = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    gtk_container_set_border_width(GTK_CONTAINER(area), 16);
    GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_box_pack_start(GTK_BOX(box), make_label("Preset name:", "cf-heading"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), entry, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(area), box);
    gtk_widget_show_all(dialog);

    std::string name;
    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        name = gtk_entry_get_text(GTK_ENTRY(entry));
    }
    gtk_widget_destroy(dialog);
    return name;
}

bool CrossfeedGuiApp::confirm_preset(const std::string& message) {
    GtkWidget* dialog = gtk_message_dialog_new(window ? GTK_WINDOW(window) : nullptr, GTK_DIALOG_MODAL,
        GTK_MESSAGE_QUESTION, GTK_BUTTONS_OK_CANCEL, "%s", message.c_str());
    const bool accepted = gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_OK;
    gtk_widget_destroy(dialog);
    return accepted;
}

void CrossfeedGuiApp::library_action(const std::string& action) {
    const int selected = gtk_combo_box_get_active(GTK_COMBO_BOX(library_combo));
    if (action == "Load") {
        if (selected < 0 || selected >= int(user_presets.size())) return;
        const auto& entry = user_presets[selected];
        const auto p = entry.params;
        has_active_user_preset_ = true;
        active_user_preset_name_ = entry.name;
        active_user_preset_params_ = p;
        base_preset_name_ = entry.name;
        state.preamp_db = p.preamp_db;
        state.limiter = p.limiter;
        apply_params(true, p.level_db, p.freq_hz, p.delay_us);
        return;
    }
    auto next = user_presets;
    if (action == "Save" || action == "Duplicate" || action == "Rename") {
        if (action != "Save" && (selected < 0 || selected >= int(next.size()))) return;
        const std::string name = ask_preset_name((action + " preset").c_str(),
            action == "Save" ? "My preset" : next[selected].name + (action == "Duplicate" ? " copy" : ""));
        if (name.empty()) return;
        if (!UserPresets::valid_name(name)) {
            show_listening_error("Use a name of 1–80 bytes without control characters.");
            return;
        }
        int existing = -1;
        for (size_t i = 0; i < next.size(); ++i) {
            if (next[i].name == name) existing = static_cast<int>(i);
        }
        if (action == "Rename") {
            if (existing >= 0 && existing != selected) {
                show_listening_error("That preset name already exists.");
                return;
            }
            const std::string old_name = next[selected].name;
            next[selected].name = name;
            if (save_library(next, selected) && has_active_user_preset_ && active_user_preset_name_ == old_name) {
                active_user_preset_name_ = name;
                base_preset_name_ = name;
                update_preset_and_subtitle();
            }
            return;
        }
        UserPreset entry{name, action == "Save" ? current_sound() : next[selected].params};
        if (existing >= 0) {
            if (!confirm_preset("Replace the saved preset “" + name + "”?")) return;
            next[existing] = entry;
        } else {
            existing = static_cast<int>(next.size());
            next.push_back(entry);
        }
        if (save_library(next, existing) && action == "Save") {
            has_active_user_preset_ = true;
            active_user_preset_name_ = name;
            active_user_preset_params_ = entry.params;
            base_preset_name_ = name;
            update_preset_and_subtitle();
        }
    } else if (action == "Delete") {
        if (selected < 0 || selected >= int(next.size()) ||
            !confirm_preset("Delete the saved preset “" + next[selected].name + "”?")) return;
        const std::string deleted_name = next[selected].name;
        next.erase(next.begin() + selected);
        if (save_library(next) && has_active_user_preset_ && active_user_preset_name_ == deleted_name) {
            has_active_user_preset_ = false;
            active_user_preset_name_.clear();
            update_preset_and_subtitle();
        }
    } else if (action == "Import" || action == "Export") {
        if (preview_mode) return;
        const bool importing = action == "Import";
        if (!importing && (selected < 0 || selected >= int(next.size()))) return;
        GtkWidget* dialog = gtk_file_chooser_dialog_new((action + " preset").c_str(),
            window ? GTK_WINDOW(window) : nullptr,
            importing ? GTK_FILE_CHOOSER_ACTION_OPEN : GTK_FILE_CHOOSER_ACTION_SAVE,
            "Cancel", GTK_RESPONSE_CANCEL, action.c_str(), GTK_RESPONSE_ACCEPT, nullptr);
        GtkFileFilter* filter = gtk_file_filter_new();
        gtk_file_filter_set_name(filter, "Crossfeed presets (*.crossfeed)");
        gtk_file_filter_add_pattern(filter, "*.crossfeed");
        gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(dialog), filter);
        if (!importing) {
            gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(dialog), "preset.crossfeed");
            gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(dialog), TRUE);
        }
        std::string filename;
        if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
            char* path = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog));
            if (path) { filename = path; g_free(path); }
        }
        gtk_widget_destroy(dialog);
        if (filename.empty()) return;
        std::string error;
        if (importing) {
            std::vector<UserPreset> imported;
            if (!UserPresets::load(filename, imported, error)) {
                show_listening_error(error);
                return;
            }
            for (auto& entry : imported) {
                if (!g_utf8_validate(entry.name.c_str(), -1, nullptr)) {
                    show_listening_error("Preset names must be valid UTF-8.");
                    return;
                }
                const std::string base = entry.name;
                unsigned suffix = 2;
                while (std::any_of(next.begin(), next.end(), [&](const UserPreset& p) { return p.name == entry.name; })) {
                    entry.name = base + " (" + std::to_string(suffix++) + ")";
                }
                next.push_back(entry);
            }
            save_library(next, static_cast<int>(next.size()) - 1);
        } else if (!UserPresets::save(filename, {next[selected]}, error)) {
            show_listening_error(error);
        }
    }
}

GtkWidget* CrossfeedGuiApp::build_library() {
    // The saved collection has its own workspace page; file-management actions
    // belong in the More menu per AGENTS.md.
    GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_margin_top(box, 8);
    library_combo = gtk_combo_box_text_new();
    atk_object_set_name(gtk_widget_get_accessible(library_combo), "Saved user presets");
    GList* cells = gtk_cell_layout_get_cells(GTK_CELL_LAYOUT(library_combo));
    for (GList* cell = cells; cell; cell = cell->next) {
        g_object_set(cell->data, "ellipsize", PANGO_ELLIPSIZE_END, "max-width-chars", 34, nullptr);
    }
    g_list_free(cells);
    gtk_box_pack_start(GTK_BOX(box), library_combo, FALSE, FALSE, 0);
    g_signal_connect(library_combo, "changed", G_CALLBACK(+[](GtkComboBox*, gpointer data) {
        static_cast<CrossfeedGuiApp*>(data)->update_library_preview();
    }), this);

    library_preview_label = make_label("", "cf-caption");
    add_class(library_preview_label, "dim-label");
    gtk_box_pack_start(GTK_BOX(box), library_preview_label, FALSE, FALSE, 0);

    GtkWidget* actions = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    const char* names[] = {"Use preset", "Save current…"};
    const char* commands[] = {"Load", "Save"};
    for (unsigned i = 0; i < 2; ++i) {
        GtkWidget* button = gtk_button_new_with_label(names[i]);
        if (i == 0) library_load_button = button;
        if (i == 1) {
            library_save_button = button;
            gtk_button_set_image(GTK_BUTTON(button),
                gtk_image_new_from_icon_name("document-save-symbolic", GTK_ICON_SIZE_BUTTON));
            gtk_button_set_always_show_image(GTK_BUTTON(button), TRUE);
        }
        atk_object_set_name(gtk_widget_get_accessible(button), names[i]);
        g_object_set_data_full(G_OBJECT(button), "preset-action", g_strdup(commands[i]), g_free);
        g_signal_connect(button, "clicked", G_CALLBACK(+[](GtkButton* button, gpointer data) {
            static_cast<CrossfeedGuiApp*>(data)->library_action(
                static_cast<const char*>(g_object_get_data(G_OBJECT(button), "preset-action")));
        }), this);
        gtk_box_pack_start(GTK_BOX(actions), button, FALSE, FALSE, 0);
    }

    library_more_button = gtk_menu_button_new();
    gtk_button_set_label(GTK_BUTTON(library_more_button), "More…");
    gtk_widget_set_tooltip_text(library_more_button, "Rename, copy, delete, import or export presets.");
    atk_object_set_name(gtk_widget_get_accessible(library_more_button), "More preset actions");

    library_more_menu = gtk_menu_new();
    const char* menu_labels[] = {
        "Rename selected…", "Duplicate selected…", "Delete selected…",
        "Import file…", "Export selected…"
    };
    const char* menu_actions[] = {"Rename", "Duplicate", "Delete", "Import", "Export"};
    for (unsigned i = 0; i < 5; ++i) {
        if (i == 3) {
            gtk_menu_shell_append(GTK_MENU_SHELL(library_more_menu), gtk_separator_menu_item_new());
        }
        GtkWidget* item = gtk_menu_item_new_with_label(menu_labels[i]);
        g_object_set_data_full(G_OBJECT(item), "preset-action", g_strdup(menu_actions[i]), g_free);
        g_signal_connect(item, "activate", G_CALLBACK(+[](GtkMenuItem* item, gpointer data) {
            static_cast<CrossfeedGuiApp*>(data)->library_action(
                static_cast<const char*>(g_object_get_data(G_OBJECT(item), "preset-action")));
        }), this);
        if (i != 3) library_selection_actions.push_back(item);
        if (preview_mode && i >= 3) gtk_widget_set_sensitive(item, FALSE);
        gtk_menu_shell_append(GTK_MENU_SHELL(library_more_menu), item);
    }
    gtk_widget_show_all(library_more_menu);
    gtk_menu_button_set_popup(GTK_MENU_BUTTON(library_more_button), library_more_menu);
    gtk_box_pack_end(GTK_BOX(actions), library_more_button, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), actions, FALSE, FALSE, 0);

    library_label = make_label("", "dim-label");
    gtk_box_pack_start(GTK_BOX(box), library_label, FALSE, FALSE, 0);
    refresh_library();
    return box;
}

} // namespace crossfeed
