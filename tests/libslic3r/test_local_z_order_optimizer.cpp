#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include "libslic3r/LocalZOrderOptimizer.hpp"
#include "libslic3r/LocalZ/LocalZSchedule.hpp"
#include "libslic3r/LocalZ/LocalZMaskPreparation.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/GCodeWriter.hpp"

#include <sstream>
#include <string>

using namespace Slic3r;

namespace {

std::vector<unsigned int> phase_tools(const LocalZSchedule& schedule)
{
    std::vector<unsigned int> tools;
    for (const LocalZScheduledPhase& phase : schedule.phases)
        tools.push_back(phase.extruder_id);
    return tools;
}

BoundingBox box_mm(double x0, double y0, double x1, double y1)
{
    return BoundingBox(Point::new_scale(x0, y0), Point::new_scale(x1, y1));
}

// Two objects with a mixed body each, as on the second layer of two 27 mm cubes. Object 0 alternates tools 1 and 3,
// and the painted ring around it starts with a taller pass of tool 3. Object 1 alternates tools 0 and 2.
std::vector<LocalZSchedulePass> two_object_passes(double ring_z = 0.45, size_t second_object = 1)
{
    return {{0, 0, 0.33, 1, 0, {1}}, {0, 1, 0.41, 1, 1, {3}}, {0, 2, ring_z, 4, 0, {3}},
            {second_object, 0, 0.33, 2, 0, {0}}, {second_object, 1, 0.41, 2, 1, {2}}};
}

LocalZObjectSpacing two_object_spacing(double gap_mm)
{
    LocalZObjectSpacing spacing;
    spacing.footprints = {{box_mm(0., 0., 27., 27.)}, {box_mm(27. + gap_mm, 0., 54. + gap_mm, 27.)}};
    spacing.clearance  = scale_(LOCAL_Z_EARLY_PASS_CLEARANCE_MM);
    spacing.max_step   = LOCAL_Z_EARLY_PASS_MAX_STEP_MM;
    return spacing;
}

} // namespace

TEST_CASE("Local-Z schedule prints a pass ahead only beside a separated object", "[LocalZ][Schedule]")
{
    // The bottom-up order brings tool 3 back for the ring after tool 2 printed object 1.
    CHECK(phase_tools(build_local_z_schedule(two_object_passes(), 1)) == std::vector<unsigned int>{1, 0, 3, 2, 3});

    SECTION("Objects far apart: the ring is printed with the body pass of the same tool")
    {
        const LocalZObjectSpacing spacing  = two_object_spacing(30.);
        const LocalZSchedule      schedule = build_local_z_schedule(two_object_passes(), 1, &spacing);
        REQUIRE(phase_tools(schedule) == std::vector<unsigned int>{1, 0, 3, 2});
        CHECK(schedule.phases[2].passes == std::vector<size_t>{1, 2});
        CHECK(schedule.final_extruder == 2);
        CHECK_FALSE(schedule.used_dependency_fallback);
    }
    SECTION("Objects closer than the clearance keep the bottom-up order")
    {
        const LocalZObjectSpacing spacing = two_object_spacing(LOCAL_Z_EARLY_PASS_CLEARANCE_MM - 1.);
        CHECK(phase_tools(build_local_z_schedule(two_object_passes(), 1, &spacing)) == std::vector<unsigned int>{1, 0, 3, 2, 3});
    }
    SECTION("An early pass needs enough headroom for its return travel")
    {
        LocalZObjectSpacing spacing = two_object_spacing(30.);
        spacing.max_early_print_z   = 0.44;
        CHECK(phase_tools(build_local_z_schedule(two_object_passes(), 1, &spacing)) == std::vector<unsigned int>{1, 0, 3, 2, 3});
        spacing.max_early_print_z = 0.45;
        CHECK(phase_tools(build_local_z_schedule(two_object_passes(), 1, &spacing)) == std::vector<unsigned int>{1, 0, 3, 2});
    }
    SECTION("A lower pass of the same object keeps the bottom-up order")
    {
        const LocalZObjectSpacing spacing = two_object_spacing(30.);
        CHECK(phase_tools(build_local_z_schedule(two_object_passes(0.45, 0), 1, &spacing)) ==
              std::vector<unsigned int>{1, 0, 3, 2, 3});
    }
    SECTION("A pass more than the maximum step above a waiting pass is not printed ahead")
    {
        const LocalZObjectSpacing spacing = two_object_spacing(30.);
        CHECK(phase_tools(build_local_z_schedule(two_object_passes(0.41 + LOCAL_Z_EARLY_PASS_MAX_STEP_MM + 0.05), 1, &spacing)) ==
              std::vector<unsigned int>{1, 0, 3, 2, 3});
    }
}

