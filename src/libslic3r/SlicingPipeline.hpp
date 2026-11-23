#pragma once

#include <functional>
#include <string>

namespace Slic3r {

class DynamicPrintConfig;
class Print;
class PrintObject;

// Plugin checkpoints are separate from native Print/PrintObject cache milestones.
enum class SlicingPipelineStep {
    posSlice,
    posPerimeters,
    posEstimateCurledExtrusions,
    posPrepareInfill,
    posInfill,
    posIroning,
    posContouring,
    posSupportMaterial,
    posDetectOverhangsForLift,
    posSimplifyPath,
    psWipeTower,
    psSkirtBrim,
    psGCodePostProcess
};

const char* slicing_pipeline_step_name(SlicingPipelineStep step);

// Borrowed graph/config references are valid only during the synchronous callback.
struct SlicingPipelineHookContext
{
    SlicingPipelineStep       step{SlicingPipelineStep::posSlice};
    Print*                    print{nullptr};
    PrintObject*              object{nullptr};
    const DynamicPrintConfig* full_config{nullptr};
    std::string               orca_version;
    std::string               job_id;
    int                       plate_index{-1};
    std::string               gcode_path;
    std::string               host;
    std::string               output_name;
    const Print*              cancellation_source{nullptr};

    bool is_print_step() const;
    bool cancelled() const;
};

using SlicingPipelineHookFn = std::function<void(SlicingPipelineHookContext&)>;

// Clearing the hook drains active invocations; never clear it inside a callback.
using SlicingPipelineActiveFn = std::function<bool(const DynamicPrintConfig&, bool)>;
void set_slicing_pipeline_hook_fn(SlicingPipelineHookFn fn, SlicingPipelineActiveFn active = {});
bool slicing_pipeline_hook_active(const DynamicPrintConfig& config, bool wait_for_loads = false);
void fire_slicing_pipeline_hook(SlicingPipelineHookContext context);

} // namespace Slic3r
