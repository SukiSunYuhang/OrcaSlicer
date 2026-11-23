#pragma once

// Install the Python plugin dispatchers on libslic3r's hooks. Geometry and G-code
// post-processing share the same selection and enablement checks.

namespace Slic3r {

class DynamicPrintConfig;
struct PluginCapabilityId;

namespace plugin_hooks {

struct PipelineCapabilityStatus
{
    bool selected{false};
    bool enabled{false};
    bool ready() const { return selected && enabled; }
};

// A read-only preflight using the same owner resolution as the slicing dispatcher.
PipelineCapabilityStatus pipeline_capability_status(const DynamicPrintConfig& config, const PluginCapabilityId& id);

// Install every hook. Called once from PluginManager::initialize().
void install();

// Reset every hook to null so none can enter Python after the interpreter
// finalizes. The lifecycle-event hook drains callbacks already in progress
// before returning. Other hooks retain their existing caller-side shutdown
// requirements.
void uninstall();

} // namespace plugin_hooks
} // namespace Slic3r
