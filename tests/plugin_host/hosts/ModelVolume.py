import orca

vol = fixture_volume
assert vol.id() > 0
assert vol.name == "cube"
assert vol.type() == orca.host.ModelVolumeType.ModelPart
assert vol.is_model_part() is True
assert vol.is_modifier() is False
assert vol.is_negative_volume() is False
assert vol.is_support_enforcer() is False
assert vol.is_support_blocker() is False
assert vol.is_support_modifier() is False
assert isinstance(vol.extruder_id(), int)
assert vol.facets_count() == 12
assert vol.is_manifold() is True
assert vol.volume() > 0
assert vol.bounding_box().defined
assert vol.mesh().vertex_count() == 8
assert vol.mesh_errors_count() == 0
assert len(vol.offset()) == 3
assert len(vol.rotation()) == 3
assert len(vol.scaling_factor()) == 3
assert len(vol.mirror()) == 3
assert len(vol.matrix()) == 4
assert vol.is_fdm_support_painted() is False
assert vol.is_seam_painted() is False
assert vol.is_mm_painted() is False
assert vol.is_fuzzy_skin_painted() is False
assert vol.config_value("no_such_key") is None
print("ok")
