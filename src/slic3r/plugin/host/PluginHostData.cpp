#include "PluginHostData.hpp"

#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/ExPolygon.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Polygon.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/Surface.hpp"
#include "libslic3r/SurfaceCollection.hpp"
#include "slic3r/plugin/PluginAuditManager.hpp"
#include "slic3r/plugin/PluginManager.hpp"

#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <stdexcept>
#include <string>

namespace py = pybind11;

namespace Slic3r {
namespace {

py::list polygons_to_list(const Polygons& polygons)
{
    py::list out;
    for (const Polygon& polygon : polygons)
        out.append(py::cast(polygon));
    return out;
}

ExPolygons expolygons_from_sequence(py::handle source)
{
    if (!py::isinstance<py::sequence>(source) || py::isinstance<py::str>(source))
        throw py::value_error("expected a sequence of ExPolygon");
    ExPolygons expolygons;
    for (py::handle item : source)
        expolygons.push_back(item.cast<ExPolygon>());
    return expolygons;
}

void register_geometry(py::module_& host)
{
    py::class_<Point>(host, "Point")
        .def(py::init([](coord_t x, coord_t y) { return Point(x, y); }), py::arg("x"), py::arg("y"))
        .def_property("x", [](const Point& point) { return point.x(); },
                          [](Point& point, coord_t value) { point.x() = value; })
        .def_property("y", [](const Point& point) { return point.y(); },
                          [](Point& point, coord_t value) { point.y() = value; });

    py::class_<Polygon>(host, "Polygon")
        .def(py::init<>())
        .def("size", [](const Polygon& polygon) { return polygon.size(); })
        .def("is_valid", [](const Polygon& polygon) { return polygon.is_valid(); })
        .def("is_counter_clockwise", [](const Polygon& polygon) { return polygon.is_counter_clockwise(); })
        .def("is_clockwise", [](const Polygon& polygon) { return polygon.is_clockwise(); })
        .def("make_counter_clockwise", [](Polygon& polygon) { return polygon.make_counter_clockwise(); })
        .def("make_clockwise", [](Polygon& polygon) { return polygon.make_clockwise(); })
        .def("area", [](const Polygon& polygon) { return polygon.area(); })
        .def("length", [](const Polygon& polygon) { return polygon.length(); })
        .def("centroid", [](const Polygon& polygon) { return polygon.centroid(); })
        .def("contains", [](const Polygon& polygon, const Point& point) { return polygon.contains(point); },
             py::arg("point"))
        .def("translate", [](Polygon& polygon, double x, double y) { polygon.translate(x, y); },
             py::arg("x"), py::arg("y"))
        .def("rotate", [](Polygon& polygon, double angle) { polygon.rotate(angle); }, py::arg("angle"))
        .def("rotate", [](Polygon& polygon, double angle, const Point& center) { polygon.rotate(angle, center); },
             py::arg("angle"), py::arg("center"))
        .def("scale", [](Polygon& polygon, double factor) { polygon.scale(factor); }, py::arg("factor"))
        .def("reverse", [](Polygon& polygon) { polygon.reverse(); })
        .def("douglas_peucker", [](Polygon& polygon, double tolerance) { polygon.douglas_peucker(tolerance); },
             py::arg("tolerance"))
        .def("simplify", [](const Polygon& polygon, double tolerance) {
                 return polygons_to_list(polygon.simplify(tolerance));
             }, py::arg("tolerance"))
        .def("offset", [](const Polygon& polygon, coord_t delta) {
                 return polygons_to_list(offset(polygon, static_cast<float>(delta)));
             }, py::arg("delta"))
        .def_property_readonly("points", [](py::object self) {
            Polygon& polygon = self.cast<Polygon&>();
            py::list out;
            for (Point& point : polygon.points)
                out.append(py::cast(&point, py::return_value_policy::reference_internal, self));
            return out;
        })
        .def("append", [](Polygon& polygon, const Point& point) { polygon.append(point); }, py::arg("point"))
        .def("set_points", [](Polygon& polygon, py::handle source) {
            if (!py::isinstance<py::sequence>(source) || py::isinstance<py::str>(source))
                throw py::value_error("set_points expects a sequence of Point");
            Points points;
            for (py::handle item : source)
                points.push_back(item.cast<Point>());
            if (points.size() < 3)
                throw py::value_error("set_points needs at least 3 points");
            polygon.points = std::move(points);
        }, py::arg("points"));

    py::class_<ExPolygon>(host, "ExPolygon")
        .def(py::init<>())
        .def(py::init<const Polygon&>(), py::arg("contour"))
        .def_readwrite("contour", &ExPolygon::contour)
        .def_readwrite("holes", &ExPolygon::holes);
}

void register_slicing(py::module_& host)
{
    py::enum_<SurfaceType>(host, "SurfaceType")
        .value("stTop", stTop)
        .value("stBottom", stBottom)
        .value("stBottomBridge", stBottomBridge)
        .value("stInternal", stInternal)
        .value("stInternalSolid", stInternalSolid)
        .value("stInternalBridge", stInternalBridge)
        .value("stPerimeter", stPerimeter)
        .export_values();

    py::class_<Surface, std::unique_ptr<Surface, py::nodelete>>(host, "Surface")
        .def_readwrite("surface_type", &Surface::surface_type)
        .def_readwrite("expolygon", &Surface::expolygon);

    py::class_<SurfaceCollection, std::unique_ptr<SurfaceCollection, py::nodelete>>(host, "SurfaceCollection")
        .def("clear", [](SurfaceCollection& collection) { collection.clear(); })
        .def("set", [](SurfaceCollection& collection, py::handle source, SurfaceType type) {
                 collection.set(expolygons_from_sequence(source), type);
             }, py::arg("expolygons"), py::arg("surface_type"),
             "Replace this collection. An empty sequence clears it. Valid while the slicing step that owns it is still running.")
        .def_property_readonly("surfaces", [](py::object self) {
            SurfaceCollection& collection = self.cast<SurfaceCollection&>();
            py::list out;
            for (Surface& surface : collection.surfaces)
                out.append(py::cast(&surface, py::return_value_policy::reference_internal, self));
            return out;
        });

    py::class_<LayerRegion, std::unique_ptr<LayerRegion, py::nodelete>>(host, "LayerRegion")
        .def_property_readonly("slices", [](py::object self) {
            LayerRegion& region = self.cast<LayerRegion&>();
            return py::cast(&region.slices, py::return_value_policy::reference_internal, self);
        }, "Writable slice surfaces. The following perimeter and infill steps read this.")
        .def_property_readonly("fill_surfaces", [](py::object self) {
            LayerRegion& region = self.cast<LayerRegion&>();
            return py::cast(&region.fill_surfaces, py::return_value_policy::reference_internal, self);
        }, "Writable at posPrepareInfill. infill() reads this next.");

    py::class_<Layer, std::unique_ptr<Layer, py::nodelete>>(host, "Layer")
        .def("regions", [](py::object self) {
            Layer& layer = self.cast<Layer&>();
            py::list out;
            for (size_t i = 0; i < layer.region_count(); ++i)
                out.append(py::cast(layer.get_region(static_cast<int>(i)), py::return_value_policy::reference_internal, self));
            return out;
        })
        .def("make_slices", [](Layer& layer) { layer.make_slices(); },
             "Rebuild this layer's islands from its region slices.");

    py::class_<PrintObject, std::unique_ptr<PrintObject, py::nodelete>>(host, "PrintObject")
        .def("layers", [](py::object self) {
            PrintObject& object = self.cast<PrintObject&>();
            py::list out;
            for (Layer* layer : object.layers())
                out.append(py::cast(layer, py::return_value_policy::reference_internal, self));
            return out;
        });

    py::class_<Print, std::unique_ptr<Print, py::nodelete>>(host, "Print")
        .def("objects", [](py::object self) {
            Print& print = self.cast<Print&>();
            py::list out;
            for (PrintObject* object : print.objects_mutable())
                out.append(py::cast(object, py::return_value_policy::reference_internal, self));
            return out;
        });
}

} // namespace

void register_host_data(py::module_& host)
{
    register_geometry(host);
    register_slicing(host);

    auto plugin_host = host.def_submodule("plugin", "Plugin host API");
    plugin_host.def("storage", []() -> std::string {
        const std::string plugin_key = PluginAuditManager::instance().current_plugin();
        if (plugin_key.empty())
            throw std::runtime_error("plugin.storage() must be called from a plugin callback");
        return PluginManager::instance().get_storage_dir(plugin_key);
    }, "Return the storage directory of the plugin making this call.");
}

} // namespace Slic3r
