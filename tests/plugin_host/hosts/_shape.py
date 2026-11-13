import numpy as np
import orca


def square():
    ring = orca.host.Polygon()
    ring.set_points(np.array([
        [0, 0],
        [1000000, 0],
        [1000000, 1000000],
        [0, 1000000],
    ], dtype=np.int64))
    return orca.host.ExPolygon(ring)
