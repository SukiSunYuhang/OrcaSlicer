#include "SlicingPipeline.hpp"

#include "Print.hpp"

#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <utility>

namespace Slic3r {
namespace {

struct HookState
{
    std::mutex              mutex;
    std::condition_variable cv;
    SlicingPipelineHookFn   fn;
    SlicingPipelineActiveFn query;
    size_t                  active{0};
};

HookState hook_state;

bool has_selected_plugins(const DynamicPrintConfig& config)
{
    const auto* names = config.option<ConfigOptionStrings>("slicing_pipeline_plugin");
    return names && std::any_of(names->values.begin(), names->values.end(), [](const std::string& value) { return !value.empty(); });
}

struct DispatchGuard
{
    ~DispatchGuard()
    {
        std::lock_guard<std::mutex> lock(hook_state.mutex);
        if (--hook_state.active == 0)
            hook_state.cv.notify_all();
    }
};

} // namespace

const char* slicing_pipeline_step_name(SlicingPipelineStep step)
{
    switch (step) {
    case SlicingPipelineStep::posSlice: return "posSlice";
    case SlicingPipelineStep::posPerimeters: return "posPerimeters";
    case SlicingPipelineStep::posEstimateCurledExtrusions: return "posEstimateCurledExtrusions";
    case SlicingPipelineStep::posPrepareInfill: return "posPrepareInfill";
    case SlicingPipelineStep::posInfill: return "posInfill";
    case SlicingPipelineStep::posIroning: return "posIroning";
    case SlicingPipelineStep::posContouring: return "posContouring";
    case SlicingPipelineStep::posSupportMaterial: return "posSupportMaterial";
    case SlicingPipelineStep::posDetectOverhangsForLift: return "posDetectOverhangsForLift";
    case SlicingPipelineStep::posSimplifyPath: return "posSimplifyPath";
    case SlicingPipelineStep::psWipeTower: return "psWipeTower";
    case SlicingPipelineStep::psSkirtBrim: return "psSkirtBrim";
    case SlicingPipelineStep::psGCodePostProcess: return "psGCodePostProcess";
    }
    return "Unknown";
}

bool SlicingPipelineHookContext::is_print_step() const
{
    return step == SlicingPipelineStep::psWipeTower || step == SlicingPipelineStep::psSkirtBrim ||
           step == SlicingPipelineStep::psGCodePostProcess;
}

bool SlicingPipelineHookContext::cancelled() const
{
    const Print* source = cancellation_source ? cancellation_source : print;
    return source && source->canceled();
}

void set_slicing_pipeline_hook_fn(SlicingPipelineHookFn fn, SlicingPipelineActiveFn active)
{
    std::unique_lock<std::mutex> lock(hook_state.mutex);
    hook_state.fn    = std::move(fn);
    hook_state.query = std::move(active);
    if (!hook_state.fn)
        hook_state.cv.wait(lock, [] { return hook_state.active == 0; });
}

bool slicing_pipeline_hook_active(const DynamicPrintConfig& config, bool wait_for_loads)
{
    SlicingPipelineActiveFn query;
    {
        std::lock_guard<std::mutex> lock(hook_state.mutex);
        if (!hook_state.fn)
            return false;
        query = hook_state.query;
    }
    return query ? query(config, wait_for_loads) : has_selected_plugins(config);
}

void fire_slicing_pipeline_hook(SlicingPipelineHookContext context)
{
    if (!context.full_config || !slicing_pipeline_hook_active(*context.full_config))
        return;
    const Print* job_source = context.print;
    if (context.step == SlicingPipelineStep::psGCodePostProcess && context.host == "Preview")
        job_source = context.cancellation_source;
    if (job_source) {
        context.job_id = job_source->slicing_job_id();
        context.plate_index = job_source->slicing_job_plate_index();
    }
    SlicingPipelineHookFn fn;
    {
        std::lock_guard<std::mutex> lock(hook_state.mutex);
        if (!hook_state.fn)
            return;
        fn = hook_state.fn;
        ++hook_state.active;
    }
    DispatchGuard guard;
    fn(context);
}

} // namespace Slic3r
