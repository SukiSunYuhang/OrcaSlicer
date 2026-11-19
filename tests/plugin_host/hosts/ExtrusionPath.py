import numpy as np

points = fixture_path.points()
assert points.shape == (3, 3)
assert points.dtype == np.int64
assert points.flags.writeable is False
assert points.tolist() == [
    [0, 0, 0],
    [1000000, 0, 0],
    [1000000, 1000000, 0],
]
assert fixture_path.points_xy() == [(0, 0), (1000000, 0), (1000000, 1000000)]
assert fixture_path.is_ironing is False
assert fixture_path.role == "Outer wall"
assert abs(fixture_path.width - 0.4) < 1e-6
assert abs(fixture_path.height - 0.2) < 1e-6
assert abs(fixture_path.mm3_per_mm - 0.1) < 1e-9
try:
    fixture_path.points_xy(2)
except ValueError as error:
    assert "preview point budget" in str(error)
else:
    raise AssertionError("points_xy should reject a limit below the point count")
print("ok")
