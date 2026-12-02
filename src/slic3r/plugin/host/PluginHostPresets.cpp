#include "PluginHostPresets.hpp"

#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"

#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/PresetComboBoxes.hpp"
#include "slic3r/GUI/Tab.hpp"

#include <pybind11/gil.h>
#include <pybind11/stl.h>

#include <atomic>
#include <chrono>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <wx/app.h>
#include <wx/thread.h>

namespace py = pybind11;

namespace Slic3r {
namespace {

struct PresetEditor
{
    Preset::Type type = Preset::TYPE_INVALID;
};

struct PresetUpdateResult
{
    Preset::Type             type                    = Preset::TYPE_INVALID;
    std::string              target_name;
    bool                     selection_changed       = false;
    int                      slot_number             = -1;
    bool                     slot_assignment_changed = false;
    std::vector<int>         shared_slots;
    std::vector<std::string> keys;
    bool                     dirty                   = false;
};

struct PresetTransaction
{
    Preset::Type  type                    = Preset::TYPE_INVALID;
    std::string   target_name;
    bool          filament                = false;
    int           slot_number             = 0;
    std::string   slot_assignment_snapshot;
    bool          selection_changed       = false;
    bool          slot_assignment_changed = false;
    std::vector<std::pair<std::string, std::string>> staged;
    std::set<std::string>                            staged_keys;
    bool                                             committed = false;

