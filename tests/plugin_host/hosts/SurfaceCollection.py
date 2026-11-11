# 空集合上先写入切片，后面的 has / filter / set_type 才有内容可读。
import orca
from _shape import square

slices = fixture_region.slices
assert slices.empty()
slices.set([square()], orca.host.SurfaceType.stTop)
assert slices.size() == 1
assert slices.has(orca.host.SurfaceType.stTop)
assert not slices.has(orca.host.SurfaceType.stBottom)
top = slices.filter_by_type(orca.host.SurfaceType.stTop)
assert len(top) == 1
assert top[0].is_top()
slices.append([square()], orca.host.SurfaceType.stBottom)
assert slices.size() == 2
assert slices.has(orca.host.SurfaceType.stBottom)
slices.set_type(orca.host.SurfaceType.stInternal)
assert slices.has(orca.host.SurfaceType.stInternal)
assert len(slices.surfaces) == 2
surface = orca.host.Surface(orca.host.SurfaceType.stTop, square())
slices.set([surface])
assert slices.size() == 1
assert slices.surfaces[0].is_top()
slices.clear()
assert slices.empty()
print("ok")
