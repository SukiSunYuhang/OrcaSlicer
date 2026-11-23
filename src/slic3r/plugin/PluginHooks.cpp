#include "PluginHooks.hpp"

#include "PluginConfig.hpp"
#include "PluginManager.hpp"
#include "PythonInterpreter.hpp"
#include "PythonPluginInterface.hpp"
#include "pluginTypes/slicingPipeline/SlicingPipelinePluginCapability.hpp"

#include "libslic3r/Config.hpp"
#include "libslic3r/Exception.hpp"
#include "libslic3r/LifecycleEvents.hpp"
#include "libslic3r/PrintBase.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/SlicingPipeline.hpp"
#include "libslic3r/libslic3r.h"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/format.hpp"

#include <boost/log/trivial.hpp>

#include <algorithm>
#include <chrono>
#include <exception>
#include <memory>
#include <optional>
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
    bool                                                         pending{false};
};

std::optional<PluginCapabilityId> resolve_pipeline_id(const ConfigOptionStrings* refs, const std::string& name)
{
    if (refs) {
        for (const auto& entry : refs->values) {
            const auto ref = parse_capability_ref(entry);
            if (ref && ref->capability_name == name)
                return PluginCapabilityId{PluginCapabilityType::SlicingPipeline, name, ref->uuid.empty() ? ref->name : ref->uuid};
        }
    }

    // A preset saved before the plugin loaded can name the capability without a manifest entry.
    // The registry guarantees that names are unique per type across loaded packages.
    if (const auto cap = PluginManager::instance().get_plugin_capability(name, PluginCapabilityType::SlicingPipeline, false))
        return cap->identity();
    return std::nullopt;
}

PipelineCapabilities resolve_pipeline_capabilities(const DynamicPrintConfig& config, bool wait_for_loads)
{
    PluginManager&       manager = PluginManager::instance();
    PipelineCapabilities result;
    const auto*          names = config.option<ConfigOptionStrings>("slicing_pipeline_plugin");
    if (!names)
        return result;

    const auto* refs = config.option<ConfigOptionStrings>("plugins");
    for (const auto& name : names->values) {
        if (name.empty())
            continue;
        const auto id = resolve_pipeline_id(refs, name);
        if (!id)
            continue;
        if (manager.is_plugin_load_in_progress(id->plugin_key)) {
            if (!wait_for_loads) {
                result.pending = true;
            } else {
                std::string error;
                if (!manager.wait_for_plugin_load(id->plugin_key, std::chrono::seconds(30), error))
                    throw SlicingError("Failed waiting for slicing pipeline plugin '" + id->plugin_key + "': " + error);
            }
        }
        if (auto cap = std::dynamic_pointer_cast<SlicingPipelinePluginCapability>(manager.get_plugin_capability(*id, true)))
            result.loaded.push_back(std::move(cap));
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
        if (!cap->is_enabled())
            return;
        if (ctx.cancelled())
            throw CanceledException();
        ctx.orca_version = SLIC3R_VERSION;
        const ScopedSlicingPipelineConfig config(*ctx.full_config);
        result = cap->execute(ctx);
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

PipelineCapabilityStatus pipeline_capability_status(const DynamicPrintConfig& config, const PluginCapabilityId& id)
{
    PipelineCapabilityStatus result;
    if (id.empty() || id.type != PluginCapabilityType::SlicingPipeline)
        return result;

    const auto* names = config.option<ConfigOptionStrings>("slicing_pipeline_plugin");
    if (names && std::find(names->values.begin(), names->values.end(), id.name) != names->values.end())
        result.selected = resolve_pipeline_id(config.option<ConfigOptionStrings>("plugins"), id.name) == id;
    result.enabled = bool(PluginManager::instance().get_plugin_capability(id, true));
    return result;
}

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
