points = fixture_path.points()
assert len(points) == 3
assert abs(fixture_path.width - 0.4) < 1e-6
assert abs(fixture_path.height - 0.2) < 1e-6
assert abs(fixture_path.mm3_per_mm - 0.1) < 1e-9
assert fixture_path.role
print("ok")
