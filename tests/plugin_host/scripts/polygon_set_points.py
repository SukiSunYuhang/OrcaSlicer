poly = orca.host.Polygon()
poly.set_points([
    orca.host.Point(0, 0),
    orca.host.Point(2000000, 0),
    orca.host.Point(0, 2000000),
])
print(poly.size())
