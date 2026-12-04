#ifndef slic3r_LocalZMaskPreparation_hpp_
#define slic3r_LocalZMaskPreparation_hpp_

#include "LocalZPlan.hpp"

namespace Slic3r {

constexpr double LOCAL_Z_PERIMETER_MASK_EXPAND_MM = 0.10;
// Base exclusion is smaller than pass inclusion to retain a slight overlap.
constexpr double LOCAL_Z_BASE_MASK_EXPAND_MM = 0.04;

ExPolygons local_z_compensate_masks(const ExPolygons& masks, float delta_scaled, bool fallback_to_source = true);

struct PreparedLocalZPassMasks
{
    std::vector<ExPolygons> by_extruder;
    ExPolygons              raw_union;
    size_t                  raw_polygon_count         = 0;
    size_t                  compensated_polygon_count = 0;
};

// Shared by purge planning and extrusion emission. Fixed paint takes precedence
// over expanded mixed masks; fixed paths retain their original mask boundary.
PreparedLocalZPassMasks prepare_local_z_pass_masks(const SubLayerPlan& plan);

// The masks one managed object layer is exported with. Shared by purge planning
// and extrusion emission, so that both agree on what the Local-Z passes take and
// what is left for the nominal pass of the layer.
struct PreparedLocalZLayerMasks
{
    struct Pass
    {
        const SubLayerPlan*     plan = nullptr;
        std::vector<ExPolygons> by_extruder;
    };

    // False when the layer has nothing for a Local-Z pass; it is then exported as a nominal layer.
    bool              enabled = false;
    // The passes that have masks, in plan order.
    std::vector<Pass> passes;
    ExPolygons        raw_union;
    ExPolygons        pass_union;
    // raw_union (or pass_union) grown by LOCAL_Z_BASE_MASK_EXPAND_MM; empty when both are.
    ExPolygons        compensated_base_exclude;

    size_t split_plan_count                  = 0;
    size_t split_plan_with_raw_masks         = 0;
    size_t split_plan_with_compensated_masks = 0;
    size_t raw_polygon_count                 = 0;
    size_t compensated_polygon_count         = 0;

    // The nominal pass leaves out what lies inside these masks.
    const ExPolygons& base_exclude() const { return compensated_base_exclude.empty() ? pass_union : compensated_base_exclude; }
};

PreparedLocalZLayerMasks prepare_local_z_layer_masks(const LocalZInterval& interval, const std::vector<SubLayerPlan>& plans);

} // namespace Slic3r
#endif
