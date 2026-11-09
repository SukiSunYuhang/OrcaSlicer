poly = orca.host.Polygon()
poly.append(orca.host.Point(0, 0))
poly.append(orca.host.Point(1000000, 0))
poly.append(orca.host.Point(0, 1000000))
poly.points[1].x = 7
print(poly.points[1].x)
