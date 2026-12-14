#include "ObjectOps.hpp"

#include "libslic3r/BuildVolume.hpp"
#include "libslic3r/Config.hpp"
#include "libslic3r/Geometry.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Slicing.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Selection.hpp"

#include <Eigen/Geometry>
#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/nowide/convert.hpp>

#include <algorithm>
#include <cmath>
#include <cctype>
#include <exception>
#include <limits>
#include <set>
#include <vector>

namespace Slic3r { namespace GUI { namespace Ops {

namespace {

constexpr double kPi = 3.14159265358979323846;

double rad_to_deg(double rad) { return rad * (180.0 / kPi); }
double deg_to_rad(double deg) { return deg * (kPi / 180.0); }

std::string lower_ascii_obj(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

Outcome<GUI::Plater*> require_plater()
{
    GUI::Plater* plater = GUI::wxGetApp().plater();
    if (plater == nullptr)
        return Refusal{RefusalKind::Precondition, "no_plater", "Main window plater is not available", {}, {}};
    return plater;
}

Outcome<ModelObject*> require_object(GUI::Plater& plater, std::size_t index)
{
    Model& model = plater.model();
    if (index >= model.objects.size() || model.objects[index] == nullptr) {
        return Refusal{RefusalKind::Precondition, "out_of_range",
                       "object index %1% out of range (object_count=%2%)",
                       {std::to_string(index), std::to_string(model.objects.size())},
                       {}};
    }
    return model.objects[index];
}

int plate_for_object(GUI::Plater& plater, int obj_idx)
{
    GUI::PartPlateList& ppl = plater.get_partplate_list();
    return ppl.find_instance_belongs(obj_idx, 0);
}

ObjectInfo summarize_object(GUI::Plater& plater, std::size_t index, const ModelObject& obj, bool include_parts)
{
    ObjectInfo info;
    info.index          = index;
    info.object_id      = obj.id().valid() ? std::to_string(obj.id().id) : std::string{};
    info.name           = obj.name;
    info.plate_index    = plate_for_object(plater, static_cast<int>(index));
    info.instance_count = obj.instances.size();
    info.volume_count   = obj.volumes.size();

    if (!obj.instances.empty() && obj.instances.front() != nullptr) {
        const ModelInstance* inst = obj.instances.front();
        info.printable            = obj.printable && inst->printable;
        const Vec3d off           = inst->get_offset();
        const Vec3d rot           = inst->get_rotation();
        const Vec3d sc            = inst->get_scaling_factor();
        info.position             = {off.x(), off.y(), off.z()};
        info.rotation_deg         = {rad_to_deg(rot.x()), rad_to_deg(rot.y()), rad_to_deg(rot.z())};
        info.scale                = {sc.x(), sc.y(), sc.z()};
    } else {
        info.printable = obj.printable;
    }

    const BoundingBoxf3& bb = obj.bounding_box_approx();
    if (bb.defined) {
        const Vec3d sz  = bb.size();
        info.bbox_min   = {bb.min.x(), bb.min.y(), bb.min.z()};
        info.bbox_max   = {bb.max.x(), bb.max.y(), bb.max.z()};
        info.bbox_size  = {sz.x(), sz.y(), sz.z()};
    }

    if (const auto* ext = obj.config.get().opt<ConfigOptionInt>("extruder"))
        info.filament_slot = ext->value;

    if (include_parts) {
        info.parts.reserve(obj.volumes.size());
        for (std::size_t vi = 0; vi < obj.volumes.size(); ++vi) {
            const ModelVolume* v = obj.volumes[vi];
            if (v == nullptr)
                continue;
            ObjectPartSummary p;
            p.index     = vi;
            p.volume_id = v->id().valid() ? std::to_string(v->id().id) : std::string{};
            p.name      = v->name;
            p.type     = ModelVolume::type_to_string(v->type());
            p.manifold = v->mesh().stats().manifold();
            if (const auto* vext = v->config.get().opt<ConfigOptionInt>("extruder"))
                p.extruder = vext->value;
            info.parts.push_back(std::move(p));
        }
    }
    return info;
}

bool select_single_object_on_canvas(GUI::Plater& plater, std::size_t index)
{
    GUI::GLCanvas3D* canvas = plater.get_current_canvas3D(/*exclude_preview=*/true);
    if (canvas == nullptr)
        return false;
    GUI::Selection& sel = canvas->get_selection();
    sel.clear(false);
    sel.add_object(static_cast<unsigned int>(index), /*as_single_selection=*/true);
    plater.update();
    return true;
}

void refresh_plater_after_model_edit(GUI::Plater& plater)
{
    plater.update();
    if (GUI::wxGetApp().mainframe != nullptr)
        GUI::wxGetApp().mainframe->update_title();
    plater.update_project_dirty_from_presets();
}

} // namespace

Outcome<Axis> parse_axis(const std::string& axis)
{
    const std::string low = lower_ascii_obj(axis);
    if (low == "x")
        return X;
    if (low == "y")
        return Y;
    if (low == "z")
        return Z;
    return Refusal{RefusalKind::Precondition, "invalid_arguments", "axis must be 'x', 'y', or 'z'", {}, {}};
}

Outcome<PrimitiveShape> parse_primitive_shape(const std::string& shape)
{
    const std::string low = lower_ascii_obj(shape);
    if (low == "cube")
        return PrimitiveShape::Cube;
    if (low == "cylinder")
        return PrimitiveShape::Cylinder;
    if (low == "sphere")
        return PrimitiveShape::Sphere;
    if (low == "slab")
        return PrimitiveShape::Slab;
    return Refusal{RefusalKind::Precondition, "invalid_arguments", "shape must be 'cube', 'cylinder', 'sphere', or 'slab'", {}, {}};
}

Outcome<Done> validate_height_ranges(const std::vector<HeightRangeOverride>& ranges)
{
    for (const auto& r : ranges) {
        if (r.min_z < 0.0 || r.max_z <= r.min_z) {
            return Refusal{RefusalKind::Precondition, "invalid_height_range",
                           "Height range must satisfy 0 <= min_z < max_z", {}, {}};
        }
        if (r.values.empty()) {
            return Refusal{RefusalKind::Precondition, "invalid_arguments",
                           "Each height range must provide at least one setting override", {}, {}};
        }
    }
    return Done{};
}

Outcome<std::vector<ObjectInfo>> list_objects(std::optional<int> plate_index, bool include_parts)
{
    auto plater_out = require_plater();
    if (!plater_out)
        return plater_out.refusal();
    GUI::Plater& plater = *plater_out.value();

    if (plate_index.has_value()) {
        const int cnt = plater.get_partplate_list().get_plate_count();
        if (*plate_index < 0 || *plate_index >= cnt) {
            return Refusal{RefusalKind::Precondition, "out_of_range", "plate_index out of range (plate_count=%1%)", {std::to_string(cnt)}, {}};
        }
    }

    const Model&            model = plater.model();
    std::vector<ObjectInfo> out;
    for (std::size_t i = 0; i < model.objects.size(); ++i) {
        const ModelObject* obj = model.objects[i];
        if (obj == nullptr)
            continue;
        ObjectInfo item = summarize_object(plater, i, *obj, include_parts);
        if (plate_index.has_value() && item.plate_index != *plate_index)
            continue;
        out.push_back(std::move(item));
    }
    return out;
}

Outcome<std::vector<std::size_t>> select_objects(const std::vector<std::size_t>& indices, bool select_all, bool clear)
{
    auto plater_out = require_plater();
    if (!plater_out)
        return plater_out.refusal();
    GUI::Plater&     plater = *plater_out.value();
    GUI::GLCanvas3D* canvas = plater.get_current_canvas3D(/*exclude_preview=*/true);
    if (canvas == nullptr)
        return Refusal{RefusalKind::Precondition, "no_canvas", "3D canvas is not active", {}, {}};

    const Model&    model = plater.model();
    GUI::Selection& sel   = canvas->get_selection();
    if (clear) {
        sel.clear();
        plater.update();
        return std::vector<std::size_t>{};
    }

    if (select_all) {
        sel.add_all();
        plater.update();
        std::vector<std::size_t> selected;
        for (const auto& [obj_idx, _] : sel.get_content()) {
            if (obj_idx >= 0)
                selected.push_back(static_cast<std::size_t>(obj_idx));
        }
        return selected;
    }

    for (std::size_t idx : indices) {
        if (idx >= model.objects.size() || model.objects[idx] == nullptr) {
            return Refusal{RefusalKind::Precondition, "out_of_range", "object index %1% out of range", {std::to_string(idx)}, {}};
        }
    }

    sel.clear(false);
    for (std::size_t i = 0; i < indices.size(); ++i)
        sel.add_object(static_cast<unsigned int>(indices[i]), /*as_single_selection=*/(i == 0));

    plater.update();
    std::vector<std::size_t> selected;
    for (const auto& [obj_idx, _] : sel.get_content()) {
        if (obj_idx >= 0)
            selected.push_back(static_cast<std::size_t>(obj_idx));
    }
    return selected;
}

Outcome<ObjectInfo> add_primitive_object(PrimitiveShape shape, const std::array<double, 3>& size_mm, const std::string& name,
                                         const std::optional<std::array<double, 3>>& position)
{
    for (double d : size_mm) {
        if (!(d > 0.0))
            return Refusal{RefusalKind::Precondition, "invalid_arguments", "All dimensions in size_mm must be > 0", {}, {}};
    }

    auto plater_out = require_plater();
    if (!plater_out)
        return plater_out.refusal();
    GUI::Plater*     plater = plater_out.value();
    GUI::ObjectList* list   = GUI::wxGetApp().obj_list();
    if (list == nullptr)
        return Refusal{RefusalKind::Precondition, "no_plater", "Object list is not available", {}, {}};

    TriangleMesh mesh;
    std::string  default_name;
    switch (shape) {
    case PrimitiveShape::Cube:
        mesh         = make_cube(size_mm[0], size_mm[1], size_mm[2]);
        default_name = "Cube";
        break;
    case PrimitiveShape::Slab:
        mesh         = make_cube(size_mm[0], size_mm[1], size_mm[2]);
        default_name = "Slab";
        break;
    case PrimitiveShape::Cylinder:
        mesh         = make_cylinder(size_mm[0] * 0.5, size_mm[2]);
        default_name = "Cylinder";
        break;
    case PrimitiveShape::Sphere:
        mesh         = make_sphere(size_mm[0] * 0.5);
        default_name = "Sphere";
        break;
    }

    const std::string obj_name = name.empty() ? default_name : name;
    {
        GUI::Plater::TakeSnapshot snapshot(plater, "Add primitive object");
        list->load_mesh_object(mesh, GUI::from_u8(obj_name), /*center=*/!position.has_value());
    }

    Model& model = plater->model();
    if (model.objects.empty() || model.objects.back() == nullptr)
        return Refusal{RefusalKind::Failed, "add_failed", "Failed to add primitive object", {}, {}};

    const std::size_t new_idx = model.objects.size() - 1;
    ModelObject*      mo      = model.objects[new_idx];
    if (position.has_value() && !mo->instances.empty() && mo->instances.front() != nullptr) {
        mo->instances.front()->set_offset(Vec3d((*position)[0], (*position)[1], (*position)[2]));
        mo->invalidate_bounding_box();
        plater->changed_objects({new_idx});
    }

    refresh_plater_after_model_edit(*plater);
    return summarize_object(*plater, new_idx, *mo, false);
}

Outcome<std::size_t> delete_objects(const std::vector<std::size_t>& indices)
{
    if (indices.empty())
        return Refusal{RefusalKind::Precondition, "invalid_arguments", "At least one object index is required", {}, {}};

    auto plater_out = require_plater();
    if (!plater_out)
        return plater_out.refusal();
    GUI::Plater& plater = *plater_out.value();
    const Model& model  = plater.model();

    std::set<std::size_t> uniq(indices.begin(), indices.end());
    for (std::size_t idx : uniq) {
        if (idx >= model.objects.size())
            return Refusal{RefusalKind::Precondition, "out_of_range", "object index %1% out of range", {std::to_string(idx)}, {}};
    }

    GUI::Plater::TakeSnapshot snapshot(&plater, "Delete objects");
    std::size_t               deleted = 0;
    for (auto it = uniq.rbegin(); it != uniq.rend(); ++it) {
        if (plater.delete_object_from_model(*it, /*refresh_immediately=*/false))
            ++deleted;
    }

    refresh_plater_after_model_edit(plater);
    return deleted;
}

Outcome<ObjectInfo> rename_object(std::size_t index, const std::string& new_name)
{
    if (new_name.empty())
        return Refusal{RefusalKind::Precondition, "invalid_arguments", "name cannot be empty", {}, {}};

    auto plater_out = require_plater();
    if (!plater_out)
        return plater_out.refusal();
    GUI::Plater& plater = *plater_out.value();

    auto obj_out = require_object(plater, index);
    if (!obj_out)
        return obj_out.refusal();
    ModelObject* obj = obj_out.value();

    GUI::Plater::TakeSnapshot snapshot(&plater, "Rename object");
    obj->name = new_name;
    plater.changed_objects({index});
    refresh_plater_after_model_edit(plater);
    return summarize_object(plater, index, *obj, false);
}

Outcome<std::vector<ObjectInfo>> clone_object(std::size_t index, int copies)
{
    if (copies < 1 || copies > 20)
        return Refusal{RefusalKind::Precondition, "out_of_range", "copies must be between 1 and 20", {}, {}};

    auto plater_out = require_plater();
    if (!plater_out)
        return plater_out.refusal();
    GUI::Plater& plater = *plater_out.value();

    auto obj_out = require_object(plater, index);
    if (!obj_out)
        return obj_out.refusal();
    ModelObject*     src  = obj_out.value();
    GUI::ObjectList* list = GUI::wxGetApp().obj_list();

    GUI::Plater::TakeSnapshot snapshot(&plater, "Clone object");
    Model&                    model = plater.model();
    std::vector<ObjectInfo>   created;
    created.reserve(static_cast<std::size_t>(copies));

    const BoundingBoxf3 bb     = src->bounding_box_approx();
    const double        step_x = (bb.defined && bb.size().x() > 1.0) ? (bb.size().x() + 10.0) : 30.0;

    for (int i = 0; i < copies; ++i) {
        ModelObject* dup = model.add_object(*src);
        if (dup == nullptr)
            continue;
        dup->name = src->name + " (" + std::to_string(i + 1) + ")";
        for (ModelInstance* inst : dup->instances) {
            if (inst != nullptr) {
                Vec3d off = inst->get_offset();
                off.x() += step_x * (i + 1);
                inst->set_offset(off);
            }
        }
        dup->invalidate_bounding_box();
        const std::size_t new_idx = model.objects.size() - 1;
        if (list != nullptr)
            list->add_object_to_list(new_idx, /*call_selection_changed=*/true, /*notify_partplate=*/true, /*do_info_update=*/true);
        created.push_back(summarize_object(plater, new_idx, *dup, false));
    }

    refresh_plater_after_model_edit(plater);
    return created;
}

Outcome<ObjectInfo> transform_object(const ObjectTransformArgs& args)
{
    auto plater_out = require_plater();
    if (!plater_out)
        return plater_out.refusal();
    GUI::Plater& plater = *plater_out.value();

    auto obj_out = require_object(plater, args.index);
    if (!obj_out)
        return obj_out.refusal();
    ModelObject* obj = obj_out.value();

    if (obj->instances.empty())
        return Refusal{RefusalKind::Precondition, "no_instances", "Object has no instances to transform", {}, {}};

    const std::size_t inst_idx = args.instance_index.value_or(0);
    if (inst_idx >= obj->instances.size() || obj->instances[inst_idx] == nullptr) {
        return Refusal{RefusalKind::Precondition, "out_of_range", "instance_index out of range", {}, {}};
    }

    if (args.scale.has_value()) {
        for (double s : *args.scale) {
            if (!(s > 0.0))
                return Refusal{RefusalKind::Precondition, "invalid_arguments", "All scale factors must be > 0", {}, {}};
        }
    }
    if (args.size_mm.has_value()) {
        for (double s : *args.size_mm) {
            if (!(s > 0.0))
                return Refusal{RefusalKind::Precondition, "invalid_arguments", "All dimensions in size_mm must be > 0", {}, {}};
        }
    }

    GUI::Plater::TakeSnapshot snapshot(&plater, "Transform object");
    ModelInstance*            inst = obj->instances[inst_idx];

    if (args.position.has_value()) {
        inst->set_offset(Vec3d((*args.position)[0], (*args.position)[1], (*args.position)[2]));
    }
    if (args.translate.has_value()) {
        const Vec3d cur = inst->get_offset();
        inst->set_offset(cur + Vec3d((*args.translate)[0], (*args.translate)[1], (*args.translate)[2]));
    }
    if (args.rotate_deg.has_value()) {
        inst->set_rotation(Vec3d(deg_to_rad((*args.rotate_deg)[0]), deg_to_rad((*args.rotate_deg)[1]), deg_to_rad((*args.rotate_deg)[2])));
    }
    if (args.scale.has_value()) {
        inst->set_scaling_factor(Vec3d((*args.scale)[0], (*args.scale)[1], (*args.scale)[2]));
    }
    if (args.size_mm.has_value()) {
        const BoundingBoxf3 cur_bb = obj->instance_bounding_box(*inst, /*dont_translate=*/true);
        const Vec3d         cur_sz = cur_bb.size();
        const Vec3d         cur_sc = inst->get_scaling_factor();
        if (!(cur_sz.x() > 0.0 && cur_sz.y() > 0.0 && cur_sz.z() > 0.0))
            return Refusal{RefusalKind::Failed, "invalid_geometry", "Cannot resize object with zero bounding box extent", {}, {}};
        inst->set_scaling_factor(Vec3d(cur_sc.x() * ((*args.size_mm)[0] / cur_sz.x()),
                                       cur_sc.y() * ((*args.size_mm)[1] / cur_sz.y()),
                                       cur_sc.z() * ((*args.size_mm)[2] / cur_sz.z())));
    }

    obj->invalidate_bounding_box();
    if (args.center_on_bed) {
        const int p_idx = plate_for_object(plater, static_cast<int>(args.index));
        if (GUI::PartPlate* plate = plater.get_partplate_list().get_plate(p_idx >= 0 ? p_idx : 0)) {
            const Vec3d center = plate->get_build_volume().center();
            Vec3d       off    = inst->get_offset();
            off.x()            = center.x();
            off.y()            = center.y();
            inst->set_offset(off);
            obj->invalidate_bounding_box();
        }
    }
    if (args.drop_to_bed)
        obj->ensure_on_bed();

    plater.changed_objects({args.index});
    refresh_plater_after_model_edit(plater);
    return summarize_object(plater, args.index, *obj, false);
}

Outcome<ObjectInfo> mirror_object(std::size_t index, Axis axis)
{
    auto plater_out = require_plater();
    if (!plater_out)
        return plater_out.refusal();
    GUI::Plater& plater = *plater_out.value();

    auto obj_out = require_object(plater, index);
    if (!obj_out)
        return obj_out.refusal();

    if (!select_single_object_on_canvas(plater, index))
        return Refusal{RefusalKind::Precondition, "no_canvas", "3D canvas is not available", {}, {}};

    if (!plater.can_mirror())
        return Refusal{RefusalKind::Precondition, "cannot_mirror", "Selected object cannot be mirrored", {}, {}};

    plater.mirror(axis);
    refresh_plater_after_model_edit(plater);
    return summarize_object(plater, index, *obj_out.value(), false);
}

Outcome<std::size_t> auto_orient_objects(std::optional<std::size_t> index)
{
    auto plater_out = require_plater();
    if (!plater_out)
        return plater_out.refusal();
    GUI::Plater& plater = *plater_out.value();

    if (index.has_value()) {
        auto obj_out = require_object(plater, *index);
        if (!obj_out)
            return obj_out.refusal();
        if (!select_single_object_on_canvas(plater, *index))
            return Refusal{RefusalKind::Precondition, "no_canvas", "3D canvas is not available", {}, {}};
    } else if (plater.get_selection().is_empty()) {
        return Refusal{RefusalKind::Precondition, "no_selection", "Select at least one object or pass index", {}, {}};
    }

    const std::size_t count = plater.get_selection().get_content().size();
    plater.orient();
    refresh_plater_after_model_edit(plater);
    return count;
}

Outcome<std::size_t> split_object(std::size_t index, const std::string& mode)
{
    if (mode != "objects" && mode != "parts")
        return Refusal{RefusalKind::Precondition, "invalid_arguments", "mode must be 'objects' or 'parts'", {}, {}};

    auto plater_out = require_plater();
    if (!plater_out)
        return plater_out.refusal();
    GUI::Plater& plater = *plater_out.value();

    auto obj_out = require_object(plater, index);
    if (!obj_out)
        return obj_out.refusal();

    if (!select_single_object_on_canvas(plater, index))
        return Refusal{RefusalKind::Precondition, "no_canvas", "3D canvas is not available", {}, {}};

    const std::size_t before = plater.model().objects.size();
    if (mode == "objects") {
        if (!plater.can_split_to_objects())
            return Refusal{RefusalKind::Precondition, "cannot_split", "Object cannot be split into separate objects", {}, {}};
        plater.split_object();
    } else {
        if (!plater.can_split_to_volumes())
            return Refusal{RefusalKind::Precondition, "cannot_split", "Object cannot be split into parts", {}, {}};
        plater.split_volume();
    }

    refresh_plater_after_model_edit(plater);
    const std::size_t after = plater.model().objects.size();
    return after >= before ? (after - before + 1) : 1;
}

Outcome<ObjectInfo> set_object_printable(std::size_t index, bool printable, std::optional<std::size_t> instance_index)
{
    auto plater_out = require_plater();
    if (!plater_out)
        return plater_out.refusal();
    GUI::Plater& plater = *plater_out.value();

    auto obj_out = require_object(plater, index);
    if (!obj_out)
        return obj_out.refusal();
    ModelObject* obj = obj_out.value();

    GUI::Plater::TakeSnapshot snapshot(&plater, "Set object printable");
    if (instance_index.has_value()) {
        if (*instance_index >= obj->instances.size() || obj->instances[*instance_index] == nullptr)
            return Refusal{RefusalKind::Precondition, "out_of_range", "instance_index out of range", {}, {}};
        obj->instances[*instance_index]->printable = printable;
    } else {
        obj->printable = printable;
        for (ModelInstance* inst : obj->instances) {
            if (inst != nullptr)
                inst->printable = printable;
        }
    }

    plater.changed_objects({index});
    refresh_plater_after_model_edit(plater);
    return summarize_object(plater, index, *obj, false);
}

Outcome<ObjectInfo> set_object_instances(std::size_t index, std::size_t count)
{
    if (count < 1 || count > 64)
        return Refusal{RefusalKind::Precondition, "out_of_range", "count must be between 1 and 64", {}, {}};

    auto plater_out = require_plater();
    if (!plater_out)
        return plater_out.refusal();
    GUI::Plater& plater = *plater_out.value();

    auto obj_out = require_object(plater, index);
    if (!obj_out)
        return obj_out.refusal();
    ModelObject* obj = obj_out.value();

    GUI::Plater::TakeSnapshot snapshot(&plater, "Set instance count");
    const BoundingBoxf3       bb     = obj->bounding_box_approx();
    const double              step_x = (bb.defined && bb.size().x() > 1.0) ? (bb.size().x() + 8.0) : 25.0;

    while (obj->instances.size() < count) {
        ModelInstance* added = obj->instances.empty() ? obj->add_instance() : obj->add_instance(*obj->instances.front());
        if (added == nullptr)
            break;
        Vec3d off = added->get_offset();
        off.x() += step_x * static_cast<double>(obj->instances.size() - 1);
        added->set_offset(off);
    }
    while (obj->instances.size() > count && obj->instances.size() > 1) {
        obj->delete_instance(obj->instances.size() - 1);
    }

    obj->invalidate_bounding_box();
    plater.changed_objects({index});
    plater.get_partplate_list().update_plates();
    refresh_plater_after_model_edit(plater);
    return summarize_object(plater, index, *obj, false);
}

Outcome<ObjectInfo> set_object_filament(std::size_t index, int filament_slot, std::optional<std::size_t> part_index)
{
    if (filament_slot < 1 || filament_slot > static_cast<int>(MAXIMUM_EXTRUDER_NUMBER))
        return Refusal{RefusalKind::Precondition, "out_of_range", "filament_slot must be >= 1", {}, {}};

    auto plater_out = require_plater();
    if (!plater_out)
        return plater_out.refusal();
    GUI::Plater& plater = *plater_out.value();

    PresetBundle* bundle = GUI::wxGetApp().preset_bundle;
    if (bundle != nullptr && filament_slot > static_cast<int>(bundle->filament_presets.size())) {
        return Refusal{RefusalKind::Precondition, "slot_out_of_range",
                       "filament_slot %1% exceeds configured filament count (%2%)",
                       {std::to_string(filament_slot), std::to_string(bundle->filament_presets.size())},
                       {}};
    }

    auto obj_out = require_object(plater, index);
    if (!obj_out)
        return obj_out.refusal();
    ModelObject* obj = obj_out.value();

    GUI::Plater::TakeSnapshot snapshot(&plater, "Assign object filament");
    if (part_index.has_value()) {
        if (*part_index >= obj->volumes.size() || obj->volumes[*part_index] == nullptr)
            return Refusal{RefusalKind::Precondition, "out_of_range", "part_index out of range", {}, {}};
        obj->volumes[*part_index]->config.set_key_value("extruder", new ConfigOptionInt(filament_slot));
    } else {
        obj->config.set_key_value("extruder", new ConfigOptionInt(filament_slot));
    }

    plater.changed_objects({index});
    refresh_plater_after_model_edit(plater);
    if (GUI::wxGetApp().obj_list() != nullptr)
        GUI::wxGetApp().obj_list()->update_and_show_object_settings_item();
    return summarize_object(plater, index, *obj, part_index.has_value());
}

Outcome<std::size_t> set_object_height_ranges(std::size_t index, const std::vector<HeightRangeOverride>& ranges)
{
    if (!ranges.empty()) {
        if (auto ok = validate_height_ranges(ranges); !ok)
            return ok.refusal();
    }

    auto plater_out = require_plater();
    if (!plater_out)
        return plater_out.refusal();
    GUI::Plater& plater = *plater_out.value();

    auto obj_out = require_object(plater, index);
    if (!obj_out)
        return obj_out.refusal();
    ModelObject* obj = obj_out.value();

    t_layer_config_ranges built;
    try {
        for (const auto& r : ranges) {
            DynamicPrintConfig cfg;
            for (const auto& [k, v] : r.values) {
                if (Slic3r::print_config_def.get(k) == nullptr)
                    return Refusal{RefusalKind::Precondition, "unknown_key", "Unknown option key in height range: %1%", {k}, {}};
                cfg.set_deserialize_strict(k, v);
            }
            ModelConfig mc;
            mc.apply(cfg);
            built.emplace(t_layer_height_range{r.min_z, r.max_z}, std::move(mc));
        }
    } catch (const std::exception& ex) {
        return Refusal{RefusalKind::Precondition, "invalid_setting", ex.what(), {}, {}};
    }

    GUI::Plater::TakeSnapshot snapshot(&plater, "Set object height ranges");
    obj->layer_config_ranges = std::move(built);
    plater.changed_objects({index});
    refresh_plater_after_model_edit(plater);
    return obj->layer_config_ranges.size();
}

Outcome<ObjectFixResult> fix_object_mesh(std::size_t index)
{
    auto plater_out = require_plater();
    if (!plater_out)
        return plater_out.refusal();
    GUI::Plater& plater = *plater_out.value();

    auto obj_out = require_object(plater, index);
    if (!obj_out)
        return obj_out.refusal();
    ModelObject* obj = obj_out.value();

    GUI::Plater::TakeSnapshot snapshot(&plater, "Fix object mesh");
    ObjectFixResult           out;
    out.index = index;
    out.name  = obj->name;

    for (ModelVolume* vol : obj->volumes) {
        if (vol == nullptr)
            continue;
        indexed_triangle_set its_copy = vol->mesh().its;
        TriangleMesh         rebuilt(std::move(its_copy));
        const auto&          st = rebuilt.stats();
        out.manifold            = out.manifold && st.manifold();
        out.open_edges += st.open_edges;
        out.edges_fixed += st.repaired_errors.edges_fixed;
        out.degenerate_facets += st.repaired_errors.degenerate_facets;
        out.facets_removed += st.repaired_errors.facets_removed;
        out.facets_reversed += st.repaired_errors.facets_reversed;
        vol->set_mesh(std::move(rebuilt));
    }

    plater.changed_mesh(static_cast<int>(index));
    refresh_plater_after_model_edit(plater);
    return out;
}

Outcome<ObjectInfo> reload_object_from_disk(std::size_t index)
{
    auto plater_out = require_plater();
    if (!plater_out)
        return plater_out.refusal();
    GUI::Plater& plater = *plater_out.value();

    auto obj_out = require_object(plater, index);
    if (!obj_out)
        return obj_out.refusal();
    ModelObject* obj = obj_out.value();

    if (obj->input_file.empty()) {
        return Refusal{RefusalKind::Precondition, "no_input_file", "Object \"%1%\" has no backing input file on disk", {obj->name}, {}};
    }
    if (!select_single_object_on_canvas(plater, index))
        return Refusal{RefusalKind::Precondition, "no_canvas", "3D canvas is not available", {}, {}};
    if (!plater.can_reload_from_disk())
        return Refusal{RefusalKind::Precondition, "cannot_reload", "Object cannot be reloaded from disk", {}, {}};

    plater.reload_from_disk();
    refresh_plater_after_model_edit(plater);
    return summarize_object(plater, index, *obj, false);
}

namespace {

BoundingBoxf3 instance_world_bbox(const ModelObject& obj, std::size_t inst_idx)
{
    if (inst_idx < obj.instances.size() && obj.instances[inst_idx] != nullptr)
        return obj.instance_bounding_box(static_cast<int>(inst_idx));
    return obj.bounding_box_approx();
}

void drop_instance_to_bed(ModelObject& obj, std::size_t inst_idx)
{
    if (inst_idx >= obj.instances.size() || obj.instances[inst_idx] == nullptr)
        return;
    obj.invalidate_bounding_box();
    const BoundingBoxf3 bb = obj.instance_bounding_box(static_cast<int>(inst_idx));
    if (bb.defined && std::abs(bb.min.z()) > 1e-4) {
        Vec3d off = obj.instances[inst_idx]->get_offset();
        off.z() -= bb.min.z();
        obj.instances[inst_idx]->set_offset(off);
        obj.invalidate_bounding_box();
    }
}

bool parse_volume_type_name(const std::string& type_name, ModelVolumeType& out)
{
    const std::string low = lower_ascii_obj(type_name);
    if (low == "part" || low == "model" || low == "model_part") {
        out = ModelVolumeType::MODEL_PART;
        return true;
    }
    if (low == "negative" || low == "negative_part" || low == "negative_volume") {
        out = ModelVolumeType::NEGATIVE_VOLUME;
        return true;
    }
    if (low == "modifier" || low == "parameter_modifier") {
        out = ModelVolumeType::PARAMETER_MODIFIER;
        return true;
    }
    if (low == "support_enforcer") {
        out = ModelVolumeType::SUPPORT_ENFORCER;
        return true;
    }
    if (low == "support_blocker") {
        out = ModelVolumeType::SUPPORT_BLOCKER;
        return true;
    }
    return false;
}

const char* volume_type_label(ModelVolumeType t)
{
    switch (t) {
    case ModelVolumeType::MODEL_PART: return "part";
    case ModelVolumeType::NEGATIVE_VOLUME: return "negative";
    case ModelVolumeType::PARAMETER_MODIFIER: return "modifier";
    case ModelVolumeType::SUPPORT_ENFORCER: return "support_enforcer";
    case ModelVolumeType::SUPPORT_BLOCKER: return "support_blocker";
    default: return "other";
    }
}

} // namespace

Outcome<ObjectInfo> lay_object_on_face(std::size_t index, const std::array<double, 3>& normal, bool world_frame,
                                       std::optional<std::size_t> instance_index)
{
    Vec3d dir(normal[0], normal[1], normal[2]);
    if (dir.norm() < 1e-9)
        return Refusal{RefusalKind::Precondition, "invalid_arguments", "normal vector cannot be zero", {}, {}};
    dir.normalize();

    auto plater_out = require_plater();
    if (!plater_out)
        return plater_out.refusal();
    GUI::Plater& plater = *plater_out.value();

    auto obj_out = require_object(plater, index);
    if (!obj_out)
        return obj_out.refusal();
    ModelObject* obj = obj_out.value();
    if (obj->instances.empty())
        return Refusal{RefusalKind::Precondition, "no_instances", "Object has no instances", {}, {}};

    const std::size_t inst_idx = instance_index.value_or(0);
    if (inst_idx >= obj->instances.size() || obj->instances[inst_idx] == nullptr)
        return Refusal{RefusalKind::Precondition, "out_of_range", "instance_index out of range", {}, {}};

    ModelInstance*   inst      = obj->instances[inst_idx];
    const Matrix3d   cur_rot   = inst->get_transformation().get_rotation_matrix().matrix().block<3, 3>(0, 0);
    const Vec3d      world_dir = world_frame ? dir : (cur_rot * dir).normalized();
    const Vec3d      down(0.0, 0.0, -1.0);
    Matrix3d         delta_rot;
    if (world_dir.dot(down) < -0.999999) {
        delta_rot = Eigen::AngleAxisd(kPi, Vec3d::UnitX()).toRotationMatrix();
    } else {
        delta_rot = Eigen::Quaterniond::FromTwoVectors(world_dir, down).toRotationMatrix();
    }
    const Matrix3d final_rot = delta_rot * cur_rot;
    const Vec3d    euler_rad = Geometry::extract_euler_angles(Eigen::Matrix<double, 3, 3, Eigen::DontAlign>(final_rot));

    GUI::Plater::TakeSnapshot snapshot(&plater, "Lay object on face");
    inst->set_rotation(euler_rad);
    drop_instance_to_bed(*obj, inst_idx);
    plater.changed_objects({index});
    plater.get_partplate_list().update_plates();
    refresh_plater_after_model_edit(plater);
    return summarize_object(plater, index, *obj, false);
}

Outcome<ObjectMeasureResult> measure_object(std::size_t index, std::optional<std::size_t> other_index,
                                            const std::optional<std::array<double, 3>>& point_a,
                                            const std::optional<std::array<double, 3>>& point_b)
{
    auto plater_out = require_plater();
    if (!plater_out)
        return plater_out.refusal();
    GUI::Plater& plater = *plater_out.value();

    auto obj_out = require_object(plater, index);
    if (!obj_out)
        return obj_out.refusal();
    const ModelObject* obj = obj_out.value();

    const BoundingBoxf3 bb   = instance_world_bbox(*obj, 0);
    const Vec3d         sz   = bb.defined ? bb.size() : Vec3d::Zero();
    const Vec3d         ctr  = bb.defined ? bb.center() : Vec3d::Zero();
    TriangleMesh        mesh = obj->raw_mesh();
    double              vol_mm3 = mesh.volume();
    if (vol_mm3 < 0.0)
        vol_mm3 = -vol_mm3;
    if (!obj->instances.empty() && obj->instances.front() != nullptr) {
        const Vec3d sc = obj->instances.front()->get_scaling_factor();
        vol_mm3 *= std::abs(sc.x() * sc.y() * sc.z());
    }

    ObjectMeasureResult out;
    out.index          = index;
    out.name           = obj->name;
    out.bbox_min       = bb.defined ? std::array<double, 3>{bb.min.x(), bb.min.y(), bb.min.z()} : std::array<double, 3>{0.0, 0.0, 0.0};
    out.bbox_max       = bb.defined ? std::array<double, 3>{bb.max.x(), bb.max.y(), bb.max.z()} : std::array<double, 3>{0.0, 0.0, 0.0};
    out.bbox_size      = {sz.x(), sz.y(), sz.z()};
    out.center         = {ctr.x(), ctr.y(), ctr.z()};
    out.volume_cm3     = vol_mm3 / 1000.0;
    out.triangle_count = mesh.facets_count();

    if (point_a.has_value() && point_b.has_value()) {
        const Vec3d pa((*point_a)[0], (*point_a)[1], (*point_a)[2]);
        const Vec3d pb((*point_b)[0], (*point_b)[1], (*point_b)[2]);
        const Vec3d d = pb - pa;
        out.has_distance = true;
        out.delta        = {d.x(), d.y(), d.z()};
        out.distance_mm  = d.norm();
        out.bbox_gap_mm  = out.distance_mm;
    } else if (other_index.has_value()) {
        auto other_out = require_object(plater, *other_index);
        if (!other_out)
            return other_out.refusal();
        const BoundingBoxf3 obb = instance_world_bbox(*other_out.value(), 0);
        const Vec3d         octr = obb.defined ? obb.center() : Vec3d::Zero();
        const Vec3d         d    = octr - ctr;
        out.has_distance         = true;
        out.delta                = {d.x(), d.y(), d.z()};
        out.distance_mm          = d.norm();
        if (bb.defined && obb.defined) {
            const double gx = std::max({0.0, obb.min.x() - bb.max.x(), bb.min.x() - obb.max.x()});
            const double gy = std::max({0.0, obb.min.y() - bb.max.y(), bb.min.y() - obb.max.y()});
            const double gz = std::max({0.0, obb.min.z() - bb.max.z(), bb.min.z() - obb.max.z()});
            out.bbox_gap_mm = std::sqrt(gx * gx + gy * gy + gz * gz);
        }
    }
    return out;
}

Outcome<BrimEarsResult> set_object_brim_ears(std::size_t index, const std::vector<BrimEarSpec>& points, bool clear,
                                             bool enable_painted_brim)
{
    auto plater_out = require_plater();
    if (!plater_out)
        return plater_out.refusal();
    GUI::Plater& plater = *plater_out.value();

    auto obj_out = require_object(plater, index);
    if (!obj_out)
        return obj_out.refusal();
    ModelObject* obj = obj_out.value();

    for (const auto& pt : points) {
        if (pt.radius.has_value() && (*pt.radius < 0.1 || *pt.radius > 100.0))
            return Refusal{RefusalKind::Precondition, "out_of_range", "Brim ear radius must be between 0.1 and 100 mm", {}, {}};
    }

    GUI::Plater::TakeSnapshot snapshot(&plater, "Set brim ears");
    const Transform3d inv = (!obj->instances.empty() && obj->instances.front() != nullptr)
                              ? obj->instances.front()->get_matrix().inverse()
                              : Transform3d::Identity();

    if (clear) {
        obj->brim_points.clear();
    } else {
        obj->brim_points.clear();
        for (const auto& pt : points) {
            const Vec3d local = inv * Vec3d(pt.position[0], pt.position[1], 0.0);
            const float r     = static_cast<float>(pt.radius.value_or(5.0));
            obj->brim_points.emplace_back(local.cast<float>(), r);
        }
    }

    if (enable_painted_brim)
        obj->config.set_key_value("brim_type", new ConfigOptionEnum<BrimType>(btPainted));

    plater.changed_objects({index});
    refresh_plater_after_model_edit(plater);

    BrimEarsResult out;
    out.index = index;
    for (const BrimPoint& bp : obj->brim_points)
        out.ears.push_back({bp.pos.x(), bp.pos.y(), bp.pos.z(), bp.head_front_radius});

    if (const auto* opt = obj->config.option("brim_type")) {
        out.brim_type = opt->serialize();
    } else if (PresetBundle* bundle = GUI::wxGetApp().preset_bundle) {
        if (const auto* gopt = bundle->prints.get_edited_preset().config.option("brim_type")) {
            out.brim_type = gopt->serialize();
        }
    }
    out.takes_effect = (out.brim_type == "painted");
    return out;
}

Outcome<VariableLayerHeightResult> set_object_variable_layer_height(std::size_t index, const std::string& action, float quality,
                                                                    unsigned int radius, bool keep_min)
{
    const std::string low = lower_ascii_obj(action);
    if (low != "adaptive" && low != "smooth" && low != "reset")
        return Refusal{RefusalKind::Precondition, "invalid_arguments", "action must be 'adaptive', 'smooth', or 'reset'", {}, {}};

    auto plater_out = require_plater();
    if (!plater_out)
        return plater_out.refusal();
    GUI::Plater&  plater = *plater_out.value();
    PresetBundle* bundle = GUI::wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return Refusal{RefusalKind::Precondition, "no_preset_bundle", "Preset bundle is not available", {}, {}};

    auto obj_out = require_object(plater, index);
    if (!obj_out)
        return obj_out.refusal();
    ModelObject* obj = obj_out.value();

    GUI::Plater::TakeSnapshot snapshot(&plater, "Variable layer height");
    VariableLayerHeightResult out;
    out.index  = index;
    out.action = low;

    if (low == "reset") {
        obj->layer_height_profile.clear();
    } else {
        const BoundingBoxf3     bb = obj->bounding_box_approx();
        const float             h  = std::max(0.1f, static_cast<float>(bb.defined ? bb.size().z() : 10.0));
        const SlicingParameters sp = PrintObject::slicing_parameters(bundle->full_config(), *obj, h, Vec3d::Ones());
        std::vector<coordf_t>   profile;
        if (low == "adaptive") {
            profile = Slic3r::layer_height_profile_adaptive(sp, *obj, std::clamp(quality, 0.0f, 1.0f));
        } else {
            PrintObject::update_layer_height_profile(*obj, sp, profile);
            profile = Slic3r::smooth_height_profile(profile, sp, HeightProfileSmoothingParams(std::clamp(radius, 1u, 10u), keep_min));
        }
        obj->layer_height_profile.set(profile);
    }

    plater.changed_objects({index});
    refresh_plater_after_model_edit(plater);

    const std::vector<coordf_t> saved = obj->layer_height_profile.get();
    out.point_count                   = saved.size() / 2;
    if (saved.size() >= 2) {
        double min_h = std::numeric_limits<double>::max();
        double max_h = 0.0;
        for (std::size_t i = 1; i < saved.size(); i += 2) {
            min_h = std::min(min_h, saved[i]);
            max_h = std::max(max_h, saved[i]);
        }
        out.min_height = min_h;
        out.max_height = max_h;
    }
    return out;
}

Outcome<PartMutationResult> add_object_part(std::size_t index, const std::string& type_name, const std::string& shape,
                                            const std::optional<std::array<double, 3>>& size_mm, const std::string& file_path,
                                            const std::optional<std::array<double, 3>>& position, const std::string& name)
{
    ModelVolumeType vtype = ModelVolumeType::INVALID;
    if (!parse_volume_type_name(type_name, vtype)) {
        return Refusal{RefusalKind::Precondition, "invalid_arguments",
                       "type must be one of: part, negative, modifier, support_blocker, support_enforcer", {}, {}};
    }
    if (shape.empty() == file_path.empty())
        return Refusal{RefusalKind::Precondition, "invalid_arguments", "Specify exactly one of 'shape' or 'path'", {}, {}};

    auto plater_out = require_plater();
    if (!plater_out)
        return plater_out.refusal();
    GUI::Plater& plater = *plater_out.value();

    auto obj_out = require_object(plater, index);
    if (!obj_out)
        return obj_out.refusal();
    ModelObject* obj = obj_out.value();

    TriangleMesh mesh;
    std::string  default_name;
    if (!shape.empty()) {
        auto parsed_shape = parse_primitive_shape(shape);
        if (!parsed_shape)
            return parsed_shape.refusal();
        const std::array<double, 3> sz = size_mm.value_or(std::array<double, 3>{20.0, 20.0, 20.0});
        for (double d : sz) {
            if (!(d > 0.0))
                return Refusal{RefusalKind::Precondition, "invalid_arguments", "All dimensions in size must be > 0", {}, {}};
        }
        switch (parsed_shape.value()) {
        case PrimitiveShape::Cube:
            mesh         = make_cube(sz[0], sz[1], sz[2]);
            default_name = "Cube";
            break;
        case PrimitiveShape::Slab:
            mesh         = make_cube(sz[0], sz[1], sz[2]);
            default_name = "Slab";
            break;
        case PrimitiveShape::Cylinder:
            mesh         = make_cylinder(sz[0] * 0.5, sz[2]);
            default_name = "Cylinder";
            break;
        case PrimitiveShape::Sphere:
            mesh         = make_sphere(sz[0] * 0.5);
            default_name = "Sphere";
            break;
        }
    } else {
        boost::system::error_code ec;
#ifdef _WIN32
        const boost::filesystem::path fp(boost::nowide::widen(file_path));
#else
        const boost::filesystem::path fp(file_path);
#endif
        if (!boost::filesystem::exists(fp, ec))
            return Refusal{RefusalKind::Precondition, "file_not_found", "File not found: %1%", {file_path}, {}};
        try {
            Model loaded = Model::read_from_file(file_path, nullptr, nullptr, LoadStrategy::LoadModel);
            for (const ModelObject* mo : loaded.objects) {
                if (mo == nullptr)
                    continue;
                TriangleMesh m = mo->raw_mesh();
                if (!m.empty())
                    mesh.merge(m);
            }
            default_name = fp.stem().string();
        } catch (const std::exception& ex) {
            return Refusal{RefusalKind::Failed, "load_failed", "Failed to load mesh file: %1%", {ex.what()}, {}};
        }
        if (mesh.empty())
            return Refusal{RefusalKind::Failed, "empty_mesh", "Loaded file contains no geometry", {}, {}};
    }

    GUI::Plater::TakeSnapshot snapshot(&plater, "Add object part");
    ModelVolume*              vol = obj->add_volume(std::move(mesh), vtype, /*modify_to_center_geometry=*/true);
    if (vol == nullptr)
        return Refusal{RefusalKind::Failed, "add_failed", "Failed to add part to object", {}, {}};
    vol->name = name.empty() ? default_name : name;
    if (position.has_value()) {
        Vec3d local((*position)[0], (*position)[1], (*position)[2]);
        if (!obj->instances.empty() && obj->instances.front() != nullptr)
            local = obj->instances.front()->get_matrix().inverse() * local;
        vol->set_offset(local);
    }
    obj->sort_volumes(true);
    obj->invalidate_bounding_box();
    plater.changed_objects({index});
    refresh_plater_after_model_edit(plater);

    std::size_t part_idx = 0;
    for (std::size_t i = 0; i < obj->volumes.size(); ++i) {
        if (obj->volumes[i] == vol) {
            part_idx = i;
            break;
        }
    }

    PartMutationResult out;
    out.object_index   = index;
    out.part_index     = part_idx;
    out.volume_id      = vol->id().valid() ? std::to_string(vol->id().id) : std::string{};
    out.name           = vol->name;
    out.type           = volume_type_label(vol->type());
    out.part_count     = obj->volumes.size();
    out.triangle_count = vol->mesh().facets_count();
    return out;
}

Outcome<PartMutationResult> replace_object_part(std::size_t index, std::size_t part_index, const std::string& file_path)
{
    if (file_path.empty())
        return Refusal{RefusalKind::Precondition, "invalid_arguments", "path cannot be empty", {}, {}};

    auto plater_out = require_plater();
    if (!plater_out)
        return plater_out.refusal();
    GUI::Plater& plater = *plater_out.value();

    auto obj_out = require_object(plater, index);
    if (!obj_out)
        return obj_out.refusal();
    ModelObject* obj = obj_out.value();
    if (part_index >= obj->volumes.size() || obj->volumes[part_index] == nullptr)
        return Refusal{RefusalKind::Precondition, "out_of_range", "part index out of range", {}, {}};

    boost::system::error_code ec;
#ifdef _WIN32
    const boost::filesystem::path fp(boost::nowide::widen(file_path));
#else
    const boost::filesystem::path fp(file_path);
#endif
    if (!boost::filesystem::exists(fp, ec))
        return Refusal{RefusalKind::Precondition, "file_not_found", "File not found: %1%", {file_path}, {}};

    TriangleMesh mesh;
    try {
        Model loaded = Model::read_from_file(file_path, nullptr, nullptr, LoadStrategy::LoadModel);
        for (const ModelObject* mo : loaded.objects) {
            if (mo == nullptr)
                continue;
            TriangleMesh m = mo->raw_mesh();
            if (!m.empty())
                mesh.merge(m);
        }
    } catch (const std::exception& ex) {
        return Refusal{RefusalKind::Failed, "load_failed", "Failed to load replacement mesh: %1%", {ex.what()}, {}};
    }
    if (mesh.empty())
        return Refusal{RefusalKind::Failed, "empty_mesh", "Replacement mesh is empty", {}, {}};

    GUI::Plater::TakeSnapshot snapshot(&plater, "Replace part mesh");
    ModelVolume*              vol = obj->volumes[part_index];
    vol->set_mesh(std::move(mesh));
    vol->source.input_file = file_path;
    obj->invalidate_bounding_box();
    plater.changed_mesh(static_cast<int>(index));
    refresh_plater_after_model_edit(plater);

    PartMutationResult out;
    out.object_index   = index;
    out.part_index     = part_index;
    out.volume_id      = vol->id().valid() ? std::to_string(vol->id().id) : std::string{};
    out.name           = vol->name;
    out.type           = volume_type_label(vol->type());
    out.part_count     = obj->volumes.size();
    out.triangle_count = vol->mesh().facets_count();
    return out;
}

Outcome<ObjectInfo> assemble_objects(const std::vector<std::size_t>& indices, const std::string& name)
{
    std::set<std::size_t> uniq(indices.begin(), indices.end());
    if (uniq.size() < 2)
        return Refusal{RefusalKind::Precondition, "invalid_arguments", "Provide at least 2 distinct object indices to assemble", {}, {}};

    auto plater_out = require_plater();
    if (!plater_out)
        return plater_out.refusal();
    GUI::Plater&     plater = *plater_out.value();
    Model&           model  = plater.model();
    GUI::ObjectList* list   = GUI::wxGetApp().obj_list();

    for (std::size_t idx : uniq) {
        if (idx >= model.objects.size() || model.objects[idx] == nullptr)
            return Refusal{RefusalKind::Precondition, "out_of_range", "object index %1% out of range", {std::to_string(idx)}, {}};
        if (model.objects[idx]->is_cut())
            return Refusal{RefusalKind::Precondition, "cut_object", "Cannot assemble cut objects", {}, {}};
    }

    GUI::Plater::TakeSnapshot snapshot(&plater, "Assemble objects");
    ModelObject*              new_obj = model.add_object();
    new_obj->name                     = name.empty() ? std::string("Assembly") : name;
    new_obj->add_instance();

    for (std::size_t idx : uniq) {
        const ModelObject* src    = model.objects[idx];
        const Transform3d  inst_m = (!src->instances.empty() && src->instances.front() != nullptr)
                                        ? src->instances.front()->get_matrix()
                                        : Transform3d::Identity();
        for (const ModelVolume* v : src->volumes) {
            if (v == nullptr)
                continue;
            ModelVolume* nv = new_obj->add_volume(*v);
            nv->set_transformation(inst_m * nv->get_matrix());
            if (!nv->merged_group_id().valid())
                nv->set_merged_group_id(src->id());
            if (src->volumes.size() > 1)
                nv->config.assign_config(v->config);
            if (!nv->config.option("extruder")) {
                if (const ConfigOption* opt = src->config.option("extruder"))
                    nv->config.set_key_value("extruder", opt->clone());
            }
        }
        for (const auto& range : src->layer_config_ranges)
            new_obj->layer_config_ranges.emplace(range);
    }

    new_obj->sort_volumes(true);
    new_obj->ensure_on_bed();
    new_obj->center_around_origin();
    new_obj->translate_instances(-new_obj->origin_translation);
    new_obj->origin_translation = Vec3d::Zero();
    new_obj->invalidate_bounding_box();

    for (auto it = uniq.rbegin(); it != uniq.rend(); ++it)
        plater.delete_object_from_model(*it, /*refresh_immediately=*/false);

    const std::size_t new_idx = model.objects.size() - 1;
    if (list != nullptr)
        list->add_object_to_list(new_idx, /*call_selection_changed=*/true, /*notify_partplate=*/true, /*do_info_update=*/true);
    plater.changed_objects({new_idx});
    plater.get_partplate_list().update_plates();
    refresh_plater_after_model_edit(plater);
    return summarize_object(plater, new_idx, *new_obj, true);
}

Outcome<std::size_t> drop_objects(const std::vector<std::size_t>& indices, bool all_objects)
{
    auto plater_out = require_plater();
    if (!plater_out)
        return plater_out.refusal();
    GUI::Plater& plater = *plater_out.value();
    Model&       model  = plater.model();
    if (model.objects.empty())
        return std::size_t{0};

    std::vector<std::size_t> targets;
    if (all_objects) {
        for (std::size_t i = 0; i < model.objects.size(); ++i)
            targets.push_back(i);
    } else if (!indices.empty()) {
        targets = indices;
    } else {
        for (const auto& [obj_idx, _] : plater.get_selection().get_content()) {
            if (obj_idx >= 0)
                targets.push_back(static_cast<std::size_t>(obj_idx));
        }
    }
    if (targets.empty())
        return Refusal{RefusalKind::Precondition, "nothing_selected", "Specify object indices, all=true, or select objects first", {}, {}};

    for (std::size_t idx : targets) {
        if (idx >= model.objects.size() || model.objects[idx] == nullptr)
            return Refusal{RefusalKind::Precondition, "out_of_range", "object index %1% out of range", {std::to_string(idx)}, {}};
    }

    GUI::Plater::TakeSnapshot snapshot(&plater, "Drop to bed");
    std::size_t               moved = 0;
    for (std::size_t idx : targets) {
        ModelObject* obj = model.objects[idx];
        for (std::size_t inst_idx = 0; inst_idx < obj->instances.size(); ++inst_idx) {
            if (obj->instances[inst_idx] == nullptr)
                continue;
            obj->invalidate_bounding_box();
            const BoundingBoxf3 bb = obj->instance_bounding_box(static_cast<int>(inst_idx));
            if (bb.defined && std::abs(bb.min.z()) > 1e-4) {
                Vec3d off = obj->instances[inst_idx]->get_offset();
                off.z() -= bb.min.z();
                obj->instances[inst_idx]->set_offset(off);
                ++moved;
            }
        }
        obj->invalidate_bounding_box();
    }
    if (moved > 0) {
        plater.changed_objects(targets);
        plater.get_partplate_list().update_plates();
        refresh_plater_after_model_edit(plater);
    }
    return moved;
}

Outcome<ObjectInfo> scale_object_to_fit(std::size_t index, double margin_mm, std::optional<std::size_t> instance_index)
{
    if (margin_mm < 0.0)
        return Refusal{RefusalKind::Precondition, "invalid_arguments", "margin_mm must be >= 0", {}, {}};

    auto plater_out = require_plater();
    if (!plater_out)
        return plater_out.refusal();
    GUI::Plater& plater = *plater_out.value();

    auto obj_out = require_object(plater, index);
    if (!obj_out)
        return obj_out.refusal();
    ModelObject* obj = obj_out.value();
    if (obj->instances.empty())
        return Refusal{RefusalKind::Precondition, "no_instances", "Object has no instances", {}, {}};

    const std::size_t inst_idx = instance_index.value_or(0);
    if (inst_idx >= obj->instances.size() || obj->instances[inst_idx] == nullptr)
        return Refusal{RefusalKind::Precondition, "out_of_range", "instance_index out of range", {}, {}};

    const BoundingBoxf3 bed_bb = plater.build_volume().bounding_volume();
    const Vec3d         bed_sz = bed_bb.defined ? (bed_bb.size() - Vec3d(2.0 * margin_mm, 2.0 * margin_mm, margin_mm))
                                                : Vec3d(200.0, 200.0, 200.0);
    const BoundingBoxf3 obj_bb = obj->instance_bounding_box(static_cast<int>(inst_idx));
    if (!obj_bb.defined)
        return Refusal{RefusalKind::Failed, "invalid_geometry", "Object bounding box is undefined", {}, {}};

    const Vec3d cur_sz = obj_bb.size();
    if (!(cur_sz.x() > 0.0 && cur_sz.y() > 0.0 && cur_sz.z() > 0.0))
        return Refusal{RefusalKind::Failed, "invalid_geometry", "Object has zero bounding extent", {}, {}};

    const double sx    = std::max(1.0, bed_sz.x()) / cur_sz.x();
    const double sy    = std::max(1.0, bed_sz.y()) / cur_sz.y();
    const double sz_f  = std::max(1.0, bed_sz.z()) / cur_sz.z();
    const double ratio = std::min({sx, sy, sz_f});

    GUI::Plater::TakeSnapshot snapshot(&plater, "Scale to fit print volume");
    ModelInstance*            inst = obj->instances[inst_idx];
    inst->set_scaling_factor(inst->get_scaling_factor() * ratio);
    obj->invalidate_bounding_box();
    drop_instance_to_bed(*obj, inst_idx);

    plater.changed_objects({index});
    plater.get_partplate_list().update_plates();
    refresh_plater_after_model_edit(plater);
    return summarize_object(plater, index, *obj, false);
}

}}} // namespace Slic3r::GUI::Ops
