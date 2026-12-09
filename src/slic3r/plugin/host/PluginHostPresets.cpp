#include "PluginHostPresets.hpp"

#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"

#include "slic3r/GUI/Operations/Outcome.hpp"
#include "slic3r/GUI/Operations/PresetOps.hpp"
#include "slic3r/GUI/Operations/UiThread.hpp"

#include <pybind11/gil.h>
#include <pybind11/stl.h>

#include <cstring>
#include <functional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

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
    return GUI::Ops::preset_category_name(type);
}

void run_on_ui(const std::function<void()>& function)
{
    py::gil_scoped_release release;
    GUI::Ops::run_on_ui_thread(function, "The application is closing");
}

[[noreturn]] void rethrow_refusal(const GUI::Ops::Refusal& r)
{
    const char* code = r.code ? r.code : "";
    if (std::strcmp(code, "slot_out_of_range") == 0)
        throw std::out_of_range(r.english());
    if (std::strcmp(code, "invalid_arguments") == 0 || std::strcmp(code, "preset_ambiguous") == 0 ||
        std::strcmp(code, "preset_not_found") == 0 || std::strcmp(code, "mixed_filament_slot") == 0 ||
        std::strcmp(code, "invalid_setting") == 0) {
        throw std::invalid_argument(r.english());
    }
    if (std::strcmp(code, "selection_cancelled") == 0)
        throw SelectionCancelled(r.english());
    throw std::runtime_error(r.english());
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
        auto applied = GUI::Ops::apply_preset_settings(
            type, staged, target_name,
            filament ? std::optional<int>(slot_number) : std::nullopt,
            filament ? slot_assignment_snapshot : std::string{});
        if (!applied)
            rethrow_refusal(applied.refusal());

        result.type                    = applied.value().type;
        result.target_name             = applied.value().target_name;
        result.selection_changed       = selection_changed;
        result.slot_number             = filament ? slot_number : -1;
        result.slot_assignment_changed = slot_assignment_changed;
        result.shared_slots            = std::move(applied.value().shared_slots);
        result.keys                    = std::move(applied.value().applied_keys);
        result.dirty                   = applied.value().dirty;
    });

    committed = true;
    return result;
}

PresetTransaction begin_preset_update(Preset::Type type, const std::string& preset_name)
{
    PresetTransaction transaction;
    run_on_ui([&] {
        auto sel = GUI::Ops::select_preset(type, preset_name);
        if (!sel)
            rethrow_refusal(sel.refusal());
        transaction.type              = sel.value().type;
        transaction.target_name       = sel.value().target_name;
        transaction.selection_changed = sel.value().selection_changed;
    });
    return transaction;
}

PresetTransaction begin_filament_update(int slot_number, const std::string& preset_name)
{
    PresetTransaction transaction;
    run_on_ui([&] {
        auto bound = GUI::Ops::bind_filament_slot(slot_number, preset_name);
        if (!bound)
            rethrow_refusal(bound.refusal());
        transaction.type                     = Preset::TYPE_FILAMENT;
        transaction.filament                 = true;
        transaction.slot_number              = bound.value().slot_number;
        transaction.target_name              = bound.value().target_name;
        transaction.selection_changed        = bound.value().selection_changed;
        transaction.slot_assignment_changed  = bound.value().slot_assignment_changed;
        transaction.slot_assignment_snapshot = bound.value().slot_assignment_snapshot;
    });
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
