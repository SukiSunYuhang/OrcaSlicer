import numpy as np

inst = fixture_instance
assert inst.id() > 0
assert inst.printable is True
assert inst.is_printable() is True
assert inst.offset() == (100.0, 100.0, 0.0)
assert inst.rotation() == (0.0, 0.0, 0.0)
assert inst.scaling_factor() == (1.0, 1.0, 1.0)
assert inst.mirror() == (1.0, 1.0, 1.0)
matrix = np.asarray(inst.matrix())
assert matrix.shape == (4, 4)
expected = np.eye(4)
expected[0, 3] = 100.0
expected[1, 3] = 100.0
assert np.allclose(matrix, expected)
assert inst.is_left_handed() is False
assert inst.is_assemble_initialized() is False
assert len(inst.assemble_offset()) == 3
assert len(inst.assemble_rotation()) == 3
assert len(inst.assemble_matrix()) == 4
assert len(inst.offset_to_assembly()) == 3
box = inst.bounding_box()
assert box.defined is True
assert box.min == (100.0, 100.0, 0.0)
assert box.max == (120.0, 120.0, 20.0)
assert box.size == (20.0, 20.0, 20.0)
assert box.center == (110.0, 110.0, 10.0)
print("ok")
