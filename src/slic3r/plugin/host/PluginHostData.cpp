#include "PluginHostData.hpp"
#include "PluginHostPresets.hpp"
#include "PluginHostTools.hpp"
#include "PluginHostUi.hpp"

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/ExPolygon.hpp"
#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Polygon.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Surface.hpp"
#include "libslic3r/SurfaceCollection.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "slic3r/plugin/PluginAuditManager.hpp"
#include "slic3r/plugin/PluginBindingUtils.hpp"
#include "slic3r/plugin/PluginManager.hpp"

#include <pybind11/numpy.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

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

template <class Config>
py::object config_value_or_none(const Config& config, const std::string& key)
{
    if (!config.has(key))
        return py::none();
    return py::cast(config.opt_serialize(key));
}

struct PreviewPath
{
    const ExtrusionPath* path;
    bool outer;
};

void collect_extrusion_paths(const ExtrusionEntity* entity, std::vector<PreviewPath>& out, int inset = -1)
{
    if (entity == nullptr)
        return;
    if (entity->inset_idx >= 0)
        inset = entity->inset_idx;
    if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(entity)) {
        for (const ExtrusionEntity* child : collection->entities)
            collect_extrusion_paths(child, out, inset);
    } else if (const auto* loop = dynamic_cast<const ExtrusionLoop*>(entity)) {
        for (const ExtrusionPath& path : loop->paths)
            collect_extrusion_paths(&path, out, inset);
    } else if (const auto* multi = dynamic_cast<const ExtrusionMultiPath*>(entity)) {
        for (const ExtrusionPath& path : multi->paths)
            collect_extrusion_paths(&path, out, inset);
    } else if (const auto* path = dynamic_cast<const ExtrusionPath*>(entity)) {
        out.push_back({path, inset == 0 || path->role() == erExternalPerimeter});
    }
}

py::list copy_path_view(const py::object& owner, const ExtrusionEntityCollection& collection, bool wall_labels = false)
{
    std::vector<PreviewPath> paths;
    collect_extrusion_paths(&collection, paths);
    py::list out;
    for (const PreviewPath& path : paths) {
        auto ref = py::cast(path.path, py::return_value_policy::reference_internal, owner);
        if (wall_labels)
            out.append(py::make_tuple(std::move(ref), path.outer));
        else
            out.append(std::move(ref));
    }
    return out;
}

// (N, 2) int64 array -> Polygon. A Point sequence is rejected: bulk edits go through the array.
Polygon parse_polygon(py::handle source, const char* who)
{
    try {
        py::module_::import("numpy");
    } catch (py::error_already_set& err) {
        if (err.matches(PyExc_ImportError))
            throw py::import_error("numpy is required to access geometry/mesh arrays; "
                                   "add dependencies = [\"numpy\"] to your plugin metadata");
        throw;
    }
    if (!py::isinstance<py::array>(source))
        throw py::value_error(std::string(who) + ": each contour/hole must be an (N,2) int64 ndarray");
    py::array array = py::reinterpret_borrow<py::array>(source);
    if (array.dtype().kind() != 'i' || array.itemsize() != static_cast<py::ssize_t>(sizeof(coord_t)))
        throw py::value_error(std::string(who) + ": polygon coordinates must be int64 (scaled coords)");
    if (array.ndim() != 2 || array.shape(1) != 2)
        throw py::value_error(std::string(who) + ": each polygon array must have shape (N,2)");
    if (array.shape(0) < 3)
        throw py::value_error(std::string(who) + ": a polygon needs at least 3 points");
    auto contiguous = py::array_t<coord_t, py::array::c_style | py::array::forcecast>::ensure(array);
    if (!contiguous)
        throw py::value_error(std::string(who) + ": could not read polygon as a contiguous int64 array");
    auto view = contiguous.unchecked<2>();
    Polygon polygon;
    polygon.points.reserve(static_cast<size_t>(contiguous.shape(0)));
    for (py::ssize_t i = 0; i < contiguous.shape(0); ++i)
        polygon.points.emplace_back(static_cast<coord_t>(view(i, 0)), static_cast<coord_t>(view(i, 1)));
    return polygon;
}