TEST_CASE("Local-Z object spacing compares every pair of instances", "[LocalZ][Schedule]")
{
    LocalZObjectSpacing spacing = two_object_spacing(30.);
    CHECK(spacing.separated(0, 1));
    CHECK(spacing.separated(1, 0));
    CHECK_FALSE(spacing.separated(0, 0));
    // A diagonal neighbour is apart by the larger of its gaps along X and Y.
    spacing.footprints[1] = {box_mm(30., 40., 57., 67.)};
    CHECK(spacing.separated(0, 1));
    // A second instance of object 1 next to object 0.
    spacing.footprints[1].emplace_back(box_mm(29., 0., 40., 10.));
    CHECK_FALSE(spacing.separated(0, 1));
    // An index without footprints is never separated.
    spacing.footprints.emplace_back();
    CHECK_FALSE(spacing.separated(0, 2));
    CHECK_FALSE(spacing.separated(0, 7));
}

TEST_CASE("A Local-Z travel lift comes down only at the destination", "[LocalZ][GCodeWriter]")
{
    const double z_hop  = GENERATE(0., 0.4);
    PrintConfig  config = static_cast<const PrintConfig&>(FullPrintConfig::defaults());
    config.z_hop.values              = {z_hop};
    config.retract_lift_above.values = {0.};
    config.retract_lift_below.values = {0.};
    GCodeWriter writer;
    writer.apply_print_config(config);
    writer.set_is_first_layer(false);
    writer.set_extruders({0});
    writer.set_extruder(0);
    GCodeString start;
    writer.travel_to_xyz(start, Vec3d(10., 10., 0.45), "start", true);

    // A retraction may already have asked for the usual lift; the travel lift replaces it.
    writer.lift(LiftType::NormalLift);
    GCodeString moves;
    writer.lift_for_travel(moves, 0.85, 0.41, "lift");
    writer.travel_to_xyz(moves, Vec3d(60., 10., 0.41), "travel");
    moves += writer.unlift();

    std::vector<std::string> lines;
    std::istringstream       text(moves.to_string());
    for (std::string line; std::getline(text, line);)
        if (!line.empty())
            lines.push_back(line.substr(0, line.find(';')));
    CAPTURE(moves.to_string());
    REQUIRE(lines.size() == 3);
    CHECK(lines[0].rfind("G1 Z.85", 0) == 0);
    CHECK(lines[1].find("X60") != std::string::npos);
    CHECK(lines[1].find('Z') == std::string::npos);
    CHECK(lines[2].rfind("G1 Z.41", 0) == 0);
    CHECK_THAT(writer.get_position().z(), Catch::Matchers::WithinAbs(0.41, 1e-9));
}

TEST_CASE("Local-Z schedule completes lower ready planes before reusing a higher tool", "[LocalZ][Schedule]")
{
    const std::vector<LocalZSchedulePass> passes{{0, 1, 0.20, 1, 1, {0}},
                                                 {1, 0, 0.10, 1, 0, {2}},
                                                 {0, 0, 0.08, 1, 0, {1}},
                                                 {1, 1, 0.20, 1, 1, {0}}};
    const auto                            schedule = build_local_z_schedule(passes, 0);
    REQUIRE(schedule.phases.size() == 3);
    CHECK(schedule.phases[0].extruder_id == 1);
    CHECK(schedule.phases[0].passes == std::vector<size_t>{2});
    CHECK(schedule.phases[1].extruder_id == 2);
    CHECK(schedule.phases[1].passes == std::vector<size_t>{1});
    CHECK(schedule.phases[2].extruder_id == 0);
    CHECK(schedule.phases[2].passes == std::vector<size_t>{0, 3});
    CHECK(schedule.final_extruder == 0);
    CHECK_FALSE(schedule.used_dependency_fallback);
}

