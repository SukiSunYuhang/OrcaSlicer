#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/MultiMaterialSegmentation.hpp"

using namespace Slic3r;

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