Polygon as_polygon(py::handle source, const char* who)
{
    if (py::isinstance<Polygon>(source))
        return source.cast<Polygon>();
    return parse_polygon(source, who);
}

void register_geometry(py::module_& host)
{
    // Millimetres. Returned by value from meshes and models. No constructor: a script
    // reads the box an object already has, matching the upstream host API.
    py::class_<BoundingBoxf3>(host, "BoundingBox")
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
                          [](Point& point, coord_t value) { point.y() = value; })
        .def("__add__", [](const Point& left, const Point& right) { return Point(left + right); }, py::is_operator())
        .def("__sub__", [](const Point& left, const Point& right) { return Point(left - right); }, py::is_operator())
        .def("__mul__", [](const Point& point, double factor) { return Point(point.x() * factor, point.y() * factor); },
             py::is_operator())
        .def("__repr__", [](const Point& point) {
            return "orca.host.Point(" + std::to_string(point.x()) + ", " + std::to_string(point.y()) + ")";
        });

    py::class_<Polygon>(host, "Polygon")
        .def(py::init<>())
        .def("size", [](const Polygon& polygon) { return polygon.size(); })
        .def("is_valid", [](const Polygon& polygon) { return polygon.is_valid(); })
        .def("is_counter_clockwise", [](const Polygon& polygon) { return polygon.is_counter_clockwise(); })
        .def("is_clockwise", [](const Polygon& polygon) { return polygon.is_clockwise(); })
        .def("make_counter_clockwise", [](Polygon& polygon) { return polygon.make_counter_clockwise(); })
        .def("make_clockwise", [](Polygon& polygon) { return polygon.make_clockwise(); })
        .def("area", [](const Polygon& polygon) { return polygon.area(); })
        .def("centroid", [](const Polygon& polygon) { return polygon.centroid(); })
        .def("contains", [](const Polygon& polygon, const Point& point) { return polygon.contains(point); },
             py::arg("point"))
        .def("translate", [](Polygon& polygon, double x, double y) { polygon.translate(x, y); },
             py::arg("x"), py::arg("y"))
        .def("rotate", [](Polygon& polygon, double angle) { polygon.rotate(angle); }, py::arg("angle"))
        .def("rotate", [](Polygon& polygon, double angle, const Point& center) { polygon.rotate(angle, center); },
             py::arg("angle"), py::arg("center"))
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
        .def("as_array", [](py::object self) {
            Polygon& polygon = self.cast<Polygon&>();
            return with_numpy([&] {
                return py::object(make_writable_rows<coord_t, 2>(
                    self, polygon.points.empty() ? nullptr : polygon.points.front().data(),
                    static_cast<py::ssize_t>(polygon.points.size())));
            });
        }, "Writable int64 (N, 2) view of the vertices in scaled coordinates. Requires numpy.")
        .def("set_points", [](Polygon& polygon, py::handle source) {
            polygon = parse_polygon(source, "Polygon.set_points");
        }, py::arg("points"),
           "Replace the vertices from an int64 (N, 2) array in scaled coordinates. Requires numpy.");

    py::class_<ExPolygon>(host, "ExPolygon")
        .def(py::init([](py::handle contour, py::handle holes) {
                 ExPolygon expolygon;
                 expolygon.contour = as_polygon(contour, "ExPolygon.contour");
                 expolygon.contour.make_counter_clockwise();
                 if (!holes.is_none()) {
                     if (!py::isinstance<py::sequence>(holes) || py::isinstance<py::str>(holes))
                         throw py::value_error("ExPolygon holes must be a sequence of Polygon or (N,2) int64 arrays");
                     for (py::handle hole : holes) {
                         Polygon ring = as_polygon(hole, "ExPolygon.hole");
                         ring.make_clockwise();
                         expolygon.holes.push_back(std::move(ring));
                     }
                 }
                 return expolygon;
             }), py::arg("contour"), py::arg("holes") = py::none())
        .def_property("contour",
                      [](ExPolygon& expolygon) -> Polygon& { return expolygon.contour; },
                      [](ExPolygon& expolygon, py::handle contour) {
                          expolygon.contour = as_polygon(contour, "ExPolygon.contour");
                      },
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
                throw py::value_error("set_holes expects a sequence of Polygon or (N,2) int64 arrays");
            Polygons rings;
            for (py::handle hole : holes) {
                Polygon ring = as_polygon(hole, "ExPolygon.set_holes");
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

    // No constructor. ModelVolume.mesh() hands out the volume's shared_ptr, so the
    // Python object pins that mesh if the volume later replaces it. Methods stay
    // const: the const_pointer_cast only satisfies this holder. vertices/triangles
    // are zero-copy views of this object, so the Eigen rows must be packed.
    static_assert(sizeof(stl_vertex) == 3 * sizeof(float), "stl_vertex must be a packed float[3]");
    static_assert(sizeof(stl_triangle_vertex_indices) == 3 * sizeof(std::int32_t),
                  "triangle index must be a packed int32[3]");
    py::class_<TriangleMesh, std::shared_ptr<TriangleMesh>>(host, "TriangleMesh")
        .def("vertex_count", [](const TriangleMesh& mesh) { return mesh.its.vertices.size(); })
        .def("triangle_count", [](const TriangleMesh& mesh) { return mesh.its.indices.size(); })
        .def("facets_count", [](const TriangleMesh& mesh) { return mesh.its.indices.size(); })
        .def("is_empty", [](const TriangleMesh& mesh) { return mesh.its.indices.empty(); })
        .def("vertices", [](py::object self) {
            const TriangleMesh& mesh = self.cast<const TriangleMesh&>();
            return with_numpy([&] {
                const std::vector<stl_vertex>& vertices = mesh.its.vertices;
                return py::object(make_readonly_rows<float, 3>(
                    self, vertices.empty() ? nullptr : vertices.front().data(),
                    static_cast<py::ssize_t>(vertices.size())));
            });
        }, "Read-only (N, 3) float32 view of vertex positions in millimetres. Requires numpy.")
        .def("triangles", [](py::object self) {
            const TriangleMesh& mesh = self.cast<const TriangleMesh&>();
            return with_numpy([&] {
                const std::vector<stl_triangle_vertex_indices>& indices = mesh.its.indices;
                return py::object(make_readonly_rows<std::int32_t, 3>(
                    self, indices.empty() ? nullptr : indices.front().data(),
                    static_cast<py::ssize_t>(indices.size())));
            });
        }, "Read-only (M, 3) int32 view of triangle vertex indices. Requires numpy.")
        .def("face_normals", [](const TriangleMesh& mesh) {
            return with_numpy([&] {
                std::vector<Vec3f> normals = its_face_normals(mesh.its);
                py::array_t<float> array({ static_cast<py::ssize_t>(normals.size()), py::ssize_t(3) });
                if (!normals.empty()) {
                    auto view = array.mutable_unchecked<2>();
                    for (size_t i = 0; i < normals.size(); ++i) {
                        view(i, 0) = normals[i].x();
                        view(i, 1) = normals[i].y();
                        view(i, 2) = normals[i].z();
                    }
                }
                return py::object(std::move(array));
            });
        }, "Per-triangle normals as an (M, 3) float32 array. Requires numpy.")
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
        .def("volume", [](const TriangleMesh& mesh) { return mesh.stats().volume; })
        .def("bounding_box", [](const TriangleMesh& mesh) {
            const TriangleMeshStats& stats = mesh.stats();
            if (stats.number_of_facets == 0)
                return BoundingBoxf3();
            return BoundingBoxf3(stats.min.cast<double>(), stats.max.cast<double>());
        })
        .def("is_manifold", [](const TriangleMesh& mesh) { return mesh.stats().manifold(); });
}

void register_slicing(py::module_& host)
{
    py::enum_<SurfaceType>(host, "SurfaceType")
        .value("stTop", stTop)
        .value("stBottom", stBottom)
        .value("stBottomBridge", stBottomBridge)
        .value("stInternalAfterExternalBridge", stInternalAfterExternalBridge)
        .value("stInternal", stInternal)
        .value("stInternalSolid", stInternalSolid)
        .value("stInternalBridge", stInternalBridge)
        .value("stSecondInternalBridge", stSecondInternalBridge)
        .value("stInternalVoid", stInternalVoid)
        .value("stPerimeter", stPerimeter)
        .value("stCount", stCount)
        .export_values();

    py::class_<Surface>(host, "Surface")
        .def(py::init([](SurfaceType type, const ExPolygon& expolygon) { return Surface(type, expolygon); }),
             py::arg("surface_type"), py::arg("expolygon"))
        .def(py::init([](SurfaceType type) { return Surface(type); }), py::arg("surface_type"))
        .def_readwrite("surface_type", &Surface::surface_type)
        .def_readwrite("expolygon", &Surface::expolygon)
        .def_readwrite("thickness", &Surface::thickness)
        .def_readwrite("bridge_angle", &Surface::bridge_angle)
        .def_readwrite("extra_perimeters", &Surface::extra_perimeters)
        .def("area", [](const Surface& surface) { return surface.area(); })
        .def("is_top", [](const Surface& surface) { return surface.is_top(); })
        .def("is_bottom", [](const Surface& surface) { return surface.is_bottom(); })
        .def("is_bridge", [](const Surface& surface) { return surface.is_bridge(); })
        .def("is_internal", [](const Surface& surface) { return surface.is_internal(); })
        .def("is_external", [](const Surface& surface) { return surface.is_external(); })
        .def("is_solid", [](const Surface& surface) { return surface.is_solid(); });

    py::class_<SurfaceCollection, std::unique_ptr<SurfaceCollection, py::nodelete>>(host, "SurfaceCollection")
        .def("clear", [](SurfaceCollection& collection) { collection.clear(); })
        .def("size", [](const SurfaceCollection& collection) { return collection.size(); })
        .def("empty", [](const SurfaceCollection& collection) { return collection.empty(); })
        .def("has", [](const SurfaceCollection& collection, SurfaceType type) { return collection.has(type); }, py::arg("surface_type"))
        .def("set_type", [](SurfaceCollection& collection, SurfaceType type) { collection.set_type(type); }, py::arg("surface_type"))
        .def("set", [](SurfaceCollection& collection, py::handle source, SurfaceType type) {
                 collection.set(expolygons_from_sequence(source), type);
             }, py::arg("expolygons"), py::arg("surface_type"),
             "Replace this collection. An empty sequence clears it. Valid while the slicing step that owns it is still running.")
        .def("set", [](SurfaceCollection& collection, const std::vector<Surface>& surfaces) { collection.set(surfaces); },
             py::arg("surfaces"), "Replace this collection with a list of Surface.")
        .def("append", [](SurfaceCollection& collection, py::handle source, SurfaceType type) {
                 collection.append(expolygons_from_sequence(source), type);
             }, py::arg("expolygons"), py::arg("surface_type"))
        .def("filter_by_type", [](py::object self, SurfaceType type) {
            SurfaceCollection& collection = self.cast<SurfaceCollection&>();
            py::list out;
            for (const Surface* surface : collection.filter_by_type(type))
                out.append(py::cast(surface, py::return_value_policy::reference_internal, self));
            return out;
        }, py::arg("surface_type"))
        .def_property_readonly("surfaces", [](py::object self) {
            SurfaceCollection& collection = self.cast<SurfaceCollection&>();
            py::list out;
            for (Surface& surface : collection.surfaces)
                out.append(py::cast(&surface, py::return_value_policy::reference_internal, self));
            return out;
        });

    py::class_<ExtrusionEntity, std::unique_ptr<ExtrusionEntity, py::nodelete>>(host, "ExtrusionEntity")
        .def_property_readonly("role", [](const ExtrusionEntity& entity) {
            return ExtrusionEntity::role_to_string(entity.role());
        }, "Extrusion role, for example Outer wall or Sparse infill.");

    py::class_<ExtrusionPath, ExtrusionEntity, std::unique_ptr<ExtrusionPath, py::nodelete>>(host, "ExtrusionPath")
        .def("points_xy", [](const ExtrusionPath& path, size_t limit) {
            const Points& points = path.polyline.points;
            if (points.size() > limit)
                throw py::value_error("Path exceeds the preview point budget");
            py::list out;
            for (const Point& point : points)
                out.append(py::make_tuple(point.x(), point.y()));
            return out;
        }, py::arg("limit") = 100000, "Copy XY vertices in scaled coordinates.")
        .def_property_readonly("is_ironing", [](const ExtrusionPath& path) { return path.role() == erIroning; })
        .def("points", [](const ExtrusionPath& path) {
            const Points& points = path.polyline.points;
            return with_numpy([&] {
                // Upstream stores a 3D polyline and returns a zero-copy (N, 3) view.
                // This tree's polyline is planar, so copy x, y and leave z at 0.
                py::array_t<coord_t> array({ static_cast<py::ssize_t>(points.size()), py::ssize_t(3) });
                auto view = array.mutable_unchecked<2>();
                for (py::ssize_t i = 0; i < view.shape(0); ++i) {
                    view(i, 0) = points[static_cast<size_t>(i)].x();
                    view(i, 1) = points[static_cast<size_t>(i)].y();
                    view(i, 2) = 0;
                }
                array.attr("setflags")(py::arg("write") = false);
                return py::object(std::move(array));
            });
        }, "Path vertices as a read-only int64 (N, 3) array in scaled coordinates. "
           "The third column is 0. Requires numpy.")
        .def_readonly("width", &ExtrusionPath::width)
        .def_readonly("height", &ExtrusionPath::height)
        .def_readonly("mm3_per_mm", &ExtrusionPath::mm3_per_mm);

    py::class_<ExtrusionLoop, ExtrusionEntity, std::unique_ptr<ExtrusionLoop, py::nodelete>>(host, "ExtrusionLoop")
        .def_property_readonly("paths", [](py::object self) {
            ExtrusionLoop& loop = self.cast<ExtrusionLoop&>();
            py::list out;
            for (ExtrusionPath& path : loop.paths)
                out.append(py::cast(&path, py::return_value_policy::reference_internal, self));
            return out;
        });

    py::class_<ExtrusionMultiPath, ExtrusionEntity, std::unique_ptr<ExtrusionMultiPath, py::nodelete>>(host, "ExtrusionMultiPath")
        .def_property_readonly("paths", [](py::object self) {
            ExtrusionMultiPath& multi = self.cast<ExtrusionMultiPath&>();
            py::list out;
            for (ExtrusionPath& path : multi.paths)
                out.append(py::cast(&path, py::return_value_policy::reference_internal, self));
            return out;
        });

    py::class_<ExtrusionEntityCollection, ExtrusionEntity, std::unique_ptr<ExtrusionEntityCollection, py::nodelete>>(host, "ExtrusionEntityCollection")
        .def("size", [](const ExtrusionEntityCollection& collection) { return collection.entities.size(); })
        .def_property_readonly("entities", [](py::object self) {
            ExtrusionEntityCollection& collection = self.cast<ExtrusionEntityCollection&>();
            py::list out;
            for (ExtrusionEntity* entity : collection.entities)
                out.append(py::cast(entity, py::return_value_policy::reference_internal, self));
            return out;
        })
        .def("flatten_paths", [](py::object self) {
            return copy_path_view(self, self.cast<const ExtrusionEntityCollection&>());
        }, "Every ExtrusionPath under this tree.")
        .def("flatten_wall_paths", [](py::object self) {
            return copy_path_view(self, self.cast<const ExtrusionEntityCollection&>(), true);
        }, "Every path paired with its outer-wall flag, including overhang segments.");

    py::class_<PrintRegion, std::unique_ptr<PrintRegion, py::nodelete>>(host, "PrintRegion")
        .def("config_keys", [](const PrintRegion& region) { return region.config().keys(); })
        .def("config_value", [](const PrintRegion& region, const std::string& key) {
            return config_value_or_none(region.config(), key);
        }, py::arg("key"));

    py::class_<LayerRegion, std::unique_ptr<LayerRegion, py::nodelete>>(host, "LayerRegion")
        .def_property_readonly("slices", [](py::object self) {
            LayerRegion& region = self.cast<LayerRegion&>();
            return py::cast(&region.slices, py::return_value_policy::reference_internal, self);
        }, "Live slice surfaces. Direct changes do not refresh derived geometry. "
           "Use Layer.inset_slice_region for supported posSlice edits.")
        .def_property_readonly("fill_surfaces", [](py::object self) {
            LayerRegion& region = self.cast<LayerRegion&>();
            return py::cast(&region.fill_surfaces, py::return_value_policy::reference_internal, self);
        }, "Writable at posPrepareInfill. infill() reads this next.")
        .def_property_readonly("perimeters", [](py::object self) {
            LayerRegion& region = self.cast<LayerRegion&>();
            return py::cast(&region.perimeters, py::return_value_policy::reference_internal, self);
        })
        .def_property_readonly("thin_fills", [](py::object self) {
            LayerRegion& region = self.cast<LayerRegion&>();
            return py::cast(&region.thin_fills, py::return_value_policy::reference_internal, self);
        }, "Narrow-gap paths prepared by the wall generator.")
        .def_property_readonly("fills", [](py::object self) {
            LayerRegion& region = self.cast<LayerRegion&>();
            return py::cast(&region.fills, py::return_value_policy::reference_internal, self);
        })
        .def("layer", [](py::object self) {
            LayerRegion& region = self.cast<LayerRegion&>();
            return py::cast(region.layer(), py::return_value_policy::reference_internal, self);
        })
        .def("region", [](py::object self) {
            LayerRegion& region = self.cast<LayerRegion&>();
            return py::cast(const_cast<PrintRegion*>(&region.region()), py::return_value_policy::reference_internal, self);
        })
        .def("config_value", [](const LayerRegion& region, const std::string& key) {
            return config_value_or_none(region.region().config(), key);
        }, py::arg("key"));

    py::class_<Layer, std::unique_ptr<Layer, py::nodelete>>(host, "Layer")
        .def_property_readonly("id", [](const Layer& layer) { return layer.id(); }, "Layer index within its object, starting at 0.")
        .def_property_readonly("print_z", [](const Layer& layer) { return layer.print_z; }, "Print height, in millimetres.")
        .def_property_readonly("height", [](const Layer& layer) { return layer.height; }, "Layer thickness, in millimetres.")
        .def_property_readonly("slice_z", [](const Layer& layer) { return layer.slice_z; }, "Z used to slice this layer, in millimetres.")
        .def_property_readonly("island_count", [](const Layer& layer) { return layer.lslices.size(); }, "Islands written by the last make_slices.")
        .def_property_readonly("upper_layer", [](py::object self) -> py::object {
            Layer& layer = self.cast<Layer&>();
            if (layer.upper_layer == nullptr)
                return py::none();
            return py::cast(layer.upper_layer, py::return_value_policy::reference_internal, self);
        })
        .def_property_readonly("lower_layer", [](py::object self) -> py::object {
            Layer& layer = self.cast<Layer&>();
            if (layer.lower_layer == nullptr)
                return py::none();
            return py::cast(layer.lower_layer, py::return_value_policy::reference_internal, self);
        })
        .def("regions", [](py::object self) {
            Layer& layer = self.cast<Layer&>();
            py::list out;
            for (size_t i = 0; i < layer.region_count(); ++i)
                out.append(py::cast(layer.get_region(static_cast<int>(i)), py::return_value_policy::reference_internal, self));
            return out;
        })
        .def("lslices", [](py::object self) {
            Layer& layer = self.cast<Layer&>();
            py::list out;
            for (ExPolygon& island : layer.lslices)
                out.append(py::cast(&island, py::return_value_policy::reference_internal, self));
            return out;
        })
        .def("make_slices", [](Layer& layer) {
            layer.make_slices();
            layer.lslices_bboxes.clear();
            layer.lslices_bboxes.reserve(layer.lslices.size());
            for (const ExPolygon& island : layer.lslices)
                layer.lslices_bboxes.emplace_back(get_extents(island));
        }, "Rebuild this layer's islands from its region slices.")
        .def("slice_inset_unavailable_reason", [](const Layer& layer) -> py::object {
            if (const char* reason = layer.slice_inset_unavailable_reason())
                return py::str(reason);
            return py::none();
        }, "Return None if this model layer can be inset in the current posSlice callback, or a reason why it cannot.")
        .def("inset_slice_region", &Layer::inset_slice_region, py::arg("region_index"), py::arg("distance_mm"),
             "Inset a single-region slice in posSlice and update its raw slices, islands and bounding boxes.")
        .def("overhangs_for_lift", [](const Layer& layer) {
            return layer.loverhangs;
        }, "Copy regions detected for auto-lift.")
        .def("curl_lines", [](const Layer& layer, size_t limit) {
            if (layer.curled_lines.size() > limit)
                throw py::value_error("Curl estimates exceed the preview line budget");
            py::list out;
            for (const CurledLine& line : layer.curled_lines)
                out.append(py::make_tuple(line.a.x(), line.a.y(), line.b.x(), line.b.y(), line.curled_height));
            return out;
        }, py::arg("limit") = 100000)
        .def("support_paths", [](py::object self) -> py::object {
            const auto* layer = dynamic_cast<const SupportLayer*>(&self.cast<const Layer&>());
            return layer == nullptr ? py::none() : py::cast(&layer->support_fills, py::return_value_policy::reference_internal, self);
        }, "Generated support paths, or None on a model layer.");

    py::class_<PrintObject, std::unique_ptr<PrintObject, py::nodelete>>(host, "PrintObject")
        .def("id", [](const PrintObject& object) { return object.id().id; })
        .def("layers", [](py::object self) {
            PrintObject& object = self.cast<PrintObject&>();
            py::list out;
            for (Layer* layer : object.layers())
                out.append(py::cast(layer, py::return_value_policy::reference_internal, self));
            return out;
        })
        .def("support_layers", [](py::object self) {
            PrintObject& object = self.cast<PrintObject&>();
            py::list out;
            for (SupportLayer* layer : object.support_layers())
                out.append(py::cast(static_cast<Layer*>(layer), py::return_value_policy::reference_internal, self));
            return out;
        })
        .def("object_skirt", &PrintObject::object_skirt, py::return_value_policy::reference_internal)
        .def("model_object", [](py::object self) -> py::object {
            PrintObject& object = self.cast<PrintObject&>();
            if (object.model_object() == nullptr)
                return py::none();
            return py::cast(object.model_object(), py::return_value_policy::reference_internal, self);
        })
        .def("bounding_box", [](const PrintObject& object) {
            const BoundingBox box = object.bounding_box();
            return py::make_tuple(box.min.x(), box.min.y(), box.max.x(), box.max.y());
        }, "XY bounding box in scaled coordinates, (min_x, min_y, max_x, max_y).")
        .def("trafo", [](const PrintObject& object) { return mat4_to_numpy(object.trafo()); },
             "Object-to-print 4x4 float64 matrix. Requires numpy.")
        .def("trafo_values", [](const PrintObject& object) {
            std::array<std::array<double, 4>, 4> rows;
            const auto& matrix = object.trafo().matrix();
            for (size_t row = 0; row < rows.size(); ++row)
                for (size_t column = 0; column < rows[row].size(); ++column)
                    rows[row][column] = matrix(row, column);
            return rows;
        }, "Object-to-print matrix as four rows of four floats.")
        .def("config_keys", [](const PrintObject& object) { return object.config().keys(); })
        .def("config_value", [](const PrintObject& object, const std::string& key) {
            return config_value_or_none(object.config(), key);
        }, py::arg("key"));

    py::class_<Print, std::unique_ptr<Print, py::nodelete>>(host, "Print")
        .def("skirt_preview", &Print::skirt, py::return_value_policy::reference_internal, "Combined skirt in plate coordinates.")
        .def("brim_preview", [](py::object self) {
            py::list out;
            for (const auto& entry : self.cast<Print&>().get_brimMap())
                out.append(py::cast(&entry.second, py::return_value_policy::reference_internal, self));
            return out;
        }, "Object brim collections in plate coordinates.")
        .def("wipe_tower_preview", [](const Print& print, double z, size_t limit) {
            py::list rows;
            const WipeTowerData& tower = print.wipe_tower_data();
            for (const auto& layer : tower.tool_changes)
                for (const WipeTower::ToolChangeResult& change : layer) {
                    if (std::abs(change.print_z - z) > 1e-4)
                        continue;
                    for (size_t i = 1; i < change.extrusions.size(); ++i) {
                        const auto& end = change.extrusions[i];
                        if (end.width <= 0)
                            continue;
                        if (rows.size() >= limit)
                            throw py::value_error("Wipe tower exceeds the preview line budget");
                        const auto& start = change.extrusions[i - 1];
                        rows.append(py::make_tuple(start.pos.x(), start.pos.y(), end.pos.x(), end.pos.y(), end.width, end.tool));
                    }
                }
            return rows;
        }, py::arg("z"), py::arg("limit") = 100000, "Copy planned tool-change extrusions in tower coordinates.")
        .def("objects", [](py::object self) {
            Print& print = self.cast<Print&>();
            py::list out;
            for (PrintObject* object : print.objects_mutable())
                out.append(py::cast(object, py::return_value_policy::reference_internal, self));
            return out;
        })
        .def("model", [](py::object self) {
            Print& print = self.cast<Print&>();
            return py::cast(const_cast<Model*>(&print.model()), py::return_value_policy::reference_internal, self);
        }, "The Print's own model copy. Inside a slicing hook, use this rather than orca.host.model().")
        .def("canceled", [](const Print& print) { return print.canceled(); })
        .def("config_keys", [](const Print& print) { return print.full_print_config().keys(); })
        .def("config_value", [](const Print& print, const std::string& key) {
            return config_value_or_none(print.full_print_config(), key);
        }, py::arg("key"));
}

} // namespace

