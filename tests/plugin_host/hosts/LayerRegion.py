import orca

region = fixture_region
assert region.slices.empty()
assert region.fill_surfaces.empty()
assert region.perimeters.size() == 0
assert region.thin_fills.size() == 0
assert region.fills.size() == 0
assert region.layer().id == fixture_layer.id
print_region = region.region()
keys = print_region.config_keys()
assert len(keys) > 0
assert region.config_value(keys[0]) is not None
print("ok")
