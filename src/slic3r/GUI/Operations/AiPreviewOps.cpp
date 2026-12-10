#include "AiPreviewOps.hpp"

#include "libslic3r/ai_assistant/AIModelTools.hpp"
#include "libslic3r/ai_assistant/AIPrintAssistant.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "slic3r/GUI/AIModelTools.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/ParamsPanel.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Selection.hpp"
#include "slic3r/GUI/Tab.hpp"
#include "slic3r/Utils/AIPrintAssistantProvider.hpp"

#include <array>
#include <stdexcept>
#include <utility>

namespace Slic3r { namespace GUI { namespace Ops {

AiPreviewSession::AiPreviewSession()  = default;
AiPreviewSession::~AiPreviewSession() = default;

void AiPreviewSession::set_listener(Listener listener)
{
    m_listener = std::move(listener);
}

bool AiPreviewSession::pending() const
{
    return m_preview && m_preview->pending();
}

std::size_t AiPreviewSession::steps() const
{
    return m_preview ? m_preview->steps() : 0;
}

void AiPreviewSession::notify_changed(bool externally_ended, bool was_pending, const std::string& changed_by)
{
    if (m_listener)
        m_listener(externally_ended, was_pending, changed_by);
}

PreviewStatusSnapshot AiPreviewSession::status(Plater& plater)
{
    invalidate_if_externally_edited(plater, "manual_edit");
    PreviewStatusSnapshot snap;
    if (m_preview) {
        snap.steps = m_preview->steps();
        if (m_preview->pending()) {
            snap.state       = "pending";
            snap.can_apply   = snap.steps > 0;
            snap.can_dismiss = snap.steps > 0;
        } else {
            snap.state      = "applied";
            snap.can_revert = snap.steps > 0;
        }
    } else if (m_project_edited) {
        snap.state      = "changed_manually";
        snap.changed_by = m_changed_by;
    } else {
        snap.state = "none";
    }
    return snap;
}

void AiPreviewSession::begin_or_continue(Plater& plater)
{
    const auto id = ai_model_context(plater, false).id;
    if (m_preview && m_preview->pending()) {
        m_preview->verify(id);
        return;
    }
    AIPrintAssistant::PreviewCheckpoint before;
    before.state.model         = plater.model();
    auto& bundle               = *wxGetApp().preset_bundle;
    before.state.mixes         = bundle.mixed_filaments;
    before.state.model_changed = before.state.mixes_changed = true;
    const auto selected                                     = plater.get_selection().get_object_idx();
    if (selected >= 0 && size_t(selected) < plater.model().objects.size())
        before.state.result = {{"object_id", std::to_string(plater.model().objects[selected]->id().id)}};
    before.presets = {bundle.prints.get_edited_preset().config, bundle.filaments.get_edited_preset().config,
                      bundle.printers.get_edited_preset().config};
    auto preview   = std::make_unique<AIPrintAssistant::LivePreview>(std::move(before), id);
    plater.take_snapshot("AI assistant changes");
    m_preview        = std::move(preview);
    m_project_edited = false;
    m_changed_by.clear();
    notify_changed(false, true);
}

void AiPreviewSession::record_step(Plater& plater)
{
    if (!m_preview)
        throw std::runtime_error("Live preview is not active.");
    m_preview->record(ai_model_context(plater, false).id);
    notify_changed(false, m_preview->pending());
}

bool AiPreviewSession::accept(Plater& plater)
{
    invalidate_if_externally_edited(plater, "manual_edit");
    if (!m_preview)
        return false;
    m_preview->accept(ai_model_context(plater, false).id);
    notify_changed(false, false);
    return true;
}

bool AiPreviewSession::restore(Plater& plater, bool* was_pending_out)
{
    invalidate_if_externally_edited(plater, "manual_edit");
    if (!m_preview)
        return false;
    const bool pending = m_preview->pending();
    if (was_pending_out != nullptr)
        *was_pending_out = pending;
    if (m_preview->steps() == 0) {
        m_preview.reset();
        notify_changed(false, false);
        return true;
    }
    auto                                    before          = m_preview->before(ai_model_context(plater, false).id);
    auto&                                   bundle          = *wxGetApp().preset_bundle;
    const std::array<DynamicPrintConfig, 3> current         = {bundle.prints.get_edited_preset().config,
                                                               bundle.filaments.get_edited_preset().config,
                                                               bundle.printers.get_edited_preset().config};
    auto                                    restore_presets = [&](const std::array<DynamicPrintConfig, 3>& values) {
        const std::array<PresetCollection*, 3> collections = {&bundle.prints, &bundle.filaments, &bundle.printers};
        const std::array<Preset::Type, 3>      types       = {Preset::TYPE_PRINT, Preset::TYPE_FILAMENT, Preset::TYPE_PRINTER};
        for (size_t i = 0; i < collections.size(); ++i) {
            if (collections[i]->get_edited_preset().config == values[i])
                continue;
            collections[i]->get_edited_preset().config = values[i];
            auto* tab                                  = wxGetApp().get_tab(types[i]);
            tab->reload_config();
            tab->update_dirty();
        }
    };
    Plater::SuppressSnapshots suppress(&plater);
    try {
        restore_presets(before.presets);
        ai_commit_model_edit(plater, std::move(before.state), "Dismiss assistant preview");
    } catch (...) {
        restore_presets(current);
        plater.on_config_change(bundle.full_config());
        throw;
    }
    m_preview.reset();
    notify_changed(false, false);
    return true;
}

void AiPreviewSession::reset()
{
    const bool had = m_preview != nullptr;
    m_preview.reset();
    m_project_edited = false;
    m_changed_by.clear();
    if (had)
        notify_changed(false, false);
}

bool AiPreviewSession::invalidate_if_externally_edited(Plater& plater, const std::string& reason)
{
    if (!m_preview || m_preview->current(ai_model_context(plater, false).id))
        return false;
    const bool pending = m_preview->pending();
    const bool shown   = m_preview->steps() > 0;
    m_preview.reset();
    if (shown) {
        m_project_edited = true;
        m_changed_by     = reason.empty() ? "manual_edit" : reason;
        notify_changed(true, pending, m_changed_by);
    } else {
        notify_changed(false, false);
    }
    return true;
}

bool AiPreviewSession::consume_edited_flag()
{
    const bool edited = m_project_edited;
    m_project_edited  = false;
    if (edited)
        m_changed_by.clear();
    return edited;
}

namespace {

Tab* preset_tab_for_scope(AIPrintAssistant::Scope scope)
{
    if (scope != AIPrintAssistant::Scope::Process && scope != AIPrintAssistant::Scope::Filament)
        return nullptr;
    auto* tab = wxGetApp().get_tab(scope == AIPrintAssistant::Scope::Process ? Preset::TYPE_PRINT : Preset::TYPE_FILAMENT);
    return tab && tab->get_config() ? tab : nullptr;
}

void refresh_object_config_ui(Plater& plater, ModelObject& object)
{
    if (auto* obj_list = wxGetApp().obj_list())
        obj_list->object_config_options_changed({&object, nullptr});
    if (auto* tab = dynamic_cast<TabPrintModel*>(wxGetApp().get_model_tab()))
        tab->update_model_config();
    if (auto* params = wxGetApp().params_panel())
        params->notify_object_config_changed();
    plater.schedule_background_process();
    plater.update_title_dirty_status();
}

} // namespace

AIPrintAssistant::Context ai_capture_print_context(Plater&                                          plater,
                                                   AIPrintAssistant::Scope                          scope,
                                                   const std::string&                               object_id,
                                                   bool                                             inspect,
                                                   const std::vector<AIPrintAssistant::ImageInput>& images,
                                                   ModelObject**                                    object_out)
{
    if (plater.printer_technology() != ptFFF)
        throw std::runtime_error("The print assistant currently supports filament printing only.");
    auto* plate    = plater.get_partplate_list().get_curr_plate();
    auto* selected = scope == AIPrintAssistant::Scope::Object ?
                         AIPrintAssistant::resolve_settings_object(plate ? plate->get_objects_on_this_plate() : ModelObjectPtrs{}, object_id) :
                         nullptr;
    if (scope == AIPrintAssistant::Scope::Object && !selected && !inspect)
        throw std::runtime_error("Specify object_id from the active plate inventory before changing object settings.");
    auto inherited = wxGetApp().preset_bundle->full_config();
    if (plate && scope == AIPrintAssistant::Scope::Object)
        inherited.apply(*plate->config());
    auto*      tab      = preset_tab_for_scope(scope);
    const auto identity = (tab ? tab->m_presets->get_edited_preset().name : std::string()) +
                          ":plate:" + std::to_string(plater.get_partplate_list().get_curr_plate_index());
    const auto                image_ctx = AIPrintAssistant::image_context(images);
    AIPrintAssistant::Context context;
    if (tab)
        context = AIPrintAssistant::capture_preset_context(inherited, scope, *tab->get_config(), identity, image_ctx);
    else if (selected) {
        try {
            context = AIPrintAssistant::capture_context(inherited, *selected, scope, tab ? tab->get_config() : nullptr, identity, image_ctx);
        } catch (const std::runtime_error& error) {
            if (!inspect)
                throw;
            context = AIPrintAssistant::capture_read_context(inherited, selected, scope, tab ? tab->get_config() : nullptr, identity, image_ctx);
            context.public_context["editing_unavailable"] = error.what();
        }
    } else {
        context = AIPrintAssistant::capture_read_context(inherited, nullptr, scope, tab ? tab->get_config() : nullptr, identity, image_ctx);
    }
    context.public_context["plate_context"] = ai_plate_context(plater);
    context.public_context["read_only"]     = context.read_only;
    if (object_out != nullptr)
        *object_out = selected;
    return context;
}

void ai_commit_object_settings(Plater& plater, ModelObject& object, DynamicPrintConfig config, const std::string& description)
{
    const ModelConfig        before   = static_cast<const ModelConfig&>(object.config);
    const DynamicPrintConfig expected = config;
    plater.take_snapshot(description);
    object.config.assign_config(std::move(config));
    try {
        refresh_object_config_ui(plater, object);
        if (object.config.get() != expected)
            throw std::runtime_error("Refreshing the settings changed additional values. The assistant changes were rolled back.");
    } catch (...) {
        object.config.assign_config(before);
        refresh_object_config_ui(plater, object);
        throw;
    }
}

void ai_commit_preset_settings(Plater& plater, AIPrintAssistant::Scope scope, DynamicPrintConfig config)
{
    auto* tab = preset_tab_for_scope(scope);
    if (!tab)
        throw std::runtime_error("The requested preset is unavailable.");
    {
        PresetBundle staged(*wxGetApp().preset_bundle);
        auto&        presets               = scope == AIPrintAssistant::Scope::Process ? staged.prints : staged.filaments;
        presets.get_edited_preset().config = config;
        const auto errors                  = staged.full_config().validate(true);
        if (!errors.empty())
            throw std::runtime_error("Preset validation failed for " + errors.begin()->first + ": " + errors.begin()->second);
    }
    auto&      bundle          = *wxGetApp().preset_bundle;
    const auto before_print    = bundle.prints.get_edited_preset().config;
    const auto before_filament = bundle.filaments.get_edited_preset().config;
    const auto before_printer  = bundle.printers.get_edited_preset().config;
    const auto before_project  = bundle.project_config;
    auto       notify          = [&] {
        plater.on_config_change(bundle.full_config());
        if (auto* model_tab = dynamic_cast<TabPrintModel*>(wxGetApp().get_model_tab()))
            model_tab->update_model_config();
        plater.schedule_background_process();
        plater.update_title_dirty_status();
    };
    try {
        tab->load_config(config);
        if (*tab->get_config() != config || bundle.project_config != before_project ||
            (scope != AIPrintAssistant::Scope::Process && bundle.prints.get_edited_preset().config != before_print) ||
            (scope != AIPrintAssistant::Scope::Filament && bundle.filaments.get_edited_preset().config != before_filament) ||
            bundle.printers.get_edited_preset().config != before_printer)
            throw std::runtime_error("These settings require additional dependent changes. The proposal was rolled back; include those "
                                     "changes in a new proposal.");
        notify();
    } catch (...) {
        bundle.prints.get_edited_preset().config    = before_print;
        bundle.filaments.get_edited_preset().config = before_filament;
        bundle.printers.get_edited_preset().config  = before_printer;
        bundle.project_config                       = before_project;
        for (const auto type : {Preset::TYPE_PRINT, Preset::TYPE_FILAMENT, Preset::TYPE_PRINTER}) {
            auto* changed_tab = wxGetApp().get_tab(type);
            changed_tab->reload_config();
            changed_tab->update_dirty();
        }
        notify();
        throw;
    }
}

}}} // namespace Slic3r::GUI::Ops
