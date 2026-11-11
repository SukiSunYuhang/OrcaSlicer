import orca

assert fixture_model.object_count() == 1
assert fixture_model.object(0).name == "cube"
assert len(fixture_model.objects()) == 1
assert fixture_model.bounding_box().defined
assert fixture_model.bounding_box_approx().defined
assert fixture_model.max_z() > 0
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
