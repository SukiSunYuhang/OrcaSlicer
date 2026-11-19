assert fixture_collection.size() == 3
assert len(fixture_collection.entities) == 3
flat = fixture_collection.flatten_paths()
assert len(flat) == 3
walls = fixture_collection.flatten_wall_paths()
assert len(walls) == 3
for path, outer in walls:
    assert outer is True
    assert path.points_xy() == [(0, 0), (1000000, 0), (1000000, 1000000)]
    assert path.role == "Outer wall"
print("ok")
