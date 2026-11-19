# add_volume 默认把几何中心移到原点，20 mm 立方体的部件盒子是 [-10, 10]³。
# 物体上的 raw_mesh_bounding_box 会把部件偏移加回去，所以仍是 [0, 20]³。
import math

import orca

box = fixture_volume.bounding_box()
assert box.defined is True, box.defined
assert box.min == (-10.0, -10.0, -10.0), box.min
assert box.max == (10.0, 10.0, 10.0), box.max
assert box.size == (20.0, 20.0, 20.0), box.size
assert box.center == (0.0, 0.0, 0.0), box.center
# radius() 是半对角线：0.5 * |(20, 20, 20)|
assert abs(box.radius - 10.0 * math.sqrt(3.0)) < 1e-9, box.radius
print("ok")
