# Headless. One call per bound member.
import orca

outer = orca.host.Polygon()
outer.set_points([
    orca.host.Point(0, 0),
    orca.host.Point(1000000, 0),
    orca.host.Point(1000000, 1000000),
    orca.host.Point(0, 1000000),
])
hole = orca.host.Polygon()
hole.set_points([
    orca.host.Point(200000, 200000),
    orca.host.Point(200000, 400000),
    orca.host.Point(400000, 400000),
    orca.host.Point(400000, 200000),
])
expolygon = orca.host.ExPolygon(outer, [hole])
print("contour", expolygon.contour.size())
print("holes", len(expolygon.holes))
expolygon.set_holes([hole])
print("set_holes", len(expolygon.holes))
print("area", expolygon.area())
print("is_valid", expolygon.is_valid())
print("contains", expolygon.contains(orca.host.Point(100000, 100000)))
print("num_contours", expolygon.num_contours())
expolygon.translate(0, 0)
expolygon.rotate(0)
expolygon.rotate(0, orca.host.Point(0, 0))
expolygon.scale(1)
expolygon.douglas_peucker(1)
print("translate", expolygon.contour.size())
print("rotate", expolygon.contour.size())
print("scale", expolygon.contour.size())
print("douglas_peucker", expolygon.contour.size())
print("simplify", len(expolygon.simplify(1)))
print("offset", len(expolygon.offset(0)))
other = orca.host.ExPolygon(outer)
print("union_ex", len(expolygon.union_ex(other)))
print("diff_ex", len(expolygon.diff_ex(other)))
print("intersection_ex", len(expolygon.intersection_ex(other)))
