import math

poly = orca.host.Polygon()
poly.append(orca.host.Point(0, 0))
poly.append(orca.host.Point(1000000, 0))
poly.append(orca.host.Point(0, 1000000))
poly.rotate(math.pi, orca.host.Point(0, 0))
print(poly.points[1].x < 0)
