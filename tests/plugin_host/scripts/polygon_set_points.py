import numpy as np

poly = orca.host.Polygon()
poly.set_points(np.array([
    [0, 0],
    [2000000, 0],
    [0, 2000000],
], dtype=np.int64))
print(poly.size())
