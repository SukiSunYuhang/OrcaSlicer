assert fixture_collection.size() == 3
assert len(fixture_collection.entities) == 3
assert len(fixture_collection.flatten_paths()) == 3
assert fixture_collection.role
print("ok")
