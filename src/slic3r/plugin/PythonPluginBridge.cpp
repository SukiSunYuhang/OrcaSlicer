#include <pybind11/embed.h>
#include <pybind11/pybind11.h>

#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/Polygon.hpp"

namespace py = pybind11;

static py::list polygons_to_list(const Slic3r::Polygons& polygons)
{
    py::list out;
    for (const Slic3r::Polygon& polygon : polygons)
        out.append(py::cast(polygon));
    return out;
}

static void register_geometry(py::module_& host)
{
    py::class_<Slic3r::Point>(host, "Point")
        .def(py::init([](coord_t x, coord_t y) { return Slic3r::Point(x, y); }),
             py::arg("x"), py::arg("y"))
        .def_property("x", [](const Slic3r::Point& point) { return point.x(); },
                          [](Slic3r::Point& point, coord_t value) { point.x() = value; })
        .def_property("y", [](const Slic3r::Point& point) { return point.y(); },
                          [](Slic3r::Point& point, coord_t value) { point.y() = value; });

    py::class_<Slic3r::Polygon>(host, "Polygon")
        .def(py::init<>())
        .def("size", [](const Slic3r::Polygon& polygon) { return polygon.size(); })
        .def("is_valid", [](const Slic3r::Polygon& polygon) { return polygon.is_valid(); })
        .def("is_counter_clockwise", [](const Slic3r::Polygon& polygon) { return polygon.is_counter_clockwise(); })
        .def("is_clockwise", [](const Slic3r::Polygon& polygon) { return polygon.is_clockwise(); })
        .def("make_counter_clockwise", [](Slic3r::Polygon& polygon) { return polygon.make_counter_clockwise(); })
        .def("make_clockwise", [](Slic3r::Polygon& polygon) { return polygon.make_clockwise(); })
        .def("area", [](const Slic3r::Polygon& polygon) { return polygon.area(); })
        .def("length", [](const Slic3r::Polygon& polygon) { return polygon.length(); })
        .def("centroid", [](const Slic3r::Polygon& polygon) { return polygon.centroid(); })
        .def("contains", [](const Slic3r::Polygon& polygon, const Slic3r::Point& point) { return polygon.contains(point); },
             py::arg("point"))
        .def("translate", [](Slic3r::Polygon& polygon, double x, double y) { polygon.translate(x, y); },
             py::arg("x"), py::arg("y"))
        .def("rotate", [](Slic3r::Polygon& polygon, double angle) { polygon.rotate(angle); },
             py::arg("angle"))
        .def("rotate", [](Slic3r::Polygon& polygon, double angle, const Slic3r::Point& center) { polygon.rotate(angle, center); },
             py::arg("angle"), py::arg("center"))
        .def("scale", [](Slic3r::Polygon& polygon, double factor) { polygon.scale(factor); },
             py::arg("factor"))
        .def("reverse", [](Slic3r::Polygon& polygon) { polygon.reverse(); })
        .def("douglas_peucker", [](Slic3r::Polygon& polygon, double tolerance) { polygon.douglas_peucker(tolerance); },
             py::arg("tolerance"))
        .def("simplify", [](const Slic3r::Polygon& polygon, double tolerance) {
                 return polygons_to_list(polygon.simplify(tolerance));
             },
             py::arg("tolerance"))
        .def("offset", [](const Slic3r::Polygon& polygon, coord_t delta) {
                 return polygons_to_list(Slic3r::offset(polygon, static_cast<float>(delta)));
             },
             py::arg("delta"))
        .def_property_readonly("points", [](py::object self) {
            Slic3r::Polygon& polygon = self.cast<Slic3r::Polygon&>();
            py::list out;
            for (Slic3r::Point& point : polygon.points)
                out.append(py::cast(&point, py::return_value_policy::reference_internal, self));
            return out;
        })
        .def("append", [](Slic3r::Polygon& polygon, const Slic3r::Point& point) { polygon.append(point); },
             py::arg("point"))
        .def("set_points", [](Slic3r::Polygon& polygon, py::handle source) {
            if (!py::isinstance<py::sequence>(source) || py::isinstance<py::str>(source))
                throw py::value_error("set_points expects a sequence of Point");
            Slic3r::Points points;
            for (py::handle item : source)
                points.push_back(item.cast<Slic3r::Point>());
            if (points.size() < 3)
                throw py::value_error("set_points needs at least 3 points");
            polygon.points = std::move(points);
        }, py::arg("points"));
}

PYBIND11_EMBEDDED_MODULE(orca, module)
{
    register_geometry(module.def_submodule("host", "Host application API"));
}
