import orca

assert fixture_model.object_count() == 1
assert fixture_model.object(0).name == "cube"
assert len(fixture_model.objects()) == 1
box = fixture_model.bounding_box()
assert box.defined is True
assert box.min == (100.0, 100.0, 0.0)
assert box.max == (120.0, 120.0, 20.0)
approx = fixture_model.bounding_box_approx()
assert approx.defined is True
assert approx.min == (100.0, 100.0, 0.0)
assert approx.max == (120.0, 120.0, 20.0)
assert fixture_model.max_z() == 20
assert fixture_model.material_count() == 0
assert fixture_model.is_fdm_support_painted() is False
assert fixture_model.is_seam_painted() is False
assert fixture_model.is_mm_painted() is False
assert fixture_model.is_fuzzy_skin_painted() is False
assert fixture_model.current_plate_index() == 0
assert fixture_model.designer() == ""
assert fixture_model.design_id() == ""
assert fixture_model.id() > 0
print("ok")
