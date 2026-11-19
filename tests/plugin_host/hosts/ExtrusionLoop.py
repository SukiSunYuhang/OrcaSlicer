assert len(fixture_loop.paths) == 1
path = fixture_loop.paths[0]
assert path.points_xy() == [(0, 0), (1000000, 0), (1000000, 1000000)]
assert path.role == "Outer wall"
assert fixture_loop.role == "Outer wall"
print("ok")
