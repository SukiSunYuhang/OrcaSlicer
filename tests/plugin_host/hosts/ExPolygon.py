# 外轮廓 1 mm 正方形，孔是 [0.2, 0.4] mm 的 0.2 mm 正方形。
# 面积单位与 Polygon.area 相同：外轮廓 1e12，孔 4e10，相减得 9.6e11。
import numpy as np
import orca

OUTER_AREA = 1000000000000.0
HOLE_AREA = 200000.0 * 200000.0
MATERIAL_AREA = OUTER_AREA - HOLE_AREA


def ring(points):
    polygon = orca.host.Polygon()
    polygon.set_points(np.array(points, dtype=np.int64))
    return polygon


def holed():
    outer = ring([
        [0, 0],
        [1000000, 0],
        [1000000, 1000000],
        [0, 1000000],
    ])
    hole = ring([
        [200000, 200000],
        [200000, 400000],
        [400000, 400000],
        [400000, 200000],
    ])
    return orca.host.ExPolygon(outer, [hole])


def solid():
    return orca.host.ExPolygon(ring([
        [0, 0],
        [1000000, 0],
        [1000000, 1000000],
        [0, 1000000],
    ]))


expolygon = holed()
assert expolygon.contour.size() == 4
assert len(expolygon.holes) == 1
assert expolygon.holes[0].is_clockwise() is True
assert expolygon.num_contours() == 2
assert expolygon.is_valid() is True
assert expolygon.area() == MATERIAL_AREA
assert expolygon.contains(orca.host.Point(100000, 100000)) is True
assert expolygon.contains(orca.host.Point(300000, 300000)) is False
assert expolygon.contains(orca.host.Point(-1, -1)) is False

expolygon.set_holes([expolygon.holes[0]])
assert len(expolygon.holes) == 1
assert expolygon.area() == MATERIAL_AREA

# 带孔的区域并上实心外轮廓，孔被填上。差集为空。交集仍是带孔区域。
union = holed().union_ex(solid())
assert len(union) == 1
assert union[0].area() == OUTER_AREA
assert len(union[0].holes) == 0
difference = holed().diff_ex(solid())
assert len(difference) == 0
intersection = holed().intersection_ex(solid())
assert len(intersection) == 1
assert intersection[0].area() == MATERIAL_AREA
assert intersection[0].contains(orca.host.Point(300000, 300000)) is False

moved = holed()
moved.translate(10, 20)
assert (moved.contour.points[0].x, moved.contour.points[0].y) == (10, 20)
assert (moved.holes[0].points[0].x, moved.holes[0].points[0].y) == (200010, 200020)

moved.rotate(0)
moved.rotate(0, orca.host.Point(0, 0))
assert moved.contour.size() == 4

scaled = holed()
scaled.scale(2)
assert (scaled.contour.points[1].x, scaled.contour.points[1].y) == (2000000, 0)
assert (scaled.holes[0].points[0].x, scaled.holes[0].points[0].y) == (400000, 400000)

kept = holed()
kept.douglas_peucker(1)
assert kept.contour.size() == 4
assert kept.holes[0].size() == 4

simplified = holed().simplify(1)
assert len(simplified) == 1
assert simplified[0].area() == MATERIAL_AREA

same = holed().offset(0)
assert len(same) == 1
assert same[0].area() == MATERIAL_AREA
print("ok")
