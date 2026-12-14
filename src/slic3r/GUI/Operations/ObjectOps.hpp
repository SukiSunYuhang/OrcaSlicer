#pragma once

#include "Outcome.hpp"
#include "libslic3r/Point.hpp"

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Ops {

enum class PrimitiveShape
{
    Cube,
    Cylinder,
    Sphere,
    Slab
};

struct ObjectPartSummary
{
    std::size_t index = 0;
    std::string volume_id;
    std::string name;
    std::string type;
    int         extruder = 0;
    bool        manifold = true;
};

struct ObjectInfo
{
    std::size_t                    index          = 0;
    std::string                    object_id;
    std::string                    name;
    int                            plate_index    = -1;
    std::size_t                    instance_count = 0;
    std::size_t                    volume_count   = 0;
    bool                           printable      = true;
    std::array<double, 3>          bbox_min{0.0, 0.0, 0.0};
    std::array<double, 3>          bbox_max{0.0, 0.0, 0.0};
    std::array<double, 3>          bbox_size{0.0, 0.0, 0.0};
    std::array<double, 3>          position{0.0, 0.0, 0.0};
    std::array<double, 3>          rotation_deg{0.0, 0.0, 0.0};
    std::array<double, 3>          scale{1.0, 1.0, 1.0};
    int                            filament_slot  = 0;
    std::vector<ObjectPartSummary> parts;
};

struct ObjectTransformArgs
{
    std::size_t                          index          = 0;
    std::optional<std::size_t>           instance_index;
    std::optional<std::array<double, 3>> translate;
    std::optional<std::array<double, 3>> position;
    std::optional<std::array<double, 3>> rotate_deg;
    std::optional<std::array<double, 3>> scale;
    std::optional<std::array<double, 3>> size_mm;
    bool                                 drop_to_bed    = false;
    bool                                 center_on_bed  = false;
};

struct HeightRangeOverride
{
    double                                           min_z = 0.0;
    double                                           max_z = 0.0;
    std::vector<std::pair<std::string, std::string>> values;
};

struct ObjectFixResult
{
    std::size_t index             = 0;
    std::string name;
    bool        manifold          = true;
    int         open_edges        = 0;
    int         edges_fixed       = 0;
    int         degenerate_facets = 0;
    int         facets_removed    = 0;
    int         facets_reversed   = 0;
};

// Pure validation helpers (headless-testable)
Outcome<Axis>           parse_axis(const std::string& axis);
Outcome<PrimitiveShape> parse_primitive_shape(const std::string& shape);
Outcome<Done>           validate_height_ranges(const std::vector<HeightRangeOverride>& ranges);

// Live GUI operations
Outcome<std::vector<ObjectInfo>> list_objects(std::optional<int> plate_index, bool include_parts);
Outcome<std::vector<std::size_t>> select_objects(const std::vector<std::size_t>& indices, bool select_all, bool clear);
Outcome<ObjectInfo>               add_primitive_object(PrimitiveShape shape, const std::array<double, 3>& size_mm,
                                                       const std::string& name, const std::optional<std::array<double, 3>>& position);
Outcome<std::size_t>              delete_objects(const std::vector<std::size_t>& indices);
Outcome<ObjectInfo>               rename_object(std::size_t index, const std::string& new_name);
Outcome<std::vector<ObjectInfo>>  clone_object(std::size_t index, int copies);
Outcome<ObjectInfo>               transform_object(const ObjectTransformArgs& args);
Outcome<ObjectInfo>               mirror_object(std::size_t index, Axis axis);
Outcome<std::size_t>              auto_orient_objects(std::optional<std::size_t> index);
Outcome<std::size_t>              split_object(std::size_t index, const std::string& mode);
Outcome<ObjectInfo>               set_object_printable(std::size_t index, bool printable, std::optional<std::size_t> instance_index);
Outcome<ObjectInfo>               set_object_instances(std::size_t index, std::size_t count);
Outcome<ObjectInfo>               set_object_filament(std::size_t index, int filament_slot, std::optional<std::size_t> part_index);
Outcome<std::size_t>              set_object_height_ranges(std::size_t index, const std::vector<HeightRangeOverride>& ranges);
Outcome<ObjectFixResult>          fix_object_mesh(std::size_t index);
Outcome<ObjectInfo>               reload_object_from_disk(std::size_t index);

struct ObjectMeasureResult
{
    std::size_t           index          = 0;
    std::string           name;
    std::array<double, 3> bbox_min{0.0, 0.0, 0.0};
    std::array<double, 3> bbox_max{0.0, 0.0, 0.0};
    std::array<double, 3> bbox_size{0.0, 0.0, 0.0};
    std::array<double, 3> center{0.0, 0.0, 0.0};
    double                volume_cm3     = 0.0;
    std::size_t           triangle_count = 0;
    bool                  has_distance   = false;
    double                distance_mm    = 0.0;
    double                bbox_gap_mm    = 0.0;
    std::array<double, 3> delta{0.0, 0.0, 0.0};
};

struct BrimEarSpec
{
    std::array<double, 2> position{0.0, 0.0};
    std::optional<double> radius;
};

struct BrimEarsResult
{
    std::size_t                     index = 0;
    std::vector<std::array<double, 4>> ears; // [x, y, z, radius]
    std::string                     brim_type;
    bool                            takes_effect = false;
};

struct VariableLayerHeightResult
{
    std::size_t index       = 0;
    std::string action;
    std::size_t point_count = 0;
    double      min_height  = 0.0;
    double      max_height  = 0.0;
};

struct PartMutationResult
{
    std::size_t object_index   = 0;
    std::size_t part_index     = 0;
    std::string volume_id;
    std::string name;
    std::string type;
    std::size_t part_count     = 0;
    std::size_t triangle_count = 0;
};

Outcome<ObjectInfo>                lay_object_on_face(std::size_t index, const std::array<double, 3>& normal, bool world_frame,
                                                      std::optional<std::size_t> instance_index);
Outcome<ObjectMeasureResult>       measure_object(std::size_t index, std::optional<std::size_t> other_index,
                                                  const std::optional<std::array<double, 3>>& point_a,
                                                  const std::optional<std::array<double, 3>>& point_b);
Outcome<BrimEarsResult>            set_object_brim_ears(std::size_t index, const std::vector<BrimEarSpec>& points, bool clear,
                                                        bool enable_painted_brim);
Outcome<VariableLayerHeightResult> set_object_variable_layer_height(std::size_t index, const std::string& action, float quality,
                                                                    unsigned int radius, bool keep_min);
Outcome<PartMutationResult>        add_object_part(std::size_t index, const std::string& type_name, const std::string& shape,
                                                   const std::optional<std::array<double, 3>>& size_mm, const std::string& file_path,
                                                   const std::optional<std::array<double, 3>>& position, const std::string& name);
Outcome<PartMutationResult>        replace_object_part(std::size_t index, std::size_t part_index, const std::string& file_path);
Outcome<ObjectInfo>                assemble_objects(const std::vector<std::size_t>& indices, const std::string& name);
Outcome<std::size_t>               drop_objects(const std::vector<std::size_t>& indices, bool all_objects);
Outcome<ObjectInfo>                scale_object_to_fit(std::size_t index, double margin_mm, std::optional<std::size_t> instance_index);

}}} // namespace Slic3r::GUI::Ops
