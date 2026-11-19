import numpy as np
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
assert abs(vol.volume() - 8000.0) < 1e-2
box = vol.bounding_box()
assert box.defined is True
assert box.min == (-10.0, -10.0, -10.0), box.min
assert box.max == (10.0, 10.0, 10.0), box.max
assert vol.mesh().vertex_count() == 8
# 网格被移到原点，原来的中心留在部件偏移里。
assert vol.offset() == (10.0, 10.0, 10.0), vol.offset()
assert vol.rotation() == (0.0, 0.0, 0.0)
assert vol.scaling_factor() == (1.0, 1.0, 1.0)
assert vol.mirror() == (1.0, 1.0, 1.0)
assert vol.config_keys() == []
assert vol.mesh_errors_count() == 0
matrix = np.asarray(vol.matrix())
assert matrix.shape == (4, 4), matrix.shape
expected = np.eye(4)
expected[0, 3] = 10.0
expected[1, 3] = 10.0
expected[2, 3] = 10.0
assert np.allclose(matrix, expected), matrix
assert vol.is_fdm_support_painted() is False
assert vol.is_seam_painted() is False
assert vol.is_mm_painted() is False
assert vol.is_fuzzy_skin_painted() is False
assert vol.config_value("no_such_key") is None
print("ok")
