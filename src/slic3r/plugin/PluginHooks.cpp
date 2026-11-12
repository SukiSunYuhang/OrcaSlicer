#include "PluginHooks.hpp"

#include "PluginManager.hpp"
#include "PythonInterpreter.hpp"
#include "PythonPluginInterface.hpp"
#include "pluginTypes/slicingPipeline/SlicingPipelinePluginCapability.hpp"

#include "libslic3r/Config.hpp"
#include "libslic3r/Exception.hpp"
#include "libslic3r/LifecycleEvents.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/libslic3r.h"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/format.hpp"

#include <boost/log/trivial.hpp>

#include <algorithm>
#include <chrono>
#include <exception>
#include <memory>
#include <string>

namespace Slic3r::plugin_hooks {
namespace {

const char* object_step_name(int step)
{
    switch (static_cast<PrintObjectStep>(step)) {
    case posSlice: return "posSlice";
    case posPerimeters: return "posPerimeters";
    case posEstimateCurledExtrusions: return "posEstimateCurledExtrusions";
    case posPrepareInfill: return "posPrepareInfill";
    case posInfill: return "posInfill";
    case posIroning: return "posIroning";
    case posSupportMaterial: return "posSupportMaterial";
    case posSimplifyPath: return "posSimplifyPath";
    case posSimplifySupportPath: return "posSimplifySupportPath";
    case posDetectOverhangsForLift: return "posDetectOverhangsForLift";
    case posSimplifyWall: return "posSimplifyWall";
    case posSimplifyInfill: return "posSimplifyInfill";
    case posCount: break;
    }
    return "Unknown";
}

const char* print_step_name(int step)
{
    switch (static_cast<PrintStep>(step)) {
    case psWipeTower: return "psWipeTower";
    case psSkirtBrim: return "psSkirtBrim";
    case psGCodeExport: return "psGCodeExport";
    case psConflictCheck: return "psConflictCheck";
    case psCount: break;
    }
    return "Unknown";
}

void install_capability_resolver()
{
    ConfigBase::set_resolve_capability_fn([](const std::string& cap_name, const std::string& cap_type) {
        PluginManager& plugin_mgr = PluginManager::instance();
        const PluginCapabilityType type = plugin_capability_type_from_string(cap_type);
        auto plugin_cap = plugin_mgr.get_plugin_capability(cap_name, type, /*only_enabled=*/false);
        if (!plugin_cap)
            return std::string();

        PluginDescriptor descriptor;
        if (!plugin_mgr.try_get_plugin_descriptor_for_capability(cap_name, type, descriptor))
            return std::string();

        const std::string identity = descriptor.is_cloud_plugin() ? descriptor.name : descriptor.plugin_key;
        return identity + ';' + descriptor.cloud_uuid() + ';' + cap_name;
    });
}

void install_lifecycle_event_hook()
{
    set_lifecycle_hook_fn([](LifecycleEvent event, const LifecycleEventContext& ctx) {
        PluginManager::instance().dispatch_lifecycle_event(event, ctx);
    });
}

void run_slicing_pipeline_capability(Print* print, PrintObject* object, int step, bool is_print_step,
                                     const std::shared_ptr<SlicingPipelinePluginCapability>& cap,
                                     const std::string& capability_name)
{
    ExecutionResult result;
    try {
        PythonGILState gil;
        if (!gil)
            throw std::runtime_error("Python interpreter is shutting down");
        if (print->canceled())
            throw CanceledException();
        SlicingPipelineContext ctx;
        ctx.orca_version  = SLIC3R_VERSION;
        ctx.step          = step;
        ctx.is_print_step = is_print_step;
        ctx.print         = print;
        ctx.object        = object;
        result = cap->execute(ctx);
    } catch (const CanceledException&) {
        throw;
    } catch (const std::exception& ex) {
        throw SlicingError(GUI::format(_u8L("Slicing pipeline plugin '%1%' error: %2%"),
                                       capability_name, ex.what()));
    }
    if (result.status == PluginResult::FatalError)
        throw SlicingError(GUI::format(_u8L("Slicing pipeline plugin '%1%' error: %2%"),
                                       capability_name, result.message));
    if (!result.message.empty()) {
        const char* step_name = is_print_step ? print_step_name(step) : object_step_name(step);
        BOOST_LOG_TRIVIAL(info) << "Slicing pipeline plugin '" << capability_name
                                << "' [" << step_name << "]: " << result.message;
    }
}

void install_slicing_pipeline_hook()
{
    Print::set_slicing_pipeline_hook_fn(
        [](Print* print, PrintObject* object, int step, bool is_print_step) {
            if (print == nullptr)
                return;
            const auto* caps  = print->config().option<ConfigOptionStrings>("slicing_pipeline_plugin");
            const auto* plugs = print->full_print_config().option<ConfigOptionStrings>("plugins");
            const bool named = caps != nullptr && std::any_of(caps->values.begin(), caps->values.end(),
                [](const std::string& value) { return !value.empty(); });
            if (named) {
                execute_capabilities_from_refs<SlicingPipelinePluginCapability>(
                    *caps, plugs, PluginCapabilityType::SlicingPipeline,
                    [&](std::shared_ptr<SlicingPipelinePluginCapability> cap, const PluginCapabilityRef& ref) {
                        run_slicing_pipeline_capability(print, object, step, is_print_step, cap, ref.capability_name);
                    });
                return;
            }

            // No preset entry: run every enabled slicing-pipeline capability.
            PluginManager& plugin_mgr = PluginManager::instance();
            if (!plugin_mgr.wait_for_all_plugin_loads(std::chrono::seconds(10))) {
                BOOST_LOG_TRIVIAL(warning) << "Slicing Pipeline: timed out waiting for plugin loads; enabled capabilities may be skipped";
            }
            const auto enabled = plugin_mgr.get_plugin_capabilities("", PluginCapabilityType::SlicingPipeline, true);
            for (const auto& capability : enabled) {
                auto pipeline = std::dynamic_pointer_cast<SlicingPipelinePluginCapability>(capability);
                if (!pipeline)
                    continue;
                run_slicing_pipeline_capability(print, object, step, is_print_step, pipeline, pipeline->get_name());
            }
        });
}

} // namespace

void install()
{
    install_capability_resolver();
    install_slicing_pipeline_hook();
    install_lifecycle_event_hook();
}

void uninstall()
{
    ConfigBase::set_resolve_capability_fn(nullptr);
    Print::set_slicing_pipeline_hook_fn(nullptr);
    set_lifecycle_hook_fn(nullptr);
}

} // namespace Slic3r::plugin_hooks
