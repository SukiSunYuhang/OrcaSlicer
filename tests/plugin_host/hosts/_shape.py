import orca


def square():
    ring = orca.host.Polygon()
    ring.set_points([
        orca.host.Point(0, 0),
        orca.host.Point(1000000, 0),
        orca.host.Point(1000000, 1000000),
        orca.host.Point(0, 1000000),
    ])
    return orca.host.ExPolygon(ring)
