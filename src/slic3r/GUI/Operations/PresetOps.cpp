#include "PresetOps.hpp"

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Config.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/OptionsGroup.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/PresetComboBoxes.hpp"
#include "slic3r/GUI/Tab.hpp"

#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/nowide/convert.hpp>

#include <algorithm>
#include <cctype>
#include <stdexcept>

namespace Slic3r { namespace GUI { namespace Ops {

namespace {

Refusal precondition(const char* code, std::string msg, std::vector<std::string> args = {}, std::vector<std::string> names = {})
{
    return Refusal{RefusalKind::Precondition, code, std::move(msg), std::move(args), std::move(names)};
}

Refusal failed(const char* code, std::string msg, std::vector<std::string> args = {})
{
    return Refusal{RefusalKind::Failed, code, std::move(msg), std::move(args), {}};
}

Outcome<GUI::GUI_App*> require_preset_app()
{
    GUI::GUI_App& app = GUI::wxGetApp();
    if (app.is_closing())
        return failed("app_closing", "The application is closing");
    if (app.preset_bundle == nullptr)
        return precondition("no_preset_bundle", "Preset bundle is not available");
    if (app.plater() == nullptr)
        return precondition("no_plater", "The main window is not available");
    return &app;
}

Outcome<GUI::Tab*> require_preset_tab(GUI::GUI_App& app, Preset::Type type)
{
    GUI::Tab* tab = app.get_tab(type);
    if (tab == nullptr)
        return precondition("tab_unavailable", "The %1% preset tab is not available", {preset_category_name(type)});
    if (!tab->supports_printer_technology(app.preset_bundle->printers.get_selected_preset().printer_technology())) {
        return precondition("technology_mismatch", "The %1% preset is not available for the selected printer technology",
                            {preset_category_name(type)});
    }
    return tab;
}

bool combo_item_is_marker(GUI::PresetComboBox& combo, int item)
{
    const auto marker = reinterpret_cast<std::size_t>(combo.GetClientData(item));
    return marker >= GUI::PresetComboBox::LABEL_ITEM_DISABLED && marker < GUI::PresetComboBox::LABEL_ITEM_MAX;
}

std::string internal_name_for_label(PresetCollection& collection, const std::string& label)
{
    const std::string aliased = collection.get_preset_name_by_alias(label);
    if (collection.find_preset(aliased, false) != nullptr)
        return aliased;
    if (collection.find_preset(label, false) != nullptr)
        return label;
    return label;
}

struct ComboPresetMatch
{
    int                      item      = -1;
    bool                     ambiguous = false;
    std::string              internal_name;
    std::vector<std::string> candidates;
};

ComboPresetMatch resolve_combo_preset(GUI::PresetComboBox& combo, PresetCollection& collection, const std::string& requested)
{
    ComboPresetMatch  match;
    const std::string want       = Preset::remove_suffix_modified(requested);
    const int         item_count = combo.GetCount();
    for (int item = 0; item < item_count; ++item) {
        if (combo_item_is_marker(combo, item))
            continue;
        const std::string label    = Preset::remove_suffix_modified(combo.GetString(item).ToUTF8().data());
        const std::string internal = internal_name_for_label(collection, label);
        match.candidates.push_back(label);
        if (label != want && internal != want)
            continue;
        if (match.item >= 0 && match.item != item) {
            match.ambiguous = true;
            return match;
        }
        match.item          = item;
        match.internal_name = internal;
    }
    return match;
}

Outcome<std::string> resolve_preset_in_combo(GUI::PresetComboBox& combo, PresetCollection& collection, const std::string& requested,
                                             const std::string& category, const std::string& where)
{
    const ComboPresetMatch match = resolve_combo_preset(combo, collection, requested);
    if (match.ambiguous) {
        return precondition("preset_ambiguous", "The %1% name \"%2%\" is ambiguous in the %3%; more than one entry shows it",
                            {category, requested, where});
    }
    if (match.item < 0) {
        return precondition("preset_not_found", "No %1% preset named \"%2%\" is offered by the %3%", {category, requested, where},
                            closest_names(match.candidates, requested));
    }
    return match.internal_name;
}

Outcome<std::string> resolved_slot_preset_in(PresetBundle& bundle, int slot_number)
{
    if (slot_number < 1 || static_cast<std::size_t>(slot_number) > bundle.filament_presets.size()) {
        return precondition("slot_out_of_range", "Filament slot %1% is out of range; slot numbers are 1-based and this printer has %2% filament slot(s)",
                            {std::to_string(slot_number), std::to_string(bundle.filament_presets.size())});
    }
    const std::string& assigned_name = bundle.filament_presets[static_cast<std::size_t>(slot_number) - 1];
    if (assigned_name.empty())
        return failed("slot_unassigned", "Filament slot %1% has no assigned filament preset", {std::to_string(slot_number)});
    Preset* preset = bundle.filaments.find_preset(assigned_name, false);
    if (preset == nullptr) {
        return failed("slot_unassigned", "Filament slot %1% is assigned \"%2%\", which does not resolve to a filament preset",
                      {std::to_string(slot_number), assigned_name});
    }
    return preset->name;
}

} // namespace

const char* preset_category_name(Preset::Type type)
{
    switch (type) {
    case Preset::TYPE_PRINT: return "process";
    case Preset::TYPE_FILAMENT: return "filament";
    case Preset::TYPE_PRINTER: return "printer";
    default: return "preset";
    }
}

Outcome<Preset::Type> parse_preset_category(const std::string& category)
{
    if (category == "process")
        return Preset::TYPE_PRINT;
    if (category == "filament")
        return Preset::TYPE_FILAMENT;
    if (category == "printer")
        return Preset::TYPE_PRINTER;
    return precondition("invalid_arguments", "Unknown preset category: %1%", {category});
}

PresetCollection& preset_collection_for(PresetBundle& bundle, Preset::Type type)
{
    switch (type) {
    case Preset::TYPE_PRINT: return bundle.prints;
    case Preset::TYPE_FILAMENT: return bundle.filaments;
    case Preset::TYPE_PRINTER: return static_cast<PresetCollection&>(bundle.printers);
    default: throw std::invalid_argument("Unsupported preset category");
    }
}

const PresetCollection& preset_collection_for(const PresetBundle& bundle, Preset::Type type)
{
    switch (type) {
    case Preset::TYPE_PRINT: return bundle.prints;
    case Preset::TYPE_FILAMENT: return bundle.filaments;
    case Preset::TYPE_PRINTER: return static_cast<const PresetCollection&>(bundle.printers);
    default: throw std::invalid_argument("Unsupported preset category");
    }
}

Outcome<PresetListResult> list_presets(Preset::Type type, bool include_hidden)
{
    PresetBundle* bundle = GUI::wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return precondition("no_preset_bundle", "Preset bundle is not available");

    const PresetCollection& col = preset_collection_for(*bundle, type);
    PresetListResult        out;
    out.type     = type;
    out.selected = col.get_selected_preset_name();
    const Preset& edited = col.get_edited_preset();
    out.edited   = edited.name;
    out.dirty    = edited.is_dirty;
    for (const Preset& preset : col.get_presets()) {
        if (!include_hidden && !preset.is_visible)
            continue;
        out.presets.push_back(PresetEntry{preset.name, preset.is_system, preset.is_user(), preset.is_compatible, preset.is_visible});
    }
    return out;
}

Outcome<PresetSettingsRead> read_preset_settings(Preset::Type type, const std::vector<std::string>& keys)
{
    PresetBundle* bundle = GUI::wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return precondition("no_preset_bundle", "Preset bundle is not available");

    const PresetCollection& col    = preset_collection_for(*bundle, type);
    const Preset&           edited = col.get_edited_preset();
    PresetSettingsRead      out;
    out.type        = type;
    out.preset_name = edited.name;
    out.dirty       = edited.is_dirty;
    for (const std::string& key : keys) {
        if (const ConfigOption* opt = edited.config.optptr(key))
            out.values.emplace_back(key, opt->serialize());
        else
            out.missing.push_back(key);
    }
    return out;
}

Outcome<PresetSelectionResult> select_preset(Preset::Type type, const std::string& preset_name)
{
    auto app_out = require_preset_app();
    if (!app_out)
        return app_out.refusal();
    GUI::GUI_App& app = *app_out.value();

    auto tab_out = require_preset_tab(app, type);
    if (!tab_out)
        return tab_out.refusal();
    GUI::Tab* tab = tab_out.value();

    PresetCollection& collection        = preset_collection_for(*app.preset_bundle, type);
    const std::string current           = collection.get_edited_preset().name;
    std::string       target            = current;
    bool              selection_changed = false;

    if (!preset_name.empty()) {
        GUI::TabPresetComboBox* combo    = tab->get_combo_box();
        std::string             resolved = preset_name;
        if (combo != nullptr && combo->GetCount() > 0) {
            auto res = resolve_preset_in_combo(*combo, collection, preset_name, preset_category_name(type),
                                               "preset selector for the selected printer");
            if (!res)
                return res.refusal();
            resolved = res.value();
        }
        Preset* requested = collection.find_preset(resolved, false);
        if (requested == nullptr) {
            return precondition("preset_not_found", "No %1% preset named \"%2%\" is available to select",
                                {preset_category_name(type), resolved});
        }
        target = requested->name;
        if (target != current) {
            if (!tab->select_preset(target)) {
                return failed("selection_cancelled", "Switching the edited %1% preset to \"%2%\" was canceled; nothing was staged",
                              {preset_category_name(type), target});
            }
            selection_changed = true;
        }
    }

    if (collection.get_edited_preset().name != target) {
        return failed("selection_mismatch", "The edited %1% preset is \"%2%\", not \"%3%\"; the transaction was not created",
                      {preset_category_name(type), collection.get_edited_preset().name, target});
    }

    return PresetSelectionResult{type, std::move(target), selection_changed};
}

Outcome<std::string> resolved_filament_slot_preset(int slot_number)
{
    auto app_out = require_preset_app();
    if (!app_out)
        return app_out.refusal();
    return resolved_slot_preset_in(*app_out.value()->preset_bundle, slot_number);
}

Outcome<FilamentBindResult> bind_filament_slot(int slot_number, const std::string& preset_name)
{
    auto app_out = require_preset_app();
    if (!app_out)
        return app_out.refusal();
    GUI::GUI_App& app    = *app_out.value();
    PresetBundle& bundle = *app.preset_bundle;
    GUI::Plater*  plater = app.plater();

    if (slot_number >= 1 && static_cast<std::size_t>(slot_number) <= bundle.filament_presets.size()
        && bundle.mixed_filaments.is_mixed(static_cast<unsigned>(slot_number), bundle.filament_presets.size())) {
        return precondition("mixed_filament_slot",
                            "Filament slot %1% is a mixed-color virtual slot; it has no single filament preset to edit or assign",
                            {std::to_string(slot_number)});
    }

    auto assigned_out = resolved_slot_preset_in(bundle, slot_number);
    if (!assigned_out)
        return assigned_out.refusal();
    const std::string assigned_internal = assigned_out.value();

    auto tab_out = require_preset_tab(app, Preset::TYPE_FILAMENT);
    if (!tab_out)
        return tab_out.refusal();
    GUI::Tab* tab = tab_out.value();

    const std::size_t slot_index = static_cast<std::size_t>(slot_number) - 1;
    std::string       target     = assigned_internal;

    if (!preset_name.empty()) {
        std::vector<GUI::PlaterPresetComboBox*>& slot_combos = plater->sidebar().combos_filament();
        GUI::PlaterPresetComboBox* slot_combo = slot_index < slot_combos.size() ? slot_combos[slot_index] : nullptr;
        std::string                resolved;
        if (slot_combo != nullptr && slot_combo->GetCount() > 0) {
            const ComboPresetMatch match = resolve_combo_preset(*slot_combo, bundle.filaments, preset_name);
            if (match.ambiguous) {
                return precondition("preset_ambiguous",
                                    "The filament name \"%1%\" is ambiguous in the filament preset selector for filament slot %2%; more than one entry shows it",
                                    {preset_name, std::to_string(slot_number)});
            }
            if (match.item >= 0) {
                resolved = match.internal_name;
            } else {
                Preset* by_name = bundle.filaments.find_preset(preset_name, false);
                if (by_name == nullptr)
                    by_name = bundle.filaments.find_preset(bundle.filaments.get_preset_name_by_alias(preset_name), false);
                if (by_name == nullptr || by_name->name != assigned_internal) {
                    return precondition("preset_not_found",
                                        "Filament preset \"%1%\" is not offered by the filament preset selector for filament slot %2%",
                                        {preset_name, std::to_string(slot_number)}, closest_names(match.candidates, preset_name));
                }
                resolved = by_name->name;
            }
        } else {
            GUI::TabPresetComboBox* tab_combo = tab->get_combo_box();
            if (tab_combo != nullptr && tab_combo->GetCount() > 0) {
                auto res = resolve_preset_in_combo(*tab_combo, bundle.filaments, preset_name, "filament",
                                                   "filament preset selector for the selected printer");
                if (!res)
                    return res.refusal();
                resolved = res.value();
            } else {
                resolved = preset_name;
            }
        }

        Preset* requested = bundle.filaments.find_preset(resolved, false);
        if (requested == nullptr)
            return precondition("preset_not_found", "No filament preset named \"%1%\" is available to select", {resolved});
        target = requested->name;
    }

    bool selection_changed = false;
    if (bundle.filaments.get_edited_preset().name != target) {
        if (!tab->select_preset(target)) {
            return failed("selection_cancelled",
                          "Switching the edited filament preset to \"%1%\" for filament slot %2% was canceled; nothing was changed",
                          {target, std::to_string(slot_number)});
        }
        if (bundle.filaments.get_edited_preset().name != target) {
            return failed("selection_mismatch",
                          "The edited filament preset is \"%1%\", not \"%2%\"; the transaction was not created",
                          {bundle.filaments.get_edited_preset().name, target});
        }
        selection_changed = true;
    }

    bool assignment_changed = false;
    if (!preset_name.empty() && target != assigned_internal) {
        if (app.app_config == nullptr)
            return failed("no_app_config", "Application configuration is not available");
        const bool was_support = GUI::is_support_filament(static_cast<int>(slot_index));
        bundle.set_filament_preset(slot_index, target);
        plater->update_project_dirty_from_presets();
        bundle.export_selections(*app.app_config);
        plater->sidebar().update_dynamic_filament_list();
        plater->sidebar().update_color_mix_panel();
        if (GUI::is_support_filament(static_cast<int>(slot_index)) != was_support)
            plater->sidebar().auto_calc_flushing_volumes(static_cast<int>(slot_index));
        std::vector<GUI::PlaterPresetComboBox*>& slot_combos = plater->sidebar().combos_filament();
        if (slot_index < slot_combos.size() && slot_combos[slot_index] != nullptr)
            slot_combos[slot_index]->update();
        if (app.app_config->get("auto_calculate_when_filament_change") == "true")
            plater->sidebar().auto_calc_flushing_volumes(static_cast<int>(slot_index));
        plater->on_config_change(bundle.full_config());
        assignment_changed = true;
    }

    if (GUI::TabPresetComboBox* combo = tab->get_combo_box())
        combo->set_filament_idx(slot_number - 1);

    auto snapshot_out = resolved_slot_preset_in(bundle, slot_number);
    if (!snapshot_out)
        return snapshot_out.refusal();

    return FilamentBindResult{std::move(target), slot_number, selection_changed, assignment_changed, snapshot_out.value()};
}

Outcome<PresetApplyResult> apply_preset_settings(Preset::Type type, const std::vector<std::pair<std::string, std::string>>& staged,
                                                 const std::string& expected_edited_name, std::optional<int> filament_slot,
                                                 const std::string& expected_slot_preset)
{
    auto app_out = require_preset_app();
    if (!app_out)
        return app_out.refusal();
    GUI::GUI_App& app    = *app_out.value();
    PresetBundle& bundle = *app.preset_bundle;

    auto tab_out = require_preset_tab(app, type);
    if (!tab_out)
        return tab_out.refusal();
    GUI::Tab* tab = tab_out.value();

    PresetCollection& collection = preset_collection_for(bundle, type);
    const std::string edited     = collection.get_edited_preset().name;
    if (!expected_edited_name.empty() && edited != expected_edited_name) {
        return failed("target_changed", "The edited %1% preset is \"%2%\", not this transaction's target \"%3%\"; nothing was applied",
                      {preset_category_name(type), edited, expected_edited_name});
    }

    if (filament_slot.has_value()) {
        auto slot_out = resolved_slot_preset_in(bundle, *filament_slot);
        if (!slot_out)
            return slot_out.refusal();
        if (!expected_slot_preset.empty() && slot_out.value() != expected_slot_preset) {
            return failed("slot_changed", "Filament slot %1% now holds \"%2%\", not \"%3%\" as when this transaction was created; nothing was applied",
                          {std::to_string(*filament_slot), slot_out.value(), expected_slot_preset});
        }
    }

    try {
        tab->apply_preset_config_values(staged);
    } catch (const std::invalid_argument& ex) {
        return precondition("invalid_setting", ex.what());
    } catch (const std::exception& ex) {
        return failed("apply_failed", ex.what());
    }

    PresetApplyResult result;
    result.type        = type;
    result.target_name = collection.get_edited_preset().name;
    result.dirty       = collection.get_edited_preset().is_dirty;
    result.applied_keys.reserve(staged.size());
    for (const auto& entry : staged)
        result.applied_keys.push_back(entry.first);
    if (type == Preset::TYPE_FILAMENT && filament_slot.has_value()) {
        for (std::size_t index = 0; index < bundle.filament_presets.size(); ++index) {
            Preset* preset = bundle.filaments.find_preset(bundle.filament_presets[index], false);
            if (preset != nullptr && preset->name == result.target_name)
                result.shared_slots.push_back(static_cast<int>(index) + 1);
        }
    }
    return result;
}

namespace {

std::string lower_str(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

bool contains_ci(const std::string& hay, const std::string& needle_lower)
{
    if (needle_lower.empty())
        return true;
    return lower_str(hay).find(needle_lower) != std::string::npos;
}

} // namespace

Outcome<PresetSaveResult> save_preset(Preset::Type type, const std::string& new_name, bool detach, bool save_to_project)
{
    if (new_name.empty())
        return precondition("invalid_arguments", "Preset name cannot be empty");

    auto app_out = require_preset_app();
    if (!app_out)
        return app_out.refusal();
    GUI::GUI_App& app    = *app_out.value();
    PresetBundle& bundle = *app.preset_bundle;

    auto tab_out = require_preset_tab(app, type);
    if (!tab_out)
        return tab_out.refusal();
    GUI::Tab* tab = tab_out.value();

    PresetCollection& col = preset_collection_for(bundle, type);
    if (Preset* existing = col.find_preset(new_name, false); existing != nullptr && existing->is_system) {
        return precondition("cannot_overwrite_system_preset", "Cannot overwrite built-in system preset \"%1%\"", {new_name});
    }

    col.save_current_preset(new_name, detach, save_to_project, nullptr, &bundle.printers.get_selected_preset());
    col.select_preset_by_name(new_name, true);
    tab->update_preset_choice();
    tab->update();
    if (app.app_config != nullptr)
        bundle.export_selections(*app.app_config);
    app.plater()->sidebar().update_presets(type);
    app.plater()->update_project_dirty_from_presets();

    return PresetSaveResult{type, col.get_selected_preset_name(), save_to_project};
}

Outcome<Done> delete_preset(Preset::Type type, const std::string& name)
{
    if (name.empty())
        return precondition("invalid_arguments", "Preset name cannot be empty");

    auto app_out = require_preset_app();
    if (!app_out)
        return app_out.refusal();
    GUI::GUI_App& app    = *app_out.value();
    PresetBundle& bundle = *app.preset_bundle;

    auto tab_out = require_preset_tab(app, type);
    if (!tab_out)
        return tab_out.refusal();
    GUI::Tab* tab = tab_out.value();

    PresetCollection& col    = preset_collection_for(bundle, type);
    Preset*           target = col.find_preset(name, false);
    if (target == nullptr)
        return precondition("preset_not_found", "No %1% preset named \"%2%\"", {preset_category_name(type), name});
    if (target->is_system || !target->is_user())
        return precondition("cannot_delete_system_preset", "Preset \"%1%\" is a read-only system preset and cannot be deleted", {target->name});

    const std::string resolved_name = target->name;
    if (!col.delete_preset(resolved_name))
        return failed("delete_failed", "Failed to delete %1% preset \"%2%\"", {preset_category_name(type), resolved_name});

    tab->update_preset_choice();
    tab->update();
    if (app.app_config != nullptr)
        bundle.export_selections(*app.app_config);
    app.plater()->sidebar().update_presets(type);
    app.plater()->update_project_dirty_from_presets();
    return Done{};
}

SettingsSearchResult search_print_config_options(const std::string& query, bool include_meta, std::size_t offset, std::size_t limit)
{
    const std::string q_low = lower_str(query);
    SettingsSearchResult out;
    std::vector<SettingMetaItem> all;

    for (const auto& [key, def] : Slic3r::print_config_def.options) {
        if (!contains_ci(key, q_low) && !contains_ci(def.label, q_low) && !contains_ci(def.category, q_low) && !contains_ci(def.tooltip, q_low))
            continue;
        SettingMetaItem item;
        item.key = key;
        item.category = def.category;
        if (include_meta) {
            item.label       = def.label;
            item.tooltip     = def.tooltip;
            item.enum_values = def.enum_values;
        }
        all.push_back(std::move(item));
    }

    out.total = all.size();
    const std::size_t begin = std::min(offset, all.size());
    const std::size_t end   = std::min(begin + limit, all.size());
    for (std::size_t i = begin; i < end; ++i)
        out.items.push_back(std::move(all[i]));
    return out;
}

Outcome<SettingsSearchResult> search_preset_settings(const std::string& category, const std::string& query, bool modified_only,
                                                     bool include_meta, std::size_t offset, std::size_t limit)
{
    std::vector<Preset::Type> types;
    if (category.empty() || category == "all") {
        types = {Preset::TYPE_PRINT, Preset::TYPE_FILAMENT, Preset::TYPE_PRINTER};
    } else {
        auto parsed = parse_preset_category(category);
        if (!parsed)
            return parsed.refusal();
        types.push_back(parsed.value());
    }

    PresetBundle* bundle = GUI::wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return precondition("no_preset_bundle", "Preset bundle is not available");

    const std::string            q_low = lower_str(query);
    std::vector<SettingMetaItem> all;

    for (Preset::Type t : types) {
        const PresetCollection& col      = preset_collection_for(*bundle, t);
        const Preset&           edited   = col.get_edited_preset();
        const Preset&           selected = col.get_selected_preset();
        const std::string       cat_name = preset_category_name(t);

        for (const std::string& key : edited.config.keys()) {
            const ConfigOption* opt = edited.config.optptr(key);
            if (opt == nullptr)
                continue;
            const std::string cur_val = opt->serialize();
            const ConfigOption* base_opt = selected.config.optptr(key);
            const bool is_mod = (base_opt == nullptr) || (base_opt->serialize() != cur_val);
            if (modified_only && !is_mod)
                continue;

            const ConfigOptionDef* def = Slic3r::print_config_def.get(key);
            const std::string      lbl = def ? def->label : std::string{};
            const std::string      tip = def ? def->tooltip : std::string{};
            if (!contains_ci(key, q_low) && !contains_ci(lbl, q_low) && !contains_ci(tip, q_low))
                continue;

            SettingMetaItem item;
            item.key      = key;
            item.category = cat_name;
            item.value    = cur_val;
            item.modified = is_mod;
            if (include_meta && def != nullptr) {
                item.label       = def->label;
                item.tooltip     = def->tooltip;
                item.enum_values = def->enum_values;
            }
            all.push_back(std::move(item));
        }
    }

    SettingsSearchResult out;
    out.total               = all.size();
    const std::size_t begin = std::min(offset, all.size());
    const std::size_t end   = std::min(begin + limit, all.size());
    for (std::size_t i = begin; i < end; ++i)
        out.items.push_back(std::move(all[i]));
    return out;
}

Outcome<PresetApplyResult> reset_preset_settings(Preset::Type type, const std::vector<std::string>& keys, bool reset_all)
{
    auto app_out = require_preset_app();
    if (!app_out)
        return app_out.refusal();
    PresetBundle&           bundle = *app_out.value()->preset_bundle;
    const PresetCollection& col    = preset_collection_for(bundle, type);
    const Preset&           edited = col.get_edited_preset();
    const Preset&           base   = col.get_selected_preset();

    std::vector<std::pair<std::string, std::string>> staged;
    if (reset_all) {
        for (const std::string& key : edited.config.keys()) {
            const ConfigOption* cur_opt  = edited.config.optptr(key);
            const ConfigOption* base_opt = base.config.optptr(key);
            if (cur_opt == nullptr || base_opt == nullptr)
                continue;
            const std::string base_val = base_opt->serialize();
            if (cur_opt->serialize() != base_val)
                staged.emplace_back(key, base_val);
        }
    } else {
        if (keys.empty())
            return precondition("invalid_arguments", "Specify keys to reset or pass reset_all=true");
        for (const std::string& key : keys) {
            const ConfigOption* base_opt = base.config.optptr(key);
            if (base_opt == nullptr)
                return precondition("unknown_key", "Option key \"%1%\" is not present in base %2% preset",
                                    {key, preset_category_name(type)});
            staged.emplace_back(key, base_opt->serialize());
        }
    }

    if (staged.empty()) {
        return PresetApplyResult{type, edited.name, {}, edited.is_dirty, {}};
    }
    return apply_preset_settings(type, staged);
}

Outcome<PresetSettingsRead> read_object_settings(std::size_t object_index, const std::vector<std::string>& keys)
{
    GUI::Plater* plater = GUI::wxGetApp().plater();
    if (plater == nullptr)
        return precondition("no_plater", "The main window is not available");

    const Model& model = plater->model();
    if (object_index >= model.objects.size() || model.objects[object_index] == nullptr)
        return precondition("out_of_range", "object_index %1% is out of range", {std::to_string(object_index)});

    const ModelObject*        obj = model.objects[object_index];
    const DynamicPrintConfig& cfg = obj->config.get();
    PresetSettingsRead        out;
    out.type        = Preset::TYPE_PRINT;
    out.preset_name = obj->name;
    out.dirty       = plater->is_project_dirty();
    for (const std::string& key : keys) {
        if (const ConfigOption* opt = cfg.optptr(key))
            out.values.emplace_back(key, opt->serialize());
        else
            out.missing.push_back(key);
    }
    return out;
}

Outcome<PresetApplyResult> apply_object_settings(std::size_t object_index, const std::vector<std::pair<std::string, std::string>>& staged)
{
    if (staged.empty())
        return precondition("invalid_arguments", "At least one setting key/value is required");

    GUI::Plater* plater = GUI::wxGetApp().plater();
    if (plater == nullptr)
        return precondition("no_plater", "The main window is not available");

    Model& model = plater->model();
    if (object_index >= model.objects.size() || model.objects[object_index] == nullptr)
        return precondition("out_of_range", "object_index %1% is out of range", {std::to_string(object_index)});

    ModelObject* obj = model.objects[object_index];
    DynamicPrintConfig tmp;
    try {
        for (const auto& [k, v] : staged) {
            if (Slic3r::print_config_def.get(k) == nullptr)
                return precondition("unknown_key", "Unknown option key: %1%", {k});
            tmp.set_deserialize_strict(k, v);
        }
    } catch (const std::exception& ex) {
        return precondition("invalid_setting", ex.what());
    }

    GUI::Plater::TakeSnapshot snapshot(plater, "Modify object settings");
    obj->config.apply(tmp);
    plater->update();
    if (GUI::wxGetApp().obj_list() != nullptr)
        GUI::wxGetApp().obj_list()->update_and_show_object_settings_item();

    PresetApplyResult out;
    out.type        = Preset::TYPE_PRINT;
    out.target_name = obj->name;
    out.dirty       = plater->is_project_dirty();
    for (const auto& [k, _] : staged)
        out.applied_keys.push_back(k);
    return out;
}

Outcome<PresetImportResult> import_presets_from_files(const std::vector<std::string>& paths, bool overwrite)
{
    if (paths.empty())
        return precondition("invalid_arguments", "At least one preset file path is required");

    auto app_out = require_preset_app();
    if (!app_out)
        return app_out.refusal();
    GUI::GUI_App& app    = *app_out.value();
    PresetBundle& bundle = *app.preset_bundle;

    std::vector<std::string> files = paths;
    for (const std::string& p : files) {
        if (p.empty())
            return precondition("invalid_arguments", "Preset path cannot be empty");
        boost::system::error_code ec;
#ifdef _WIN32
        const boost::filesystem::path fp(boost::nowide::widen(p));
#else
        const boost::filesystem::path fp(p);
#endif
        if (!boost::filesystem::exists(fp, ec))
            return precondition("file_not_found", "Preset file not found: %1%", {p});
    }

    PresetsConfigSubstitutions subs = bundle.import_presets(
        files,
        [overwrite](std::string const&) -> int { return overwrite ? 3 : 2; },
        ForwardCompatibilitySubstitutionRule::EnableSilent);

    if (app.app_config != nullptr && !files.empty())
        app.app_config->update_config_dir(GUI::into_u8(wxFileName(GUI::from_u8(files.back())).GetPath()));
    app.load_current_presets();

    PresetImportResult out;
    out.imported_files = std::move(files);
    out.substitutions  = subs.size();
    return out;
}

Outcome<PresetExportResult> export_presets_to_folder(const std::string& folder_path, bool overwrite, bool include_modified, bool export_system)
{
    if (folder_path.empty())
        return precondition("invalid_arguments", "folder_path cannot be empty");

    auto app_out = require_preset_app();
    if (!app_out)
        return app_out.refusal();
    GUI::GUI_App& app    = *app_out.value();
    PresetBundle& bundle = *app.preset_bundle;

    boost::system::error_code ec;
#ifdef _WIN32
    const boost::filesystem::path dir(boost::nowide::widen(folder_path));
#else
    const boost::filesystem::path dir(folder_path);
#endif
    if (!boost::filesystem::exists(dir, ec) || !boost::filesystem::is_directory(dir, ec))
        return precondition("invalid_path", "Destination folder does not exist: %1%", {folder_path});

    std::vector<std::string> exported = bundle.export_current_configs(
        folder_path,
        [overwrite](std::string const&) -> int { return overwrite ? 3 : 2; },
        include_modified,
        export_system);

    PresetExportResult out;
    out.exported_files = std::move(exported);
    return out;
}

Outcome<SettingsPagesResult> list_settings_pages(Preset::Type type)
{
    auto app_out = require_preset_app();
    if (!app_out)
        return app_out.refusal();
    GUI::GUI_App& app = *app_out.value();

    auto tab_out = require_preset_tab(app, type);
    if (!tab_out)
        return tab_out.refusal();
    GUI::Tab* tab = tab_out.value();

    SettingsPagesResult out;
    out.type = type;
    for (const GUI::PageShp& page : tab->pages()) {
        if (!page)
            continue;
        SettingsPageSummary page_sum;
        page_sum.title = GUI::into_u8(page->title());
        for (const GUI::ConfigOptionsGroupShp& og : page->m_optgroups) {
            if (!og)
                continue;
            SettingsGroupSummary grp;
            grp.title = GUI::into_u8(og->title);
            for (const GUI::Line& line : og->get_lines()) {
                for (const GUI::Option& opt : line.get_options()) {
                    if (!opt.opt_id.empty())
                        grp.keys.push_back(opt.opt_id);
                }
            }
            grp.option_count = grp.keys.size();
            page_sum.groups.push_back(std::move(grp));
        }
        out.pages.push_back(std::move(page_sum));
    }
    return out;
}

namespace {

std::string lower_ascii_preset(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

} // namespace

Outcome<SettingsModeResult> set_settings_mode(const std::string& mode)
{
    auto app_out = require_preset_app();
    if (!app_out)
        return app_out.refusal();
    GUI::GUI_App& app = *app_out.value();
    if (app.app_config == nullptr)
        return failed("no_app_config", "Application configuration is not available");

    const std::string low = lower_ascii_preset(mode);
    int               enum_mode = comSimple;
    if (low == "simple")
        enum_mode = comSimple;
    else if (low == "advanced")
        enum_mode = comAdvanced;
    else if (low == "develop" || low == "developer" || low == "expert")
        enum_mode = comDevelop;
    else
        return precondition("invalid_arguments", "mode must be one of: simple, advanced, develop (developer)");

    SettingsModeResult out;
    out.previous_mode = app.get_mode_str();
    app.save_mode(enum_mode);
    out.mode = app.get_mode_str();
    return out;
}

Outcome<std::vector<VendorInfo>> list_vendor_profiles(const std::string& query, bool installed_only)
{
    auto app_out = require_preset_app();
    if (!app_out)
        return app_out.refusal();
    GUI::GUI_App&     app    = *app_out.value();
    const PresetBundle& bundle = *app.preset_bundle;
    const AppConfig*    cfg    = app.app_config;
    const std::string   q_low  = lower_ascii_preset(query);

    std::vector<VendorInfo> out;
    for (const auto& [vid, vp] : bundle.vendors) {
        VendorInfo vinfo;
        vinfo.id   = vp.id.empty() ? vid : vp.id;
        vinfo.name = vp.name;
        const bool vendor_matches = q_low.empty() || contains_ci(vinfo.id, q_low) || contains_ci(vinfo.name, q_low);
        for (const auto& model : vp.models) {
            if (!vendor_matches && !contains_ci(model.id, q_low) && !contains_ci(model.name, q_low))
                continue;
            VendorModelInfo minfo;
            minfo.id         = model.id;
            minfo.name       = model.name;
            minfo.technology = (model.technology == ptFFF) ? "FFF" : "SLA";
            for (const auto& var : model.variants) {
                minfo.variants.push_back(var.name);
                if (cfg != nullptr && cfg->get_variant(vinfo.id, model.id, var.name))
                    minfo.installed_variants.push_back(var.name);
            }
            if (installed_only && minfo.installed_variants.empty())
                continue;
            vinfo.models.push_back(std::move(minfo));
        }
        if (!vinfo.models.empty() || (!installed_only && vendor_matches))
            out.push_back(std::move(vinfo));
    }
    return out;
}

Outcome<VendorModelInfo> install_vendor_bundle(const std::string& vendor_id_or_name, const std::string& model_id_or_name,
                                               const std::vector<std::string>& variants)
{
    if (vendor_id_or_name.empty() || model_id_or_name.empty())
        return precondition("invalid_arguments", "Both 'vendor' and 'model' are required");

    auto app_out = require_preset_app();
    if (!app_out)
        return app_out.refusal();
    GUI::GUI_App& app    = *app_out.value();
    PresetBundle& bundle = *app.preset_bundle;
    if (app.app_config == nullptr)
        return failed("no_app_config", "Application configuration is not available");

    const VendorProfile*                found_vendor = nullptr;
    const VendorProfile::PrinterModel*  found_model  = nullptr;
    const std::string                   v_low        = lower_ascii_preset(vendor_id_or_name);
    const std::string                   m_low        = lower_ascii_preset(model_id_or_name);

    for (const auto& [vid, vp] : bundle.vendors) {
        const std::string vp_id = vp.id.empty() ? vid : vp.id;
        if (lower_ascii_preset(vp_id) == v_low || lower_ascii_preset(vp.name) == v_low) {
            found_vendor = &vp;
            for (const auto& model : vp.models) {
                if (lower_ascii_preset(model.id) == m_low || lower_ascii_preset(model.name) == m_low) {
                    found_model = &model;
                    break;
                }
            }
            break;
        }
    }
    if (found_vendor == nullptr)
        return precondition("vendor_not_found", "Vendor not found: %1%", {vendor_id_or_name});
    if (found_model == nullptr)
        return precondition("model_not_found", "Printer model \"%1%\" not found for vendor \"%2%\"", {model_id_or_name, found_vendor->name});

    const std::string vendor_key = found_vendor->id;
    std::vector<std::string> to_enable;
    if (variants.empty()) {
        for (const auto& v : found_model->variants)
            to_enable.push_back(v.name);
        if (to_enable.empty())
            to_enable.push_back("0.4");
    } else {
        for (const std::string& req : variants) {
            if (found_model->variant(req) == nullptr)
                return precondition("variant_not_found", "Variant \"%1%\" not offered by model \"%2%\"", {req, found_model->name});
            to_enable.push_back(req);
        }
    }

    for (const std::string& var : to_enable)
        app.app_config->set_variant(vendor_key, found_model->id, var, true);

    bundle.load_installed_printers(*app.app_config);
    app.load_current_presets();
    if (GUI::Plater* plater = app.plater())
        plater->sidebar().update_presets(Preset::TYPE_PRINTER);

    VendorModelInfo out;
    out.id         = found_model->id;
    out.name       = found_model->name;
    out.technology = (found_model->technology == ptFFF) ? "FFF" : "SLA";
    for (const auto& v : found_model->variants) {
        out.variants.push_back(v.name);
        if (app.app_config->get_variant(vendor_key, found_model->id, v.name))
            out.installed_variants.push_back(v.name);
    }
    return out;
}

}}} // namespace Slic3r::GUI::Ops
