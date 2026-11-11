#include "host_fixture.hpp"

#include "slic3r/plugin/host/PluginHostData.hpp"

#include <memory>
#include <stdexcept>
#include <string>

#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"

namespace py = pybind11;

namespace {

struct HostFixture {
    Slic3r::Model model;
    Slic3r::Print print;
    Slic3r::ExtrusionPath path;
    Slic3r::ExtrusionLoop loop;
    Slic3r::ExtrusionMultiPath multi;
    Slic3r::ExtrusionEntityCollection collection;
    Slic3r::PrintObject* print_object = nullptr;
    Slic3r::Layer* layer = nullptr;
    Slic3r::Layer* upper = nullptr;
    Slic3r::PrintRegion* print_region = nullptr;
    bool built = false;
    bool failed = false;
    std::string failure;
};

void reset_layer(Slic3r::Layer* layer)
{
    layer->lslices.clear();
    layer->lslices_bboxes.clear();
    for (size_t index = 0; index < layer->region_count(); ++index) {
        Slic3r::LayerRegion* region = layer->get_region(static_cast<int>(index));
        region->slices.clear();
        region->fill_surfaces.clear();
    }
}

void build(HostFixture& fixture)
{
    const Slic3r::FullPrintConfig& defaults = Slic3r::FullPrintConfig::defaults();
    Slic3r::DynamicPrintConfig config;
    config.apply(static_cast<const Slic3r::PrintObjectConfig&>(defaults), true);
    config.apply(static_cast<const Slic3r::PrintRegionConfig&>(defaults), true);
    config.apply(static_cast<const Slic3r::PrintConfig&>(defaults), true);

    Slic3r::ModelObject* object = fixture.model.add_object("cube", "cube.stl", Slic3r::make_cube(20, 20, 20));
    Slic3r::ModelInstance* instance = object->add_instance();
    instance->set_offset(Slic3r::Vec3d(100, 100, 0));
    object->ensure_on_bed();
    fixture.print.set_status_silent();
    fixture.print.auto_assign_extruders(object);
    fixture.print.apply(fixture.model, config);
    if (fixture.print.objects_mutable().empty())
        throw std::runtime_error("Print::apply produced no object");
    if (fixture.print.print_regions_mutable().empty())
        throw std::runtime_error("Print::apply produced no region");

    fixture.print_object = fixture.print.objects_mutable().front();
    fixture.print_region = fixture.print.print_regions_mutable().front();
    fixture.layer = fixture.print_object->add_layer(0, 0.2, 0.2, 0.1);
    fixture.upper = fixture.print_object->add_layer(1, 0.2, 0.4, 0.3);
    fixture.layer->upper_layer = fixture.upper;
    fixture.upper->lower_layer = fixture.layer;
    fixture.layer->add_region(fixture.print_region);
    fixture.upper->add_region(fixture.print_region);
    fixture.print_object->add_support_layer(0, -1, 0.2, 0.2);

    fixture.path.set_extrusion_role(Slic3r::erExternalPerimeter);
    fixture.path.mm3_per_mm = 0.1;
    fixture.path.width = 0.4f;
    fixture.path.height = 0.2f;
    fixture.path.polyline.points = {
        Slic3r::Point(0, 0),
        Slic3r::Point(1000000, 0),
        Slic3r::Point(1000000, 1000000),
    };
    fixture.loop.paths.push_back(fixture.path);
    fixture.multi.paths.push_back(fixture.path);
    fixture.collection.append(fixture.path);
    fixture.collection.append(fixture.loop);
    fixture.collection.append(fixture.multi);
}

HostFixture& fixture()
{
    static HostFixture* stored = new HostFixture();
    if (stored->failed)
        throw std::runtime_error(stored->failure);
    if (stored->built)
        return *stored;
    try {
        build(*stored);
        stored->built = true;
    } catch (const std::exception& exception) {
        stored->failed = true;
        stored->failure = exception.what();
        throw;
    }
    return *stored;
}

} // namespace

void inject_host_fixture(py::dict& globals)
{
    HostFixture& current = fixture();
    reset_layer(current.layer);
    reset_layer(current.upper);

    Slic3r::ModelObject* object = current.model.objects.front();
    Slic3r::publish_model_fixture(globals, &current.model, object, object->volumes.front(), object->instances.front());
    Slic3r::publish_slicing_fixture(globals, &current.print, current.print_object, current.layer, current.upper,
                                    current.layer->get_region(0), current.print_region, &current.path, &current.loop,
                                    &current.multi, &current.collection);
}
