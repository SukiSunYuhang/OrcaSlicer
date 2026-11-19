# 坐标是缩放后的整数，1 mm = 1_000_000。下面是边长 1 mm 的正方形。
import math

import numpy as np
import orca

SQUARE = np.array([
    [0, 0],
    [1000000, 0],
    [1000000, 1000000],
    [0, 1000000],
], dtype=np.int64)
SQUARE_AREA = 1000000000000.0


def square():
    polygon = orca.host.Polygon()
    polygon.set_points(SQUARE)
    return polygon


polygon = square()
assert polygon.size() == 4
assert polygon.is_valid() is True
assert polygon.is_counter_clockwise() is True
assert polygon.is_clockwise() is False
assert polygon.area() == SQUARE_AREA
centroid = polygon.centroid()
assert (centroid.x, centroid.y) == (500000, 500000)
assert polygon.contains(orca.host.Point(500000, 500000)) is True
assert polygon.contains(orca.host.Point(-1, -1)) is False

view = polygon.as_array()
assert view.shape == (4, 2)
assert view.dtype == np.int64
view[0, 0] = 11
assert polygon.points[0].x == 11

assert polygon.make_counter_clockwise() is False
assert polygon.make_clockwise() is True
assert polygon.is_clockwise() is True
polygon.make_counter_clockwise()
assert polygon.is_counter_clockwise() is True

polygon.translate(10, 20)
assert (polygon.points[0].x, polygon.points[0].y) == (21, 20)

turned = square()
turned.rotate(math.pi)
# 绕原点转 180°：(x, y) -> (-x, -y)。(0, 0) 不动。
assert [(point.x, point.y) for point in turned.points] == [
    (0, 0),
    (-1000000, 0),
    (-1000000, -1000000),
    (0, -1000000),
]
turned.rotate(math.pi, orca.host.Point(0, 0))
assert [(point.x, point.y) for point in turned.points] == [
    (0, 0),
    (1000000, 0),
    (1000000, 1000000),
    (0, 1000000),
]

simplified_source = square()
simplified_source.douglas_peucker(1)
assert simplified_source.size() == 4
assert simplified_source.area() == SQUARE_AREA

simplified = square().simplify(1)
assert len(simplified) == 1
assert simplified[0].size() == 4
assert simplified[0].area() == SQUARE_AREA

# jtMiter：正方形每边向外扩 delta，边长增加 2*delta。
grown = square().offset(1000)
assert len(grown) == 1
assert grown[0].size() == 4
assert grown[0].area() == 1002000.0 * 1002000.0
same = square().offset(0)
assert len(same) == 1
assert same[0].size() == 4
assert same[0].area() == SQUARE_AREA

appended = square()
appended.append(orca.host.Point(0, 500000))
assert appended.size() == 5
print("ok")