    void               set(const std::string& key, const std::string& value);
    PresetUpdateResult commit();
};

struct SelectionCancelled : std::runtime_error
{
    using std::runtime_error::runtime_error;
};

const char* preset_tab_name(Preset::Type type)
{
    switch (type) {
    case Preset::TYPE_PRINT:    return "process";
    case Preset::TYPE_FILAMENT: return "filament";
    case Preset::TYPE_PRINTER:  return "printer";
    default:                    return "preset";
    }
}

PresetCollection& collection_for(PresetBundle& bundle, Preset::Type type)
{
    switch (type) {
    case Preset::TYPE_PRINT:    return bundle.prints;
    case Preset::TYPE_FILAMENT: return bundle.filaments;
    case Preset::TYPE_PRINTER:  return static_cast<PresetCollection&>(bundle.printers);
    default:                    throw std::invalid_argument("Unsupported preset category");
    }
}

bool app_closing() { return wxTheApp == nullptr || GUI::wxGetApp().is_closing(); }

void run_on_ui(const std::function<void()>& function)
{
    if (wxTheApp == nullptr)
        throw std::runtime_error("The application is not running");
    if (wxIsMainThread()) {
        py::gil_scoped_release release;
        function();
        return;
    }
    if (app_closing())
        throw std::runtime_error("The application is closing");

    struct Call
    {
        enum : int { Pending, Claimed, Abandoned };
        std::promise<std::exception_ptr> prom;
        std::atomic<int>                 state;
        Call() : state(Pending) {}
    };
    auto                            call = std::make_shared<Call>();
    std::future<std::exception_ptr> fut  = call->prom.get_future();

    py::gil_scoped_release release;
    wxTheApp->CallAfter([call, &function] {
        int expected = Call::Pending;
        if (!call->state.compare_exchange_strong(expected, Call::Claimed))
            return;
        try {
            function();
            call->prom.set_value(nullptr);
        } catch (...) {
            call->prom.set_value(std::current_exception());
        }
    });
    while (fut.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready) {
        int expected = Call::Pending;
        if (app_closing() && call->state.compare_exchange_strong(expected, Call::Abandoned))
            throw std::runtime_error("The application is closing");
    }

    std::exception_ptr error = fut.get();
    if (error)
        std::rethrow_exception(error);
}

GUI::GUI_App& require_gui_app()
{
    GUI::GUI_App& app = GUI::wxGetApp();
    if (app.is_closing())
        throw std::runtime_error("The application is closing");
    if (app.preset_bundle == nullptr)
        throw std::runtime_error("Preset bundle is not available");
    if (app.plater() == nullptr)
        throw std::runtime_error("The main window is not available");
    return app;
}

GUI::Tab* require_tab(GUI::GUI_App& app, Preset::Type type)
{
    GUI::Tab* tab = app.get_tab(type);
    if (tab == nullptr)
        throw std::runtime_error(std::string("The ") + preset_tab_name(type) + " preset tab is not available");
    if (!tab->supports_printer_technology(app.preset_bundle->printers.get_selected_preset().printer_technology()))
        throw std::runtime_error(std::string("The ") + preset_tab_name(type)
                                 + " preset is not available for the selected printer technology");
    return tab;
}

bool combo_item_is_marker(GUI::PresetComboBox& combo, int item)
{
    const auto marker = reinterpret_cast<size_t>(combo.GetClientData(item));
    return marker >= GUI::PresetComboBox::LABEL_ITEM_DISABLED && marker < GUI::PresetComboBox::LABEL_ITEM_MAX;
}

struct ComboPresetMatch
{
    int         item = -1;
    bool        ambiguous = false;
    std::string internal_name;
};

std::string internal_name_for_label(PresetCollection& collection, const std::string& label)
{
    const std::string aliased = collection.get_preset_name_by_alias(label);
    if (collection.find_preset(aliased, false) != nullptr)
        return aliased;
    if (collection.find_preset(label, false) != nullptr)
        return label;
    return label;
}

ComboPresetMatch resolve_combo_preset(GUI::PresetComboBox& combo, PresetCollection& collection, const std::string& requested)
{
    ComboPresetMatch match;
    const std::string want = Preset::remove_suffix_modified(requested);
    const int item_count = combo.GetCount();
    for (int item = 0; item < item_count; ++item) {
        if (combo_item_is_marker(combo, item))
            continue;
        const std::string label = Preset::remove_suffix_modified(combo.GetString(item).ToUTF8().data());
        const std::string internal = internal_name_for_label(collection, label);
        if (label != want && internal != want)
            continue;
        if (match.item >= 0 && match.item != item) {
            match.ambiguous = true;
            return match;
        }
        match.item = item;
        match.internal_name = internal;
    }
    return match;
}

std::string resolve_preset_in_combo(GUI::PresetComboBox& combo, PresetCollection& collection, const std::string& requested,
                                    const std::string& category, const std::string& where)
{
    const ComboPresetMatch match = resolve_combo_preset(combo, collection, requested);
    if (match.ambiguous)
        throw std::invalid_argument("The " + category + " name \"" + requested + "\" is ambiguous in the " + where
                                    + "; more than one entry shows it");
    if (match.item < 0)
        throw std::invalid_argument("No " + category + " preset named \"" + requested + "\" is offered by the " + where);
    return match.internal_name;
}

const std::string& resolved_slot_preset(PresetBundle& bundle, int slot_number)
{
    if (slot_number < 1 || static_cast<size_t>(slot_number) > bundle.filament_presets.size())
        throw std::out_of_range("Filament slot " + std::to_string(slot_number)
                                    + " is out of range; slot numbers are 1-based and this printer has "
                                    + std::to_string(bundle.filament_presets.size()) + " filament slot(s)");
    const std::string& assigned_name = bundle.filament_presets[static_cast<size_t>(slot_number) - 1];
    if (assigned_name.empty())
        throw std::runtime_error("Filament slot " + std::to_string(slot_number) + " has no assigned filament preset");
    Preset* preset = bundle.filaments.find_preset(assigned_name, false);
    if (preset == nullptr)
        throw std::runtime_error("Filament slot " + std::to_string(slot_number) + " is assigned \"" + assigned_name
                                 + "\", which does not resolve to a filament preset");
    return preset->name;
}

void PresetTransaction::set(const std::string& key, const std::string& value)
{
    if (committed)
        throw std::runtime_error("This preset transaction has already been committed; start a new begin_update()");
    if (key.empty())
        throw std::invalid_argument("A setting key is required");
    if (!staged_keys.insert(key).second)
        throw std::invalid_argument("Setting \"" + key + "\" is already staged in this transaction");
    staged.emplace_back(key, value);
}

PresetUpdateResult PresetTransaction::commit()
{
    if (committed)
        throw std::runtime_error("This preset transaction has already been committed; start a new begin_update()");
    if (type == Preset::TYPE_INVALID)
        throw std::runtime_error("This preset transaction has no target");

    PresetUpdateResult result;
    run_on_ui([&] {
        GUI::GUI_App& app = require_gui_app();
        GUI::Tab* tab = require_tab(app, type);
        PresetBundle& bundle = *app.preset_bundle;
        PresetCollection& collection = collection_for(bundle, type);

        const std::string edited = collection.get_edited_preset().name;
        if (edited != target_name)
            throw std::runtime_error("The edited " + std::string(preset_tab_name(type)) + " preset is \"" + edited
                                     + "\", not this transaction's target \"" + target_name + "\"; nothing was applied");

        if (filament) {
            const std::string now_assigned = resolved_slot_preset(bundle, slot_number);
            if (now_assigned != slot_assignment_snapshot)
                throw std::runtime_error("Filament slot " + std::to_string(slot_number) + " now holds \"" + now_assigned
                                         + "\", not \"" + slot_assignment_snapshot
                                         + "\" as when this transaction was created; nothing was applied");
        }

        tab->apply_preset_config_values(staged);

        result.type = type;
        result.target_name = target_name;
        result.selection_changed = selection_changed;
        result.slot_number = filament ? slot_number : -1;
        result.slot_assignment_changed = slot_assignment_changed;
        result.keys.reserve(staged.size());
        for (const auto& entry : staged)
            result.keys.push_back(entry.first);
        result.dirty = collection.get_edited_preset().is_dirty;
        if (filament) {
            for (size_t index = 0; index < bundle.filament_presets.size(); ++index) {
                Preset* preset = bundle.filaments.find_preset(bundle.filament_presets[index], false);
                if (preset != nullptr && preset->name == target_name)
                    result.shared_slots.push_back(static_cast<int>(index) + 1);
            }
        }
    });

    committed = true;
    return result;
}

void bind_preset_target(Preset::Type type, const std::string& preset_name, PresetTransaction& transaction)
{
    GUI::GUI_App& app = require_gui_app();
    GUI::Tab* tab = require_tab(app, type);
    PresetCollection& collection = collection_for(*app.preset_bundle, type);
    const std::string current = collection.get_edited_preset().name;
    std::string target = current;
    bool selection_changed = false;

    if (!preset_name.empty()) {
        GUI::TabPresetComboBox* combo = tab->get_combo_box();
        std::string resolved = preset_name;
        if (combo != nullptr && combo->GetCount() > 0)
            resolved = resolve_preset_in_combo(*combo, collection, preset_name, preset_tab_name(type),
                                               "preset selector for the selected printer");
        Preset* requested = collection.find_preset(resolved, false);
        if (requested == nullptr)
            throw std::invalid_argument("No " + std::string(preset_tab_name(type)) + " preset named \"" + resolved
                                        + "\" is available to select");
        target = requested->name;
        if (target != current) {
            if (!tab->select_preset(target))
                throw SelectionCancelled("Switching the edited " + std::string(preset_tab_name(type)) + " preset to \""
                                         + target + "\" was canceled; nothing was staged");
            selection_changed = true;
        }
    }

    if (collection.get_edited_preset().name != target)
        throw std::runtime_error("The edited " + std::string(preset_tab_name(type)) + " preset is \""
                                 + collection.get_edited_preset().name + "\", not \"" + target
                                 + "\"; the transaction was not created");

    transaction.type = type;
    transaction.target_name = target;
    transaction.selection_changed = selection_changed;
}

PresetTransaction begin_preset_update(Preset::Type type, const std::string& preset_name)
{
    PresetTransaction transaction;
    run_on_ui([&] { bind_preset_target(type, preset_name, transaction); });
    return transaction;
}

void bind_filament_target(int slot_number, const std::string& preset_name, PresetTransaction& transaction)
{
    GUI::GUI_App& app = require_gui_app();
    PresetBundle& bundle = *app.preset_bundle;
    GUI::Plater* plater = app.plater();

    if (slot_number >= 1 && static_cast<size_t>(slot_number) <= bundle.filament_presets.size()
        && bundle.mixed_filaments.is_mixed(static_cast<unsigned>(slot_number), bundle.filament_presets.size()))
        throw std::invalid_argument("Filament slot " + std::to_string(slot_number)
                                    + " is a mixed-color virtual slot; it has no single filament preset to edit or assign");

    const std::string assigned_internal = resolved_slot_preset(bundle, slot_number);
    GUI::Tab* tab = require_tab(app, Preset::TYPE_FILAMENT);
    const size_t slot_index = static_cast<size_t>(slot_number) - 1;
    std::string target = assigned_internal;

    if (!preset_name.empty()) {
        std::vector<GUI::PlaterPresetComboBox*>& slot_combos = plater->sidebar().combos_filament();
        GUI::PlaterPresetComboBox* slot_combo = slot_index < slot_combos.size() ? slot_combos[slot_index] : nullptr;
        std::string resolved;
        if (slot_combo != nullptr && slot_combo->GetCount() > 0) {
            const ComboPresetMatch match = resolve_combo_preset(*slot_combo, bundle.filaments, preset_name);
            if (match.ambiguous)
                throw std::invalid_argument("The filament name \"" + preset_name
                                            + "\" is ambiguous in the filament preset selector for filament slot "
                                            + std::to_string(slot_number)
                                            + "; more than one entry shows it");
            if (match.item >= 0) {
                resolved = match.internal_name;
            } else {
                Preset* by_name = bundle.filaments.find_preset(preset_name, false);
                if (by_name == nullptr)
                    by_name = bundle.filaments.find_preset(bundle.filaments.get_preset_name_by_alias(preset_name), false);
                if (by_name == nullptr || by_name->name != assigned_internal)
                    throw std::invalid_argument("Filament preset \"" + preset_name
                                                + "\" is not offered by the filament preset selector for filament slot "
                                                + std::to_string(slot_number));
                resolved = by_name->name;
            }
        } else {
            GUI::TabPresetComboBox* tab_combo = tab->get_combo_box();
            if (tab_combo != nullptr && tab_combo->GetCount() > 0)
                resolved = resolve_preset_in_combo(*tab_combo, bundle.filaments, preset_name, "filament",
                                                   "filament preset selector for the selected printer");
            else
                resolved = preset_name;
        }

        Preset* requested = bundle.filaments.find_preset(resolved, false);
        if (requested == nullptr)
            throw std::invalid_argument("No filament preset named \"" + resolved + "\" is available to select");
        target = requested->name;
    }

    bool selection_changed = false;
    if (bundle.filaments.get_edited_preset().name != target) {
        if (!tab->select_preset(target))
            throw SelectionCancelled("Switching the edited filament preset to \"" + target + "\" for filament slot "
                                     + std::to_string(slot_number) + " was canceled; nothing was changed");
        if (bundle.filaments.get_edited_preset().name != target)
            throw std::runtime_error("The edited filament preset is \"" + bundle.filaments.get_edited_preset().name
                                     + "\", not \"" + target + "\"; the transaction was not created");
        selection_changed = true;
    }

    bool assignment_changed = false;
    if (!preset_name.empty() && target != assigned_internal) {
        if (app.app_config == nullptr)
            throw std::runtime_error("Application configuration is not available");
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

    transaction.type = Preset::TYPE_FILAMENT;
    transaction.filament = true;
    transaction.slot_number = slot_number;
    transaction.target_name = target;
    transaction.selection_changed = selection_changed;
    transaction.slot_assignment_changed = assignment_changed;
    transaction.slot_assignment_snapshot = resolved_slot_preset(bundle, slot_number);
}

PresetTransaction begin_filament_update(int slot_number, const std::string& preset_name)
{
    PresetTransaction transaction;
    run_on_ui([&] { bind_filament_target(slot_number, preset_name, transaction); });
    return transaction;
}

void update_edited_preset(Preset::Type type, const std::string& key, const std::string& value)
{
    PresetTransaction transaction = begin_preset_update(type, std::string());
    transaction.set(key, value);
    transaction.commit();
}

void update_filament_slot(int slot_number, const std::string& key, const std::string& value)
{
    PresetTransaction transaction = begin_filament_update(slot_number, std::string());
    transaction.set(key, value);
    transaction.commit();
}

} // namespace

void register_preset_updates(py::module_& host)
{
    auto preset = host.def_submodule("preset", "Preset editing. Changes stay dirty until the user saves them.");

    py::class_<PresetUpdateResult>(preset, "PresetUpdateResult",
                                   "Outcome of one committed preset transaction. target_name is the preset that was "
                                   "edited. selection_changed says whether begin_update() switched the active preset. "
                                   "For filament, slot_number is the 1-based target slot, slot_assignment_changed says "
                                   "whether that slot was reassigned, and shared_slots lists every 1-based slot that "
                                   "uses the edited preset. keys lists the settings applied, and dirty says whether "
                                   "the edited preset now differs from its saved state.")
        .def_readonly("type", &PresetUpdateResult::type)
        .def_readonly("target_name", &PresetUpdateResult::target_name)
        .def_readonly("selection_changed", &PresetUpdateResult::selection_changed)
        .def_readonly("slot_number", &PresetUpdateResult::slot_number)
        .def_readonly("slot_assignment_changed", &PresetUpdateResult::slot_assignment_changed)
        .def_readonly("shared_slots", &PresetUpdateResult::shared_slots)
        .def_readonly("keys", &PresetUpdateResult::keys)
        .def_readonly("dirty", &PresetUpdateResult::dirty)
        .def_property_readonly("category", [](const PresetUpdateResult& result) { return preset_tab_name(result.type); })
        .def("__repr__", [](const PresetUpdateResult& result) {
            return std::string("<PresetUpdateResult ") + preset_tab_name(result.type) + " \"" + result.target_name
                   + "\" keys=" + std::to_string(result.keys.size()) + ">";
        });

    py::class_<PresetTransaction>(preset, "PresetTransaction",
                                  "A staged edit of one preset, returned by begin_update(). set() stores a serialized "
                                  "value without changing the preset. commit() checks the batch and applies it through "
                                  "the same path as editing the setting in the GUI. On the UI thread commit() runs there; "
                                  "from another thread it waits for the UI thread. Nothing is written to disk.")
        .def_readonly("type", &PresetTransaction::type)
        .def_readonly("target_name", &PresetTransaction::target_name)
        .def_readonly("selection_changed", &PresetTransaction::selection_changed)
        .def_property_readonly("slot_number", [](const PresetTransaction& transaction) {
            return transaction.filament ? transaction.slot_number : -1;
        })
        .def_property_readonly("category", [](const PresetTransaction& transaction) { return preset_tab_name(transaction.type); })
        .def_property_readonly("staged_keys", [](const PresetTransaction& transaction) {
            std::vector<std::string> keys;
            keys.reserve(transaction.staged.size());
            for (const auto& entry : transaction.staged)
                keys.push_back(entry.first);
            return keys;
        })
        .def("set", &PresetTransaction::set, py::arg("key"), py::arg("value"),
             "Stage one setting. key is a setting of the target category and value is its serialized form. "
             "Staging the same key twice raises ValueError. commit() is where an invalid key or value fails.")
        .def("commit", &PresetTransaction::commit,
             "Validate and apply every staged setting, then return a PresetUpdateResult. An invalid key or value "
             "raises ValueError. A target or filament slot that changed since begin_update() raises RuntimeError "
             "and applies nothing. The edited preset stays dirty until the user saves it.");

    py::class_<PresetEditor>(preset, "PresetEditor",
                             "One preset category. It always resolves the preset that category's tab edits now. "
                             "update() edits that preset in place and does not save it.")
        .def_readonly("type", &PresetEditor::type)
        .def("begin_update",
             [](const PresetEditor& editor, const std::string& preset_name) {
                 if (editor.type == Preset::TYPE_FILAMENT)
                     throw std::invalid_argument("begin_update on the filament editor takes "
                                                 "(slot_number, preset_name=\"\")");
                 return begin_preset_update(editor.type, preset_name);
             },
             py::arg("preset_name") = "",
             "Bind this category's target and return a PresetTransaction. With no preset_name the active preset is "
             "used. A preset_name selects that preset through the normal preset selector, including its unsaved-edit "
             "prompt. On the UI thread this runs there; from another thread it waits for the UI thread. "
             "A canceled selection raises RuntimeError and stages nothing. "
             "This form is for process and printer.")
        .def("begin_update",
             [](const PresetEditor& editor, int slot_number, const std::string& preset_name) {
                 if (editor.type != Preset::TYPE_FILAMENT)
                     throw std::invalid_argument("The slot_number form of begin_update() is only available on "
                                                 "orca.host.preset.filament");
                 return begin_filament_update(slot_number, preset_name);
             },
             py::arg("slot_number"), py::arg("preset_name") = "",
             "Bind the filament preset for a 1-based slot and return a PresetTransaction. Omitting preset_name keeps "
             "the slot's current preset. A different name selects it for the slot and refreshes the sidebar filament "
             "list, the slot combo, the color-mix panel, and flushing volumes when a support filament changes. "
             "A mixed-color virtual slot is rejected. A canceled selection changes nothing. On the UI thread this "
             "runs there; from another thread it waits for the UI thread.")
        .def("update",
             [](const PresetEditor& editor, const std::string& key, const std::string& value) {
                 update_edited_preset(editor.type, key, value);
             },
             py::arg("key"), py::arg("value"),
             "Set one setting of the currently edited process or printer preset. Equivalent to begin_update() on the "
             "active preset, set(key, value), and commit().")
        .def("update",
             [](const PresetEditor& editor, int slot_number, const std::string& key, const std::string& value) {
                 if (editor.type != Preset::TYPE_FILAMENT)
                     throw std::invalid_argument("The slot_number form of update() is only available on "
                                                 "orca.host.preset.filament");
                 update_filament_slot(slot_number, key, value);
             },
             py::arg("slot_number"), py::arg("key"), py::arg("value"),
             "Set one setting of the filament preset assigned to a 1-based slot. The slot assignment is left as it is.");

    preset.attr("process") = py::cast(PresetEditor{Preset::TYPE_PRINT});
    preset.attr("printer") = py::cast(PresetEditor{Preset::TYPE_PRINTER});
    preset.attr("filament") = py::cast(PresetEditor{Preset::TYPE_FILAMENT});
}

} // namespace Slic3r
