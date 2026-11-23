# make_slices 只把各区域已经写好的切片合并成岛屿，它不切片网格。
# 所以先往区域里放一块正方形切片，再调用它。
import orca
from _shape import square

region = fixture_layer.regions()[0]
assert region.slices.empty()
assert fixture_layer.island_count == 0

region.slices.set([square()], orca.host.SurfaceType.stInternal)
assert region.slices.size() == 1

fixture_layer.make_slices()

assert fixture_layer.island_count == 1
assert len(fixture_layer.lslices()) == 1
assert fixture_layer.id == 0
assert abs(fixture_layer.height - 0.2) < 1e-9
assert abs(fixture_layer.print_z - 0.2) < 1e-9
assert abs(fixture_layer.slice_z - 0.1) < 1e-9
assert fixture_layer.lower_layer is None
assert fixture_layer.slice_inset_unavailable_reason() is not None
assert fixture_layer.upper_layer.id == fixture_upper_layer.id
assert fixture_upper_layer.lower_layer.id == fixture_layer.id
# 夹具没有做悬垂检测，也没有卷曲线。模型层没有支撑路径；支撑层有，但是空的。
assert fixture_layer.overhangs_for_lift() == []
assert fixture_layer.curl_lines() == []
assert fixture_layer.support_paths() is None
support = fixture_print_object.support_layers()[0]
assert support.support_paths() is not None
assert support.support_paths().size() == 0
assert support.id == 0
assert abs(support.height - 0.2) < 1e-9
assert abs(support.print_z - 0.2) < 1e-9
print("ok")
