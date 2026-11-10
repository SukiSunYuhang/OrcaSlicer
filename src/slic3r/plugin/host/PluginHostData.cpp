#include "PluginHostData.hpp"

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/ExPolygon.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Polygon.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/Surface.hpp"
#include "libslic3r/SurfaceCollection.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "slic3r/plugin/PluginAuditManager.hpp"
#include "slic3r/plugin/PluginManager.hpp"

#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <cstdint>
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

py::tuple vec3_to_tuple(const Vec3d& value)
{
    return py::make_tuple(value.x(), value.y(), value.z());
}

Vec3d tuple_to_vec3(py::handle source, const char* what)
{
    if (!py::isinstance<py::sequence>(source) || py::isinstance<py::str>(source) || py::len(source) != 3)
        throw py::value_error(std::string(what) + " must be (x, y, z)");
    py::sequence xyz = source.cast<py::sequence>();
    return Vec3d(xyz[0].cast<double>(), xyz[1].cast<double>(), xyz[2].cast<double>());
}

void register_geometry(py::module_& host)
{
    // Millimetres. Returned by value from meshes and models, and constructible so a
    // headless script can build one without a loaded project.
    py::class_<BoundingBoxf3>(host, "BoundingBox")
        .def(py::init([](py::handle min_point, py::handle max_point) {
                 return BoundingBoxf3(tuple_to_vec3(min_point, "BoundingBox.min"),
                                      tuple_to_vec3(max_point, "BoundingBox.max"));
             }), py::arg("min"), py::arg("max"), "Example: (0, 0, 0), (2, 4, 6)")
        .def_property_readonly("defined", [](const BoundingBoxf3& box) { return box.defined; })
        .def_property_readonly("min", [](const BoundingBoxf3& box) { return vec3_to_tuple(box.min); })
        .def_property_readonly("max", [](const BoundingBoxf3& box) { return vec3_to_tuple(box.max); })
        .def_property_readonly("size", [](const BoundingBoxf3& box) { return vec3_to_tuple(box.size()); })
        .def_property_readonly("center", [](const BoundingBoxf3& box) { return vec3_to_tuple(box.center()); })
        .def_property_readonly("radius", [](const BoundingBoxf3& box) { return box.radius(); });

    py::class_<Point>(host, "Point")
        .def(py::init([](coord_t x, coord_t y) { return Point(x, y); }), py::arg("x"), py::arg("y"), "Example: 1, 2")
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
        .def(py::init([](const Polygon& contour, py::handle holes) {
                 ExPolygon expolygon;
                 expolygon.contour = contour;
                 expolygon.contour.make_counter_clockwise();
                 if (!holes.is_none()) {
                     if (!py::isinstance<py::sequence>(holes) || py::isinstance<py::str>(holes))
                         throw py::value_error("ExPolygon holes must be a sequence of Polygon");
                     for (py::handle hole : holes) {
                         Polygon ring = hole.cast<Polygon>();
                         ring.make_clockwise();
                         expolygon.holes.push_back(std::move(ring));
                     }
                 }
                 return expolygon;
             }), py::arg("contour"), py::arg("holes") = py::none())
        .def_property("contour",
                      [](ExPolygon& expolygon) -> Polygon& { return expolygon.contour; },
                      [](ExPolygon& expolygon, const Polygon& contour) { expolygon.contour = contour; },
                      py::return_value_policy::reference_internal)
        .def_property_readonly("holes", [](py::object self) {
            ExPolygon& expolygon = self.cast<ExPolygon&>();
            py::list out;
            for (Polygon& hole : expolygon.holes)
                out.append(py::cast(&hole, py::return_value_policy::reference_internal, self));
            return out;
        })
        .def("set_holes", [](ExPolygon& expolygon, py::handle holes) {
            if (!py::isinstance<py::sequence>(holes) || py::isinstance<py::str>(holes))
                throw py::value_error("set_holes expects a sequence of Polygon");
            Polygons rings;
            for (py::handle hole : holes) {
                Polygon ring = hole.cast<Polygon>();
                ring.make_clockwise();
                rings.push_back(std::move(ring));
            }
            expolygon.holes = std::move(rings);
        }, py::arg("holes"))
        .def("area", [](const ExPolygon& expolygon) { return expolygon.area(); })
        .def("is_valid", [](const ExPolygon& expolygon) { return expolygon.is_valid(); })
        .def("contains", [](const ExPolygon& expolygon, const Point& point) { return expolygon.contains(point); },
             py::arg("point"))
        .def("num_contours", [](const ExPolygon& expolygon) { return expolygon.num_contours(); })
        .def("translate", [](ExPolygon& expolygon, double x, double y) { expolygon.translate(x, y); },
             py::arg("x"), py::arg("y"))
        .def("rotate", [](ExPolygon& expolygon, double angle) { expolygon.rotate(angle); }, py::arg("angle"))
        .def("rotate", [](ExPolygon& expolygon, double angle, const Point& center) { expolygon.rotate(angle, center); },
             py::arg("angle"), py::arg("center"))
        .def("scale", [](ExPolygon& expolygon, double factor) { expolygon.scale(factor); }, py::arg("factor"))
        .def("douglas_peucker", [](ExPolygon& expolygon, double tolerance) { expolygon.douglas_peucker(tolerance); },
             py::arg("tolerance"))
        .def("simplify", [](const ExPolygon& expolygon, double tolerance) { return expolygon.simplify(tolerance); },
             py::arg("tolerance"))
        .def("offset", [](const ExPolygon& expolygon, coord_t delta) {
                 return offset_ex(expolygon, static_cast<float>(delta));
             }, py::arg("delta"))
        .def("union_ex", [](const ExPolygon& expolygon, const ExPolygon& other) {
                 return union_ex(ExPolygons{expolygon, other});
             }, py::arg("other"))
        .def("diff_ex", [](const ExPolygon& expolygon, const ExPolygon& other) {
                 return diff_ex(expolygon, other);
             }, py::arg("other"))
        .def("intersection_ex", [](const ExPolygon& expolygon, const ExPolygon& other) {
                 return intersection_ex(expolygon, other);
             }, py::arg("other"));

    // Lists, not numpy views: the embedded interpreter does not ship numpy.
    py::class_<TriangleMesh>(host, "TriangleMesh")
        .def(py::init([](py::handle vertices, py::handle faces) {
                 if (!py::isinstance<py::sequence>(vertices) || py::isinstance<py::str>(vertices))
                     throw py::value_error("vertices must be a sequence of (x, y, z)");
                 if (!py::isinstance<py::sequence>(faces) || py::isinstance<py::str>(faces))
                     throw py::value_error("faces must be a sequence of (i, j, k)");
                 std::vector<Vec3f> points;
                 for (py::handle item : vertices) {
                     const Vec3d point = tuple_to_vec3(item, "vertex");
                     points.emplace_back(static_cast<float>(point.x()), static_cast<float>(point.y()), static_cast<float>(point.z()));
                 }
                 std::vector<Vec3i32> indices;
                 for (py::handle item : faces) {
                     if (!py::isinstance<py::sequence>(item) || py::len(item) != 3)
                         throw py::value_error("each triangle must be (i, j, k)");
                     py::sequence triangle = item.cast<py::sequence>();
                     indices.emplace_back(triangle[0].cast<int32_t>(), triangle[1].cast<int32_t>(), triangle[2].cast<int32_t>());
                 }
                 return TriangleMesh(std::move(points), std::move(indices));
             }), py::arg("vertices"), py::arg("faces"),
             "Example: [(0, 0, 0), (1, 0, 0), (0, 1, 0)], [(0, 1, 2)]")
        .def("vertex_count", [](const TriangleMesh& mesh) { return mesh.its.vertices.size(); })
        .def("triangle_count", [](const TriangleMesh& mesh) { return mesh.its.indices.size(); })
        .def("facets_count", [](const TriangleMesh& mesh) { return mesh.facets_count(); })
        .def("is_empty", [](const TriangleMesh& mesh) { return mesh.empty(); })
        .def("vertices", [](const TriangleMesh& mesh) {
            py::list out;
            for (const stl_vertex& vertex : mesh.its.vertices)
                out.append(py::make_tuple(vertex.x(), vertex.y(), vertex.z()));
            return out;
        })
        .def("triangles", [](const TriangleMesh& mesh) {
            py::list out;
            for (const stl_triangle_vertex_indices& triangle : mesh.its.indices)
                out.append(py::make_tuple(triangle[0], triangle[1], triangle[2]));
            return out;
        })
        .def("face_normals", [](const TriangleMesh& mesh) {
            py::list out;
            for (const Vec3f& normal : its_face_normals(mesh.its))
                out.append(py::make_tuple(normal.x(), normal.y(), normal.z()));
            return out;
        })
        .def("vertex", [](const TriangleMesh& mesh, size_t index) {
            if (index >= mesh.its.vertices.size())
                throw py::index_error("vertex index out of range");
            const stl_vertex& vertex = mesh.its.vertices[index];
            return py::make_tuple(vertex.x(), vertex.y(), vertex.z());
        }, py::arg("index"))
        .def("triangle", [](const TriangleMesh& mesh, size_t index) {
            if (index >= mesh.its.indices.size())
                throw py::index_error("triangle index out of range");
            const stl_triangle_vertex_indices& triangle = mesh.its.indices[index];
            return py::make_tuple(triangle[0], triangle[1], triangle[2]);
        }, py::arg("index"))
        .def("volume", [](TriangleMesh& mesh) { return mesh.volume(); })
        .def("bounding_box", [](const TriangleMesh& mesh) { return mesh.bounding_box(); })
        .def("is_manifold", [](const TriangleMesh& mesh) { return mesh.stats().manifold(); });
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

    py::class_<Surface>(host, "Surface")
        .def(py::init<SurfaceType, const ExPolygon&>(), py::arg("surface_type"), py::arg("expolygon"))
        .def_readwrite("surface_type", &Surface::surface_type)
        .def_readwrite("expolygon", &Surface::expolygon)
        .def("area", [](const Surface& surface) { return surface.area(); })
        .def("is_top", [](const Surface& surface) { return surface.is_top(); })
        .def("is_bottom", [](const Surface& surface) { return surface.is_bottom(); })
        .def("is_bridge", [](const Surface& surface) { return surface.is_bridge(); })
        .def("is_internal", [](const Surface& surface) { return surface.is_internal(); })
        .def("is_external", [](const Surface& surface) { return surface.is_external(); })
        .def("is_solid", [](const Surface& surface) { return surface.is_solid(); });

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
