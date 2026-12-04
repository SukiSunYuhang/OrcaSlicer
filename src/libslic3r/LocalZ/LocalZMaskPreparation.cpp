#include "LocalZMaskPreparation.hpp"
#include "../ClipperUtils.hpp"

namespace Slic3r {

ExPolygons local_z_compensate_masks(const ExPolygons& masks, float delta_scaled, bool fallback_to_source)
{
    if (masks.empty() || std::abs(delta_scaled) <= EPSILON)
        return masks;
    ExPolygons compensated = offset_ex(masks, delta_scaled);
    if (compensated.size() > 1)
        compensated = union_ex(compensated);
    return compensated.empty() && fallback_to_source ? masks : compensated;
}

PreparedLocalZPassMasks prepare_local_z_pass_masks(const SubLayerPlan& plan)
{
    PreparedLocalZPassMasks result;
    result.by_extruder.resize(std::max(plan.painted_masks_by_extruder.size(), plan.fixed_painted_masks_by_extruder.size()));
    const float expansion = float(scale_(LOCAL_Z_PERIMETER_MASK_EXPAND_MM));
    ExPolygons  fixed_union;
    for (const auto& masks : plan.fixed_painted_masks_by_extruder)
        append(fixed_union, masks);
    if (fixed_union.size() > 1)
        fixed_union = union_ex(fixed_union);
    const ExPolygons guard = local_z_compensate_masks(fixed_union, expansion);
    const ExPolygons empty;
    for (size_t tool = 0; tool < result.by_extruder.size(); ++tool) {
        const auto& mixed = tool < plan.painted_masks_by_extruder.size() ? plan.painted_masks_by_extruder[tool] : empty;
        const auto& fixed = tool < plan.fixed_painted_masks_by_extruder.size() ? plan.fixed_painted_masks_by_extruder[tool] : empty;
        result.raw_polygon_count += mixed.size() + fixed.size();
        append(result.raw_union, mixed);
        append(result.raw_union, fixed);
        auto& compensated = result.by_extruder[tool];
        if (!mixed.empty()) {
            compensated = local_z_compensate_masks(mixed, expansion);
            if (!guard.empty())
                compensated = diff_ex(compensated, guard);
        }
        append(compensated, fixed);
        if (compensated.size() > 1)
            compensated = union_ex(compensated);
        result.compensated_polygon_count += compensated.size();
    }
    return result;
}

PreparedLocalZLayerMasks prepare_local_z_layer_masks(const LocalZInterval& interval, const std::vector<SubLayerPlan>& plans)
{
    PreparedLocalZLayerMasks result;
    const bool   independent_layer_height = interval.independent_layer_height && !interval.managed_masks.empty();
    const size_t first_idx                = std::min(plans.size(), interval.first_sublayer_idx);
    const size_t end_idx                  = std::min(plans.size(), first_idx + interval.sublayer_count);
    if (independent_layer_height)
        result.raw_union = interval.managed_masks;
    for (size_t plan_idx = first_idx; plan_idx < end_idx; ++plan_idx) {
        const SubLayerPlan& plan = plans[plan_idx];
        if (!plan.split_interval)
            continue;
        ++result.split_plan_count;

        PreparedLocalZPassMasks prepared = prepare_local_z_pass_masks(plan);
        result.raw_polygon_count += prepared.raw_polygon_count;
        result.compensated_polygon_count += prepared.compensated_polygon_count;
        append(result.raw_union, prepared.raw_union);
        if (prepared.raw_polygon_count != 0)
            ++result.split_plan_with_raw_masks;
        if (prepared.compensated_polygon_count != 0) {
            ++result.split_plan_with_compensated_masks;
            for (const ExPolygons& masks : prepared.by_extruder)
                append(result.pass_union, masks);
            result.passes.push_back({&plan, std::move(prepared.by_extruder)});
        }
    }
    if (result.raw_union.size() > 1)
        result.raw_union = union_ex(result.raw_union);
    if (result.pass_union.size() > 1) {
        ExPolygons merged = union_ex(result.pass_union);
        if (!merged.empty())
            result.pass_union = std::move(merged);
        else if (!result.raw_union.empty())
            result.pass_union = result.raw_union;
    }
    if (result.pass_union.empty() && !result.raw_union.empty())
        result.pass_union = result.raw_union;
    const ExPolygons& base_exclude_source = !result.raw_union.empty() ? result.raw_union : result.pass_union;
    if (!base_exclude_source.empty())
        result.compensated_base_exclude = local_z_compensate_masks(base_exclude_source, float(scale_(LOCAL_Z_BASE_MASK_EXPAND_MM)), true);
    result.enabled = (independent_layer_height || !result.passes.empty()) && !result.pass_union.empty();
    return result;
}

} // namespace Slic3r
