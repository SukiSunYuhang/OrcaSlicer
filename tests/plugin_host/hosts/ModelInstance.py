inst = fixture_instance
assert inst.id() > 0
assert inst.printable is True
assert inst.is_printable() is True
assert len(inst.offset()) == 3
assert len(inst.rotation()) == 3
assert len(inst.scaling_factor()) == 3
assert len(inst.mirror()) == 3
assert len(inst.matrix()) == 4
assert inst.is_left_handed() is False
assert inst.is_assemble_initialized() is False
assert len(inst.assemble_offset()) == 3
assert len(inst.assemble_rotation()) == 3
assert len(inst.assemble_matrix()) == 4
assert len(inst.offset_to_assembly()) == 3
box = inst.bounding_box()
assert box.defined
assert len(box.size) == 3
print("ok")
