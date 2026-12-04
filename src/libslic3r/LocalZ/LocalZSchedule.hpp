#ifndef slic3r_LocalZSchedule_hpp_
#define slic3r_LocalZSchedule_hpp_

#include "../BoundingBox.hpp"

#include <cstddef>
#include <limits>
#include <vector>

namespace Slic3r {

// A pass may be printed ahead of the lowest waiting height only next to objects at least this far away, so that the
// nozzle never prints beside a taller pass of another object. The height steps are bounded by
// LOCAL_Z_EARLY_PASS_MAX_STEP_MM, far below the heater block, so this only has to clear the nozzle tip and its cone.
constexpr double LOCAL_Z_EARLY_PASS_CLEARANCE_MM = 5.;
// The most a pass printed ahead may stand above a waiting pass of another object.
constexpr double LOCAL_Z_EARLY_PASS_MAX_STEP_MM = 0.5;
// After a pass printed ahead, travels to and from a lower pass stay at least this far above the tallest pass printed at
// the print height and come down only where the next extrusion starts.
constexpr double LOCAL_Z_EARLY_PASS_TRAVEL_CLEARANCE_MM = 0.4;

// Where the objects of one print height stand on the plate. Indexed by LocalZSchedulePass::object_layer.
struct LocalZObjectSpacing
{
    // The XY bounding boxes of each object's instances, in scaled plate coordinates. Empty for an index that is not
    // an object layer.
    std::vector<std::vector<BoundingBox>> footprints;
    coord_t                               clearance{0};
    double                                max_step{0.};
    // Highest object-space Z at which a later travel can still clear an early pass.
    double max_early_print_z{std::numeric_limits<double>::infinity()};

    // Whether every instance of one object is at least `clearance` away from every instance of the other.
    bool separated(size_t lhs, size_t rhs) const;
};

// Tool IDs are zero-based. Source indices in the result refer to the input
// vector, so consumers retain ownership of geometry and extrusion entities.
struct LocalZSchedulePass
{
    size_t                    object_layer     = 0;
    size_t                    pass_index       = 0;
    double                    print_z          = 0.0;
    size_t                    dependency_group = 0;
    size_t                    dependency_order = 0;
    std::vector<unsigned int> extruders;
};

struct LocalZScheduledPhase
{
    unsigned int        extruder_id = 0;
    double              print_z     = 0.0;
    std::vector<size_t> passes;
};

struct LocalZSchedule
{
    std::vector<LocalZScheduledPhase> phases;
    int                               final_extruder           = -1;
    bool                              used_dependency_fallback = false;
};

// Both purge prediction and G-code emission use this deterministic ordering.
// Inputs may be unsorted; empty-tool passes are ignored.
//
// Passes are printed from the lowest waiting height up. With `spacing`, a phase also takes the passes of its tool
// that are ready above that height, as long as every pass still waiting below such a pass belongs to another object
// that is separated from it and lies at most max_step lower. This saves coming back with the same tool for a pass
// that only had to wait for another object. G-code emission travels to and from a lower pass above the taller passes,
// see LOCAL_Z_EARLY_PASS_TRAVEL_CLEARANCE_MM.
LocalZSchedule build_local_z_schedule(const std::vector<LocalZSchedulePass>& passes,
                                      int                                    starting_extruder,
                                      const LocalZObjectSpacing*             spacing = nullptr);

} // namespace Slic3r
#endif
