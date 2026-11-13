#include "PluginHooks.hpp"

#include "PluginManager.hpp"
#include "PythonInterpreter.hpp"
#include "PythonPluginInterface.hpp"
#include "pluginTypes/slicingPipeline/SlicingPipelinePluginCapability.hpp"

#include "libslic3r/Config.hpp"
#include "libslic3r/Exception.hpp"
#include "libslic3r/LifecycleEvents.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/SlicingPipeline.hpp"
#include "libslic3r/libslic3r.h"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/format.hpp"

#include <boost/log/trivial.hpp>

#include <algorithm>
#include <chrono>
#include <exception>
#include <memory>
#include <string>
#include <vector>

namespace Slic3r::plugin_hooks {
namespace {

void install_capability_resolver()
{
    ConfigBase::set_resolve_capability_fn([](const std::string& cap_name, const std::string& cap_type) {
        PluginManager&             plugin_mgr = PluginManager::instance();
        const PluginCapabilityType type       = plugin_capability_type_from_string(cap_type);
        auto                       plugin_cap = plugin_mgr.get_plugin_capability(cap_name, type, /*only_enabled=*/false);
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
    set_lifecycle_hook_fn(
        [](LifecycleEvent event, const LifecycleEventContext& ctx) { PluginManager::instance().dispatch_lifecycle_event(event, ctx); });
}

struct PipelineCapabilities
{
    std::vector<std::shared_ptr<SlicingPipelinePluginCapability>> loaded;
    bool                                                          pending{false};
};

PipelineCapabilities resolve_pipeline_capabilities(const DynamicPrintConfig& config, bool wait_for_loads)
{
    PluginManager&       manager = PluginManager::instance();
    PipelineCapabilities result;
    const auto*          names = config.option<ConfigOptionStrings>("slicing_pipeline_plugin");
    if (names && std::any_of(names->values.begin(), names->values.end(), [](const std::string& n) { return !n.empty(); })) {
        const auto* refs = config.option<ConfigOptionStrings>("plugins");
        if (!refs)
            return result;
        for (const auto& name : names->values) {
            if (name.empty())
                continue;
            for (const auto& value : refs->values) {
                auto ref = parse_capability_ref(value);
                if (!ref || ref->capability_name != name)
                    continue;
                const std::string owner = ref->uuid.empty() ? ref->name : ref->uuid;
                if (manager.is_plugin_load_in_progress(owner)) {
                    if (!wait_for_loads) {
                        result.pending = true;
                    } else {
                        std::string error;
                        if (!manager.wait_for_plugin_load(owner, std::chrono::seconds(30), error))
                            throw SlicingError("Failed waiting for slicing pipeline plugin '" + owner + "': " + error);
                    }
                }
                if (auto cap = std::dynamic_pointer_cast<SlicingPipelinePluginCapability>(
                        manager.get_plugin_capability({PluginCapabilityType::SlicingPipeline, name, owner}, true)))
                    result.loaded.push_back(std::move(cap));
                break;
            }
        }
    } else {
        // A loading package's types are unknown. Auto-discovery uses loaded capabilities only.
        for (const auto& cap : manager.get_plugin_capabilities("", PluginCapabilityType::SlicingPipeline, true))
            if (auto pipeline = std::dynamic_pointer_cast<SlicingPipelinePluginCapability>(cap))
                result.loaded.push_back(std::move(pipeline));
    }
    return result;
}

bool pipeline_active(const DynamicPrintConfig& config, bool wait_for_loads)
{
    const auto result = resolve_pipeline_capabilities(config, wait_for_loads);
    return result.pending || !result.loaded.empty();
}

void execute_pipeline(SlicingPipelineHookContext& ctx, const std::shared_ptr<SlicingPipelinePluginCapability>& cap, const std::string& name)
{
    ExecutionResult result;
    try {
        PythonGILState gil;
        if (!gil)
            throw std::runtime_error("Python interpreter is shutting down");
        if (ctx.cancelled())
            throw CanceledException();
        ctx.orca_version = SLIC3R_VERSION;
        result           = cap->execute(ctx);
    } catch (const CanceledException&) {
        throw;
    } catch (const std::exception& ex) {
        throw SlicingError(GUI::format(_u8L("Slicing pipeline plugin '%1%' error: %2%"), name, ex.what()));
    }
    if (result.status == PluginResult::FatalError)
        throw SlicingError(GUI::format(_u8L("Slicing pipeline plugin '%1%' error: %2%"), name, result.message));
    if (!result.message.empty())
        BOOST_LOG_TRIVIAL(info) << "Slicing pipeline plugin '" << name << "' [" << slicing_pipeline_step_name(ctx.step)
                                << "]: " << result.message;
}

void install_slicing_pipeline_hook()
{
    set_slicing_pipeline_hook_fn(
        [](SlicingPipelineHookContext& ctx) {
            if (!ctx.full_config)
                return;
            for (const auto& cap : resolve_pipeline_capabilities(*ctx.full_config, true).loaded)
                execute_pipeline(ctx, cap, cap->name());
        },
        pipeline_active);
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
    set_slicing_pipeline_hook_fn(nullptr);
    set_lifecycle_hook_fn(nullptr);
}

} // namespace Slic3r::plugin_hooks