TEST_CASE("Local-Z dependencies wait for every tool in a pass", "[LocalZ][Schedule]")
{
    const auto schedule = build_local_z_schedule({{0, 0, 0.1, 1, 0, {0, 1}}, {0, 1, 0.1, 1, 1, {0}}}, 0);
    REQUIRE(schedule.phases.size() == 3);
    CHECK(schedule.phases[0].passes == std::vector<size_t>{0});
    CHECK(schedule.phases[1].extruder_id == 1);
    CHECK(schedule.phases[1].passes == std::vector<size_t>{0});
    CHECK(schedule.phases[2].passes == std::vector<size_t>{1});
}

TEST_CASE("Local-Z height ordering retains active and next-plane tools", "[LocalZ][Schedule]")
{
    const auto schedule = build_local_z_schedule({{0, 2, 0.2, 0, 0, {1}}, {0, 0, 0.1, 0, 0, {0, 1, 2}}}, 0);
    REQUIRE(schedule.phases.size() == 4);
    CHECK(schedule.phases[0].extruder_id == 0);
    CHECK(schedule.phases[1].extruder_id == 2);
    CHECK(schedule.phases[2].extruder_id == 1);
    CHECK(schedule.phases[3].extruder_id == 1);
    CHECK(schedule.phases[3].passes == std::vector<size_t>{0});
    const auto empty = build_local_z_schedule({{0, 0, 0.1, 1, 0, {}}}, 2);
    CHECK(empty.phases.empty());
    CHECK(empty.final_extruder == 2);
}

TEST_CASE("Local-Z prepared masks preserve fixed paint and guard mixed boundaries", "[LocalZ][Masks]")
{
    const auto rectangle = [](double x0, double x1) {
        return ExPolygons{
            ExPolygon(Polygon({Point::new_scale(x0, 0), Point::new_scale(x1, 0), Point::new_scale(x1, 2), Point::new_scale(x0, 2)}))};
    };
    SubLayerPlan plan;
    plan.painted_masks_by_extruder       = {rectangle(0, 2), {}};
    plan.fixed_painted_masks_by_extruder = {{}, rectangle(1, 2)};
    const auto prepared                  = prepare_local_z_pass_masks(plan);
    REQUIRE(prepared.by_extruder.size() == 2);
    CHECK(prepared.by_extruder[1] == plan.fixed_painted_masks_by_extruder[1]);
    CHECK(intersection_ex(prepared.by_extruder[0], prepared.by_extruder[1]).empty());
    CHECK(!intersection_ex(prepared.by_extruder[0], rectangle(-0.05, 0)).empty());
    CHECK(prepared.raw_polygon_count == 2);
    CHECK(plan.painted_masks_by_extruder[0] == rectangle(0, 2));
}

TEST_CASE("Local-Z bucket ordering starts with the active extruder when possible", "[LocalZ][GCode]")
{
    const std::vector<unsigned int> ordered =
        LocalZOrderOptimizer::order_bucket_extruders({1, 2}, 2, 1);

    REQUIRE(ordered == std::vector<unsigned int>{2, 1});
}

TEST_CASE("Local-Z pass groups keep a matching active extruder bucket first", "[LocalZ][GCode]")
{
    const std::vector<size_t> ordered =
        LocalZOrderOptimizer::order_pass_group({{1}, {2}}, 2);

    REQUIRE(ordered == std::vector<size_t>{1, 0});
}

TEST_CASE("Local-Z pass groups keep original order when no bucket matches the active extruder", "[LocalZ][GCode]")
{
    const std::vector<size_t> ordered =
        LocalZOrderOptimizer::order_pass_group({{1}, {2}, {3}}, 0);

    REQUIRE(ordered == std::vector<size_t>{0, 1, 2});
}
