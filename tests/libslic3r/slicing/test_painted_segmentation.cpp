#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/EdgeGrid.hpp"
#include "libslic3r/MultiMaterialSegmentation.hpp"
#include "libslic3r/Slicing/PaintedProjection.hpp"

using namespace Slic3r;

TEST_CASE("Paint projection keeps nearly touching holes from crossing", "[PaintSegmentation][Voronoi]")
{
    const Polygon outline{{-1000000, -1000000}, {1000000, -1000000}, {1000000, 1000000}, {-1000000, 1000000}};
    // The tip of the first hole crosses the second hole by less than one coordinate unit.
    const Polygon first{{-34843, 156413}, {0, 0}, {-13193, -62389}};
    Polygon second{{373, -3394}, {-16477, 149926}, {173863, 145156}};
    const bool separated = GENERATE(false, true);
    if (separated)
        second.translate(10000, 0);

    ExPolygons outlines{ExPolygon(outline)};
    outlines.front().holes = {first, second};
    EdgeGrid::Grid grid;
    build_painted_layer_grid(grid, outlines, get_extents(outlines));
    REQUIRE_FALSE(grid.has_intersecting_edges());
    REQUIRE(outlines.size() == 1);
    CHECK(outlines.front().contains(Point(-500000, -500000)));
    CHECK_FALSE(outlines.front().contains(Point(-16000, 30000)));
    CHECK_FALSE(outlines.front().contains(Point(70000, 100000)));
    if (separated)
        CHECK((outlines.front().holes == Polygons{first, second}));
}

TEST_CASE("A tiny bend at a paint transition keeps its wall color", "[PaintSegmentation][Voronoi]")
{
    // A sub-micron corner, a three-micron corner and a corner only 0.4um off the divider
    // vertex exercise crossing and snapping independently.
    const Point corner = GENERATE(Point(-7018863, -25320393), Point(-7016172, -25320830), Point(-7016172, -25321230));
    CAPTURE(corner.x(), corner.y());
    const Polygon outline{{-7504065, -25237228}, corner, {-7019172, -25320830}, {-6327717, -25427084}, {41017, -25923087}};
    ColoredLines  contour;
    for (const Line& line : outline.lines())
        contour.push_back({line, contour.size() < 2 ? 0 : 1});
    const auto regions = segment_painted_contours({contour}, 2);
    REQUIRE(regions.size() == 2);
    ExPolygons combined = regions[0];
    append(combined, regions[1]);
    const ExPolygons covered        = union_ex(combined);
    const double     area_tolerance = sqr(double(scale_(0.001)));
    CHECK(area(diff_ex(ExPolygons{ExPolygon(outline)}, covered)) <= area_tolerance);
    CHECK(area(intersection_ex(regions[0], regions[1])) <= area_tolerance);

    // The long painted edge lies immediately after the color transition.
    const Line& edge  = contour[2].line;
    bool        found = false;
    for (const ExPolygon& face : regions[1])
        for (const Line& boundary : face.contour.lines())
            found |= boundary.a == edge.a && boundary.b == edge.b;
    CHECK(found);
}
