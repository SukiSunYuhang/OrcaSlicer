# Headless. Coordinates are scaled integers. One call per bound member.
# as_array needs numpy, which this embedded interpreter does not ship.
import orca

polygon = orca.host.Polygon()
polygon.set_points([
    orca.host.Point(0, 0),
    orca.host.Point(1000000, 0),
    orca.host.Point(1000000, 1000000),
    orca.host.Point(0, 1000000),
])
print("points", [(point.x, point.y) for point in polygon.points])
print("as_array", "目标无此函数")
print("size", polygon.size())
print("is_valid", polygon.is_valid())
print("area", polygon.area())
print("centroid", (polygon.centroid().x, polygon.centroid().y))
print("contains", polygon.contains(orca.host.Point(500000, 500000)))
print("is_counter_clockwise", polygon.is_counter_clockwise())
print("is_clockwise", polygon.is_clockwise())
polygon.make_counter_clockwise()
print("make_counter_clockwise", polygon.is_counter_clockwise())
polygon.make_clockwise()
print("make_clockwise", polygon.is_clockwise())
polygon.make_counter_clockwise()
polygon.translate(10, 20)
print("translate", (polygon.points[0].x, polygon.points[0].y))
polygon.rotate(0)
print("rotate", polygon.size())
polygon.rotate(0, orca.host.Point(0, 0))
print("rotate_center", polygon.size())
polygon.douglas_peucker(1)
print("douglas_peucker", polygon.size())
print("simplify", len(polygon.simplify(1)))
print("offset", len(polygon.offset(0)))
polygon.append(orca.host.Point(0, 500000))
print("append", polygon.size())
