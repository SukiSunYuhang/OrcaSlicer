import numpy as np

points = fixture_path.points()
assert points.shape == (3, 3)
assert points.dtype == np.int64
assert not points.flags.writeable
assert int(points[0, 2]) == 0
assert abs(fixture_path.width - 0.4) < 1e-6
assert abs(fixture_path.height - 0.2) < 1e-6
assert abs(fixture_path.mm3_per_mm - 0.1) < 1e-9
assert fixture_path.role
print("ok")