void register_host_scene(py::module_& host);

void register_host_data(py::module_& host)
{
    register_geometry(host);
    register_slicing(host);
    register_host_scene(host);
    register_preset_updates(host);

    auto plugin_host = host.def_submodule("plugin", "Plugin host API");
    plugin_host.def("storage", []() -> std::string {
        const std::string plugin_key = PluginAuditManager::instance().current_plugin();
        if (plugin_key.empty())
            throw std::runtime_error("plugin.storage() must be called from a plugin callback");
        return PluginManager::instance().get_storage_dir(plugin_key);
    }, "Return the storage directory of the plugin making this call.");

    register_host_ui(host);
    register_host_tools(host);
}

template <class T>
py::object hold_published(T* value)
{
    if (value == nullptr)
        return py::none();
    return py::cast(std::unique_ptr<T, py::nodelete>(value));
}

void publish_slicing_fixture(py::dict& globals, Print* print, PrintObject* print_object, Layer* layer, Layer* upper,
                             LayerRegion* region, PrintRegion* print_region, ExtrusionPath* path, ExtrusionLoop* loop,
                             ExtrusionMultiPath* multi, ExtrusionEntityCollection* collection)
{
    globals["fixture_print"] = hold_published(print);
    globals["fixture_print_object"] = hold_published(print_object);
    globals["fixture_layer"] = hold_published(layer);
    globals["fixture_upper_layer"] = hold_published(upper);
    globals["fixture_region"] = hold_published(region);
    globals["fixture_print_region"] = hold_published(print_region);
    globals["fixture_path"] = hold_published(path);
    globals["fixture_loop"] = hold_published(loop);
    globals["fixture_multipath"] = hold_published(multi);
    globals["fixture_collection"] = hold_published(collection);
}

} // namespace Slic3r
